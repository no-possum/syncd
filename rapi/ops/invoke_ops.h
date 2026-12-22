/*
 * invoke_ops.h — CeRapiInvoke (opcode 0x45): run an exported function from a
 * DLL on the device, either as one buffered request/reply or as a raw
 * duplex byte stream.
 *
 * Wire behavior here is hardware-confirmed (HP Jornada 720, CE 3.0 build
 * 126, wire-captured). Developer-facing detail — writing the device-side
 * function, designing a stream protocol, pitfalls — lives in
 * docs/RAPI_INVOKE_DEVELOPER_GUIDE.md; this header is the host API contract.
 *
 * Payloads are opaque. Nothing here swaps, interprets, or frames them: the
 * invoked function and its caller agree on the layout. Use the
 * rapi_pack_*()/rapi_unpack_*() helpers below (explicit little-endian)
 * rather than memcpy'ing structs.
 *
 * DLL paths and function names are UTF-8 at this API. Either '\' or '/' path
 * separators work on the device.
 */
#ifndef SYNCE_REVISITED_INVOKE_OPS_H
#define SYNCE_REVISITED_INVOKE_OPS_H

#include "../session/rapi_session.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define RAPI_OP_INVOKE 0x45u

/* Sanity bound on a buffered output payload (the real bound is the frame). */
#define RAPI_INVOKE_MAX_OUTPUT (16u * 1024u * 1024u)

/* --- explicit little-endian payload helpers --- */

static inline void rapi_pack_u16(uint8_t *dst, uint16_t v)
{
	dst[0] = (uint8_t)v;
	dst[1] = (uint8_t)(v >> 8);
}

static inline void rapi_pack_u32(uint8_t *dst, uint32_t v)
{
	dst[0] = (uint8_t)v;
	dst[1] = (uint8_t)(v >> 8);
	dst[2] = (uint8_t)(v >> 16);
	dst[3] = (uint8_t)(v >> 24);
}

static inline uint16_t rapi_unpack_u16(const uint8_t *src)
{
	return (uint16_t)(src[0] | (src[1] << 8));
}

static inline uint32_t rapi_unpack_u32(const uint8_t *src)
{
	return (uint32_t)src[0] | ((uint32_t)src[1] << 8) | ((uint32_t)src[2] << 16) | ((uint32_t)src[3] << 24);
}

/* ===================== buffered mode ===================== */

typedef struct {
	/* false when the device sent no results at all — a missing function
	 * (the only case observed on hardware) produces a 4-byte reply with
	 * nothing after it. last_error/return_value are then meaningless. */
	bool executed;
	uint32_t last_error;   /* GetLastError() on the device after the call */
	int32_t return_value;  /* the invoked function's own HRESULT */
	uint8_t *output;       /* owned; NULL when output_len == 0 */
	uint32_t output_len;
} rapi_invoke_result_t;

void rapi_invoke_result_free(rapi_invoke_result_t *result);

/*
 * One request, one reply. Returns true if the exchange completed cleanly —
 * regardless of what the device reported; check out->executed, then
 * out->return_value (a FAILED() HRESULT is a function-level failure, not a
 * transport one). Returns false on I/O failure or a malformed reply; *out
 * is zeroed. The session stays aligned and reusable after any true return.
 *
 * input may be NULL only when input_len == 0. timeout_seconds bounds the
 * wait for the reply: size it for the invoked function, since it runs
 * between send and reply.
 */
bool rapi_op_invoke_buffered(rapi_session_t *session, const char *dll_path_utf8,
	const char *function_name_utf8, const uint8_t *input, uint32_t input_len,
	int timeout_seconds, rapi_invoke_result_t *out);

/* ===================== stream mode ===================== */

typedef struct rapi_invoke_stream rapi_invoke_stream_t;

typedef enum {
	RAPI_INVOKE_STREAM_OK,
	RAPI_INVOKE_STREAM_BAD_ARGS,
	RAPI_INVOKE_STREAM_CONNECT_FAILED,
	RAPI_INVOKE_STREAM_ACCESS_DENIED,
	RAPI_INVOKE_STREAM_IO_ERROR,        /* send failed, or no ack */
	RAPI_INVOKE_STREAM_DEVICE_ERROR,    /* nonzero ack: the call could not be started */
} rapi_invoke_stream_result_t;

