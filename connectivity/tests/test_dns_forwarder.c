/* SPDX-License-Identifier: MIT */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "../network/dns_forwarder.h"

#include <arpa/inet.h>
#include <assert.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

/*
 * Everything runs on loopback with unprivileged ports:
 *   fake upstream resolvers : 127.0.0.1:19931 (A) and :19932 (B)
 *   forwarder under test    : 127.0.0.1:19940+
 * The fake upstream answers a query by echoing it with QR set and one marker
 * byte appended that identifies WHICH upstream answered.
 */
#define UP_A_PORT 19931
#define UP_B_PORT 19932
#define DEAD_PORT 19939 /* nothing listens here */
#define FWD_PORT 19940

typedef enum { UP_ANSWER, UP_SILENT, UP_WRONG_ID } up_mode_t;

typedef struct {
	uint16_t port;
	unsigned char marker;
	volatile up_mode_t mode;
	volatile int udp_seen;
	volatile int tcp_seen;
	volatile bool stop;
	int udp_fd, tcp_fd;
	pthread_t thread;
} fake_upstream_t;

static int make_socket(int type, uint16_t port)
{
	int fd = socket(AF_INET, type, 0);
	assert(fd >= 0);
	int one = 1;
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port) };
	a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	assert(bind(fd, (struct sockaddr *)&a, sizeof(a)) == 0);
	if (type == SOCK_STREAM)
		assert(listen(fd, 4) == 0);
	return fd;
}

static size_t make_reply(fake_upstream_t *u, unsigned char *msg, size_t len)
{
	msg[2] |= 0x80;
	if (u->mode == UP_WRONG_ID)
		msg[0] ^= 0xff;
	msg[len] = u->marker;
	return len + 1;
}

static void *upstream_main(void *arg)
{
	fake_upstream_t *u = arg;
	while (!u->stop) {
		struct pollfd fds[2] = { { .fd = u->udp_fd, .events = POLLIN }, { .fd = u->tcp_fd, .events = POLLIN } };
		if (poll(fds, 2, 50) <= 0)
			continue;
		if (fds[0].revents & POLLIN) {
			unsigned char buf[2048];
			struct sockaddr_in from;
			socklen_t fl = sizeof(from);
			ssize_t n = recvfrom(u->udp_fd, buf, sizeof(buf) - 1, 0, (struct sockaddr *)&from, &fl);
			if (n > 0) {
				u->udp_seen++;
				if (u->mode != UP_SILENT) {
					size_t rl = make_reply(u, buf, (size_t)n);
					sendto(u->udp_fd, buf, rl, 0, (struct sockaddr *)&from, fl);
				}
			}
		}
		if (fds[1].revents & POLLIN) {
			int c = accept(u->tcp_fd, NULL, NULL);
			if (c < 0)
				continue;
			struct timeval tv = { .tv_sec = 2 };
			setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
			unsigned char hdr[2], buf[2048];
			if (recv(c, hdr, 2, MSG_WAITALL) == 2) {
				size_t len = (size_t)((hdr[0] << 8) | hdr[1]);
				if (len < sizeof(buf) - 1 && recv(c, buf, len, MSG_WAITALL) == (ssize_t)len) {
					u->tcp_seen++;
					if (u->mode != UP_SILENT) {
						size_t rl = make_reply(u, buf, len);
						unsigned char out[2] = { (unsigned char)(rl >> 8), (unsigned char)rl };
						send(c, out, 2, MSG_NOSIGNAL);
						send(c, buf, rl, MSG_NOSIGNAL);
					}
				}
			}
			close(c);
		}
	}
	return NULL;
}

static void upstream_start(fake_upstream_t *u, uint16_t port, unsigned char marker)
{
	memset(u, 0, sizeof(*u));
	u->port = port;
	u->marker = marker;
	u->udp_fd = make_socket(SOCK_DGRAM, port);
	u->tcp_fd = make_socket(SOCK_STREAM, port);
	assert(pthread_create(&u->thread, NULL, upstream_main, u) == 0);
}

