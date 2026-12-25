/* SPDX-License-Identifier: MIT */
/*
 * invoke_ops.c — see invoke_ops.h for the host API contract and
 * docs/architecture/RAPI.md for the protocol behavior.
 *
 * Reference: invoke.c's CeRapiInvokeCommon/CeRapiInvokeBuffers/
 * CeRapiInvokeStream and irapistream.c. Deliberate departures, all
 * hardware-driven: no second reply frame is read in buffered mode (the
 * Jornada never sends one); the buffered reply is parsed field by field
 * instead of through the generic response header; a stream's connection can
 * be handed back for ordinary RAPI calls (detach).
 */
#define _DEFAULT_SOURCE
#include "invoke_ops.h"
#include "../../support/byteorder.h"
#include "../../support/ioutil.h"
#include "../../support/log.h"
#include "../../support/wstr.h"

#include <errno.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

void rapi_invoke_result_free(rapi_invoke_result_t *result)
{
	if (!result)
		return;
	free(result->output);
	memset(result, 0, sizeof(*result));
}

/* CeRapiInvokeCommon. Leaves the request in the session's send buffer. */
static bool build_invoke_request(rapi_session_t *session, const char *dll_utf8, const char *func_utf8,
	const uint8_t *input, uint32_t input_len, bool stream)
{
	if (!dll_utf8 || !func_utf8 || (input_len > 0 && !input))
		return false;

	wchar16_t *wdll = wstr_from_utf8(dll_utf8);
	wchar16_t *wfunc = wstr_from_utf8(func_utf8);
	if (!wdll || !wfunc) {
		wstr_free(wdll);
		wstr_free(wfunc);
		return false;
	}

	rapi_buffer_t *send = rapi_session_send_buffer(session);
	bool ok = rapi_session_begin_command(session, RAPI_OP_INVOKE) &&
		  rapi_buffer_write_u32(send, 0) /* dwReserved */ &&
		  rapi_buffer_write_string(send, wdll) &&
		  rapi_buffer_write_string(send, wfunc) &&
		  rapi_buffer_write_u32(send, input_len) &&
		  (input_len == 0 || rapi_buffer_write_bytes(send, input, input_len)) &&
		  rapi_buffer_write_u32(send, stream ? 1u : 0u);
	wstr_free(wdll);
	wstr_free(wfunc);
	return ok;
}

bool rapi_op_invoke_buffered(rapi_session_t *session, const char *dll_path_utf8, const char *function_name_utf8,
	const uint8_t *input, uint32_t input_len, int timeout_seconds, rapi_invoke_result_t *out)
{
	memset(out, 0, sizeof(*out));

	if (!build_invoke_request(session, dll_path_utf8, function_name_utf8, input, input_len, false))
		return false;
	if (!rapi_session_send_request(session)) {
		sr_error("CeRapiInvoke: send failed");
		return false;
	}
	if (!rapi_session_recv_frame(session, timeout_seconds)) {
		sr_error("CeRapiInvoke: no reply");
		return false;
	}

	rapi_buffer_t *recv = rapi_session_recv_buffer(session);

	/* Reply: [status word][last_error][return value][output_size][output].
	 * The status word is always 0 on the Jornada and carries no meaning we
	 * rely on. The reply may end after any field; ending right after the
	 * status word is how a missing function presents. */
	uint32_t status;
	if (!rapi_buffer_read_u32(recv, &status)) {
		sr_error("CeRapiInvoke: empty reply frame");
		return false;
	}
	if (rapi_buffer_remaining(recv) < 8)
		return true; /* executed stays false */

	uint32_t last_error, rv;
	rapi_buffer_read_u32(recv, &last_error);
	rapi_buffer_read_u32(recv, &rv);
	out->executed = true;
	out->last_error = last_error;
	out->return_value = (int32_t)rv;

	uint32_t output_len = 0;
	if (rapi_buffer_remaining(recv) >= 4)
		rapi_buffer_read_u32(recv, &output_len);

	if (output_len > rapi_buffer_remaining(recv) || output_len > RAPI_INVOKE_MAX_OUTPUT) {
		sr_error("CeRapiInvoke: output_size %u exceeds the %zu bytes left in the reply", output_len,
			rapi_buffer_remaining(recv));
		memset(out, 0, sizeof(*out));
		return false;
	}
	if (output_len > 0) {
		out->output = malloc(output_len);
		if (!out->output || !rapi_buffer_read_bytes(recv, out->output, output_len)) {
			free(out->output);
			memset(out, 0, sizeof(*out));
			return false;
		}
		out->output_len = output_len;
	}
	return true;
}

/* --- stream mode --- */

struct rapi_invoke_stream {
	rapi_session_t *session; /* the connection; used raw after the handshake */
	int fd;
	bool owns_session;
};