typedef enum {
	RAPI_STREAM_OK,
	RAPI_STREAM_TIMEOUT, /* nothing arrived within the timeout */
	RAPI_STREAM_CLOSED,  /* peer closed (EOF) or the connection broke */
} rapi_stream_status_t;

/*
 * Opens a NEW connection to device_ip:990 (password check as for
 * rapi_session_open), sends the stream-mode invoke on it, and reads the
 * device's raw 4-byte ack. Ack 0 = started; nonzero (0x78 for a missing
 * function) = not started, reported as DEVICE_ERROR with *out_last_error set
 * (may be NULL). The ack arrives BEFORE the function finishes and says
 * nothing about its eventual result.
 *
 * Until the function returns, the connection is a raw byte pipe owned by
 * that function — message framing is entirely its own protocol — and the
 * host receives no signal when it returns. When it does, rapisrv resumes
 * ordinary command processing on the same connection.
 */
rapi_invoke_stream_result_t rapi_invoke_stream_open(const char *device_ip, const char *password, uint8_t key,
	const char *dll_path_utf8, const char *function_name_utf8, const uint8_t *input, uint32_t input_len,
	int handshake_timeout_seconds, rapi_invoke_stream_t **out_stream, uint32_t *out_last_error);

/* Same, against an explicit port (tests can't bind 990). */
rapi_invoke_stream_result_t rapi_invoke_stream_open_at(const char *device_ip, uint16_t port, const char *password,
	uint8_t key, const char *dll_path_utf8, const char *function_name_utf8, const uint8_t *input,
	uint32_t input_len, int handshake_timeout_seconds, rapi_invoke_stream_t **out_stream,
	uint32_t *out_last_error);

/* Same, on an EXISTING session the caller owns (the stream borrows it). The
 * session is unusable for anything else until the function has returned and
 * the caller knows that — see rapi_invoke_stream_detach(). */
rapi_invoke_stream_result_t rapi_invoke_stream_start(rapi_session_t *session, const char *dll_path_utf8,
	const char *function_name_utf8, const uint8_t *input, uint32_t input_len,
	int handshake_timeout_seconds, rapi_invoke_stream_t **out_stream, uint32_t *out_last_error);

/* Reads exactly len bytes. TIMEOUT only if nothing at all arrived in time; a
 * stall after partial data is CLOSED (the stream is no longer on a message
 * boundary). */
rapi_stream_status_t rapi_invoke_stream_read(rapi_invoke_stream_t *stream, void *buf, size_t len,
	int timeout_seconds);

/* Reads whatever is available, up to max bytes (at least one byte unless
 * TIMEOUT/CLOSED) — for variable-size messages. *out_got is set on OK. */
rapi_stream_status_t rapi_invoke_stream_read_some(rapi_invoke_stream_t *stream, void *buf, size_t max,
	int timeout_seconds, size_t *out_got);

/* Writes exactly len bytes. Never raises SIGPIPE; returns false if the peer
 * is gone. */
bool rapi_invoke_stream_write(rapi_invoke_stream_t *stream, const void *data, size_t len);

/* For poll()ing from an event loop. Owned by the stream. */
int rapi_invoke_stream_fd(const rapi_invoke_stream_t *stream);

/*
 * Ends the stream phase WITHOUT closing the connection: frees the stream
 * object and returns its session for ordinary RAPI calls. Valid only once
 * the invoked function's own protocol says it has returned (bytes the host
 * sends while the function is still reading belong to the function). For a
 * stream made by open*(), the caller now owns the session and must
 * rapi_session_close() it; for start(), it is the session the caller
 * already owned.
 */
rapi_session_t *rapi_invoke_stream_detach(rapi_invoke_stream_t *stream);

/* Closes an owned stream's connection. On a borrowed stream this only frees
 * the wrapper and leaves the session to the caller. */
void rapi_invoke_stream_close(rapi_invoke_stream_t *stream);

#endif /* SYNCE_REVISITED_INVOKE_OPS_H */
