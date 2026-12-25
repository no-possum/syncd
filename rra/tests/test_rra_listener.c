/* SPDX-License-Identifier: MIT */
/* The host-side listener: bind, deadlines, peer validation, channel order, cleanup.
 * Loopback port 19920. */
#include "fake_device.h"

#include "../transport/rra_listener.h"
#include "../wire/rra_io.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>

#define TEST_PORT 19920

static int open_fd_count(void)
{
	int n = 0;
	for (int fd = 0; fd < 256; fd++)
		if (fcntl(fd, F_GETFD) != -1)
			n++;
	return n;
}

/* Connects to 127.0.0.1:port from source address `from_ip`. */
static int connect_from(const char *from_ip, uint16_t port)
{
	int fd = socket(AF_INET, SOCK_STREAM, 0);
	assert(fd >= 0);
	struct sockaddr_in src = { .sin_family = AF_INET }, dst = { .sin_family = AF_INET, .sin_port = htons(port) };
	inet_pton(AF_INET, from_ip, &src.sin_addr);
	inet_pton(AF_INET, "127.0.0.1", &dst.sin_addr);
	assert(bind(fd, (struct sockaddr *)&src, sizeof(src)) == 0);
	assert(connect(fd, (struct sockaddr *)&dst, sizeof(dst)) == 0);
	return fd;
}

/* True if the other end closed `fd` (EOF, or a reset because it closed with our
 * byte still unread) rather than leaving it open. */
static bool peer_hung_up(int fd)
{
	struct timeval tv = { .tv_sec = 2 };
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	char c;
	ssize_t n = recv(fd, &c, 1, 0);
	return n == 0 || (n < 0 && errno == ECONNRESET);
}

struct plan {
	int delay_ms;
	int connections;            /* how many to open from 127.0.0.1 */
	bool stranger_first;        /* open one from 127.0.0.2 before each real one */
	int fds[4];
	int stranger_fds[4];
	char tags[4];               /* a byte written on each connection, in connect order */
};

static void *connector(void *arg)
{
	struct plan *p = arg;
	fd_sleep_ms(p->delay_ms);
	for (int i = 0; i < p->connections; i++) {
		if (p->stranger_first)
			p->stranger_fds[i] = connect_from("127.0.0.2", TEST_PORT);
		p->fds[i] = connect_from("127.0.0.1", TEST_PORT);
		p->tags[i] = (char)('A' + i);
		assert(fd_write_all(p->fds[i], &p->tags[i], 1));
		fd_sleep_ms(20);
	}
	return NULL;
}

static void close_plan(struct plan *p)
{
	for (int i = 0; i < p->connections; i++) {
		close(p->fds[i]);
		if (p->stranger_first)
			close(p->stranger_fds[i]);
	}
}

