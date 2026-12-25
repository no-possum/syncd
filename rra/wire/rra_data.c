/* SPDX-License-Identifier: MIT */
#include "rra_data.h"
#include "rra_command.h"
#include "rra_io.h"

#include <stdlib.h>
#include <string.h>

/* A run of this many empty non-final chunks is treated as a broken stream
 * rather than followed forever. */
#define MAX_CONSECUTIVE_EMPTY_CHUNKS 16

rra_status_t rra_data_recv_header(rra_session_t *s, int64_t deadline_ms, rra_data_header_t *out)
{
	uint8_t raw[RRA_DATA_HEADER_SIZE];
	rra_status_t st = rra_io_read_full(s->data_fd, raw, sizeof(raw), deadline_ms, NULL);
	if (st != RRA_OK)
		return st;
	s->counters.data_bytes_received += sizeof(raw);
	out->object_id = rra_get_u32(raw);
	out->type_id = rra_get_u32(raw + 4);
	out->flags = rra_get_u32(raw + 8);
	if (s->trace)
		s->trace(s->trace_ctx, RRA_DIR_RECEIVED, RRA_CH_DATA, "object-header", raw, sizeof(raw));
	return RRA_OK;
}

rra_status_t rra_data_recv_body(rra_session_t *s, int64_t deadline_ms, uint8_t **payload, size_t *len,
	rra_data_stats_t *stats)
{
	rra_data_stats_t local;
	if (!stats)
		stats = &local;
	memset(stats, 0, sizeof(*stats));
	*payload = NULL;
	*len = 0;

	size_t total = 0, cap = 0;
	uint8_t *buf = malloc(1);
	if (!buf)
		return RRA_ERR_NOMEM;
	unsigned empty_run = 0;
	rra_status_t st;

	for (;;) {
		uint8_t raw[RRA_CHUNK_HEADER_SIZE];
		st = rra_io_read_full(s->data_fd, raw, sizeof(raw), deadline_ms, NULL);
		if (st != RRA_OK)
			break;
		s->counters.data_bytes_received += sizeof(raw);
		if (s->trace)
			s->trace(s->trace_ctx, RRA_DIR_RECEIVED, RRA_CH_DATA, "chunk-header", raw, sizeof(raw));

		uint16_t size = rra_get_u16(raw);
		uint16_t stuff = rra_get_u16(raw + 2);
		size_t pad = (size_t)((4 - (size & 3)) & 3);
		bool last = (stuff & RRA_CHUNK_FLAG_LAST) != 0;

		if (stats->chunks == 0)
			stats->first_stuff = stuff;
		stats->last_stuff = stuff;
		stats->chunks++;
		if (size > RRA_CHUNK_NOMINAL_MAX)
			stats->oversize_chunks++;
		if ((size_t)((stuff & RRA_CHUNK_PAD_MASK) >> 2) != pad) {
			stats->pad_flag_mismatches++;
			if (s->limits.strict_chunk_padding) {
				st = RRA_ERR_PROTOCOL;
				break;
			}
		}
		if (size == 0 && !last) {
			if (++empty_run > MAX_CONSECUTIVE_EMPTY_CHUNKS) {
				st = RRA_ERR_PROTOCOL;
				break;
			}
		} else {
			empty_run = 0;
		}
		if (total + size > s->limits.max_object_bytes) {
			st = RRA_ERR_LIMIT;
			break;
		}
		if (total + size > cap) {
			size_t want = cap ? cap * 2 : 0x2000;
			while (want < total + size)
				want *= 2;
			uint8_t *grown = realloc(buf, want);
			if (!grown) {
				st = RRA_ERR_NOMEM;
				break;
			}
			buf = grown;
			cap = want;
		}
		if (size) {
			st = rra_io_read_full(s->data_fd, buf + total, size, deadline_ms, NULL);
			if (st != RRA_OK)
				break;
			total += size;
		}
		if (pad) {
			uint8_t padding[3];
			st = rra_io_read_full(s->data_fd, padding, pad, deadline_ms, NULL);
			if (st != RRA_OK)
				break;
			for (size_t i = 0; i < pad; i++)
				if (padding[i])
					stats->nonzero_pad_bytes++;
		}
		s->counters.data_bytes_received += size + pad;
		if (last) {
			*payload = buf;
			*len = total;
			return RRA_OK;
		}
	}
	free(buf);
	return st;
}

rra_status_t rra_data_send_object(rra_session_t *s, uint32_t object_id, uint32_t type_id, uint32_t flags,
	const uint8_t *payload, size_t length)
{
	if (!s)
		return RRA_ERR_ARG;
	if (!s->write_policy.allow_put) {
		s->counters.refused_by_gate++;
		return RRA_ERR_READ_ONLY;
	}
	bool is_new = flags == RRA_OBJECT_FLAG_NEW && object_id == 0;
	bool is_update = flags == RRA_OBJECT_FLAG_UPDATE && object_id != 0 && object_id != RRA_OBJECT_ID_STOP;
	if ((!is_new && !is_update) || !payload || length == 0 || length > s->limits.max_object_bytes)
		return RRA_ERR_ARG;

	int64_t deadline = rra_deadline_in(s->io_timeout_ms);
	uint8_t header[RRA_DATA_HEADER_SIZE];
	rra_put_u32(header, object_id);
	rra_put_u32(header + 4, type_id);
	rra_put_u32(header + 8, flags);
	rra_status_t st = rra_io_write_full(s->data_fd, header, sizeof(header), deadline);
	if (st != RRA_OK)
		return st;
	s->counters.data_bytes_sent += sizeof(header);
	if (s->trace)
		s->trace(s->trace_ctx, RRA_DIR_SENT, RRA_CH_DATA, "object-header", header, sizeof(header));

	size_t offset = 0, left = length;
	uint16_t block = 0x0010;
	while (left) {
		size_t chunk = left < RRA_CHUNK_NOMINAL_MAX ? left : RRA_CHUNK_NOMINAL_MAX;
		size_t pad = (4 - (chunk & 3)) & 3;
		left -= chunk;
		uint16_t stuff = left ? block : (uint16_t)(0xffa0u | (pad << 2));
		uint8_t frame[RRA_CHUNK_HEADER_SIZE + RRA_CHUNK_NOMINAL_MAX + 3];
		rra_put_u16(frame, (uint16_t)chunk);
		rra_put_u16(frame + 2, stuff);
		memcpy(frame + RRA_CHUNK_HEADER_SIZE, payload + offset, chunk);
		memset(frame + RRA_CHUNK_HEADER_SIZE + chunk, 0, pad);
		/* every chunk gets a fresh deadline: a large file over a serial PPP link
		 * legitimately takes longer than one I/O timeout in total */
		st = rra_io_write_full(s->data_fd, frame, RRA_CHUNK_HEADER_SIZE + chunk + pad, rra_deadline_in(s->io_timeout_ms));
		if (st != RRA_OK)
			return st;
		s->counters.data_bytes_sent += RRA_CHUNK_HEADER_SIZE + chunk + pad;
		if (s->trace)
			s->trace(s->trace_ctx, RRA_DIR_SENT, RRA_CH_DATA, "chunk-header", frame, RRA_CHUNK_HEADER_SIZE);
		offset += chunk;
		block = (uint16_t)(block + 0x0010);
	}
	s->counters.objects_sent++;
	return RRA_OK;
}
