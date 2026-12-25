/* SPDX-License-Identifier: MIT */
#define _DEFAULT_SOURCE /* must precede any system header */
#include "dccm_control.h"
#include "../../support/byteorder.h"
#include "../../support/ioutil.h"
#include "../../support/log.h"
#include "../../support/secure.h"
#include "../../support/wstr.h"
#include "../auth/password_codec.h"

#include <fcntl.h>
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

/*
 * Info packet layout, all fields little-endian, offsets relative to the
 * start of the packet body (i.e. after the 4-byte length header consumed in
 * step 6). Confirmed directly against source (Tier 1, not RE-findings
 * inference): synce-device-legacy.c's synce_device_legacy_info_received()
 * parses this exact layout field-by-field with matching debug labels, and
 * utils.c's synce_guid_to_string()/synce_rapi_unicode_string_to_string_at_offset()
 * show exactly how the two variable parts work:
 *
 *   offset 0  (u32)  unknown
 *   offset 4  (u8)   os_major
 *   offset 5  (u8)   os_minor
 *   offset 6  (u16)  unknown / possibly build number
 *   offset 8  (u16)  cpu_type
 *   offset 10 (u16)  unknown
 *   offset 12 (u32)  unknown
 *   offset 16 (u32)  current_partner_id
 *   offset 20 (u32)  second partner id (unused downstream in the reference)
 *   offset 24 (u32)  offset to device name string
 *   offset 28 (u32)  offset to platform name string
 *   offset 32 (u32)  offset to model name string
 *
 * Correction from an earlier version of this file: the three string offsets
 * do NOT point at a length-prefixed string. synce_rapi_unicode_string_to_string_at_offset()
 * reads the u32 at the offset field as an absolute byte offset into the
 * packet, then calls wstr_to_utf8() on a plain NUL-terminated UTF-16LE
 * string starting there — no length field at that location at all. (The
 * original's wstr_to_utf8(LPCWSTR) has no bound past the NUL terminator,
 * trusting the device; this rewrite bounds the scan at the packet end
 * instead, since we don't control what a device sends.)
 *
 * The "GUID": synce_guid_to_string() is not a hash of anything — it
 * formats the raw first 16 bytes of the packet (offsets 0-15, i.e. the
 * unknown u32 + os_major/minor + unknown u16 + cpu_type + two more unknown
 * fields) as a Microsoft-GUID-shaped string, purely for a stable display/
 * cache-key tag. Pre-WM5 devices like the 728 don't report a real GUID —
 * this was never meant to be one. Replicated exactly here (not hashed with
 * something else) so a device looks the same way here as it would to the
 * original tooling.
 */
#define INFO_OFF_OS_MAJOR 4
#define INFO_OFF_OS_MINOR 5
#define INFO_OFF_CPU_TYPE 8
#define INFO_OFF_CURRENT_PARTNER_ID 16
#define INFO_OFF_SECOND_PARTNER_ID 20
#define INFO_OFF_DEVICE_NAME_PTR 24
#define INFO_OFF_PLATFORM_NAME_PTR 28
#define INFO_OFF_MODEL_NAME_PTR 32
#define INFO_FIXED_HEADER_SIZE 36
#define INFO_GUID_SOURCE_BYTES 16 /* pseudo-GUID is formatted from the packet's first 16 bytes */

struct dccm_control_conn {
	int fd;
	dccm_state_t state;

	uint8_t pw_key;           /* 0 until a header in the password-challenge range is seen */
	bool info_received;

	dccm_device_info_t info;
	bool info_valid;

	char *cached_password;    /* ASCII, owned; set on a successful provide_password() */

	time_t last_ping_sent;
	int missed_pings;       /* ping WRITES that failed */
	int unanswered_pings;   /* pings sent since the last echo was seen */
	unsigned pings_sent;
	unsigned ping_replies;
	bool peer_closed;
};

/* --- setup --- */

