/* SPDX-License-Identifier: MIT */
/*
 * rra_session.h — one RRA session: the command channel and the data channel
 * the device opened back to the host (librra rrac.c: struct _RRAC), plus the
 * limits and counters every layer above shares.
 *
 * The session only owns two already-connected sockets. How they came to exist
 * (rra_listener + a RAPI CeStartReplication issued by somebody else, or a
 * socketpair in a test) is none of its business.
 */
#ifndef SYNCD_RRA_SESSION_H
#define SYNCD_RRA_SESSION_H

#include "../rra_status.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define RRA_PORT 5678               /* [V] librra rrac.c RRAC_PORT, sync-engine constants.py */
#define RRA_DEFAULT_IO_TIMEOUT_MS 30000 /* [V] librra RRAC_TIMEOUT = 30 s */

typedef struct {
	uint32_t max_object_bytes;  /* per-object payload cap on the data channel */
	uint32_t max_types;         /* datastore types accepted from discovery */
	uint32_t max_ids_per_type;  /* object ids remembered per datastore */
	bool strict_chunk_padding;  /* true: a chunk whose pad bits disagree with its size is an error
	                             * (librra only warns; default false until hardware shows what the
	                             * device really sends) */
} rra_limits_t;

void rra_limits_default(rra_limits_t *limits);

/*
 * WRITE POLICY. A session is read-only unless its owner turns individual
 * classes of device-mutating messages on. Everything defaults to false; the
 * gate in wire/rra_command.c and the data-channel sender in wire/rra_data.c
 * consult this and nothing else. See docs/design/RRA_WRITE_DESIGN.md.
 *
 *   allow_ack     0x65 host->device "mark object unchanged" (changes the
 *                 device's per-object sync state, not the object)
 *   allow_put     objects on the data channel (create / update), the 0x65
 *                 id confirmation that follows a put, and 0x6F sub 6
 *   allow_delete  0x66 (deletes an object ON THE DEVICE)
 */
typedef struct {
	bool allow_ack;
	bool allow_put;
	bool allow_delete;
} rra_write_policy_t;

typedef enum { RRA_CH_COMMAND = 0, RRA_CH_DATA = 1 } rra_channel_t;
typedef enum { RRA_DIR_SENT = 0, RRA_DIR_RECEIVED = 1 } rra_direction_t;

/* Optional observer for every framed unit crossing the wire: whole command
 * messages (header + payload), data-channel object headers and chunk headers
 * (`what` says which; chunk payload bytes are not traced, they are the object). */
typedef void (*rra_trace_fn)(void *ctx, rra_direction_t dir, rra_channel_t ch, const char *what,
	const uint8_t *bytes, size_t len);

typedef struct {
	uint64_t cmd_messages_sent, cmd_messages_received;
	uint64_t cmd_bytes_sent, cmd_bytes_received;
	uint64_t data_bytes_received;
	uint64_t data_bytes_sent; /* stays 0 unless the write policy allows puts */
	uint64_t refused_by_gate; /* messages the gate refused to send (not a read message, or not allowed by the write policy) */
	/* write path (all stay 0 in a read-only session) */
	uint64_t acks_sent;        /* 0x65 mark-unchanged */
	uint64_t objects_sent;     /* objects written to the data channel */
	uint64_t id_confirms_sent; /* 0x65 with flags 0x08000000 */
	uint64_t commits_sent;     /* 0x6F sub 6 */
	uint64_t deletes_sent;     /* 0x66 */
} rra_counters_t;

typedef struct rra_session {
	int cmd_fd;
	int data_fd;
	int io_timeout_ms;
	rra_limits_t limits;
	rra_counters_t counters;
	rra_trace_fn trace;
	void *trace_ctx;
	rra_write_policy_t write_policy; /* all false after rra_session_create */
} rra_session_t;

/* Takes ownership of both fds (closed by rra_session_close, also when create
 * fails). `limits` may be NULL for the defaults. */
rra_status_t rra_session_create(int cmd_fd, int data_fd, const rra_limits_t *limits, rra_session_t **out);

void rra_session_set_trace(rra_session_t *s, rra_trace_fn trace, void *ctx);

/* Replaces the session's write policy. NULL = read-only (everything off). */
void rra_session_set_write_policy(rra_session_t *s, const rra_write_policy_t *policy);

/* Closes both channels (data first, then command, as librra does) and frees
 * the session. There is no "goodbye" message in the historical protocol. */
void rra_session_close(rra_session_t *s);

#endif /* SYNCD_RRA_SESSION_H */
