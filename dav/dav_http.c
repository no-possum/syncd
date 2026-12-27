/* SPDX-License-Identifier: MIT */
/* dav_http.c -- see dav_http.h. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE /* memmem, strcasestr, accept4 */
#endif
#include "dav_http.h"

#include "../support/log.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

typedef struct conn {
	struct dav_http_server *server;
	int fd;
	char peer[64];
	struct conn *prev, *next;
} conn_t;

struct dav_http_server {
	dav_http_options_t opt;
	int listeners[DAV_HTTP_MAX_LISTENERS];
	int listener_count;
	int port;
	int wake[2]; /* pipe that ends the accept loop */
	pthread_t accept_thread;
	pthread_mutex_t lock;
	pthread_cond_t idle;
	conn_t *conns;
	int conn_count;
	bool stopping;
};

const char *dav_http_header(const dav_http_request_t *req, const char *name)
{
	for (int i = 0; i < req->header_count; i++)
		if (!strcasecmp(req->headers[i].name, name))
			return req->headers[i].value;
	return NULL;
}

void dav_http_add_header(dav_http_response_t *res, const char *name, const char *value)
{
	/* a header value must never carry a line break */
	dav_buf_add(&res->headers, name);
	dav_buf_add(&res->headers, ": ");
	for (const char *p = value; *p; p++)
		if (*p != '\r' && *p != '\n')
			dav_buf_add_n(&res->headers, p, 1);
	dav_buf_add(&res->headers, "\r\n");
}

bool dav_http_is_loopback(const char *bind)
{
	if (!bind || !*bind)
		return true;
	if (!strcasecmp(bind, "localhost") || !strcmp(bind, "::1"))
		return true;
	struct in_addr a;
	return inet_pton(AF_INET, bind, &a) == 1 && (ntohl(a.s_addr) >> 24) == 127;
}

static const char *reason(int status)
{
	switch (status) {
	case 100: return "Continue";
	case 200: return "OK";
	case 201: return "Created";
	case 204: return "No Content";
	case 207: return "Multi-Status";
	case 301: return "Moved Permanently";
	case 304: return "Not Modified";
	case 400: return "Bad Request";
	case 401: return "Unauthorized";
	case 403: return "Forbidden";
	case 404: return "Not Found";
	case 405: return "Method Not Allowed";
	case 408: return "Request Timeout";
	case 409: return "Conflict";
	case 411: return "Length Required";
	case 412: return "Precondition Failed";
	case 413: return "Content Too Large";
	case 415: return "Unsupported Media Type";
	case 431: return "Request Header Fields Too Large";
	case 500: return "Internal Server Error";
	case 501: return "Not Implemented";
	case 503: return "Service Unavailable";
	case 507: return "Insufficient Storage";
	default: return "Status";
	}
}

static bool send_all(int fd, const char *data, size_t len)
{
	while (len) {
		ssize_t n = send(fd, data, len, MSG_NOSIGNAL);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			return false;
		}
		data += n;
		len -= (size_t)n;
	}
	return true;
}

static bool send_response(int fd, const dav_http_response_t *res, bool head_only, bool close_after)
{
	dav_buf_t h;
	dav_buf_init(&h);
	char date[64];
	time_t now = time(NULL);
	struct tm tm;
	gmtime_r(&now, &tm);
	strftime(date, sizeof(date), "%a, %d %b %Y %H:%M:%S GMT", &tm);
	int status = res->status ? res->status : 500;
	dav_buf_addf(&h, "HTTP/1.1 %d %s\r\nDate: %s\r\nServer: Syncd-DAV\r\n", status, reason(status), date);
	if (res->content_type[0])
		dav_buf_addf(&h, "Content-Type: %s\r\n", res->content_type);
	if (status != 304 && status != 204)
		dav_buf_addf(&h, "Content-Length: %zu\r\n", res->body.len);
	if (res->headers.len)
		dav_buf_add_n(&h, res->headers.data, res->headers.len);
	dav_buf_add(&h, close_after ? "Connection: close\r\n\r\n" : "\r\n");
	bool ok = !h.failed && send_all(fd, h.data, h.len);
	if (ok && !head_only && status != 304 && status != 204 && res->body.len)
		ok = send_all(fd, res->body.data, res->body.len);
	dav_buf_free(&h);
	return ok;
}