bool dccm_send_trigger(const char *device_ip)
{
	int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (fd < 0) {
		sr_error("socket(UDP) failed: %s", strerror(errno));
		return false;
	}

	struct sockaddr_in addr;
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_port = htons(DCCM_PORT);

	if (inet_pton(AF_INET, device_ip, &addr.sin_addr) != 1) {
		sr_error("invalid device IP '%s'", device_ip);
		close(fd);
		return false;
	}

	uint8_t trigger_byte = 0x7f;
	ssize_t n = sendto(fd, &trigger_byte, 1, 0, (struct sockaddr *)&addr, sizeof(addr));
	close(fd);

	if (n != 1) {
		sr_error("sendto(%s:%d) failed: %s", device_ip, DCCM_PORT, strerror(errno));
		return false;
	}

	sr_info("sent DCCM trigger byte to %s:%d", device_ip, DCCM_PORT);
	return true;
}

int dccm_listener_create(const char *bind_ip)
{
	int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0); /* pppd and rapi-fuse must not inherit the listener */
	if (fd < 0) {
		sr_error("socket(TCP) failed: %s", strerror(errno));
		return -1;
	}

	int one = 1;
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

	struct sockaddr_in addr;
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_port = htons(DCCM_PORT);

	if (bind_ip) {
		if (inet_pton(AF_INET, bind_ip, &addr.sin_addr) != 1) {
			sr_error("invalid bind_ip '%s'", bind_ip);
			close(fd);
			return -1;
		}
	} else {
		addr.sin_addr.s_addr = INADDR_ANY;
	}

	if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
		sr_error("bind(%s:%d) failed: %s", bind_ip ? bind_ip : "0.0.0.0", DCCM_PORT, strerror(errno));
		close(fd);
		return -1;
	}

	if (listen(fd, 4) != 0) {
		sr_error("listen() failed: %s", strerror(errno));
		close(fd);
		return -1;
	}

	sr_info("listening for DCCM callback on %s:%d", bind_ip ? bind_ip : "0.0.0.0", DCCM_PORT);
	return fd;
}

int dccm_listener_accept_from(int listener_fd, const char *expected_remote_ip, int timeout_seconds)
{
	time_t deadline = time(NULL) + timeout_seconds;

	for (;;) {
		int remaining = (int)(deadline - time(NULL));
		if (remaining <= 0) {
			sr_error("timed out waiting for a connection from %s", expected_remote_ip);
			return -1;
		}

		struct pollfd pfd = { .fd = listener_fd, .events = POLLIN };
		int rc = poll(&pfd, 1, remaining * 1000);
		if (rc < 0) {
			if (errno == EINTR)
				continue;
			sr_error("poll() on listener failed: %s", strerror(errno));
			return -1;
		}
		if (rc == 0)
			continue; /* loop back around; the deadline check above catches real expiry */

		struct sockaddr_in peer_addr;
		socklen_t peer_len = sizeof(peer_addr);
		int conn_fd = accept(listener_fd, (struct sockaddr *)&peer_addr, &peer_len);
		if (conn_fd >= 0)
			fcntl(conn_fd, F_SETFD, FD_CLOEXEC); /* an accepted socket is not inherited either */
		if (conn_fd < 0) {
			if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
				continue;
			sr_error("accept() failed: %s", strerror(errno));
			return -1;
		}

		char peer_ip[INET_ADDRSTRLEN];
		inet_ntop(AF_INET, &peer_addr.sin_addr, peer_ip, sizeof(peer_ip));

		if (strcmp(peer_ip, expected_remote_ip) == 0)
			return conn_fd;

		sr_warning("rejecting connection from unexpected peer %s (waiting for %s)", peer_ip, expected_remote_ip);
		close(conn_fd);
		/* keep looping — the real device may still connect before the deadline */
	}
}

/* --- lifecycle --- */

