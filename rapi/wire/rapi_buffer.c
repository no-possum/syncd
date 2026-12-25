/* SPDX-License-Identifier: MIT */
#define _DEFAULT_SOURCE /* must precede any system header — see support/byteorder.h */
#include "rapi_buffer.h"
#include "../../support/byteorder.h"
#include "../../support/log.h"

#include <poll.h>
#include <sys/socket.h>
#include <time.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>

#define RAPI_BUFFER_INITIAL_CAPACITY 64

struct rapi_buffer {
	uint8_t *data;
	size_t capacity;
	size_t size;       /* bytes actually holding data (write extent, or read extent after a recv) */
	size_t read_index;
};

rapi_buffer_t *rapi_buffer_new(void)
{
	rapi_buffer_t *buf = calloc(1, sizeof(*buf));
	return buf;
}

void rapi_buffer_free(rapi_buffer_t *buf)
{
	if (!buf)
		return;
	free(buf->data);
	free(buf);
}

void rapi_buffer_clear(rapi_buffer_t *buf)
{
	buf->size = 0;
	buf->read_index = 0;
}

size_t rapi_buffer_size(const rapi_buffer_t *buf)
{
	return buf->size;
}

const uint8_t *rapi_buffer_data(const rapi_buffer_t *buf)
{
	return buf->data;
}

size_t rapi_buffer_remaining(const rapi_buffer_t *buf)
{
	return buf->size - buf->read_index;
}

static bool ensure_capacity(rapi_buffer_t *buf, size_t needed_total)
{
	if (needed_total <= buf->capacity)
		return true;

	/* Doubling below would wrap (and then spin forever) once needed_total
	 * exceeds half the address space; refuse that outright. */
	if (needed_total > SIZE_MAX / 2) {
		sr_error("buffer size request %zu is unreasonably large", needed_total);
		return false;
	}

	size_t new_cap = buf->capacity ? buf->capacity : RAPI_BUFFER_INITIAL_CAPACITY;
	while (new_cap < needed_total)
		new_cap <<= 1;

	uint8_t *new_data = realloc(buf->data, new_cap);
	if (!new_data) {
		sr_error("realloc(%zu) failed", new_cap);
		return false;
	}
	buf->data = new_data;
	buf->capacity = new_cap;
	return true;
}

bool rapi_buffer_write_bytes(rapi_buffer_t *buf, const void *data, size_t size)
{
	if (!data && size > 0) {
		sr_error("NULL data with nonzero size");
		return false;
	}
	if (size > SIZE_MAX - buf->size) {
		sr_error("write of %zu bytes would overflow the buffer size", size);
		return false;
	}
	if (!ensure_capacity(buf, buf->size + size))
		return false;

	if (size > 0)
		memcpy(buf->data + buf->size, data, size);
	buf->size += size;
	return true;
}

bool rapi_buffer_write_u16(rapi_buffer_t *buf, uint16_t value)
{
	uint16_t le = htole16(value);
	return rapi_buffer_write_bytes(buf, &le, sizeof(le));
}

bool rapi_buffer_write_u32(rapi_buffer_t *buf, uint32_t value)
{
	uint32_t le = htole32(value);
	return rapi_buffer_write_bytes(buf, &le, sizeof(le));
}

bool rapi_buffer_write_string(rapi_buffer_t *buf, const wchar16_t *str)
{
	if (!str)
		return rapi_buffer_write_u32(buf, 0);

	uint32_t length = (uint32_t)(wstr_strlen(str) + 1); /* incl. NUL, matching reference */
	return rapi_buffer_write_u32(buf, 1) &&
	       rapi_buffer_write_u32(buf, length) &&
	       rapi_buffer_write_bytes(buf, str, length * sizeof(wchar16_t));
}

bool rapi_buffer_write_optional_string(rapi_buffer_t *buf, const wchar16_t *str)
{
	if (!str)
		return rapi_buffer_write_u32(buf, 0);

	uint32_t size_bytes = (uint32_t)((wstr_strlen(str) + 1) * sizeof(wchar16_t));
	return rapi_buffer_write_u32(buf, 1) &&
	       rapi_buffer_write_u32(buf, size_bytes) &&
	       rapi_buffer_write_u32(buf, 1) &&  /* send_data: always 1 for this shape — see file_ops.h */
	       rapi_buffer_write_bytes(buf, str, size_bytes);
}

