/* SPDX-License-Identifier: MIT */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE /* accept4(), pipe2() */
#endif
#include "dns_forwarder.h"
#include "../../support/log.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define DNS_HEADER_LEN 12
#define UDP_QUERY_MAX 1500   /* a query never legitimately approaches this */
#define UDP_REPLY_MAX 4096   /* EDNS replies; larger ones arrive truncated and retry over TCP */
#define TCP_MSG_MAX 65535
#define TCP_IDLE_SECONDS 10

typedef struct {
	bool in_use;
	int fd;                       /* connected UDP socket to the current upstream */
	int upstream;                 /* index of the upstream being tried */
	long long deadline_ms;
	struct sockaddr_in client;
	uint16_t id;
	size_t len;
	unsigned char query[UDP_QUERY_MAX];
} pending_t;

struct dns_forwarder {
	dns_forwarder_config_t cfg;
	struct in_addr peer;
	bool filter_peer;
	uint16_t port;
	int udp_fd;
	int tcp_fd;
	int wake[2];
	pthread_t thread;
	bool thread_started;
	atomic_bool stopping; /* set by dns_forwarder_stop(), read by the worker threads */

	pending_t pending[DNS_FORWARDER_MAX_PENDING];

	pthread_mutex_t lock; /* stats + TCP client table */
	pthread_cond_t tcp_done;
	dns_forwarder_stats_t stats;
	int tcp_fds[DNS_FORWARDER_MAX_TCP];
	int tcp_active;
};

static void set_err(char *err, size_t err_size, const char *fmt, ...)
{
	if (!err || !err_size)
		return;
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(err, err_size, fmt, ap);
	va_end(ap);
}

static long long now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

#define STAT_INC(f, field) do { \
	pthread_mutex_lock(&(f)->lock); (f)->stats.field++; pthread_mutex_unlock(&(f)->lock); } while (0)

static bool make_addr(const char *ip, uint16_t port, struct sockaddr_in *out)
{
	memset(out, 0, sizeof(*out));
	out->sin_family = AF_INET;
	out->sin_port = htons(port);
	return inet_pton(AF_INET, ip, &out->sin_addr) == 1;
}

static uint16_t upstream_port(const dns_forwarder_t *f)
{
	return f->cfg.upstream_port ? f->cfg.upstream_port : 53;
}

/* ---------- UDP path ---------- */

static void pending_close(pending_t *p)
{
	if (p->fd >= 0)
		close(p->fd);
	p->fd = -1;
	p->in_use = false;
}

/* Opens a fresh socket to upstream index p->upstream and sends the query.
 * A fresh socket per attempt gives each query its own random source port. */
static bool pending_send(dns_forwarder_t *f, pending_t *p)
{
	if (p->fd >= 0) {
		close(p->fd);
		p->fd = -1;
	}
	struct sockaddr_in up;
	if (!make_addr(f->cfg.upstreams[p->upstream], upstream_port(f), &up))
		return false;
	int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	if (fd < 0)
		return false;
	if (connect(fd, (struct sockaddr *)&up, sizeof(up)) != 0 ||
	    send(fd, p->query, p->len, MSG_NOSIGNAL) != (ssize_t)p->len) {
		close(fd);
		return false;
	}
	p->fd = fd;
	p->deadline_ms = now_ms() + f->cfg.timeout_ms;
	return true;
}

static void send_servfail(dns_forwarder_t *f, const pending_t *p)
{
	unsigned char reply[UDP_QUERY_MAX];
	memcpy(reply, p->query, p->len);
	reply[2] = (unsigned char)(0x80 | (p->query[2] & 0x79)); /* QR=1, keep opcode + RD, clear AA/TC */
	reply[3] = 0x82;                                         /* RA=1, RCODE=2 (SERVFAIL) */
	/* answer/authority/additional counts -> 0; the question is echoed. Any
	 * additional section (EDNS OPT) bytes after the question are left in the
	 * buffer but no longer counted, so trim to header + question. */
	reply[6] = reply[7] = reply[8] = reply[9] = reply[10] = reply[11] = 0;
	size_t len = p->len;
	if (((p->query[4] << 8) | p->query[5]) == 1) {
		size_t off = DNS_HEADER_LEN;
		while (off < p->len && p->query[off] != 0 && (p->query[off] & 0xc0) == 0)
			off += (size_t)p->query[off] + 1;
		if (off < p->len && p->query[off] == 0 && off + 5 <= p->len)
			len = off + 5; /* root label + QTYPE + QCLASS */
	}
	sendto(f->udp_fd, reply, len, MSG_NOSIGNAL, (const struct sockaddr *)&p->client, sizeof(p->client));
	STAT_INC(f, servfail);
}