dccm_control_conn_t *dccm_control_conn_new(int accepted_fd)
{
	dccm_control_conn_t *conn = calloc(1, sizeof(*conn));
	if (!conn)
		return NULL;

	conn->fd = accepted_fd;
	conn->state = DCCM_STATE_WAITING_HEADER;
	return conn;
}

static void free_info(dccm_device_info_t *info)
{
	free(info->device_name);
	free(info->platform_name);
	free(info->model_name);
	memset(info, 0, sizeof(*info));
}

void dccm_control_conn_free(dccm_control_conn_t *conn)
{
	if (!conn)
		return;
	if (conn->fd >= 0)
		close(conn->fd);
	if (conn->info_valid)
		free_info(&conn->info);
	sr_secure_zero_str(conn->cached_password);
	free(conn->cached_password);
	free(conn);
}

dccm_state_t dccm_control_conn_state(const dccm_control_conn_t *conn)
{
	return conn->state;
}

const dccm_device_info_t *dccm_control_conn_info(const dccm_control_conn_t *conn)
{
	return conn->info_valid ? &conn->info : NULL;
}

bool dccm_control_conn_needs_password(const dccm_control_conn_t *conn)
{
	return conn->pw_key != 0;
}

const char *dccm_control_conn_cached_password(const dccm_control_conn_t *conn)
{
	return conn->cached_password;
}

uint8_t dccm_control_conn_pw_key(const dccm_control_conn_t *conn)
{
	return conn->pw_key;
}

/* Reads a plain NUL-terminated UTF-16LE string starting at `offset` within
 * `packet` (see the layout comment above the offset macros — this is NOT
 * length-prefixed). Returns NULL (with a warning, not a hard failure) if
 * the offset is out of range or no NUL terminator is found before the
 * packet ends — a malformed or unexpected field shouldn't take down the
 * whole parse. Bounding the scan at packet_size is a deliberate safety
 * addition over the original (which trusted the device to terminate within
 * bounds); see the file-header note above. */
static char *read_info_string(const uint8_t *packet, size_t packet_size, uint32_t offset)
{
	if (offset > packet_size) {
		sr_warning("info string offset 0x%x out of range (packet is %zu bytes)", offset, packet_size);
		return NULL;
	}

	/* Find the NUL terminator (a 0x0000 code unit), without reading past
	 * packet_size. Requires an even alignment for the remaining bytes to
	 * contain a whole number of wchar16_t units; an odd remainder means the
	 * last dangling byte can never complete a terminator, so just exclude it
	 * from the scan range. */
	size_t available_units = (packet_size - offset) / sizeof(wchar16_t);

	size_t unit_count = 0;
	while (unit_count < available_units) {
		uint16_t unit_le;
		memcpy(&unit_le, packet + offset + unit_count * sizeof(wchar16_t), sizeof(unit_le));
		if (letoh16(unit_le) == 0)
			break;
		unit_count++;
	}

	if (unit_count == available_units) {
		sr_warning("info string at 0x%x has no NUL terminator before packet end (%zu bytes)",
			offset, packet_size);
		return NULL;
	}

	wchar16_t *tmp = malloc(unit_count * sizeof(wchar16_t));
	if (unit_count > 0 && !tmp)
		return NULL;
	for (size_t i = 0; i < unit_count; i++) {
		uint16_t unit_le;
		memcpy(&unit_le, packet + offset + i * sizeof(wchar16_t), sizeof(unit_le));
		tmp[i] = letoh16(unit_le);
	}

	char *utf8 = wstr_to_utf8(tmp, unit_count);
	free(tmp);
	return utf8;
}

/* Replicates synce_guid_to_string() exactly (see the file-header note): not
 * a hash, just the packet's first 16 bytes formatted as a Microsoft-GUID-
 * shaped string. Caller guarantees packet_size >= INFO_GUID_SOURCE_BYTES
 * (parse_info_packet() already requires >= INFO_FIXED_HEADER_SIZE, which is
 * larger). */
