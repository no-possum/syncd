/* SPDX-License-Identifier: MIT */
/* The HTTP listener over real loopback sockets: framing, keep-alive, limits and abuse. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE /* strcasestr */
#endif
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "../dav_http.h"

#include <arpa/inet.h>
#include <assert.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int g_port;

/* Echoes what it understood, so the tests can see the parse. */
static void handler(void *ctx, const dav_http_request_t *req, dav_http_response_t *res)
{
	(void)ctx;
	if (!strcmp(req->target, "/silent"))
		return; /* a handler that forgets to answer */
	if (!strcmp(req->target, "/nocontent")) {
		res->status = 204;
		return;
	}
	res->status = 200;
	snprintf(res->content_type, sizeof(res->content_type), "text/plain");
	const char *x = dav_http_header(req, "x-test");
	dav_buf_addf(&res->body, "%s %s 1.%d x=%s len=%zu body=", req->method, req->target, req->version_minor, x ? x : "-",
		req->body_len);
	dav_buf_add_n(&res->body, req->body, req->body_len);
	dav_http_add_header(res, "X-Echo", "one\r\nInjected: two"); /* line breaks must not survive */
}

static int connect_port(void)
{
	int fd = socket(AF_INET, SOCK_STREAM, 0);
	struct sockaddr_in sa = {.sin_family = AF_INET, .sin_port = htons((uint16_t)g_port)};
	inet_pton(AF_INET, "127.0.0.1", &sa.sin_addr);
	assert(connect(fd, (struct sockaddr *)&sa, sizeof(sa)) == 0);
	struct timeval tv = {.tv_sec = 10};
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	return fd;
}

static void send_text(int fd, const char *text)
{
	size_t len = strlen(text);
	while (len) {
		ssize_t n = send(fd, text, len, MSG_NOSIGNAL);
		if (n <= 0)
			return; /* the server may already have answered and closed */
		text += n;
		len -= (size_t)n;
	}
}

/* Reads one response (headers + Content-Length body). Returns malloc'd text, or NULL at EOF. */
static char *read_response(int fd)
{
	size_t cap = 1 << 16, len = 0;
	char *buf = malloc(cap);
	for (;;) {
		buf[len] = '\0';
		char *end = strstr(buf, "\r\n\r\n");
		if (end) {
			size_t need = 0;
			char *cl = strcasestr(buf, "Content-Length:");
			if (cl && cl < end)
				need = (size_t)atol(cl + 15);
			size_t total = (size_t)(end + 4 - buf) + need;
			while (len < total) {
				ssize_t n = recv(fd, buf + len, cap - len - 1, 0);
				assert(n > 0);
				len += (size_t)n;
			}
			buf[len] = '\0';
			assert(len == total); /* tests never pipeline responses */
			return buf;
		}
		ssize_t n = recv(fd, buf + len, cap - len - 1, 0);
		if (n <= 0) {
			free(buf);
			return NULL;
		}
		len += (size_t)n;
	}
}

static char *exchange(const char *request)
{
	int fd = connect_port();
	send_text(fd, request);
	char *r = read_response(fd);
	close(fd);
	return r;
}

static void expect_status(const char *request, const char *status)
{
	char *r = exchange(request);
	if (!r || strncmp(r + 9, status, 3) != 0) {
		fprintf(stderr, "expected %s for:\n%s\ngot:\n%s\n", status, request, r ? r : "(closed)");
		abort();
	}
	free(r);
}

static void test_basics(void)
{
	char *r = exchange("GET /a?b=1 HTTP/1.1\r\nHost: x\r\nX-Test: hi\r\n\r\n");
	assert(r && !strncmp(r, "HTTP/1.1 200 OK\r\n", 17));
	assert(strstr(r, "GET /a?b=1 1.1 x=hi len=0 body="));
	assert(strstr(r, "Content-Type: text/plain\r\n") && strstr(r, "Server: Syncd-DAV\r\n") && strstr(r, "Date: "));
	assert(strstr(r, "X-Echo: oneInjected: two\r\n")); /* one header, not two */
	free(r);

	r = exchange("PUT /x HTTP/1.1\r\nHost: x\r\nContent-Length: 5\r\n\r\nhello");
	assert(r && strstr(r, "PUT /x 1.1 x=- len=5 body=hello"));
	free(r);

	/* chunked upload with a chunk extension and a trailer */
	r = exchange("PUT /c HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n3;ext=1\r\nabc\r\n2\r\nde\r\n0\r\nTrailer: x\r\n\r\n");
	assert(r && strstr(r, "len=5 body=abcde"));
	free(r);

	/* HEAD: headers describe the body, the body is not sent */
	int fd = connect_port();
	send_text(fd, "HEAD /h HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n");
	char buf[2048];
	size_t len = 0;
	ssize_t n;
	while ((n = recv(fd, buf + len, sizeof(buf) - 1 - len, 0)) > 0)
		len += (size_t)n;
	buf[len] = '\0';
	close(fd);
	assert(strstr(buf, "Content-Length: 27\r\n") && !strstr(buf, "HEAD /h"));
	assert(!strcmp(buf + len - 4, "\r\n\r\n"));

	/* 204 carries no Content-Length; a handler that does not answer becomes a 500 */
	r = exchange("GET /nocontent HTTP/1.1\r\nHost: x\r\n\r\n");
	assert(r && !strncmp(r, "HTTP/1.1 204", 12) && !strstr(r, "Content-Length"));
	free(r);
	expect_status("GET /silent HTTP/1.1\r\nHost: x\r\n\r\n", "500");

	/* 100-continue: the interim response arrives before the body is sent */
	fd = connect_port();
	send_text(fd, "PUT /e HTTP/1.1\r\nHost: x\r\nContent-Length: 3\r\nExpect: 100-continue\r\n\r\n");
	char interim[64] = "";
	n = recv(fd, interim, 25, MSG_WAITALL);
	assert(n == 25 && !memcmp(interim, "HTTP/1.1 100 Continue\r\n\r\n", 25));
	send_text(fd, "xyz");
	r = read_response(fd);
	assert(r && strstr(r, "len=3 body=xyz"));
	free(r);
	close(fd);
}