static void upstream_stop(fake_upstream_t *u)
{
	u->stop = true;
	pthread_join(u->thread, NULL);
	close(u->udp_fd);
	close(u->tcp_fd);
}

/* A plausible query: header (id, RD) + "a.example" A IN. Returns its length. */
static size_t build_query(unsigned char *q, uint16_t id)
{
	static const unsigned char body[] = {
		0x01, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		1, 'a', 7, 'e', 'x', 'a', 'm', 'p', 'l', 'e', 0, 0x00, 0x01, 0x00, 0x01,
	};
	q[0] = (unsigned char)(id >> 8);
	q[1] = (unsigned char)id;
	memcpy(q + 2, body, sizeof(body));
	return 2 + sizeof(body);
}

/* Sends one UDP query from `src_ip` to the forwarder; returns reply length, or
 * -1 if nothing came back within timeout_ms. */
static ssize_t udp_ask(const char *src_ip, uint16_t fwd_port, uint16_t id, unsigned char *reply, size_t reply_size,
	int timeout_ms)
{
	int fd = socket(AF_INET, SOCK_DGRAM, 0);
	struct sockaddr_in src = { .sin_family = AF_INET };
	inet_pton(AF_INET, src_ip, &src.sin_addr);
	assert(bind(fd, (struct sockaddr *)&src, sizeof(src)) == 0);
	struct sockaddr_in dst = { .sin_family = AF_INET, .sin_port = htons(fwd_port) };
	dst.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

	unsigned char q[64];
	size_t ql = build_query(q, id);
	assert(sendto(fd, q, ql, 0, (struct sockaddr *)&dst, sizeof(dst)) == (ssize_t)ql);
	struct pollfd p = { .fd = fd, .events = POLLIN };
	ssize_t n = -1;
	if (poll(&p, 1, timeout_ms) > 0)
		n = recv(fd, reply, reply_size, 0);
	close(fd);
	return n;
}

static dns_forwarder_config_t base_config(void)
{
	dns_forwarder_config_t c;
	memset(&c, 0, sizeof(c));
	snprintf(c.listen_ip, sizeof(c.listen_ip), "127.0.0.1");
	c.listen_port = FWD_PORT;
	c.upstream_port = UP_A_PORT;
	c.upstream_count = 1;
	snprintf(c.upstreams[0], 16, "127.0.0.1");
	c.timeout_ms = 300;
	return c;
}