static void format_pseudo_guid(const uint8_t *packet, char out[39])
{
	uint32_t v1_le;
	uint16_t v2_le, v3_le;
	memcpy(&v1_le, packet, sizeof(v1_le));
	memcpy(&v2_le, packet + 4, sizeof(v2_le));
	memcpy(&v3_le, packet + 6, sizeof(v3_le));

	snprintf(out, 39, "{%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}",
		letoh32(v1_le), letoh16(v2_le), letoh16(v3_le),
		packet[8], packet[9], packet[10], packet[11],
		packet[12], packet[13], packet[14], packet[15]);
}

static bool parse_info_packet(dccm_control_conn_t *conn, const uint8_t *packet, size_t size)
{
	if (size < INFO_FIXED_HEADER_SIZE) {
		sr_error("info packet too short: %zu bytes (need at least %d)", size, INFO_FIXED_HEADER_SIZE);
		return false;
	}

	dccm_device_info_t info;
	memset(&info, 0, sizeof(info));

	info.os_major = packet[INFO_OFF_OS_MAJOR];
	info.os_minor = packet[INFO_OFF_OS_MINOR];

	uint16_t cpu_type_le;
	memcpy(&cpu_type_le, packet + INFO_OFF_CPU_TYPE, sizeof(cpu_type_le));
	info.cpu_type = letoh16(cpu_type_le);

	uint32_t partner_le, second_partner_le;
	memcpy(&partner_le, packet + INFO_OFF_CURRENT_PARTNER_ID, sizeof(partner_le));
	memcpy(&second_partner_le, packet + INFO_OFF_SECOND_PARTNER_ID, sizeof(second_partner_le));
	info.current_partner_id = letoh32(partner_le);
	info.second_partner_id = letoh32(second_partner_le);

	uint32_t name_off_le, platform_off_le, model_off_le;
	memcpy(&name_off_le, packet + INFO_OFF_DEVICE_NAME_PTR, sizeof(name_off_le));
	memcpy(&platform_off_le, packet + INFO_OFF_PLATFORM_NAME_PTR, sizeof(platform_off_le));
	memcpy(&model_off_le, packet + INFO_OFF_MODEL_NAME_PTR, sizeof(model_off_le));

	info.device_name = read_info_string(packet, size, letoh32(name_off_le));
	info.platform_name = read_info_string(packet, size, letoh32(platform_off_le));
	info.model_name = read_info_string(packet, size, letoh32(model_off_le));
	format_pseudo_guid(packet, info.synth_guid);

	if (conn->info_valid)
		free_info(&conn->info);
	conn->info = info;
	conn->info_valid = true;

	sr_info("device info: CE %u.%u, cpu_type=%u, partner_id=0x%08x, name='%s', platform='%s', model='%s', pseudo_guid=%s",
		info.os_major, info.os_minor, info.cpu_type, info.current_partner_id,
		info.device_name ? info.device_name : "(none)",
		info.platform_name ? info.platform_name : "(none)",
		info.model_name ? info.model_name : "(none)",
		info.synth_guid);

	return true;
}

/*
 * Sequencing assumption (flagged for hardware confirmation, not just source
 * reading): RE findings §3 step 8 evaluates "if pw_key != 0" synchronously
 * the moment GOT_INFO is reached, with no further waiting. That only makes
 * sense if a password-challenge header (when the device sends one at all)
 * arrives BEFORE the info-length header in the control handshake loop, not
 * after. This implementation follows that literal reading: pw_key is
 * decided at GOT_INFO time using whatever's been seen so far, with no grace
 * period for a later challenge header. If real hardware turns out to send
 * the challenge header after the info packet, this decision point needs to
 * move — flag that during Phase 0/1 testing rather than assuming either way.
 */
