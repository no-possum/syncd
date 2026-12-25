/* SPDX-License-Identifier: MIT */
#define _DEFAULT_SOURCE
#include "../control/dccm_control.h"

#include <fcntl.h>
#include <arpa/inet.h>
#include <assert.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int connect_from(const char *source_ip)
{
	int fd = socket(AF_INET, SOCK_STREAM, 0);
	assert(fd >= 0);

	struct sockaddr_in local_addr;
	memset(&local_addr, 0, sizeof(local_addr));
	local_addr.sin_family = AF_INET;
	inet_pton(AF_INET, source_ip, &local_addr.sin_addr);
	assert(bind(fd, (struct sockaddr *)&local_addr, sizeof(local_addr)) == 0);

	struct sockaddr_in dest_addr;
	memset(&dest_addr, 0, sizeof(dest_addr));
	dest_addr.sin_family = AF_INET;
	dest_addr.sin_port = htons(DCCM_PORT);
	inet_pton(AF_INET, "127.0.0.1", &dest_addr.sin_addr);
	assert(connect(fd, (struct sockaddr *)&dest_addr, sizeof(dest_addr)) == 0);

	return fd;
}

static void test_accepts_matching_peer_ignores_others(void)
{
	int listener = dccm_listener_create(NULL);
	assert(listener >= 0);
	/* pppd and rapi-fuse are started by the daemon and must not inherit the listener */
	assert(fcntl(listener, F_GETFD) & FD_CLOEXEC);

	/* "Wrong device" connects first, from 127.0.0.3. */
	int wrong_fd = connect_from("127.0.0.3");
	/* Give the listener a moment to have it queued before the real device
	 * connects, so the ordering (wrong first, then right) is deterministic
	 * rather than racing. */
	usleep(50 * 1000);
	/* "Right device" connects from 127.0.0.2. */
	int right_fd = connect_from("127.0.0.2");

	int accepted_fd = dccm_listener_accept_from(listener, "127.0.0.2", 5);
	assert(accepted_fd >= 0);
	assert(fcntl(accepted_fd, F_GETFD) & FD_CLOEXEC); /* nor the accepted connection */

	/* Confirm it's really the 127.0.0.2 connection: send a byte through
	 * `right_fd` and check we can read it on `accepted_fd`. */
	uint8_t marker = 0x42;
	assert(send(right_fd, &marker, 1, 0) == 1);
	uint8_t received = 0;
	assert(recv(accepted_fd, &received, 1, 0) == 1);
	assert(received == 0x42);

	close(wrong_fd);
	close(right_fd);
	close(accepted_fd);
	close(listener);
	printf("ok: accepts the matching peer, rejects a different one that connected first\n");
}

static void test_timeout_when_nobody_connects(void)
{
	int listener = dccm_listener_create(NULL);
	assert(listener >= 0);

	int accepted_fd = dccm_listener_accept_from(listener, "127.0.0.2", 1);
	assert(accepted_fd == -1);

	close(listener);
	printf("ok: times out cleanly when the expected peer never connects\n");
}

int main(void)
{
	test_accepts_matching_peer_ignores_others();
	test_timeout_when_nobody_connects();
	printf("All dccm_listener_accept_from tests passed.\n");
	return 0;
}