static double now_s(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

/* The forwarder counts a reply just after sending it, so a client can see the
 * reply first. Wait (up to 1 s) for the count before asserting on the stats. */
static void stats_after_replies(dns_forwarder_t *f, dns_forwarder_stats_t *st, unsigned answered)
{
	for (int i = 0; i < 200; i++) {
		dns_forwarder_get_stats(f, st);
		if (st->answered + st->servfail >= answered)
			return;
		usleep(5000);
	}
}

static void test_udp_relay_and_peer_filter(fake_upstream_t *a)
{
	dns_forwarder_config_t c = base_config();
	snprintf(c.peer_ip, sizeof(c.peer_ip), "127.0.0.2"); /* "the device" */
	char err[128];
	dns_forwarder_t *f = dns_forwarder_start(&c, err, sizeof(err));
	assert(f && dns_forwarder_port(f) == FWD_PORT);

	unsigned char r[512];
	ssize_t n = udp_ask("127.0.0.2", FWD_PORT, 0xBEEF, r, sizeof(r), 1000);
	assert(n == 27 + 1);
	assert(r[0] == 0xBE && r[1] == 0xEF && (r[2] & 0x80) && r[n - 1] == 'A');

	/* A different source (anything that is not the PPP peer) gets nothing. */
	int before = a->udp_seen;
	n = udp_ask("127.0.0.3", FWD_PORT, 0x1111, r, sizeof(r), 300);
	assert(n == -1 && a->udp_seen == before);

	dns_forwarder_stats_t st;
	stats_after_replies(f, &st, 1);
	assert(st.port == FWD_PORT && st.udp_queries == 1 && st.answered == 1 && st.dropped_foreign == 1);

	/* Several queries in flight at once all come back with their own ids. */
	for (uint16_t id = 100; id < 110; id++) {
		n = udp_ask("127.0.0.2", FWD_PORT, id, r, sizeof(r), 1000);
		assert(n > 0 && ((r[0] << 8) | r[1]) == id);
	}
	dns_forwarder_stop(f);
	printf("ok: UDP queries from the peer are relayed verbatim; other sources are dropped\n");
}

static void test_failover_and_servfail(fake_upstream_t *a, fake_upstream_t *b)
{
	unsigned char r[512];
	char err[128];

	/* First upstream is a dead port (ICMP refused), second answers. */
	dns_forwarder_config_t c = base_config();
	c.upstream_count = 2;
	snprintf(c.upstreams[0], 16, "127.0.0.9"); /* same port, but nothing bound on .9 */
	snprintf(c.upstreams[1], 16, "127.0.0.1");
	dns_forwarder_t *f = dns_forwarder_start(&c, err, sizeof(err));
	assert(f);
	ssize_t n = udp_ask("127.0.0.1", FWD_PORT, 0x0A0A, r, sizeof(r), 2000);
	assert(n > 0 && r[n - 1] == 'A');
	dns_forwarder_stats_t st;
	stats_after_replies(f, &st, 1);
	assert(st.failovers == 1 && st.answered == 1 && st.servfail == 0);
	dns_forwarder_stop(f);

	/* First upstream is silent (timeout), second (B) answers. Both listen on
	 * different ports, so run B-as-only-port with A's address trick: use two
	 * forwarders' worth of config by pointing at port B and making B silent
	 * first, then answering. */
	c = base_config();
	c.upstream_port = UP_B_PORT;
	b->mode = UP_SILENT;
	f = dns_forwarder_start(&c, err, sizeof(err));
	assert(f);
	double t0 = now_s();
	n = udp_ask("127.0.0.1", FWD_PORT, 0x0B0B, r, sizeof(r), 2000);
	double took = now_s() - t0;
	/* Every upstream failed: SERVFAIL with the SAME id and the question echoed. */
	assert(n == 27);
	assert(r[0] == 0x0B && r[1] == 0x0B && (r[2] & 0x80) && (r[3] & 0x0f) == 2);
	assert(r[4] == 0 && r[5] == 1 && r[6] == 0 && r[7] == 0); /* 1 question, 0 answers */
	assert(took >= 0.25 && took < 1.5);
	stats_after_replies(f, &st, 1);
	assert(st.servfail == 1 && st.answered == 0);

	/* A reply with the wrong transaction id is never passed on. */
	b->mode = UP_WRONG_ID;
	n = udp_ask("127.0.0.1", FWD_PORT, 0x0C0C, r, sizeof(r), 2000);
	assert(n == 27 && (r[3] & 0x0f) == 2 && r[0] == 0x0C && r[1] == 0x0C);
	b->mode = UP_ANSWER;
	n = udp_ask("127.0.0.1", FWD_PORT, 0x0D0D, r, sizeof(r), 2000);
	assert(n == 28 && r[n - 1] == 'B');
	dns_forwarder_stop(f);
	(void)a;
	printf("ok: upstream failure fails over; total failure is SERVFAIL (same id), never a made-up answer\n");
}

static bool tcp_roundtrip(int fd, uint16_t id, unsigned char *marker_out)
{
	unsigned char q[64], out[66], hdr[2], r[512];
	size_t ql = build_query(q, id);
	out[0] = (unsigned char)(ql >> 8);
	out[1] = (unsigned char)ql;
	memcpy(out + 2, q, ql);
	if (send(fd, out, ql + 2, MSG_NOSIGNAL) != (ssize_t)(ql + 2))
		return false;
	if (recv(fd, hdr, 2, MSG_WAITALL) != 2)
		return false;
	size_t rl = (size_t)((hdr[0] << 8) | hdr[1]);
	if (rl > sizeof(r) || recv(fd, r, rl, MSG_WAITALL) != (ssize_t)rl)
		return false;
	if (((r[0] << 8) | r[1]) != id || !(r[2] & 0x80))
		return false;
	*marker_out = r[rl - 1];
	return true;
}

static int tcp_connect_from(const char *src_ip, uint16_t port)
{
	int fd = socket(AF_INET, SOCK_STREAM, 0);
	struct sockaddr_in src = { .sin_family = AF_INET };
	inet_pton(AF_INET, src_ip, &src.sin_addr);
	assert(bind(fd, (struct sockaddr *)&src, sizeof(src)) == 0);
	struct sockaddr_in dst = { .sin_family = AF_INET, .sin_port = htons(port) };
	dst.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	struct timeval tv = { .tv_sec = 3 };
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	assert(connect(fd, (struct sockaddr *)&dst, sizeof(dst)) == 0);
	return fd;
}

static void test_tcp_relay(fake_upstream_t *a)
{
	dns_forwarder_config_t c = base_config();
	snprintf(c.peer_ip, sizeof(c.peer_ip), "127.0.0.2");
	char err[128];
	dns_forwarder_t *f = dns_forwarder_start(&c, err, sizeof(err));
	assert(f);

	/* Two messages on ONE connection (DNS-over-TCP pipelining). */
	int fd = tcp_connect_from("127.0.0.2", FWD_PORT);
	unsigned char marker = 0;
	assert(tcp_roundtrip(fd, 0x7001, &marker) && marker == 'A');
	assert(tcp_roundtrip(fd, 0x7002, &marker) && marker == 'A');
	assert(a->tcp_seen >= 2);

	/* A foreign TCP client is closed without being served. */
	int foreign = tcp_connect_from("127.0.0.3", FWD_PORT);
	unsigned char byte;
	assert(recv(foreign, &byte, 1, 0) <= 0);
	close(foreign);

	dns_forwarder_stats_t st;
	stats_after_replies(f, &st, 2);
	assert(st.tcp_queries == 2 && st.answered == 2 && st.dropped_foreign == 1);

	/* Stopping with an idle client still connected returns promptly. */
	double t0 = now_s();
	dns_forwarder_stop(f);
	assert(now_s() - t0 < 2.0);
	assert(recv(fd, &byte, 1, 0) <= 0);
	close(fd);
	printf("ok: TCP DNS is relayed (several messages per connection), filtered, and shuts down promptly\n");
}

static void test_port_fallback_and_bad_config(void)
{
	char err[128];
	/* Something else (think avahi on 5353) already owns the preferred UDP port. */
	int squatter = make_socket(SOCK_DGRAM, FWD_PORT);
	dns_forwarder_config_t c = base_config();
	dns_forwarder_t *f = dns_forwarder_start(&c, err, sizeof(err));
	assert(f && dns_forwarder_port(f) == FWD_PORT + 1);
	unsigned char r[512];
	assert(udp_ask("127.0.0.1", FWD_PORT + 1, 0x4242, r, sizeof(r), 1000) > 0);
	dns_forwarder_stop(f);
	close(squatter);

	/* The port is free again after stop (reconnect must be able to rebind). */
	f = dns_forwarder_start(&c, err, sizeof(err));
	assert(f && dns_forwarder_port(f) == FWD_PORT);
	dns_forwarder_stop(f);

	c = base_config();
	c.upstream_count = 0;
	assert(!dns_forwarder_start(&c, err, sizeof(err)) && strstr(err, "upstream"));
	c = base_config();
	snprintf(c.listen_ip, sizeof(c.listen_ip), "203.0.113.7"); /* not a local address */
	assert(!dns_forwarder_start(&c, err, sizeof(err)) && strstr(err, "bind"));
	c = base_config();
	snprintf(c.upstreams[0], 16, "nonsense");
	assert(!dns_forwarder_start(&c, err, sizeof(err)));
	dns_forwarder_stop(NULL);
	printf("ok: a busy port moves the forwarder to the next one; bad configs fail with a reason\n");
}

static void test_malformed_and_overload(fake_upstream_t *b)
{
	dns_forwarder_config_t c = base_config();
	c.upstream_port = UP_B_PORT;
	c.timeout_ms = 400;
	char err[128];
	dns_forwarder_t *f = dns_forwarder_start(&c, err, sizeof(err));
	assert(f);

	int fd = socket(AF_INET, SOCK_DGRAM, 0);
	struct sockaddr_in dst = { .sin_family = AF_INET, .sin_port = htons(FWD_PORT) };
	dst.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	/* Runt packet, and a "response" sent to a server: both ignored. */
	sendto(fd, "abc", 3, 0, (struct sockaddr *)&dst, sizeof(dst));
	unsigned char q[64];
	size_t ql = build_query(q, 1);
	q[2] |= 0x80;
	sendto(fd, q, ql, 0, (struct sockaddr *)&dst, sizeof(dst));

	/* Flood more queries than the pending table holds while upstream is silent. */
	b->mode = UP_SILENT;
	for (int i = 0; i < DNS_FORWARDER_MAX_PENDING + 8; i++) {
		ql = build_query(q, (uint16_t)(1000 + i));
		sendto(fd, q, ql, 0, (struct sockaddr *)&dst, sizeof(dst));
	}
	usleep(900 * 1000); /* let every pending entry time out */
	dns_forwarder_stats_t st;
	dns_forwarder_get_stats(f, &st);
	assert(st.dropped_malformed == 2);
	assert(st.dropped_overload == 8);
	assert(st.servfail == DNS_FORWARDER_MAX_PENDING);

	/* And it still works afterwards: no slot leaked. */
	b->mode = UP_ANSWER;
	unsigned char r[512];
	assert(udp_ask("127.0.0.1", FWD_PORT, 0x5151, r, sizeof(r), 1000) > 0);
	close(fd);
	dns_forwarder_stop(f);
	printf("ok: malformed packets are ignored; overload is bounded, counted, and recovers\n");
}

static void test_discover_upstreams(void)
{
	const char *path = "/tmp/syncd_test_resolv.conf";
	FILE *fp = fopen(path, "w");
	assert(fp);
	fprintf(fp, "# generated\nsearch lan\nnameserver 192.168.131.1\nnameserver 192.168.1.254\n"
		"nameserver fe80::1\nnameserver 192.168.1.254\nnameserver 127.0.0.53\nnameserver 9.9.9.9\n"
		"nameserver 1.1.1.1\noptions edns0\n");
	fclose(fp);
	char up[DNS_FORWARDER_MAX_UPSTREAMS][16];
	/* Skips the link's own address (loop), IPv6 and duplicates; keeps a local stub. */
	int n = dns_forwarder_discover_upstreams(path, "192.168.131.1", up, DNS_FORWARDER_MAX_UPSTREAMS);
	assert(n == 3);
	assert(!strcmp(up[0], "192.168.1.254") && !strcmp(up[1], "127.0.0.53") && !strcmp(up[2], "9.9.9.9"));
	assert(dns_forwarder_discover_upstreams("/nonexistent/resolv.conf", NULL, up, 3) == 0);
	unlink(path);
	printf("ok: upstream discovery reads resolv.conf (IPv4, no loop to the link, stub resolvers allowed)\n");
}

int main(void)
{
	fake_upstream_t a, b;
	upstream_start(&a, UP_A_PORT, 'A');
	upstream_start(&b, UP_B_PORT, 'B');

	test_udp_relay_and_peer_filter(&a);
	test_failover_and_servfail(&a, &b);
	test_tcp_relay(&a);
	test_port_fallback_and_bad_config();
	test_malformed_and_overload(&b);
	test_discover_upstreams();

	upstream_stop(&a);
	upstream_stop(&b);
	printf("All DNS forwarder tests passed.\n");
	return 0;
}