dccm_step_result_t dccm_control_conn_step(dccm_control_conn_t *conn, int timeout_seconds)
{
	if (conn->state == DCCM_STATE_ERROR)
		return DCCM_STEP_ERROR;
	if (conn->state == DCCM_STATE_CONNECTED)
		return DCCM_STEP_CONNECTED;
	if (conn->state == DCCM_STATE_AUTH_PENDING)
		return DCCM_STEP_NEED_PASSWORD; /* nothing to read until the caller acts */

	uint32_t header_le;
	io_status_t rs = io_read_fully_timeout(conn->fd, &header_le, sizeof(header_le), timeout_seconds);
	if (rs == IO_TIMEOUT)
		return DCCM_STEP_WOULD_BLOCK;
	if (rs == IO_ERROR) {
		conn->state = DCCM_STATE_ERROR;
		return DCCM_STEP_ERROR;
	}

	uint32_t header = letoh32(header_le);

	if (header == 0) {
		sr_trace("DCCM keepalive/empty packet");
		return DCCM_STEP_PROGRESS; /* caller calls step() again */
	}

	if (header >= DCCM_MAX_PACKET_SIZE) {
		conn->pw_key = (uint8_t)(header & 0xff);
		sr_info("DCCM password challenge seen, pw_key=0x%02x", conn->pw_key);
		/* If info has already arrived, this is the point step 8 describes:
		 * decide now rather than waiting for another header. */
		if (conn->info_received) {
			conn->state = DCCM_STATE_AUTH_PENDING;
			return DCCM_STEP_NEED_PASSWORD;
		}
		return DCCM_STEP_PROGRESS;
	}

	if (header < DCCM_INFO_MIN_SIZE) {
		sr_error("control header 0x%x is neither keepalive, valid info length, nor password challenge", header);
		conn->state = DCCM_STATE_ERROR;
		return DCCM_STEP_ERROR;
	}

	/* 0x24 <= header < 512: an info packet of `header` bytes follows. */
	conn->state = DCCM_STATE_GETTING_INFO;

	uint8_t *packet = malloc(header);
	if (!packet) {
		sr_error("malloc(%u) failed for info packet", header);
		conn->state = DCCM_STATE_ERROR;
		return DCCM_STEP_ERROR;
	}

	rs = io_read_fully_timeout(conn->fd, packet, header, timeout_seconds > 0 ? timeout_seconds : 5);
	if (rs != IO_OK) {
		free(packet);
		conn->state = DCCM_STATE_ERROR;
		return DCCM_STEP_ERROR;
	}

	bool parsed = parse_info_packet(conn, packet, header);
	free(packet);
	if (!parsed) {
		conn->state = DCCM_STATE_ERROR;
		return DCCM_STEP_ERROR;
	}

	conn->info_received = true;
	conn->state = DCCM_STATE_GOT_INFO;

	if (conn->pw_key != 0) {
		conn->state = DCCM_STATE_AUTH_PENDING;
		return DCCM_STEP_NEED_PASSWORD;
	}

	conn->state = DCCM_STATE_CONNECTED;
	return DCCM_STEP_CONNECTED;
}

bool dccm_control_conn_provide_password(dccm_control_conn_t *conn, const char *ascii_password, bool *out_correct)
{
	if (conn->state != DCCM_STATE_AUTH_PENDING) {
		sr_error("provide_password() called outside DCCM_STATE_AUTH_PENDING");
		return false;
	}

	/* RE findings §5 item 1: shared wire scheme, 2-byte reply on this
	 * (port-5679) connection — see transport/auth/password_codec.h for why
	 * that differs from the port-990 RAPI session's 1-byte reply. */
	if (!password_codec_send(conn->fd, ascii_password, conn->pw_key)) {
		conn->state = DCCM_STATE_ERROR;
		return false;
	}

	bool correct = false;
	if (!password_codec_recv_reply(conn->fd, 2, 10, &correct)) {
		conn->state = DCCM_STATE_ERROR;
		return false;
	}

	*out_correct = correct;

	if (correct) {
		sr_secure_zero_str(conn->cached_password);
		free(conn->cached_password);
		conn->cached_password = strdup(ascii_password);
		conn->state = DCCM_STATE_CONNECTED;
	} else {
		/* RE findings §3 step 8: zero reply drops back to "provide again". */
		conn->state = DCCM_STATE_AUTH_PENDING;
	}

	return true;
}

