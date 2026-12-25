/* SPDX-License-Identifier: MIT */
/*
 * syncd-udev-notify — the RUN+= target for 85-syncd.rules.
 *
 * Reads $ACTION/$DEVPATH/$DEVNAME straight from udev's own environment —
 * exactly how the original SynCE's udev-synce-serial.in read os.environ, no
 * libudev needed here either, matching identity/hotplug_scan.h's own reason
 * for avoiding that dependency — and forwards a one-line ATTACH/REMOVE
 * notification to syncd's control socket. Takes no arguments; udev supplies
 * everything via environment, same convention the original's scripts used.
 *
 * Deliberately does NOT background itself with `&`, unlike the original's
 * synce-udev-serial.in -> udev-synce-serial.in split. That split existed
 * because the original script did the FULL pppd bring-up synchronously,
 * and udev kills slow RUN+= processes. This program's only job is one
 * connect()+write()+close() to an already-running daemon — fast enough to
 * run directly inside the udev worker. The bounded connect timeout below
 * still guards against a stuck or absent daemon wedging that worker
 * regardless of how fast the happy path is.
 *
 * Logs to syslog rather than stderr/stdout: udev workers don't have a
 * terminal, and `logger`/journald is where the original's own scripts sent
 * their output too (see synce-udev-serial.in's `logger -p daemon.info`).
 */
#define _DEFAULT_SOURCE
#include "syncd_control_socket.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <syslog.h>
#include <unistd.h>

#define CONNECT_TIMEOUT_MS 500

static int connect_with_timeout(const char *path, int timeout_ms)
{
	int fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0)
		return -1;

	int flags = fcntl(fd, F_GETFL, 0);
	fcntl(fd, F_SETFL, flags | O_NONBLOCK);

	struct sockaddr_un addr;
	memset(&addr, 0, sizeof(addr));
	addr.sun_family = AF_UNIX;
	snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);

	if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
		fcntl(fd, F_SETFL, flags); /* back to blocking for the write() below */
		return fd;
	}
	if (errno != EINPROGRESS) {
		close(fd);
		return -1;
	}

	struct pollfd pfd = { .fd = fd, .events = POLLOUT };
	if (poll(&pfd, 1, timeout_ms) <= 0) {
		close(fd);
		return -1;
	}

	int err = 0;
	socklen_t len = sizeof(err);
	if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) != 0 || err != 0) {
		close(fd);
		return -1;
	}

	fcntl(fd, F_SETFL, flags);
	return fd;
}

int main(void)
{
	openlog("syncd-udev-notify", LOG_PID, LOG_DAEMON);

	const char *action = getenv("ACTION");
	const char *devpath = getenv("DEVPATH");
	const char *devname = getenv("DEVNAME");

	if (!action || !devpath) {
		syslog(LOG_ERR, "udev environment incomplete: ACTION=%s DEVPATH=%s",
			action ? action : "(missing)", devpath ? devpath : "(missing)");
		return 1;
	}

	char line[512];
	if (strcmp(action, "add") == 0) {
		if (!devname) {
			syslog(LOG_ERR, "ACTION=add but DEVNAME missing for %s", devpath);
			return 1;
		}
		snprintf(line, sizeof(line), "ATTACH %s %s\n", devpath, devname);
	} else if (strcmp(action, "remove") == 0) {
		snprintf(line, sizeof(line), "REMOVE %s\n", devpath);
	} else {
		/* Rule also matches on bare ENV{syncd}=="serial" with no
		 * ACTION filter (see 85-syncd.rules.in's own comment on
		 * why), so something other than add/remove (e.g. "change") can
		 * reach here. Nothing for us to do with those yet. */
		return 0;
	}

	int fd = connect_with_timeout(SYNCD_CONTROL_SOCKET_DEFAULT, CONNECT_TIMEOUT_MS);
	if (fd < 0) {
		syslog(LOG_WARNING, "could not reach syncd control socket at %s (is the daemon running?)",
			SYNCD_CONTROL_SOCKET_DEFAULT);
		return 1;
	}

	ssize_t n = write(fd, line, strlen(line));
	close(fd);
	if (n < 0 || (size_t)n != strlen(line)) {
		syslog(LOG_WARNING, "short/failed write to syncd control socket for %s", devpath);
		return 1;
	}

	return 0;
}