int main(void)
{
	int baseline = open_fd_count();
	rra_listener_t *l = NULL, *second = NULL;
	int err = 0, cmd = 7, data = 7;
	rra_accept_info_t info;

	/* --- bind failures --- */
	assert(rra_listener_open("not-an-address", TEST_PORT, &l, &err) == RRA_ERR_ARG && l == NULL);
	assert(rra_listener_open(NULL, TEST_PORT, &l, &err) == RRA_ERR_ARG);
	/* an address this host does not own (TEST-NET-3): the PPP link is not up */
	assert(rra_listener_open("203.0.113.77", TEST_PORT, &l, &err) == RRA_ERR_BIND && l == NULL && err != 0);
	assert(rra_listener_open("127.0.0.1", TEST_PORT, &l, &err) == RRA_OK && rra_listener_port(l) == TEST_PORT);
	/* port already taken (e.g. a second transaction, or another sync tool) */
	assert(rra_listener_open("127.0.0.1", TEST_PORT, &second, &err) == RRA_ERR_BIND && second == NULL &&
		err == EADDRINUSE);
	printf("ok: bind failures are reported (bad address, address not on this host, port in use)\n");

	/* --- argument checks --- */
	assert(rra_listener_accept_pair(l, NULL, 50, &cmd, &data, &info) == RRA_ERR_ARG && cmd == -1 && data == -1);
	assert(rra_listener_accept_pair(l, "bogus", 50, &cmd, &data, &info) == RRA_ERR_ARG);

	/* --- nobody connects: bounded wait --- */
	int64_t t0 = rra_now_ms();
	assert(rra_listener_accept_pair(l, "127.0.0.1", 150, &cmd, &data, &info) == RRA_ERR_TIMEOUT);
	int64_t waited = rra_now_ms() - t0;
	assert(waited >= 140 && waited < 1500);
	assert(cmd == -1 && data == -1 && !info.command_accepted && !info.data_accepted);
	printf("ok: listener timeout with no connection (%lld ms)\n", (long long)waited);

	/* --- command channel only: partial establishment is reported and cleaned up --- */
	struct plan only_cmd = { .delay_ms = 20, .connections = 1 };
	pthread_t th;
	pthread_create(&th, NULL, connector, &only_cmd);
	assert(rra_listener_accept_pair(l, "127.0.0.1", 300, &cmd, &data, &info) == RRA_ERR_TIMEOUT);
	pthread_join(th, NULL);
	assert(info.command_accepted && !info.data_accepted && cmd == -1 && data == -1);
	/* the half-open command connection was closed by the listener: the peer sees EOF */
	char c;
	assert(peer_hung_up(only_cmd.fds[0]));
	close_plan(&only_cmd);
	printf("ok: command connection without a data connection times out and the half-open channel is closed\n");

	/* --- peer rejection: strangers are closed and counted, the real device still gets in --- */
	struct plan mixed = { .delay_ms = 20, .connections = 2, .stranger_first = true };
	pthread_create(&th, NULL, connector, &mixed);
	assert(rra_listener_accept_pair(l, "127.0.0.1", 3000, &cmd, &data, &info) == RRA_OK);
	pthread_join(th, NULL);
	assert(info.rejected_peers == 2 && strcmp(info.last_rejected_ip, "127.0.0.2") == 0);
	assert(info.command_accepted && info.data_accepted && info.command_peer_port && info.data_peer_port);
	/* first accepted = command channel, second = data channel */
	assert(recv(cmd, &c, 1, 0) == 1 && c == 'A');
	assert(recv(data, &c, 1, 0) == 1 && c == 'B');
	assert(peer_hung_up(mixed.stranger_fds[0])); /* the stranger was hung up on */
	close(cmd);
	close(data);
	close_plan(&mixed);
	printf("ok: connections from another address are rejected (2 closed); command then data channel accepted in order\n");

	/* --- only strangers: never adopted --- */
	struct plan strangers = { .delay_ms = 10, .connections = 0 };
	(void)strangers;
	int s1 = connect_from("127.0.0.2", TEST_PORT), s2 = connect_from("127.0.0.3", TEST_PORT);
	assert(rra_listener_accept_pair(l, "127.0.0.1", 200, &cmd, &data, &info) == RRA_ERR_TIMEOUT);
	assert(info.rejected_peers == 2 && !info.command_accepted && cmd == -1);
	close(s1);
	close(s2);
	printf("ok: a pair of connections from the wrong address is never accepted as a session\n");

	/* --- plain success, device already queued before accept is called --- */
	struct plan good = { .delay_ms = 0, .connections = 2 };
	connector(&good);
	assert(rra_listener_accept_pair(l, "127.0.0.1", 1000, &cmd, &data, &info) == RRA_OK);
	assert(recv(cmd, &c, 1, 0) == 1 && c == 'A' && recv(data, &c, 1, 0) == 1 && c == 'B');
	assert(info.rejected_peers == 0 && strcmp(info.peer_ip, "127.0.0.1") == 0);
	close(cmd);
	close(data);
	close_plan(&good);
	printf("ok: successful two-channel establishment (connections queued before accept)\n");

	rra_listener_close(l);
	rra_listener_close(NULL);
	/* the port is free again straight away */
	assert(rra_listener_open("127.0.0.1", TEST_PORT, &l, &err) == RRA_OK);
	rra_listener_close(l);
	assert(rra_listener_open_ephemeral("127.0.0.1", &l) == RRA_OK && rra_listener_port(l) != 0);
	rra_listener_close(l);

	assert(open_fd_count() == baseline);
	printf("ok: no file descriptor leaked across every failure and success path\n");
	return 0;
}
