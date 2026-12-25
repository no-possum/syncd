/* SPDX-License-Identifier: MIT */
#include "ioutil.h"
#include "log.h"

#include <errno.h>
#include <poll.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

io_status_t io_read_fully_timeout(int fd, void *out, size_t size, int timeout_seconds)
{
	uint8_t *p = out;
	size_t got = 0;
	while (got < size) {
		struct pollfd pfd = { .fd = fd, .events = POLLIN };
		int rc = poll(&pfd, 1, timeout_seconds * 1000);
		if (rc < 0) {
			if (errno == EINTR)
				continue;
			sr_error("poll() failed: %s", strerror(errno));
			return IO_ERROR;
		}
		if (rc == 0)
			return got == 0 ? IO_TIMEOUT : IO_ERROR;

		ssize_t n = read(fd, p + got, size - got);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			sr_error("read() failed: %s", strerror(errno));
			return IO_ERROR;
		}
		if (n == 0) {
			sr_error("peer closed connection (got %zu of %zu bytes)", got, size);
			return IO_ERROR;
		}
		got += (size_t)n;
	}
	return IO_OK;
}

bool io_write_fully(int fd, const void *data, size_t size)
{
	const uint8_t *p = data;
	size_t written = 0;
	while (written < size) {
		ssize_t n = write(fd, p + written, size - written);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			sr_error("write() failed: %s", strerror(errno));
			return false;
		}
		written += (size_t)n;
	}
	return true;
}