bool rapi_buffer_write_optional_in(rapi_buffer_t *buf, const void *data, size_t size)
{
	if (!data)
		return rapi_buffer_write_u32(buf, 0);

	return rapi_buffer_write_u32(buf, 1) &&
	       rapi_buffer_write_u32(buf, (uint32_t)size) &&
	       rapi_buffer_write_bytes(buf, data, size);
}

bool rapi_buffer_write_optional_out(rapi_buffer_t *buf, bool present, size_t size)
{
	if (!present)
		return rapi_buffer_write_u32(buf, 0);

	/* presence, size, "send_data" flag (always 0 for a pure out-param — we're
	 * reserving space, not sending a current value) */
	return rapi_buffer_write_u32(buf, 1) &&
	       rapi_buffer_write_u32(buf, (uint32_t)size) &&
	       rapi_buffer_write_u32(buf, 0);
}

bool rapi_buffer_write_optional_inout(rapi_buffer_t *buf, const void *data, size_t size)
{
	if (!data)
		return rapi_buffer_write_u32(buf, 0);

	/* presence, size, send_data=1, then the current value */
	return rapi_buffer_write_u32(buf, 1) &&
	       rapi_buffer_write_u32(buf, (uint32_t)size) &&
	       rapi_buffer_write_u32(buf, 1) &&
	       rapi_buffer_write_bytes(buf, data, size);
}

bool rapi_buffer_read_bytes(rapi_buffer_t *buf, void *out, size_t size)
{
	if (rapi_buffer_remaining(buf) < size) {
		sr_error("short read: need %zu, have %zu", size, rapi_buffer_remaining(buf));
		return false;
	}
	if (out)
		memcpy(out, buf->data + buf->read_index, size);
	buf->read_index += size;
	return true;
}

bool rapi_buffer_read_u16(rapi_buffer_t *buf, uint16_t *out)
{
	uint16_t le;
	if (!rapi_buffer_read_bytes(buf, &le, sizeof(le)))
		return false;
	*out = letoh16(le);
	return true;
}

bool rapi_buffer_read_u32(rapi_buffer_t *buf, uint32_t *out)
{
	uint32_t le;
	if (!rapi_buffer_read_bytes(buf, &le, sizeof(le)))
		return false;
	*out = letoh32(le);
	return true;
}

bool rapi_buffer_read_string(rapi_buffer_t *buf, wchar16_t *out, uint32_t *inout_count)
{
	uint32_t presence = 0;
	if (!rapi_buffer_read_u32(buf, &presence))
		return false;

	if (presence != 1) {
		if (presence != 0)
			sr_warning("string presence flag not boolean: 0x%08x", presence);
		*inout_count = 0;
		return true;
	}

	uint32_t exact_count = 0;
	if (!rapi_buffer_read_u32(buf, &exact_count))
		return false;

	/* Compare in units, not bytes: exact_count * 2 can wrap a 32-bit size_t. */
	if (exact_count > rapi_buffer_remaining(buf) / sizeof(wchar16_t)) {
		sr_error("string length %u exceeds remaining buffer", exact_count);
		return false;
	}
	size_t byte_len = (size_t)exact_count * sizeof(wchar16_t);

	bool fits = exact_count <= *inout_count;
	if (fits) {
		memcpy(out, buf->data + buf->read_index, byte_len);
	} else {
		sr_warning("caller buffer (%u units) too small for wire string (%u units)",
			*inout_count, exact_count);
	}
	buf->read_index += byte_len;
	*inout_count = exact_count;
	return fits;
}

bool rapi_buffer_skip(rapi_buffer_t *buf, size_t n)
{
	if (rapi_buffer_remaining(buf) < n) {
		sr_error("cannot skip %zu bytes, only %zu remain", n, rapi_buffer_remaining(buf));
		return false;
	}
	buf->read_index += n;
	return true;
}

bool rapi_buffer_write_filetime(rapi_buffer_t *buf, uint32_t low, uint32_t high)
{
	return rapi_buffer_write_u32(buf, low) && rapi_buffer_write_u32(buf, high);
}

bool rapi_buffer_read_filetime(rapi_buffer_t *buf, uint32_t *out_low, uint32_t *out_high)
{
	uint32_t low, high;
	if (!rapi_buffer_read_u32(buf, &low) || !rapi_buffer_read_u32(buf, &high))
		return false;
	if (out_low)
		*out_low = low;
	if (out_high)
		*out_high = high;
	return true;
}