/*
 * Consumes whatever the device has sent since we last looked: ping echoes
 * (4 bytes, DCCM_PING_MAGIC) and empty-header words. Non-blocking, whole
 * 4-byte words only. Also notices the peer closing the connection, which
 * nothing previously did — a dead control connection looked healthy until
 * pppd itself died.
 */
static void drain_incoming(dccm_control_conn_t *conn)
{
	for (;;) {
		struct pollfd pfd = { .fd = conn->fd, .events = POLLIN };
		if (poll(&pfd, 1, 0) <= 0)
			return;
		if (!(pfd.revents & POLLIN)) {
			if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))
				conn->peer_closed = true;
			return;
		}

		uint32_t word_le;
		ssize_t n = recv(conn->fd, &word_le, sizeof(word_le), MSG_PEEK | MSG_DONTWAIT);
		if (n == 0) {
			conn->peer_closed = true;
			sr_warning("DCCM control connection closed by the device");
			return;
		}
		if (n < 0) {
			if (errno == EINTR)
				continue;
			if (errno != EAGAIN && errno != EWOULDBLOCK)
				conn->peer_closed = true;
			return;
		}
		if ((size_t)n < sizeof(word_le))
			return; /* partial word: wait for the rest */

		if (recv(conn->fd, &word_le, sizeof(word_le), MSG_DONTWAIT) != (ssize_t)sizeof(word_le))
			return;
		uint32_t word = letoh32(word_le);
		if (word == DCCM_PING_MAGIC) {
			conn->unanswered_pings = 0;
			conn->ping_replies++;
			sr_trace("DCCM ping echo received (%u/%u)", conn->ping_replies, conn->pings_sent);
		} else if (word != 0) {
			sr_trace("DCCM: unexpected word 0x%08x on the control connection", word);
		}
	}
}

bool dccm_control_conn_maybe_ping(dccm_control_conn_t *conn)
{
	if (conn->state != DCCM_STATE_CONNECTED)
		return true; /* nothing to do yet */

	drain_incoming(conn);
	if (conn->peer_closed)
		return false;

	time_t now = time(NULL);
	if (conn->last_ping_sent != 0 && (now - conn->last_ping_sent) < DCCM_PING_INTERVAL_SEC)
		return true;

	uint32_t magic_le = htole32(DCCM_PING_MAGIC);
	if (!io_write_fully(conn->fd, &magic_le, sizeof(magic_le))) {
		conn->missed_pings++;
		return false;
	}

	conn->last_ping_sent = now;
	conn->pings_sent++;
	if (++conn->unanswered_pings >= 2)
		sr_warning("DCCM: %d consecutive pings without an echo", conn->unanswered_pings);
	return true;
}

bool dccm_control_conn_ping_timed_out(const dccm_control_conn_t *conn)
{
	return conn->missed_pings >= DCCM_MAX_MISSED_PINGS || conn->peer_closed ||
	       conn->unanswered_pings >= DCCM_MAX_UNANSWERED_PINGS;
}

bool dccm_control_conn_peer_closed(const dccm_control_conn_t *conn)
{
	return conn->peer_closed;
}

unsigned dccm_control_conn_pings_sent(const dccm_control_conn_t *conn)
{
	return conn->pings_sent;
}

unsigned dccm_control_conn_ping_replies(const dccm_control_conn_t *conn)
{
	return conn->ping_replies;
}

int dccm_control_conn_unanswered_pings(const dccm_control_conn_t *conn)
{
	return conn->unanswered_pings;
}