static void test_keep_alive(void)
{
	int fd = connect_port();
	for (int i = 0; i < 5; i++) {
		char req[128];
		snprintf(req, sizeof(req), "PUT /k%d HTTP/1.1\r\nHost: x\r\nContent-Length: 2\r\n\r\n%02d", i, i);
		send_text(fd, req);
		char *r = read_response(fd);
		char want[64];
		snprintf(want, sizeof(want), "PUT /k%d 1.1 x=- len=2 body=%02d", i, i);
		assert(r && strstr(r, want) && !strstr(r, "Connection: close"));
		free(r);
	}
	send_text(fd, "GET /last HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n");
	char *r = read_response(fd);
	assert(r && strstr(r, "Connection: close\r\n"));
	free(r);
	assert(read_response(fd) == NULL); /* and it really closed */
	close(fd);

	/* HTTP/1.0 closes unless asked to stay */
	fd = connect_port();
	send_text(fd, "GET /old HTTP/1.0\r\n\r\n");
	r = read_response(fd);
	assert(r && strstr(r, "GET /old 1.0") && strstr(r, "Connection: close"));
	free(r);
	assert(read_response(fd) == NULL);
	close(fd);

	/* two requests in one packet are both answered, in order */
	fd = connect_port();
	send_text(fd, "GET /p1 HTTP/1.1\r\nHost: x\r\n\r\nGET /p2 HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n");
	char both[4096];
	size_t len = 0;
	ssize_t n;
	while ((n = recv(fd, both + len, sizeof(both) - 1 - len, 0)) > 0)
		len += (size_t)n;
	both[len] = '\0';
	close(fd);
	char *p1 = strstr(both, "GET /p1"), *p2 = strstr(both, "GET /p2");
	assert(p1 && p2 && p1 < p2);
}

static void test_rejects(void)
{
	expect_status("GARBAGE\r\n\r\n", "400");
	expect_status("GET /x HTTP/2.0\r\n\r\n", "400");
	expect_status("GET  HTTP/1.1\r\n\r\n", "400");
	expect_status("GET /x HTTP/1.1\r\nNoColonHere\r\n\r\n", "400");
	expect_status("GET /x HTTP/1.1\r\n folded: x\r\n\r\n", "400");
	expect_status("PUT /x HTTP/1.1\r\nContent-Length: -5\r\n\r\n", "400");
	expect_status("PUT /x HTTP/1.1\r\nContent-Length: 12abc\r\n\r\n", "400");
	expect_status("PUT /x HTTP/1.1\r\nContent-Length: 99999999999999999999999\r\n\r\n", "400");
	expect_status("PUT /x HTTP/1.1\r\nContent-Length: 3\r\nContent-Length: 4\r\n\r\nabcd", "400"); /* smuggling shape */
	expect_status("PUT /x HTTP/1.1\r\nTransfer-Encoding: gzip\r\n\r\n", "501");
	expect_status("PUT /x HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\nzz\r\n", "400");
	expect_status("PUT /x HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n3\r\nabcXX\r\n0\r\n\r\n", "400");
	/* the body limit is checked before any body byte is read (limit is 1000 in this suite) */
	expect_status("PUT /x HTTP/1.1\r\nContent-Length: 1001\r\n\r\n", "413");
	expect_status("PUT /x HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n3e9\r\n", "413");
	expect_status("PUT /x HTTP/1.1\r\nContent-Length: 1000\r\nConnection: close\r\n\r\n" , "400"); /* body never arrives: EOF */

	/* a header block that never ends is cut off at the limit */
	int fd = connect_port();
	send_text(fd, "GET /x HTTP/1.1\r\n");
	char line[1100];
	memset(line, 'a', 1000);
	memcpy(line, "X-Pad: ", 7);
	strcpy(line + 1000, "\r\n");
	for (int i = 0; i < 40; i++)
		send_text(fd, line);
	char *r = read_response(fd);
	assert(r && !strncmp(r + 9, "431", 3));
	free(r);
	close(fd);

	/* too many header lines */
	char many[4096] = "GET /x HTTP/1.1\r\n";
	for (int i = 0; i < DAV_HTTP_MAX_HEADERS + 1; i++)
		strcat(many, "A: b\r\n");
	strcat(many, "\r\n");
	expect_status(many, "431");

	/* a NUL inside the headers */
	fd = connect_port();
	const char nul_req[] = "GET /x HTTP/1.1\r\nA: b\0c\r\n\r\n";
	send(fd, nul_req, sizeof(nul_req) - 1, MSG_NOSIGNAL);
	r = read_response(fd);
	assert(r && !strncmp(r + 9, "400", 3));
	free(r);
	close(fd);

	/* a client that connects and says nothing, then leaves: no response, no crash */
	fd = connect_port();
	close(fd);
	expect_status("GET /still-alive HTTP/1.1\r\nHost: x\r\n\r\n", "200");
}

