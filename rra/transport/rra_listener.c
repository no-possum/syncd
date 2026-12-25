/* SPDX-License-Identifier: MIT */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "rra_listener.h"
#include "../session/rra_session.h"
#include "../wire/rra_io.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

struct rra_listener {
	int fd;
	uint16_t port;
};

static rra_status_t open_at(const char *local_ip, uint16_t port, rra_listener_t **out, int *out_errno)
{
	if (out)
		*out = NULL;
	if (out_errno)
		*out_errno = 0;
	struct sockaddr_in addr;
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_port = htons(port);
	if (!out || !local_ip || inet_pton(AF_INET, local_ip, &addr.sin_addr) != 1)
		return RRA_ERR_ARG;

	int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0) {
		if (out_errno)
			*out_errno = errno;
		return RRA_ERR_BIND;
	}
	int one = 1;
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	/* backlog 4: the device opens exactly two connections; a little slack lets
	 * a stray connection be accepted-and-rejected without blocking the device. */
	if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(fd, 4) != 0) {
		if (out_errno)
			*out_errno = errno;
		close(fd);
		return RRA_ERR_BIND;
	}
	socklen_t alen = sizeof(addr);
	getsockname(fd, (struct sockaddr *)&addr, &alen);

	rra_listener_t *l = calloc(1, sizeof(*l));
	if (!l) {
		close(fd);
		return RRA_ERR_NOMEM;
	}
	l->fd = fd;
	l->port = ntohs(addr.sin_port);
	*out = l;
	return RRA_OK;
}

rra_status_t rra_listener_open(const char *local_ip, uint16_t port, rra_listener_t **out, int *out_errno)
{
	return open_at(local_ip, port ? port : RRA_PORT, out, out_errno);
}

rra_status_t rra_listener_open_ephemeral(const char *local_ip, rra_listener_t **out)
{
	return open_at(local_ip, 0, out, NULL);
}

uint16_t rra_listener_port(const rra_listener_t *l)
{
	return l ? l->port : 0;
}

void rra_listener_close(rra_listener_t *l)
{
	if (!l)
		return;
	if (l->fd >= 0)
		close(l->fd);
	free(l);
}

/* Accepts one connection from `expected` before the deadline, closing (and
 * counting) connections from anywhere else. */
static rra_status_t accept_from(rra_listener_t *l, const struct in_addr *expected, int64_t deadline_ms,
	int *out_fd, uint16_t *out_port, rra_accept_info_t *info)
{
	for (;;) {
		rra_status_t st = rra_io_wait_readable(l->fd, deadline_ms);
		if (st != RRA_OK)
			return st;
		struct sockaddr_in peer;
		socklen_t plen = sizeof(peer);
		int fd = accept(l->fd, (struct sockaddr *)&peer, &plen);
		if (fd < 0) {
			if (errno == EINTR || errno == EAGAIN || errno == ECONNABORTED)
				continue;
			return RRA_ERR_IO;
		}
		fcntl(fd, F_SETFD, FD_CLOEXEC);
		if (peer.sin_family != AF_INET || peer.sin_addr.s_addr != expected->s_addr) {
			info->rejected_peers++;
			inet_ntop(AF_INET, &peer.sin_addr, info->last_rejected_ip, sizeof(info->last_rejected_ip));
			close(fd);
			continue;
		}
		int one = 1;
		setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
		*out_fd = fd;
		*out_port = ntohs(peer.sin_port);
		return RRA_OK;
	}
}

rra_status_t rra_listener_accept_pair(rra_listener_t *l, const char *expected_peer_ip, int timeout_ms,
	int *out_cmd_fd, int *out_data_fd, rra_accept_info_t *info)
{
	rra_accept_info_t local;
	if (!info)
		info = &local;
	memset(info, 0, sizeof(*info));
	if (out_cmd_fd)
		*out_cmd_fd = -1;
	if (out_data_fd)
		*out_data_fd = -1;

	struct in_addr expected;
	if (!l || !out_cmd_fd || !out_data_fd || !expected_peer_ip ||
		inet_pton(AF_INET, expected_peer_ip, &expected) != 1)
		return RRA_ERR_ARG;
	snprintf(info->peer_ip, sizeof(info->peer_ip), "%s", expected_peer_ip);

	int64_t start = rra_now_ms();
	int64_t deadline = rra_deadline_in(timeout_ms);
	int cmd_fd = -1, data_fd = -1;

	rra_status_t st = accept_from(l, &expected, deadline, &cmd_fd, &info->command_peer_port, info);
	if (st == RRA_OK) {
		info->command_accepted = true;
		st = accept_from(l, &expected, deadline, &data_fd, &info->data_peer_port, info);
		if (st == RRA_OK)
			info->data_accepted = true;
	}
	info->elapsed_ms = (int)(rra_now_ms() - start);
	if (st != RRA_OK) {
		if (cmd_fd >= 0)
			close(cmd_fd);
		return st;
	}
	*out_cmd_fd = cmd_fd;
	*out_data_fd = data_fd;
	return RRA_OK;
}
