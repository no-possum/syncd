/* SPDX-License-Identifier: MIT */
#define _DEFAULT_SOURCE /* must precede any system header */
#include "rapi_session.h"
#include "../../support/log.h"
#include "../../transport/auth/password_codec.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <netinet/tcp.h>
#include <netinet/in.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

/* Bounded: this used to be a plain blocking connect(), which sits in SYN_SENT
 * for ~2 minutes if the PPP link vanishes mid-handshake — long enough to pin
 * a daemon session slot and make every re-attach look "already active". */
#define RAPI_CONNECT_TIMEOUT_MS 3000

struct rapi_session {
	int fd;
	rapi_buffer_t *send_buffer;
	rapi_buffer_t *recv_buffer;
};

static bool connect_to(const char *device_ip, uint16_t port, int *out_fd)
{
	int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0) {
		sr_error("socket() failed: %s", strerror(errno));
		return false;
	}

	struct sockaddr_in addr;
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_port = htons(port);

	if (inet_pton(AF_INET, device_ip, &addr.sin_addr) != 1) {
		sr_error("invalid device IP '%s'", device_ip);
		close(fd);
		return false;
	}

	int flags = fcntl(fd, F_GETFL, 0);
	if (flags >= 0)
		fcntl(fd, F_SETFL, flags | O_NONBLOCK);

	int rc = connect(fd, (struct sockaddr *)&addr, sizeof(addr));
	int err = rc == 0 ? 0 : errno;
	if (rc != 0 && err == EINPROGRESS) {
		struct pollfd pfd = { .fd = fd, .events = POLLOUT };
		int p;
		do {
			p = poll(&pfd, 1, RAPI_CONNECT_TIMEOUT_MS);
		} while (p < 0 && errno == EINTR);

		if (p == 0) {
			err = ETIMEDOUT;
		} else if (p < 0) {
			err = errno;
		} else {
			socklen_t len = sizeof(err);
			if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) != 0)
				err = errno;
		}
	}
	if (err != 0) {
		sr_error("connect(%s:%u) failed: %s", device_ip, port, strerror(err));
		close(fd);
		return false;
	}
	if (flags >= 0)
		fcntl(fd, F_SETFL, flags);

	/* A link that dies without FIN/RST (every abrupt USB drop) should surface
	 * within ~25 s instead of leaving a persistent session blocked forever. */
	int on = 1, idle = 10, intvl = 5, cnt = 3;
	setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &on, sizeof(on));
	setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
	setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &intvl, sizeof(intvl));
	setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &cnt, sizeof(cnt));
#ifdef TCP_USER_TIMEOUT
	unsigned int user_timeout_ms = 30000;
	setsockopt(fd, IPPROTO_TCP, TCP_USER_TIMEOUT, &user_timeout_ms, sizeof(user_timeout_ms));
#endif

	*out_fd = fd;
	return true;
}

static uint16_t g_default_port = RAPI_PORT;

void rapi_session_set_default_port(uint16_t port)
{
	g_default_port = port ? port : RAPI_PORT;
}

rapi_session_open_result_t rapi_session_open(const char *device_ip, const char *password, uint8_t key,
	rapi_session_t **out_session)
{
	return rapi_session_open_at(device_ip, g_default_port, password, key, out_session);
}

rapi_session_open_result_t rapi_session_open_at(const char *device_ip, uint16_t port, const char *password,
	uint8_t key, rapi_session_t **out_session)
{
	*out_session = NULL;

	int fd;
	if (!connect_to(device_ip, port, &fd))
		return RAPI_SESSION_CONNECT_FAILED;

	/* Mirrors rapi_context_connect()'s `if (password && strlen(password))`
	 * guard exactly: an empty password is treated the same as no password. */
	if (password && password[0] != '\0') {
		if (!password_codec_send(fd, password, key)) {
			sr_error("failed to send password on RAPI session");
			close(fd);
			return RAPI_SESSION_ACCESS_DENIED;
		}

		bool correct = false;
		/* 1-byte reply here, unlike the control connection's 2 — see
		 * password_codec.h's file comment. 10s is generous for a local
		 * link; the reference implementation doesn't specify a timeout
		 * for this particular read. */
		if (!password_codec_recv_reply(fd, 1, 10, &correct)) {
			sr_error("failed to read password reply on RAPI session");
			close(fd);
			return RAPI_SESSION_ACCESS_DENIED;
		}

		if (!correct) {
			sr_error("RAPI session password rejected");
			close(fd);
			return RAPI_SESSION_ACCESS_DENIED;
		}
	}

	rapi_session_t *session = calloc(1, sizeof(*session));
	if (!session) {
		close(fd);
		return RAPI_SESSION_IO_ERROR;
	}

	session->fd = fd;
	session->send_buffer = rapi_buffer_new();
	session->recv_buffer = rapi_buffer_new();
	if (!session->send_buffer || !session->recv_buffer) {
		rapi_session_close(session);
		return RAPI_SESSION_IO_ERROR;
	}

	*out_session = session;
	return RAPI_SESSION_OK;
}

void rapi_session_close(rapi_session_t *session)
{
	if (!session)
		return;
	if (session->fd >= 0)
		close(session->fd);
	rapi_buffer_free(session->send_buffer);
	rapi_buffer_free(session->recv_buffer);
	free(session);
}

rapi_buffer_t *rapi_session_send_buffer(rapi_session_t *session)
{
	return session->send_buffer;
}

rapi_buffer_t *rapi_session_recv_buffer(rapi_session_t *session)
{
	return session->recv_buffer;
}

bool rapi_session_begin_command(rapi_session_t *session, uint32_t opcode)
{
	rapi_buffer_clear(session->send_buffer);
	return rapi_buffer_write_opcode(session->send_buffer, opcode);
}

bool rapi_session_call(rapi_session_t *session, int timeout_seconds, rapi_response_header_t *header)
{
	if (!rapi_buffer_send(session->fd, session->send_buffer)) {
		sr_error("rapi_session_call: send failed");
		return false;
	}

	if (!rapi_buffer_recv(session->fd, session->recv_buffer, timeout_seconds)) {
		sr_error("rapi_session_call: recv failed");
		return false;
	}

	if (!rapi_buffer_read_response_header(session->recv_buffer, header)) {
		sr_error("rapi_session_call: failed to parse response header");
		return false;
	}

	if (header->protocol_failed)
		sr_warning("rapi_session_call: protocol failure, hresult=0x%08x", (uint32_t)header->hresult);

	return true;
}

bool rapi_session_send_request(rapi_session_t *session)
{
	return rapi_buffer_send(session->fd, session->send_buffer);
}

bool rapi_session_recv_frame(rapi_session_t *session, int timeout_seconds)
{
	return rapi_buffer_recv(session->fd, session->recv_buffer, timeout_seconds);
}

int rapi_session_fd(const rapi_session_t *session)
{
	return session->fd;
}
