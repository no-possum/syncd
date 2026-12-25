/* SPDX-License-Identifier: MIT */
/*
 * rra_data.h — the RRA data channel: receiving objects, and (only when the
 * session's write policy allows puts) sending one.
 *
 * Wire format [V librra rrac_packet.h DataHeader/ChunkHeader, rrac.c rrac_recv_data]:
 *     object header   u32 object_id, u32 type_id, u32 flags
 *     then chunks     u16 size, u16 stuff, `size` bytes, zero padding to a 4-byte boundary
 *     last chunk      stuff & 0x8000
 *     pad length      (stuff & 0x000C) >> 2   (librra warns when it disagrees with `size`)
 * object_id == 0xFFFFFFFF is the end-of-data marker: a bare header, no chunks.
 *
 * Unknown until hardware shows it: what a non-final chunk's `stuff` looks like
 * when the DEVICE is the sender (librra as sender uses 0x0010, 0x0020, ... and
 * 0xFFA0|pad<<2 on the last one), the device's chunk size, and how a
 * zero-length object is framed (librra as sender emits no chunk at all for one,
 * which its own receiver could not read back).
 *
 * SENDING. rra_data_send_object() is the only function that writes to the data
 * channel. It is a port of librra rrac_send_data() and refuses to run unless
 * session->write_policy.allow_put is set: writing an object to the device is
 * how the historical protocol creates and updates records.
 */
#ifndef SYNCD_RRA_DATA_H
#define SYNCD_RRA_DATA_H

#include "../session/rra_session.h"

#define RRA_DATA_HEADER_SIZE 12
#define RRA_CHUNK_HEADER_SIZE 4
#define RRA_CHUNK_NOMINAL_MAX 0x1000u /* [V] librra CHUNK_MAX_SIZE (its own send size) */
#define RRA_OBJECT_ID_STOP 0xffffffffu
#define RRA_CHUNK_FLAG_LAST 0x8000u
#define RRA_CHUNK_PAD_MASK 0x000cu

typedef struct {
	uint32_t object_id;
	uint32_t type_id;
	uint32_t flags;
} rra_data_header_t;

typedef struct {
	uint32_t chunks;
	uint32_t pad_flag_mismatches;   /* chunks whose pad bits disagree with their size */
	uint32_t oversize_chunks;       /* chunks larger than RRA_CHUNK_NOMINAL_MAX */
	uint32_t nonzero_pad_bytes;     /* padding bytes that were not zero */
	uint16_t first_stuff, last_stuff;
} rra_data_stats_t;

/* Reads one 12-byte object header. */
rra_status_t rra_data_recv_header(rra_session_t *s, int64_t deadline_ms, rra_data_header_t *out);

/* Reads the chunk sequence following a non-STOP header. On RRA_OK *payload is
 * malloc'd (never NULL, even for length 0) and holds exactly *len bytes with
 * all padding removed. RRA_ERR_LIMIT if the object would exceed
 * limits.max_object_bytes (the channel is then out of sync: close the session). */
rra_status_t rra_data_recv_body(rra_session_t *s, int64_t deadline_ms, uint8_t **payload, size_t *len,
	rra_data_stats_t *stats);

/*
 * Writes one object: the 12-byte header, then chunks of at most
 * RRA_CHUNK_NOMINAL_MAX bytes, each zero-padded to 4 bytes.
 * [V librra rrac_send_data]: non-final chunks carry stuff 0x0010, 0x0020, ...
 * (+0x10 per chunk); the final chunk carries 0xFFA0 | pad << 2. On hardware
 * the DEVICE's own final chunks were seen to use exactly that last form
 * (0xFFA8 for a 2-byte pad); the non-final values are librra's, unverified.
 *
 * Refused with RRA_ERR_READ_ONLY (nothing written, refused_by_gate bumped)
 * unless write_policy.allow_put. RRA_ERR_ARG (nothing written) unless:
 *   flags == RRA_OBJECT_FLAG_NEW    and object_id == 0, or
 *   flags == RRA_OBJECT_FLAG_UPDATE and object_id is a real id (not 0, not STOP),
 * and length is 1..limits.max_object_bytes. librra never sends a zero-length
 * object ("Empty object ... ignoring") and never sends a STOP header after a
 * put (that code is #if 0), so neither exists here.
 *
 * A failure part-way leaves the data channel out of sync: close the session.
 */
rra_status_t rra_data_send_object(rra_session_t *s, uint32_t object_id, uint32_t type_id, uint32_t flags,
	const uint8_t *payload, size_t length);

#endif /* SYNCD_RRA_DATA_H */