bool rapi_buffer_read_counted_string(rapi_buffer_t *buf, wchar16_t *out, uint32_t *inout_count)
{
	if (!out || !inout_count) {
		sr_error("rapi_buffer_read_counted_string: bad parameter");
		return false;
	}

	uint32_t exact_count = 0;
	if (!rapi_buffer_read_u32(buf, &exact_count))
		return false;

	if (exact_count > rapi_buffer_remaining(buf) / sizeof(wchar16_t)) {
		sr_error("counted string length %u exceeds remaining buffer", exact_count);
		return false;
	}
	size_t byte_len = (size_t)exact_count * sizeof(wchar16_t);

	/* Room for the terminator is part of the contract: see the header. */
	bool fits = (uint64_t)exact_count + 1 <= *inout_count;
	if (fits) {
		for (uint32_t i = 0; i < exact_count; i++) {
			uint16_t unit_le;
			memcpy(&unit_le, buf->data + buf->read_index + (size_t)i * sizeof(unit_le), sizeof(unit_le));
			out[i] = letoh16(unit_le);
		}
		out[exact_count] = 0;
	} else {
		sr_warning("caller buffer (%u units) too small for counted string (%u units + NUL)",
			*inout_count, exact_count);
	}
	buf->read_index += byte_len;
	*inout_count = exact_count;
	return fits;
}

bool rapi_buffer_read_optional_bytes(rapi_buffer_t *buf, void *out, size_t max_size)
{
	uint32_t have_parameter = 0;
	if (!rapi_buffer_read_u32(buf, &have_parameter))
		return false;

	if (have_parameter != 1) {
		if (have_parameter != 0)
			sr_warning("have_parameter not boolean: 0x%08x", have_parameter);
		return true;
	}

	uint32_t size = 0, have_value = 0;
	if (!rapi_buffer_read_u32(buf, &size))
		return false;
	if (!rapi_buffer_read_u32(buf, &have_value))
		return false;

	if (have_value != 1) {
		if (have_value != 0)
			sr_warning("have_value not boolean: 0x%08x", have_value);
		return true;
	}

	size_t to_copy = size < max_size ? size : max_size;
	/* Passing out == NULL to read_bytes discards (still bounds-checked). */
	if (!rapi_buffer_read_bytes(buf, out, to_copy))
		return false;

	if (size > max_size) {
		size_t overflow = size - max_size;
		sr_warning("optional param overflow by %zu bytes (wire says %u, caller has %zu)",
			overflow, size, max_size);
		if (!rapi_buffer_skip(buf, overflow))
			return false;
	}
	return true;
}

bool rapi_buffer_read_optional_u32(rapi_buffer_t *buf, bool *out_present, uint32_t *out_value)
{
	/* Implemented directly (not via rapi_buffer_read_optional_bytes) since
	 * that helper already consumes its own have_parameter field — delegating
	 * would read the presence flag twice. */
	uint32_t have_parameter = 0;
	if (!rapi_buffer_read_u32(buf, &have_parameter))
		return false;

	if (have_parameter != 1) {
		if (have_parameter != 0)
			sr_warning("have_parameter not boolean: 0x%08x", have_parameter);
		*out_present = false;
		*out_value = 0;
		return true;
	}

	uint32_t size = 0, have_value = 0;
	if (!rapi_buffer_read_u32(buf, &size))
		return false;
	if (!rapi_buffer_read_u32(buf, &have_value))
		return false;

	*out_present = true;
	*out_value = 0;

	if (have_value != 1) {
		if (have_value != 0)
			sr_warning("have_value not boolean: 0x%08x", have_value);
		return true;
	}

	uint32_t raw = 0;
	size_t to_copy = size < sizeof(raw) ? size : sizeof(raw);
	if (!rapi_buffer_read_bytes(buf, &raw, to_copy))
		return false;
	if (size > sizeof(raw)) {
		size_t overflow = size - sizeof(raw);
		sr_warning("optional u32 overflow by %zu bytes (wire says %u)", overflow, size);
		if (!rapi_buffer_skip(buf, overflow))
			return false;
	}

	*out_value = letoh32(raw);
	return true;
}

bool rapi_buffer_read_response_header(rapi_buffer_t *buf, rapi_response_header_t *header)
{
	uint32_t result_1 = 0;
	if (!rapi_buffer_read_u32(buf, &result_1))
		return false;

	header->protocol_failed = (result_1 == 1);
	header->hresult = 0;

	if (header->protocol_failed) {
		uint32_t result_2 = 0;
		if (!rapi_buffer_read_u32(buf, &result_2))
			return false;
		header->hresult = (int32_t)result_2;
	}
	return true;
}