static void send_simple(int fd, int status, const char *text)
{
	dav_http_response_t res;
	memset(&res, 0, sizeof(res));
	res.status = status;
	snprintf(res.content_type, sizeof(res.content_type), "text/plain; charset=utf-8");
	dav_buf_add(&res.body, text);
	dav_buf_add(&res.body, "\n");
	send_response(fd, &res, false, true);
	dav_buf_free(&res.body);
}

/* A buffered reader over the socket, so pipelined requests are not lost. */
typedef struct {
	int fd;
	char *buf;
	size_t len, cap;
	time_t deadline; /* 0 = none yet; set when a request's first byte arrives */
	int limit;
} reader_t;

static ssize_t reader_fill(reader_t *r)
{
	if (r->len == r->cap) {
		size_t cap = r->cap ? r->cap * 2 : 8192;
		char *p = realloc(r->buf, cap);
		if (!p)
			return -1;
		r->buf = p;
		r->cap = cap;
	}
	for (;;) {
		struct timespec now;
		clock_gettime(CLOCK_MONOTONIC, &now);
		if (r->deadline && now.tv_sec >= r->deadline)
			return -1;
		ssize_t n = recv(r->fd, r->buf + r->len, r->cap - r->len, 0);
		if (n < 0 && errno == EINTR)
			continue;
		if (n > 0 && !r->deadline)
			r->deadline = now.tv_sec + r->limit;
		if (n > 0)
			r->len += (size_t)n;
		return n;
	}
}

static void reader_consume(reader_t *r, size_t n)
{
	memmove(r->buf, r->buf + n, r->len - n);
	r->len -= n;
}

/* Reads exactly n body bytes into out. */
static bool reader_take(reader_t *r, dav_buf_t *out, size_t n)
{
	while (n) {
		if (r->len == 0 && reader_fill(r) <= 0)
			return false;
		size_t take = r->len < n ? r->len : n;
		dav_buf_add_n(out, r->buf, take);
		reader_consume(r, take);
		n -= take;
	}
	return !out->failed;
}

/* Reads one CRLF-terminated line (without the line end) of at most max bytes. */
static bool reader_line(reader_t *r, char *out, size_t max)
{
	for (;;) {
		char *nl = memchr(r->buf, '\n', r->len);
		if (nl) {
			size_t n = (size_t)(nl - r->buf);
			size_t text = n && r->buf[n - 1] == '\r' ? n - 1 : n;
			if (text >= max)
				return false;
			memcpy(out, r->buf, text);
			out[text] = '\0';
			reader_consume(r, n + 1);
			return true;
		}
		if (r->len >= max || reader_fill(r) <= 0)
			return false;
	}
}

/* Returns 0 on success, an HTTP status to answer with on a bad request, or -1
 * when the connection should simply be closed (EOF, timeout before any byte). */