/* Current upstream failed (timeout or socket error): next one, or give up. */
static void pending_fail(dns_forwarder_t *f, pending_t *p)
{
	while (++p->upstream < f->cfg.upstream_count) {
		STAT_INC(f, failovers);
		if (pending_send(f, p))
			return;
	}
	send_servfail(f, p);
	pending_close(p);
}

static void handle_udp_query(dns_forwarder_t *f)
{
	unsigned char buf[UDP_QUERY_MAX];
	struct sockaddr_in from;
	socklen_t from_len = sizeof(from);
	ssize_t n = recvfrom(f->udp_fd, buf, sizeof(buf), 0, (struct sockaddr *)&from, &from_len);
	if (n < 0)
		return;
	if (f->filter_peer && from.sin_addr.s_addr != f->peer.s_addr) {
		STAT_INC(f, dropped_foreign);
		return;
	}
	if (n < DNS_HEADER_LEN || (buf[2] & 0x80)) { /* too short, or a response */
		STAT_INC(f, dropped_malformed);
		return;
	}
	STAT_INC(f, udp_queries);

	pending_t *p = NULL;
	for (int i = 0; i < DNS_FORWARDER_MAX_PENDING && !p; i++)
		if (!f->pending[i].in_use)
			p = &f->pending[i];
	if (!p) {
		STAT_INC(f, dropped_overload);
		return;
	}
	p->in_use = true;
	p->fd = -1;
	p->upstream = 0;
	p->client = from;
	p->id = (uint16_t)((buf[0] << 8) | buf[1]);
	p->len = (size_t)n;
	memcpy(p->query, buf, (size_t)n);
	if (!pending_send(f, p))
		pending_fail(f, p);
}

static void handle_udp_reply(dns_forwarder_t *f, pending_t *p)
{
	unsigned char buf[UDP_REPLY_MAX];
	ssize_t n = recv(p->fd, buf, sizeof(buf), 0);
	if (n < 0) {
		if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
			return;
		pending_fail(f, p); /* e.g. ECONNREFUSED from an ICMP port-unreachable */
		return;
	}
	if (n < DNS_HEADER_LEN || (uint16_t)((buf[0] << 8) | buf[1]) != p->id || !(buf[2] & 0x80))
		return; /* not our answer; keep waiting until the deadline */
	sendto(f->udp_fd, buf, (size_t)n, MSG_NOSIGNAL, (const struct sockaddr *)&p->client, sizeof(p->client));
	STAT_INC(f, answered);
	pending_close(p);
}

/* ---------- TCP path ---------- */

static bool read_full(int fd, void *buf, size_t len)
{
	unsigned char *p = buf;
	while (len > 0) {
		ssize_t n = recv(fd, p, len, 0);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return false;
		p += n;
		len -= (size_t)n;
	}
	return true;
}

static bool write_full(int fd, const void *buf, size_t len)
{
	const unsigned char *p = buf;
	while (len > 0) {
		ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return false;
		p += n;
		len -= (size_t)n;
	}
	return true;
}