static void *hammer(void *arg)
{
	(void)arg;
	for (int i = 0; i < 20; i++) {
		char *r = exchange("PUT /h HTTP/1.1\r\nHost: x\r\nContent-Length: 4\r\nConnection: close\r\n\r\nping");
		assert(r && strstr(r, "body=ping"));
		free(r);
	}
	return NULL;
}

static void test_concurrency_and_cap(dav_http_server_t *server)
{
	/* 3 clients at once: each can have one connection live and one the server is still closing, under the cap of 8 */
	pthread_t t[3];
	for (int i = 0; i < 3; i++)
		pthread_create(&t[i], NULL, hammer, NULL);
	for (int i = 0; i < 3; i++)
		pthread_join(t[i], NULL);

	/* the cap is 8 connections: hold 8 open, the 9th is turned away with 503 */
	int held[8];
	for (int i = 0; i < 8; i++) {
		held[i] = connect_port();
		send_text(held[i], "GET /hold HTTP/1.1\r\nHost: x\r\n\r\n");
		char *r = read_response(held[i]);
		assert(r);
		free(r);
	}
	expect_status("GET /ninth HTTP/1.1\r\nHost: x\r\n\r\n", "503");
	close(held[0]);
	/* a slot frees up once the server notices the close */
	for (int tries = 0; tries < 100; tries++) {
		char *r = exchange("GET /again HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n");
		bool ok = r && !strncmp(r + 9, "200", 3);
		free(r);
		if (ok)
			break;
		assert(tries < 99);
		usleep(20000);
	}
	/* stop with 7 idle keep-alive connections still open: must not hang */
	dav_http_server_stop(server);
	for (int i = 1; i < 8; i++) {
		assert(read_response(held[i]) == NULL);
		close(held[i]);
	}
}

int main(void)
{
	char err[200] = "";
	assert(dav_http_is_loopback("127.0.0.1") && dav_http_is_loopback("127.9.9.9") && dav_http_is_loopback("::1") &&
		dav_http_is_loopback("localhost") && dav_http_is_loopback(NULL));
	assert(!dav_http_is_loopback("0.0.0.0") && !dav_http_is_loopback("192.168.1.5") && !dav_http_is_loopback("::") &&
		!dav_http_is_loopback("example.org"));

	dav_http_options_t opt = {.bind = "127.0.0.1", .port = 0, .max_body = 1000, .max_connections = 8, .idle_seconds = 2,
		.handler = handler};
	dav_http_server_t *server = dav_http_server_start(&opt, err, sizeof(err));
	if (!server)
		fprintf(stderr, "start: %s\n", err);
	assert(server);
	g_port = dav_http_server_port(server);
	assert(g_port > 0);

	/* the port is taken now: a second server on it fails with a message */
	dav_http_options_t clash = opt;
	clash.port = g_port;
	assert(!dav_http_server_start(&clash, err, sizeof(err)) && strstr(err, "cannot listen"));
	dav_http_options_t bad = opt;
	bad.bind = "not an address !";
	assert(!dav_http_server_start(&bad, err, sizeof(err)) && err[0]);

	test_basics();
	test_keep_alive();
	test_rejects();
	test_concurrency_and_cap(server); /* stops the server */

	/* start/stop with nothing connected */
	server = dav_http_server_start(&opt, err, sizeof(err));
	assert(server);
	dav_http_server_stop(server);
	printf("dav_http: all tests passed\n");
	return 0;
}
