/* SPDX-License-Identifier: MIT */
/*
 * rapi_session.h — the port-990 RAPI session: connect, optional password
 * check, then the begin-command/call pattern every individual RAPI verb
 * (CeGetVersionEx, CeFindFirstFile, ...) will be built on top of.
 *
 * Confirmed directly from source (connection.c's rapi_context_connect() and
 * rapi_context_call(), password.c's synce_password_send/recv_reply): this
 * is the CeRapiInit-equivalent the architecture doc's Phase 3 calls for.
 * Unlike transport/control (RE-findings-derived, Tier 2 confidence), this
 * module's wire behavior is Tier 1 — read straight from working reference
 * code, not reconstructed from disassembly.
 *
 * Sequence (rapi_context_connect(), the "original dccm or vdccm" / legacy
 * serial branch — the only one relevant to a CE3/HPC2000 target per this
 * project's scope):
 *   1. TCP connect to <device_ip>:RAPI_PORT (990).
 *   2. If a password is configured: send it via the same XOR scheme used on
 *      the control connection (transport/auth/password_codec.h), but read
 *      back only a 1-byte reply here, not 2 — see password_codec.h's file
 *      comment for why the two connections differ.
 *   3. That's it — no further handshake. The connection is now a live RAPI
 *      wire (rapi/wire/rapi_buffer.h) ready for begin/call pairs.
 *
 * Per-call pattern (rapi_context_begin_command() / rapi_context_call()):
 *   - begin: reset the send buffer, write the opcode.
 *   - (caller writes verb-specific parameters directly via the rapi_buffer_t
 *     rapi_session_send_buffer() exposes — this module doesn't know about
 *     individual verbs; that's rapi/ops, not yet built.)
 *   - call: send the buffer framed, receive a framed reply, read result_1/
 *     result_2 via rapi_buffer_read_response_header(). If protocol_failed,
 *     the call is over (hresult is the error) — no verb-specific fields to
 *     read. Otherwise the caller reads whatever that verb's response
 *     contains from rapi_session_recv_buffer().
 */
#ifndef SYNCD_RAPI_SESSION_H
#define SYNCD_RAPI_SESSION_H

#include "../wire/rapi_buffer.h"

#include <stdbool.h>
#include <stdint.h>

#define RAPI_PORT 990

typedef struct rapi_session rapi_session_t;

typedef enum {
	RAPI_SESSION_OK,
	RAPI_SESSION_CONNECT_FAILED,
	RAPI_SESSION_ACCESS_DENIED,  /* password missing, wrong, or rejected */
	RAPI_SESSION_IO_ERROR,
} rapi_session_open_result_t;

/*
 * Connects to device_ip:RAPI_PORT and, if password is non-NULL and
 * non-empty, performs the password check using `key` (the pw_key learned
 * from the transport/control connection to the same device — see
 * dccm_control_conn_needs_password()/cached_password()). Pass password ==
 * NULL (or "") to skip the check entirely, matching the reference
 * implementation's `if (password && strlen(password))` guard.
 *
 * On any failure, *out_session is left NULL. On RAPI_SESSION_OK,
 * *out_session is ready for rapi_session_call().
 */
rapi_session_open_result_t rapi_session_open(const char *device_ip, const char *password, uint8_t key,
	rapi_session_t **out_session);

/* Same as rapi_session_open(), but against an explicit port instead of the
 * fixed RAPI_PORT. rapi_session_open() is just this with port=RAPI_PORT.
 * Exists both for testing (a loopback fixture can't bind the real,
 * privileged 990) and because a future proxy/tunnel transport might
 * legitimately need a different port. */
rapi_session_open_result_t rapi_session_open_at(const char *device_ip, uint16_t port, const char *password,
	uint8_t key, rapi_session_t **out_session);

/* Makes rapi_session_open() use `port` from now on (0 = RAPI_PORT again), for the
 * whole process. For `syncd rapi --rapi-port N`, which runs tool code that
 * calls rapi_session_open(). Not thread-safe: call it before opening sessions. */
void rapi_session_set_default_port(uint16_t port);

void rapi_session_close(rapi_session_t *session);

/* The send buffer a caller writes verb-specific parameters into after
 * rapi_session_begin_command(). Owned by the session; do not free it. */
rapi_buffer_t *rapi_session_send_buffer(rapi_session_t *session);

/* The recv buffer a caller reads verb-specific response fields from after a
 * successful rapi_session_call(). Owned by the session; do not free it. */
rapi_buffer_t *rapi_session_recv_buffer(rapi_session_t *session);

/* Clears the send buffer and writes `opcode` as its first field. */
bool rapi_session_begin_command(rapi_session_t *session, uint32_t opcode);

/* Sends the send buffer (framed), receives a framed reply into the recv
 * buffer, and reads the response header (result_1, and result_2 if
 * result_1 indicated failure). `timeout_seconds` bounds the receive wait
 * (the reference implementation uses 120s for this; pass that unless a
 * caller has a specific reason not to).
 *
 * Returns false on any I/O failure. On true, check header->protocol_failed:
 * if true, the call failed before producing verb-specific fields (hresult
 * is why) and nothing more should be read from the recv buffer; if false,
 * the caller reads that verb's fields from rapi_session_recv_buffer(). */
bool rapi_session_call(rapi_session_t *session, int timeout_seconds, rapi_response_header_t *header);

/* --- Lower-level pieces for ops that don't fit the standard begin/call
 * shape (CeRapiInvoke: two reply frames in buffered mode, an unframed raw
 * duplex stream in stream mode). rapi_session_call() is equivalent to
 * send_request() + recv_frame() + rapi_buffer_read_response_header(). --- */

/* Sends the current send buffer, framed. */
bool rapi_session_send_request(rapi_session_t *session);

/* Receives ONE framed reply into the recv buffer (replacing its content),
 * without parsing any header. */
bool rapi_session_recv_frame(rapi_session_t *session, int timeout_seconds);

/* The underlying fd, for raw (unframed) I/O after a command that switches
 * the connection into a stream. Owned by the session. */
int rapi_session_fd(const rapi_session_t *session);

#endif /* SYNCD_RAPI_SESSION_H */