static void set_timeouts(int fd, int ms)
{
	struct timeval tv = { .tv_sec = ms / 1000, .tv_usec = (ms % 1000) * 1000 };
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

/* One length-prefixed exchange with one upstream. msg holds [2-byte len][query];
 * on success it holds [2-byte len][reply] and *io_len is updated. */
static bool tcp_exchange(dns_forwarder_t *f, int upstream, unsigned char *msg, size_t *io_len)
{
	struct sockaddr_in up;
	if (!make_addr(f->cfg.upstreams[upstream], upstream_port(f), &up))
		return false;
	int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return false;
	set_timeouts(fd, f->cfg.timeout_ms);

	uint16_t id = (uint16_t)((msg[2] << 8) | msg[3]);
	unsigned char hdr[2];
	bool ok = connect(fd, (struct sockaddr *)&up, sizeof(up)) == 0 &&
		write_full(fd, msg, *io_len + 2) &&
		read_full(fd, hdr, 2);
	size_t rlen = ok ? (size_t)((hdr[0] << 8) | hdr[1]) : 0;
	ok = ok && rlen >= DNS_HEADER_LEN && read_full(fd, msg + 2, rlen) &&
		(uint16_t)((msg[2] << 8) | msg[3]) == id;
	close(fd);
	if (!ok)
		return false;
	msg[0] = hdr[0];
	msg[1] = hdr[1];
	*io_len = rlen;
	return true;
}

typedef struct {
	dns_forwarder_t *f;
	int fd;
	int slot;
} tcp_client_t;

static void *tcp_client_main(void *arg)
{
	tcp_client_t *c = arg;
	dns_forwarder_t *f = c->f;
	unsigned char *msg = malloc(TCP_MSG_MAX + 2);
	unsigned char *query = malloc(TCP_MSG_MAX + 2);

	set_timeouts(c->fd, TCP_IDLE_SECONDS * 1000);
	while (msg && query && !f->stopping) {
		if (!read_full(c->fd, msg, 2))
			break;
		size_t len = (size_t)((msg[0] << 8) | msg[1]);
		if (len < DNS_HEADER_LEN || !read_full(c->fd, msg + 2, len)) {
			STAT_INC(f, dropped_malformed);
			break;
		}
		STAT_INC(f, tcp_queries);
		memcpy(query, msg, len + 2);

		bool answered = false;
		for (int u = 0; u < f->cfg.upstream_count && !answered && !f->stopping; u++) {
			if (u > 0) {
				STAT_INC(f, failovers);
				memcpy(msg, query, len + 2);
			}
			size_t io = len;
			if (tcp_exchange(f, u, msg, &io)) {
				answered = write_full(c->fd, msg, io + 2);
				if (answered)
					STAT_INC(f, answered);
			}
		}
		if (!answered) {
			STAT_INC(f, servfail);
			break; /* closing the connection is the TCP failure signal */
		}
	}
	free(msg);
	free(query);

	pthread_mutex_lock(&f->lock);
	close(c->fd);
	f->tcp_fds[c->slot] = -1;
	f->tcp_active--;
	pthread_cond_broadcast(&f->tcp_done);
	pthread_mutex_unlock(&f->lock);
	free(c);
	return NULL;
}

static void handle_tcp_accept(dns_forwarder_t *f)
{
	struct sockaddr_in from;
	socklen_t from_len = sizeof(from);
	int fd = accept4(f->tcp_fd, (struct sockaddr *)&from, &from_len, SOCK_CLOEXEC);
	if (fd < 0)
		return;
	if (f->filter_peer && from.sin_addr.s_addr != f->peer.s_addr) {
		STAT_INC(f, dropped_foreign);
		close(fd);
		return;
	}

	pthread_mutex_lock(&f->lock);
	int slot = -1;
	for (int i = 0; i < DNS_FORWARDER_MAX_TCP && slot < 0; i++)
		if (f->tcp_fds[i] < 0)
			slot = i;
	if (slot < 0) {
		f->stats.dropped_overload++;
		pthread_mutex_unlock(&f->lock);
		close(fd);
		return;
	}
	f->tcp_fds[slot] = fd;
	f->tcp_active++;
	pthread_mutex_unlock(&f->lock);

	tcp_client_t *c = malloc(sizeof(*c));
	pthread_t t;
	if (c) {
		c->f = f;
		c->fd = fd;
		c->slot = slot;
	}
	if (!c || pthread_create(&t, NULL, tcp_client_main, c) != 0) {
		free(c);
		pthread_mutex_lock(&f->lock);
		close(fd);
		f->tcp_fds[slot] = -1;
		f->tcp_active--;
		pthread_mutex_unlock(&f->lock);
		return;
	}
	pthread_detach(t);
}

/* ---------- main loop ---------- */

static void *forwarder_main(void *arg)
{
	dns_forwarder_t *f = arg;
	struct pollfd fds[3 + DNS_FORWARDER_MAX_PENDING];
	pending_t *owner[3 + DNS_FORWARDER_MAX_PENDING];

	while (!f->stopping) {
		int n = 0;
		fds[n++] = (struct pollfd){ .fd = f->wake[0], .events = POLLIN };
		fds[n++] = (struct pollfd){ .fd = f->udp_fd, .events = POLLIN };
		fds[n++] = (struct pollfd){ .fd = f->tcp_fd, .events = POLLIN };

		long long now = now_ms(), nearest = now + 1000;
		for (int i = 0; i < DNS_FORWARDER_MAX_PENDING; i++) {
			pending_t *p = &f->pending[i];
			if (!p->in_use)
				continue;
			owner[n] = p;
			fds[n++] = (struct pollfd){ .fd = p->fd, .events = POLLIN };
			if (p->deadline_ms < nearest)
				nearest = p->deadline_ms;
		}

		int timeout = nearest > now ? (int)(nearest - now) : 0;
		int rc = poll(fds, (nfds_t)n, timeout);
		if (rc < 0 && errno != EINTR)
			break;
		if (f->stopping)
			break;

		if (rc > 0) {
			/* Replies first, so a reply that raced its deadline still wins. */
			for (int i = 3; i < n; i++)
				if (fds[i].revents & (POLLIN | POLLERR | POLLHUP))
					handle_udp_reply(f, owner[i]);
			if (fds[1].revents & POLLIN)
				handle_udp_query(f);
			if (fds[2].revents & POLLIN)
				handle_tcp_accept(f);
		}

		now = now_ms();
		for (int i = 0; i < DNS_FORWARDER_MAX_PENDING; i++) {
			pending_t *p = &f->pending[i];
			if (p->in_use && now >= p->deadline_ms)
				pending_fail(f, p);
		}
	}
	return NULL;
}

/* ---------- lifecycle ---------- */

static int bind_pair(const char *ip, uint16_t port, int *udp_out, int *tcp_out)
{
	struct sockaddr_in a;
	if (!make_addr(ip, port, &a))
		return -1;

	int udp = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	int tcp = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	int one = 1;
	if (udp >= 0 && tcp >= 0) {
		/* SO_REUSEADDR on TCP only (quick restart after a reconnect). Not on
		 * UDP: it would let us "share" the port with another service (avahi on
		 * 5353) instead of cleanly moving to the next port. */
		setsockopt(tcp, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
		if (bind(udp, (struct sockaddr *)&a, sizeof(a)) == 0 &&
		    bind(tcp, (struct sockaddr *)&a, sizeof(a)) == 0 && listen(tcp, 8) == 0) {
			*udp_out = udp;
			*tcp_out = tcp;
			return 0;
		}
	}
	int saved = errno;
	if (udp >= 0)
		close(udp);
	if (tcp >= 0)
		close(tcp);
	errno = saved;
	return -1;
}

dns_forwarder_t *dns_forwarder_start(const dns_forwarder_config_t *config, char *err, size_t err_size)
{
	if (!config || config->upstream_count <= 0 || config->upstream_count > DNS_FORWARDER_MAX_UPSTREAMS) {
		set_err(err, err_size, "no upstream resolver configured");
		return NULL;
	}
	struct in_addr tmp;
	if (inet_pton(AF_INET, config->listen_ip, &tmp) != 1) {
		set_err(err, err_size, "invalid listen address '%s'", config->listen_ip);
		return NULL;
	}
	for (int i = 0; i < config->upstream_count; i++) {
		if (inet_pton(AF_INET, config->upstreams[i], &tmp) != 1) {
			set_err(err, err_size, "invalid upstream resolver '%s'", config->upstreams[i]);
			return NULL;
		}
	}

	dns_forwarder_t *f = calloc(1, sizeof(*f));
	if (!f) {
		set_err(err, err_size, "out of memory");
		return NULL;
	}
	f->cfg = *config;
	if (f->cfg.timeout_ms <= 0)
		f->cfg.timeout_ms = 2000;
	f->udp_fd = f->tcp_fd = f->wake[0] = f->wake[1] = -1;
	for (int i = 0; i < DNS_FORWARDER_MAX_TCP; i++)
		f->tcp_fds[i] = -1;
	for (int i = 0; i < DNS_FORWARDER_MAX_PENDING; i++)
		f->pending[i].fd = -1;
	pthread_mutex_init(&f->lock, NULL);
	pthread_cond_init(&f->tcp_done, NULL);

	if (config->peer_ip[0]) {
		if (inet_pton(AF_INET, config->peer_ip, &f->peer) != 1) {
			set_err(err, err_size, "invalid peer address '%s'", config->peer_ip);
			dns_forwarder_stop(f);
			return NULL;
		}
		f->filter_peer = true;
	}

	uint16_t base = config->listen_port ? config->listen_port : DNS_FORWARDER_DEFAULT_PORT;
	int last_errno = 0;
	for (int i = 0; i < DNS_FORWARDER_PORT_TRIES && f->udp_fd < 0; i++) {
		if ((unsigned)base + (unsigned)i > 65535u)
			break;
		uint16_t port = (uint16_t)(base + i);
		if (bind_pair(config->listen_ip, port, &f->udp_fd, &f->tcp_fd) == 0)
			f->port = port;
		else
			last_errno = errno;
	}
	if (f->udp_fd < 0) {
		set_err(err, err_size, "could not bind %s ports %u-%u: %s", config->listen_ip, (unsigned)base,
			(unsigned)base + DNS_FORWARDER_PORT_TRIES - 1, strerror(last_errno));
		dns_forwarder_stop(f);
		return NULL;
	}
	f->stats.port = f->port;

	if (pipe2(f->wake, O_CLOEXEC | O_NONBLOCK) != 0 ||
	    pthread_create(&f->thread, NULL, forwarder_main, f) != 0) {
		set_err(err, err_size, "could not start the forwarder thread: %s", strerror(errno));
		dns_forwarder_stop(f);
		return NULL;
	}
	f->thread_started = true;
	return f;
}

void dns_forwarder_stop(dns_forwarder_t *f)
{
	if (!f)
		return;
	f->stopping = true;
	if (f->thread_started) {
		ssize_t ignored = write(f->wake[1], "x", 1);
		(void)ignored;
		pthread_join(f->thread, NULL);
	}

	/* Kick TCP clients out of their blocking reads, then wait for them. */
	pthread_mutex_lock(&f->lock);
	for (int i = 0; i < DNS_FORWARDER_MAX_TCP; i++)
		if (f->tcp_fds[i] >= 0)
			shutdown(f->tcp_fds[i], SHUT_RDWR);
	struct timespec until;
	clock_gettime(CLOCK_REALTIME, &until);
	until.tv_sec += 2 + f->cfg.timeout_ms / 1000 * DNS_FORWARDER_MAX_UPSTREAMS;
	while (f->tcp_active > 0)
		if (pthread_cond_timedwait(&f->tcp_done, &f->lock, &until) != 0)
			break;
	bool leaked = f->tcp_active > 0;
	pthread_mutex_unlock(&f->lock);

	for (int i = 0; i < DNS_FORWARDER_MAX_PENDING; i++)
		if (f->pending[i].in_use)
			pending_close(&f->pending[i]);
	if (f->udp_fd >= 0)
		close(f->udp_fd);
	if (f->tcp_fd >= 0)
		close(f->tcp_fd);
	if (f->wake[0] >= 0)
		close(f->wake[0]);
	if (f->wake[1] >= 0)
		close(f->wake[1]);

	if (leaked) {
		/* A client thread is wedged in an upstream exchange past every
		 * timeout. Leaking this small struct is safer than freeing memory
		 * that thread still uses. */
		sr_warning("dns forwarder: a TCP client did not finish in time; leaving its state allocated");
		return;
	}
	pthread_mutex_destroy(&f->lock);
	pthread_cond_destroy(&f->tcp_done);
	free(f);
}

uint16_t dns_forwarder_port(const dns_forwarder_t *f)
{
	return f ? f->port : 0;
}

void dns_forwarder_get_stats(dns_forwarder_t *f, dns_forwarder_stats_t *out)
{
	if (!f || !out)
		return;
	pthread_mutex_lock(&f->lock);
	*out = f->stats;
	pthread_mutex_unlock(&f->lock);
}

int dns_forwarder_discover_upstreams(const char *path, const char *exclude_ip, char out[][16], int max)
{
	FILE *fp = fopen(path ? path : "/etc/resolv.conf", "r");
	if (!fp)
		return 0;
	int count = 0;
	char line[256];
	while (count < max && fgets(line, sizeof(line), fp)) {
		char key[32], value[64];
		if (line[0] == '#' || line[0] == ';' || sscanf(line, "%31s %63s", key, value) != 2)
			continue;
		if (strcmp(key, "nameserver") != 0)
			continue;
		struct in_addr a;
		if (strlen(value) >= 16 || inet_pton(AF_INET, value, &a) != 1)
			continue; /* IPv6 resolvers are not used: this path is IPv4-only */
		if (exclude_ip && strcmp(value, exclude_ip) == 0)
			continue;
		bool dup = false;
		for (int i = 0; i < count && !dup; i++)
			dup = strcmp(out[i], value) == 0;
		if (!dup)
			memcpy(out[count++], value, strlen(value) + 1); /* length checked above */
	}
	fclose(fp);
	return count;
}
