/* SPDX-License-Identifier: MIT */
/*
 * dav_http.h -- the small HTTP/1.1 server under the DAV front end.
 *
 * Written for the request set DAV clients send: short requests with a
 * Content-Length (or chunked) body, keep-alive connections, and responses
 * built in memory. One thread per connection, a hard cap on connections, and
 * limits on header and body size. No TLS: on loopback it is not needed, and
 * for LAN exposure the documented setup is a reverse proxy (design decision 5).
 * libc and pthreads only.
 */
#ifndef SYNCD_DAV_HTTP_H
#define SYNCD_DAV_HTTP_H

#include "dav_xml.h"

#include <stdbool.h>
#include <stddef.h>

#define DAV_HTTP_MAX_HEADER_BYTES (32 * 1024)
#define DAV_HTTP_MAX_HEADERS 64
#define DAV_HTTP_MAX_BODY_DEFAULT (8 * 1024 * 1024)
#define DAV_HTTP_MAX_CONNECTIONS_DEFAULT 32
#define DAV_HTTP_IDLE_SECONDS_DEFAULT 60
#define DAV_HTTP_MAX_LISTENERS 4

typedef struct {
	const char *name, *value;
} dav_http_header_t;

typedef struct {
	char method[24];
	const char *target; /* request target as sent (path and query, or an absolute URI) */
	int version_minor;  /* 0 or 1 */
	dav_http_header_t headers[DAV_HTTP_MAX_HEADERS];
	int header_count;
	const char *body; /* NUL-terminated copy; "" when there is none */
	size_t body_len;
	char peer[64]; /* numeric address of the client */
} dav_http_request_t;

typedef struct {
	int status;              /* 0 = the handler did not answer; the server sends 500 */
	char content_type[96];   /* "" = no Content-Type header */
	dav_buf_t headers;       /* extra header lines, each ending in CRLF */
	dav_buf_t body;
	bool close;              /* close the connection after this response */
} dav_http_response_t;

/* First value of a header, or NULL. Names compare without case. */
const char *dav_http_header(const dav_http_request_t *req, const char *name);
void dav_http_add_header(dav_http_response_t *res, const char *name, const char *value);

typedef void (*dav_http_handler_t)(void *ctx, const dav_http_request_t *req, dav_http_response_t *res);

typedef struct {
	const char *bind; /* numeric address or host name; NULL = "127.0.0.1" */
	int port;         /* 0 = pick a free port (tests) */
	size_t max_body;  /* 0 = default */
	int max_connections;
	int idle_seconds;
	dav_http_handler_t handler;
	void *handler_ctx;
	/* Called after the headers, before a body is read. False = send `res` and close. */
	bool (*allow_body)(void *ctx, const dav_http_request_t *req, dav_http_response_t *res);
	int request_seconds; /* longest time one request may take to arrive; 0 = 30 */
} dav_http_options_t;

typedef struct dav_http_server dav_http_server_t;

dav_http_server_t *dav_http_server_start(const dav_http_options_t *options, char *err, size_t err_size);
/* Stops accepting, closes every connection and waits for the handlers to finish. */
void dav_http_server_stop(dav_http_server_t *server);
/* The port actually bound (useful with port 0). */
int dav_http_server_port(const dav_http_server_t *server);

/* True if the text is a loopback address ("127.x.y.z", "::1" or "localhost"). */
bool dav_http_is_loopback(const char *bind);

#endif /* SYNCD_DAV_HTTP_H */