static int read_request(conn_t *c, reader_t *r, char **head_out, dav_http_request_t *req, dav_buf_t *body)
{
	size_t max_body = c->server->opt.max_body ? c->server->opt.max_body : DAV_HTTP_MAX_BODY_DEFAULT;
	/* tolerate blank lines between requests */
	size_t head_len = 0;
	for (;;) {
		while (r->len >= 2 && r->buf[0] == '\r' && r->buf[1] == '\n')
			reader_consume(r, 2);
		char *end = r->len >= 4 ? memmem(r->buf, r->len, "\r\n\r\n", 4) : NULL;
		if (end) {
			head_len = (size_t)(end - r->buf) + 4;
			break;
		}
		if (r->len >= DAV_HTTP_MAX_HEADER_BYTES)
			return 431;
		ssize_t n = reader_fill(r);
		if (n <= 0)
			return r->len ? 400 : -1;
	}
	char *head = malloc(head_len + 1);
	if (!head)
		return 500;
	memcpy(head, r->buf, head_len);
	head[head_len] = '\0';
	reader_consume(r, head_len);
	*head_out = head;
	if (strlen(head) != head_len)
		return 400; /* NUL inside the header block */

	/* request line */
	char *line_end = strstr(head, "\r\n");
	*line_end = '\0';
	char *sp1 = strchr(head, ' ');
	char *sp2 = sp1 ? strrchr(sp1 + 1, ' ') : NULL;
	if (!sp1 || !sp2 || sp1 == head || (size_t)(sp1 - head) >= sizeof(req->method))
		return 400;
	*sp1 = '\0';
	*sp2 = '\0';
	snprintf(req->method, sizeof(req->method), "%s", head);
	req->target = sp1 + 1;
	if (!strcmp(sp2 + 1, "HTTP/1.1"))
		req->version_minor = 1;
	else if (!strcmp(sp2 + 1, "HTTP/1.0"))
		req->version_minor = 0;
	else
		return 400;
	if (!*req->target)
		return 400;

	/* headers */
	char *p = line_end + 2;
	while (*p && !(p[0] == '\r' && p[1] == '\n')) {
		char *e = strstr(p, "\r\n");
		if (!e)
			return 400;
		*e = '\0';
		if (*p == ' ' || *p == '\t')
			return 400; /* obsolete line folding */
		char *colon = strchr(p, ':');
		if (!colon || colon == p)
			return 400;
		*colon = '\0';
		char *v = colon + 1;
		while (*v == ' ' || *v == '\t')
			v++;
		char *ve = v + strlen(v);
		while (ve > v && (ve[-1] == ' ' || ve[-1] == '\t'))
			*--ve = '\0';
		if (req->header_count >= DAV_HTTP_MAX_HEADERS)
			return 431;
		req->headers[req->header_count].name = p;
		req->headers[req->header_count].value = v;
		req->header_count++;
		p = e + 2;
	}

	/* body */
	const char *te = dav_http_header(req, "Transfer-Encoding");
	const char *cl = dav_http_header(req, "Content-Length");
	const char *expect = dav_http_header(req, "Expect");
	bool chunked = false;
	size_t content_length = 0;
	if (te) {
		if (strcasecmp(te, "chunked") != 0)
			return 501;
		chunked = true;
	} else if (cl) {
		char *stop = NULL;
		errno = 0;
		unsigned long long v = strtoull(cl, &stop, 10);
		if (errno || stop == cl || *stop || cl[0] == '-' || cl[0] == '+')
			return 400;
		/* two different Content-Length headers are a request-smuggling shape */
		for (int i = 0; i < req->header_count; i++)
			if (!strcasecmp(req->headers[i].name, "Content-Length") && strcmp(req->headers[i].value, cl) != 0)
				return 400;
		if (v > max_body)
			return 413;
		content_length = (size_t)v;
	}
	if ((chunked || content_length) && c->server->opt.allow_body) {
		dav_http_response_t res;
		memset(&res, 0, sizeof(res));
		if (!c->server->opt.allow_body(c->server->opt.handler_ctx, req, &res)) {
			send_response(c->fd, &res, false, true);
			dav_buf_free(&res.headers);
			dav_buf_free(&res.body);
			return -1;
		}
		dav_buf_free(&res.headers);
		dav_buf_free(&res.body);
	}
	if (expect && !strcasecmp(expect, "100-continue") && (chunked || content_length)) {
		if (!send_all(c->fd, "HTTP/1.1 100 Continue\r\n\r\n", 25))
			return -1;
	}
	if (chunked) {
		for (;;) {
			char size_line[64];
			if (!reader_line(r, size_line, sizeof(size_line)))
				return 400;
			char *stop = NULL;
			errno = 0;
			unsigned long long n = strtoull(size_line, &stop, 16);
			if (errno || stop == size_line || (*stop && *stop != ';' && *stop != ' '))
				return 400;
			if (n > max_body || body->len + n > max_body)
				return 413;
			if (n == 0) {
				/* trailers, up to the blank line */
				for (int guard = 0; guard < 32; guard++) {
					if (!reader_line(r, size_line, sizeof(size_line)))
						return 400;
					if (!size_line[0])
						break;
				}
				break;
			}
			if (!reader_take(r, body, (size_t)n))
				return 400;
			if (!reader_line(r, size_line, sizeof(size_line)) || size_line[0])
				return 400;
		}
	} else if (content_length) {
		if (!reader_take(r, body, content_length))
			return 400;
	}
	if (body->failed)
		return 500;
	req->body = body->data ? body->data : "";
	req->body_len = body->len;
	return 0;
}

