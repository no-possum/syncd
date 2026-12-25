/* SPDX-License-Identifier: MIT */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "rra_io.h"

#include <errno.h>
#include <poll.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

int64_t rra_now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

int64_t rra_deadline_in(int timeout_ms)
{
	return rra_now_ms() + (timeout_ms > 0 ? timeout_ms : 0);
}

static int remaining_ms(int64_t deadline_ms)
{
	int64_t left = deadline_ms - rra_now_ms();
	if (left <= 0)
		return 0;
	return left > 0x7fffffff ? 0x7fffffff : (int)left;
}

static rra_status_t wait_fd(int fd, short events, int64_t deadline_ms)
{
	for (;;) {
		struct pollfd pfd = { .fd = fd, .events = events };
		int rc = poll(&pfd, 1, remaining_ms(deadline_ms));
		if (rc > 0)
			return RRA_OK; /* readable/writable, or HUP/ERR: let read()/send() report it */
		if (rc == 0)
			return RRA_ERR_TIMEOUT;
		if (errno != EINTR)
			return RRA_ERR_IO;
	}
}

rra_status_t rra_io_wait_readable(int fd, int64_t deadline_ms)
{
	return wait_fd(fd, POLLIN, deadline_ms);
}

rra_status_t rra_io_wait_readable2(int fd_a, int fd_b, int64_t deadline_ms, int *which)
{
	for (;;) {
		struct pollfd pfd[2] = { { .fd = fd_a, .events = POLLIN }, { .fd = fd_b, .events = POLLIN } };
		int rc = poll(pfd, 2, remaining_ms(deadline_ms));
		if (rc > 0) {
			*which = pfd[0].revents ? 0 : 1;
			return RRA_OK;
		}
		if (rc == 0)
			return RRA_ERR_TIMEOUT;
		if (errno != EINTR)
			return RRA_ERR_IO;
	}
}

rra_status_t rra_io_read_full(int fd, void *out, size_t size, int64_t deadline_ms, size_t *got_out)
{
	uint8_t *p = out;
	size_t got = 0;
	rra_status_t st = RRA_OK;
	while (got < size) {
		st = wait_fd(fd, POLLIN, deadline_ms);
		if (st != RRA_OK)
			break;
		ssize_t n = read(fd, p + got, size - got);
		if (n > 0) {
			got += (size_t)n;
		} else if (n == 0) {
			st = RRA_ERR_CLOSED;
			break;
		} else if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) {
			st = (errno == ECONNRESET) ? RRA_ERR_CLOSED : RRA_ERR_IO;
			break;
		}
	}
	if (got_out)
		*got_out = got;
	return st;
}

rra_status_t rra_io_write_full(int fd, const void *data, size_t size, int64_t deadline_ms)
{
	const uint8_t *p = data;
	size_t done = 0;
	while (done < size) {
		rra_status_t st = wait_fd(fd, POLLOUT, deadline_ms);
		if (st != RRA_OK)
			return st;
		ssize_t n = send(fd, p + done, size - done, MSG_NOSIGNAL);
		if (n < 0 && errno == ENOTSOCK)
			n = write(fd, p + done, size - done);
		if (n > 0)
			done += (size_t)n;
		else if (n < 0 && errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)
			return (errno == EPIPE || errno == ECONNRESET) ? RRA_ERR_CLOSED : RRA_ERR_IO;
	}
	return RRA_OK;
}