rapi_invoke_stream_result_t rapi_invoke_stream_start(rapi_session_t *session, const char *dll_path_utf8,
	const char *function_name_utf8, const uint8_t *input, uint32_t input_len,
	int handshake_timeout_seconds, rapi_invoke_stream_t **out_stream, uint32_t *out_last_error)
{
	*out_stream = NULL;
	if (out_last_error)
		*out_last_error = 0;

	if (!build_invoke_request(session, dll_path_utf8, function_name_utf8, input, input_len, true))
		return RAPI_INVOKE_STREAM_BAD_ARGS;
	if (!rapi_session_send_request(session))
		return RAPI_INVOKE_STREAM_IO_ERROR;

	/* A RAW 4-byte ack straight off the socket, not a framed reply. Zero =
	 * call started; nonzero = it could not be. Sent BEFORE the function
	 * body finishes. */
	int fd = rapi_session_fd(session);
	uint32_t ack_le = 0;
	if (io_read_fully_timeout(fd, &ack_le, sizeof(ack_le), handshake_timeout_seconds) != IO_OK) {
		sr_error("CeRapiInvoke stream: no ack from device");
		return RAPI_INVOKE_STREAM_IO_ERROR;
	}
	uint32_t ack = letoh32(ack_le);
	if (out_last_error)
		*out_last_error = ack;
	if (ack != 0) {
		sr_error("CeRapiInvoke stream: device could not start the call (0x%08x)", ack);
		return RAPI_INVOKE_STREAM_DEVICE_ERROR;
	}

	rapi_invoke_stream_t *stream = calloc(1, sizeof(*stream));
	if (!stream)
		return RAPI_INVOKE_STREAM_IO_ERROR;
	stream->session = session;
	stream->fd = fd;
	*out_stream = stream;
	return RAPI_INVOKE_STREAM_OK;
}

rapi_invoke_stream_result_t rapi_invoke_stream_open_at(const char *device_ip, uint16_t port, const char *password,
	uint8_t key, const char *dll_path_utf8, const char *function_name_utf8, const uint8_t *input,
	uint32_t input_len, int handshake_timeout_seconds, rapi_invoke_stream_t **out_stream,
	uint32_t *out_last_error)
{
	*out_stream = NULL;
	if (out_last_error)
		*out_last_error = 0;

	rapi_session_t *session = NULL;
	rapi_session_open_result_t r = rapi_session_open_at(device_ip, port, password, key, &session);
	if (r == RAPI_SESSION_CONNECT_FAILED)
		return RAPI_INVOKE_STREAM_CONNECT_FAILED;
	if (r == RAPI_SESSION_ACCESS_DENIED)
		return RAPI_INVOKE_STREAM_ACCESS_DENIED;
	if (r != RAPI_SESSION_OK)
		return RAPI_INVOKE_STREAM_IO_ERROR;

	rapi_invoke_stream_result_t sr = rapi_invoke_stream_start(session, dll_path_utf8, function_name_utf8,
		input, input_len, handshake_timeout_seconds, out_stream, out_last_error);
	if (sr != RAPI_INVOKE_STREAM_OK) {
		rapi_session_close(session);
		return sr;
	}
	(*out_stream)->owns_session = true;
	return RAPI_INVOKE_STREAM_OK;
}

rapi_invoke_stream_result_t rapi_invoke_stream_open(const char *device_ip, const char *password, uint8_t key,
	const char *dll_path_utf8, const char *function_name_utf8, const uint8_t *input, uint32_t input_len,
	int handshake_timeout_seconds, rapi_invoke_stream_t **out_stream, uint32_t *out_last_error)
{
	return rapi_invoke_stream_open_at(device_ip, RAPI_PORT, password, key, dll_path_utf8, function_name_utf8,
		input, input_len, handshake_timeout_seconds, out_stream, out_last_error);
}

rapi_stream_status_t rapi_invoke_stream_read(rapi_invoke_stream_t *stream, void *buf, size_t len,
	int timeout_seconds)
{
	io_status_t s = io_read_fully_timeout(stream->fd, buf, len, timeout_seconds);
	if (s == IO_OK)
		return RAPI_STREAM_OK;
	return s == IO_TIMEOUT ? RAPI_STREAM_TIMEOUT : RAPI_STREAM_CLOSED;
}

rapi_stream_status_t rapi_invoke_stream_read_some(rapi_invoke_stream_t *stream, void *buf, size_t max,
	int timeout_seconds, size_t *out_got)
{
	if (out_got)
		*out_got = 0;
	if (max == 0)
		return RAPI_STREAM_OK;

	for (;;) {
		struct pollfd pfd = { .fd = stream->fd, .events = POLLIN };
		int rc = poll(&pfd, 1, timeout_seconds * 1000);
		if (rc < 0) {
			if (errno == EINTR)
				continue;
			return RAPI_STREAM_CLOSED;
		}
		if (rc == 0)
			return RAPI_STREAM_TIMEOUT;

		ssize_t n = read(stream->fd, buf, max);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			return RAPI_STREAM_CLOSED;
		}
		if (n == 0)
			return RAPI_STREAM_CLOSED;
		if (out_got)
			*out_got = (size_t)n;
		return RAPI_STREAM_OK;
	}
}

bool rapi_invoke_stream_write(rapi_invoke_stream_t *stream, const void *data, size_t len)
{
	/* send(MSG_NOSIGNAL) rather than write(): a device that has dropped the
	 * connection must fail the call, not kill the host process with SIGPIPE
	 * (a daemon embedding this can't rely on every thread having it
	 * ignored). */
	const uint8_t *p = data;
	size_t sent = 0;
	while (sent < len) {
		ssize_t n = send(stream->fd, p + sent, len - sent, MSG_NOSIGNAL);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			sr_error("stream write failed: %s", strerror(errno));
			return false;
		}
		sent += (size_t)n;
	}
	return true;
}

int rapi_invoke_stream_fd(const rapi_invoke_stream_t *stream)
{
	return stream->fd;
}

rapi_session_t *rapi_invoke_stream_detach(rapi_invoke_stream_t *stream)
{
	if (!stream)
		return NULL;
	rapi_session_t *session = stream->session;
	free(stream);
	return session;
}

void rapi_invoke_stream_close(rapi_invoke_stream_t *stream)
{
	if (!stream)
		return;
	if (stream->owns_session)
		rapi_session_close(stream->session);
	free(stream);
}