bool rapi_buffer_send(int fd, rapi_buffer_t *buf)
{
	if (buf->size > RAPI_BUFFER_MAX_FRAME) {
		sr_error("refusing to send a %zu-byte frame (max %u)", buf->size, (unsigned)RAPI_BUFFER_MAX_FRAME);
		return false;
	}
	uint32_t size_le = htole32((uint32_t)buf->size);
	size_t total = sizeof(size_le) + buf->size;

	uint8_t *frame = malloc(total);
	if (!frame) {
		sr_error("malloc(%zu) failed for outgoing frame", total);
		return false;
	}
	memcpy(frame, &size_le, sizeof(size_le));
	memcpy(frame + sizeof(size_le), buf->data, buf->size);

	size_t written = 0;
	bool ok = true;
	while (written < total) {
		/* send(MSG_NOSIGNAL), not write(): a peer that has vanished (the
		 * normal failure mode on a dropped PPP link) must fail this call,
		 * not deliver SIGPIPE and kill a process that never asked to
		 * handle it. The ENOTSOCK fallback keeps pipes/files usable. */
		ssize_t n = send(fd, frame + written, total - written, MSG_NOSIGNAL);
		if (n < 0 && errno == ENOTSOCK)
			n = write(fd, frame + written, total - written);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			sr_error("send() failed: %s", strerror(errno));
			ok = false;
			break;
		}
		if (n == 0) {
			sr_error("send() made no progress with %zu bytes left", total - written);
			ok = false;
			break;
		}
		written += (size_t)n;
	}

	free(frame);
	return ok;
}

static int64_t monotonic_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* Reads exactly `size` bytes, giving up at `deadline_ms` (CLOCK_MONOTONIC).
 * The deadline covers the WHOLE read: a peer trickling bytes can no longer
 * re-arm the timeout on every partial read. */
static bool read_fully_until(int fd, void *out, size_t size, int64_t deadline_ms)
{
	uint8_t *p = out;
	size_t got = 0;
	while (got < size) {
		int64_t left = deadline_ms - monotonic_ms();
		int wait_ms = left > 0 ? (left > INT32_MAX ? INT32_MAX : (int)left) : 0;

		struct pollfd pfd = { .fd = fd, .events = POLLIN };
		int rc = poll(&pfd, 1, wait_ms);
		if (rc < 0) {
			if (errno == EINTR)
				continue;
			sr_error("poll() failed: %s", strerror(errno));
			return false;
		}
		if (rc == 0) {
			sr_error("timed out with %zu of %zu bytes received", got, size);
			return false;
		}
		if (pfd.revents & POLLNVAL) {
			sr_error("poll(): descriptor %d is not open", fd);
			return false;
		}
		if (!(pfd.revents & POLLIN)) {
			/* No readable data. POLLIN|POLLHUP falls through to read() below
			 * so buffered bytes are drained before EOF is reported. */
			sr_error("connection %s (got %zu of %zu bytes)",
				(pfd.revents & POLLERR) ? "error" : "hung up", got, size);
			return false;
		}

		ssize_t n = read(fd, p + got, size - got);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			sr_error("read() failed: %s", strerror(errno));
			return false;
		}
		if (n == 0) {
			sr_error("peer closed connection (got %zu of %zu bytes)", got, size);
			return false;
		}
		got += (size_t)n;
	}
	return true;
}

bool rapi_buffer_recv(int fd, rapi_buffer_t *buf, int timeout_seconds)
{
	/* One deadline for the whole frame (header + body). Clamp so a bad
	 * caller value can't overflow the millisecond arithmetic. */
	if (timeout_seconds < 0)
		timeout_seconds = 0;
	if (timeout_seconds > 24 * 3600)
		timeout_seconds = 24 * 3600;
	int64_t deadline_ms = monotonic_ms() + (int64_t)timeout_seconds * 1000;

	uint32_t size_le = 0;
	if (!read_fully_until(fd, &size_le, sizeof(size_le), deadline_ms))
		return false;

	uint32_t size = letoh32(size_le);

	/* The length prefix comes straight off the wire: bound it BEFORE it
	 * can drive an allocation. */
	if (size > RAPI_BUFFER_MAX_FRAME) {
		sr_error("declared frame size %u exceeds the %u-byte limit; rejecting",
			size, (unsigned)RAPI_BUFFER_MAX_FRAME);
		return false;
	}

	if (!ensure_capacity(buf, size))
		return false;

	if (size > 0 && !read_fully_until(fd, buf->data, size, deadline_ms))
		return false;

	buf->size = size;
	buf->read_index = 0;
	return true;
}