static void *conn_main(void *arg)
{
	conn_t *c = arg;
	dav_http_server_t *server = c->server;
	reader_t r = {.fd = c->fd, .limit = server->opt.request_seconds > 0 ? server->opt.request_seconds : 30};

	for (;;) {
		dav_http_request_t req;
		memset(&req, 0, sizeof(req));
		snprintf(req.peer, sizeof(req.peer), "%s", c->peer);
		char *head = NULL;
		dav_buf_t body;
		dav_buf_init(&body);
		r.deadline = 0;
		int rc = read_request(c, &r, &head, &req, &body);
		bool keep = false;
		if (rc > 0) {
			send_simple(c->fd, rc, reason(rc));
		} else if (rc == 0) {
			dav_http_response_t res;
			memset(&res, 0, sizeof(res));
			server->opt.handler(server->opt.handler_ctx, &req, &res);
			const char *connection = dav_http_header(&req, "Connection");
			keep = req.version_minor == 1 ? !(connection && strcasestr(connection, "close"))
										  : (connection && strcasestr(connection, "keep-alive"));
			if (res.headers.failed || res.body.failed) {
				dav_buf_free(&res.headers);
				dav_buf_free(&res.body);
				memset(&res, 0, sizeof(res));
				res.status = 500;
			}
			if (res.close || res.status >= 500 || res.status == 0)
				keep = false;
			pthread_mutex_lock(&server->lock);
			if (server->stopping)
				keep = false;
			pthread_mutex_unlock(&server->lock);
			if (req.version_minor == 0 && keep)
				dav_http_add_header(&res, "Connection", "keep-alive");
			if (!send_response(c->fd, &res, !strcmp(req.method, "HEAD"), !keep))
				keep = false;
			dav_buf_free(&res.headers);
			dav_buf_free(&res.body);
		}
		free(head);
		dav_buf_free(&body);
		if (!keep)
			break;
	}
	free(r.buf);

	pthread_mutex_lock(&server->lock);
	if (c->prev)
		c->prev->next = c->next;
	else
		server->conns = c->next;
	if (c->next)
		c->next->prev = c->prev;
	server->conn_count--;
	close(c->fd);
	pthread_cond_broadcast(&server->idle);
	pthread_mutex_unlock(&server->lock);
	free(c);
	return NULL;
}

static void peer_text(const struct sockaddr *sa, char *out, size_t size)
{
	out[0] = '\0';
	if (sa->sa_family == AF_INET)
		inet_ntop(AF_INET, &((const struct sockaddr_in *)sa)->sin_addr, out, (socklen_t)size);
	else if (sa->sa_family == AF_INET6)
		inet_ntop(AF_INET6, &((const struct sockaddr_in6 *)sa)->sin6_addr, out, (socklen_t)size);
	if (!out[0])
		snprintf(out, size, "?");
}

static void *accept_main(void *arg)
{
	dav_http_server_t *server = arg;
	int max = server->opt.max_connections > 0 ? server->opt.max_connections : DAV_HTTP_MAX_CONNECTIONS_DEFAULT;
	int idle = server->opt.idle_seconds > 0 ? server->opt.idle_seconds : DAV_HTTP_IDLE_SECONDS_DEFAULT;
	for (;;) {
		struct pollfd fds[DAV_HTTP_MAX_LISTENERS + 1];
		for (int i = 0; i < server->listener_count; i++)
			fds[i] = (struct pollfd){.fd = server->listeners[i], .events = POLLIN};
		fds[server->listener_count] = (struct pollfd){.fd = server->wake[0], .events = POLLIN};
		if (poll(fds, (nfds_t)server->listener_count + 1, -1) < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (fds[server->listener_count].revents)
			break;
		for (int i = 0; i < server->listener_count; i++) {
			if (!(fds[i].revents & POLLIN))
				continue;
			struct sockaddr_storage ss;
			socklen_t slen = sizeof(ss);
			int fd = accept4(server->listeners[i], (struct sockaddr *)&ss, &slen, SOCK_CLOEXEC);
			if (fd < 0)
				continue;
			struct timeval tv = {.tv_sec = idle};
			setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
			setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
			int one = 1;
			setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

			conn_t *c = calloc(1, sizeof(*c));
			bool started = false;
			if (c) {
				c->server = server;
				c->fd = fd;
				peer_text((struct sockaddr *)&ss, c->peer, sizeof(c->peer));
				pthread_mutex_lock(&server->lock);
				if (!server->stopping && server->conn_count < max) {
					pthread_attr_t attr;
					pthread_attr_init(&attr);
					pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
					pthread_attr_setstacksize(&attr, 512 * 1024);
					c->next = server->conns;
					if (server->conns)
						server->conns->prev = c;
					server->conns = c;
					server->conn_count++;
					pthread_t t;
					if (pthread_create(&t, &attr, conn_main, c) == 0) {
						started = true;
					} else {
						server->conns = c->next;
						if (c->next)
							c->next->prev = NULL;
						server->conn_count--;
					}
					pthread_attr_destroy(&attr);
				}
				pthread_mutex_unlock(&server->lock);
			}
			if (!started) {
				send_simple(fd, 503, "Too many connections");
				close(fd);
				free(c);
			}
		}
	}
	return NULL;
}

dav_http_server_t *dav_http_server_start(const dav_http_options_t *options, char *err, size_t err_size)
{
	if (err && err_size)
		err[0] = '\0';
	dav_http_server_t *server = calloc(1, sizeof(*server));
	if (!server || !options || !options->handler) {
		free(server);
		if (err && err_size)
			snprintf(err, err_size, "out of memory");
		return NULL;
	}
	server->opt = *options;
	pthread_mutex_init(&server->lock, NULL);
	pthread_cond_init(&server->idle, NULL);
	server->wake[0] = server->wake[1] = -1;

	const char *bind_text = options->bind && *options->bind ? options->bind : "127.0.0.1";
	char port_text[16];
	snprintf(port_text, sizeof(port_text), "%d", options->port);
	struct addrinfo hints = {.ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM, .ai_flags = AI_PASSIVE | AI_NUMERICSERV};
	struct addrinfo *list = NULL;
	int gai = getaddrinfo(bind_text, port_text, &hints, &list);
	if (gai != 0) {
		if (err && err_size)
			snprintf(err, err_size, "cannot resolve bind address '%s': %s", bind_text, gai_strerror(gai));
		goto fail;
	}
	int last_errno = 0;
	for (struct addrinfo *ai = list; ai && server->listener_count < DAV_HTTP_MAX_LISTENERS; ai = ai->ai_next) {
		int fd = socket(ai->ai_family, ai->ai_socktype | SOCK_CLOEXEC, ai->ai_protocol);
		if (fd < 0) {
			last_errno = errno;
			continue;
		}
		int one = 1;
		setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
		if (ai->ai_family == AF_INET6)
			setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &one, sizeof(one));
		if (bind(fd, ai->ai_addr, ai->ai_addrlen) != 0 || listen(fd, 16) != 0) {
			last_errno = errno;
			close(fd);
			continue;
		}
		if (!server->port) {
			struct sockaddr_storage ss;
			socklen_t slen = sizeof(ss);
			if (getsockname(fd, (struct sockaddr *)&ss, &slen) == 0)
				server->port = ntohs(ss.ss_family == AF_INET6 ? ((struct sockaddr_in6 *)&ss)->sin6_port
															   : ((struct sockaddr_in *)&ss)->sin_port);
		}
		server->listeners[server->listener_count++] = fd;
	}
	freeaddrinfo(list);
	if (server->listener_count == 0) {
		if (err && err_size)
			snprintf(err, err_size, "cannot listen on %s port %d: %s", bind_text, options->port,
				strerror(last_errno ? last_errno : EADDRNOTAVAIL));
		goto fail;
	}
	if (pipe(server->wake) != 0 || pthread_create(&server->accept_thread, NULL, accept_main, server) != 0) {
		if (err && err_size)
			snprintf(err, err_size, "cannot start the listener thread: %s", strerror(errno));
		goto fail;
	}
	return server;

fail:
	for (int i = 0; i < server->listener_count; i++)
		close(server->listeners[i]);
	if (server->wake[0] >= 0) {
		close(server->wake[0]);
		close(server->wake[1]);
	}
	pthread_mutex_destroy(&server->lock);
	pthread_cond_destroy(&server->idle);
	free(server);
	return NULL;
}

int dav_http_server_port(const dav_http_server_t *server)
{
	return server ? server->port : 0;
}

void dav_http_server_stop(dav_http_server_t *server)
{
	if (!server)
		return;
	pthread_mutex_lock(&server->lock);
	server->stopping = true;
	pthread_mutex_unlock(&server->lock);
	if (write(server->wake[1], "x", 1) < 0) {
		/* the accept thread also ends when its listeners close */
	}
	pthread_join(server->accept_thread, NULL);
	for (int i = 0; i < server->listener_count; i++)
		close(server->listeners[i]);

	pthread_mutex_lock(&server->lock);
	for (conn_t *c = server->conns; c; c = c->next)
		shutdown(c->fd, SHUT_RDWR); /* unblocks its recv; the thread closes the fd itself */
	while (server->conn_count > 0)
		pthread_cond_wait(&server->idle, &server->lock);
	pthread_mutex_unlock(&server->lock);

	close(server->wake[0]);
	close(server->wake[1]);
	pthread_mutex_destroy(&server->lock);
	pthread_cond_destroy(&server->idle);
	free(server);
}
