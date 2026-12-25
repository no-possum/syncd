/* SPDX-License-Identifier: MIT */
#define _DEFAULT_SOURCE
#include "../ops/invoke_ops.h"
#include "../ops/version_ops.h"
#include "../../support/byteorder.h"
#include "../../support/wstr.h"

#include <arpa/inet.h>
#include <assert.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define TEST_PORT 19904

static int listen_on_test_port(void)
{
	int fd = socket(AF_INET, SOCK_STREAM, 0);
	assert(fd >= 0);
	int one = 1;
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	struct sockaddr_in addr;
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	addr.sin_port = htons(TEST_PORT);
	assert(bind(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
	assert(listen(fd, 1) == 0);
	return fd;
}

struct args {
	int listen_fd;
};

/* --- fake-device helpers --- */

typedef struct {
	uint8_t *p;
	size_t size, off;
} cur_t;

static uint32_t cur_u32(cur_t *c)
{
	assert(c->off + 4 <= c->size);
	uint32_t v = rapi_unpack_u32(c->p + c->off);
	c->off += 4;
	return v;
}

/* plain write_string shape: presence(1), length in units incl NUL, data */
static char *cur_string(cur_t *c)
{
	assert(cur_u32(c) == 1);
	uint32_t units = cur_u32(c);
	assert(c->off + units * 2 <= c->size);
	wchar16_t *w = malloc(units * 2);
	for (uint32_t i = 0; i < units; i++)
		w[i] = rapi_unpack_u16(c->p + c->off + i * 2);
	c->off += units * 2;
	assert(w[units - 1] == 0);
	char *s = wstr_to_utf8(w, units - 1);
	free(w);
	return s;
}

static cur_t read_request(int conn)
{
	uint8_t size_le[4];
	assert(recv(conn, size_le, 4, MSG_WAITALL) == 4);
	cur_t c = { .size = rapi_unpack_u32(size_le) };
	c.p = malloc(c.size);
	assert(recv(conn, c.p, c.size, MSG_WAITALL) == (ssize_t)c.size);
	return c;
}

static void send_frame(int conn, const uint32_t *words, size_t nwords, const void *tail, size_t tail_len)
{
	size_t total = nwords * 4 + tail_len;
	uint8_t *buf = malloc(total + 4);
	rapi_pack_u32(buf, (uint32_t)total);
	for (size_t i = 0; i < nwords; i++)
		rapi_pack_u32(buf + 4 + i * 4, words[i]);
	if (tail_len)
		memcpy(buf + 4 + nwords * 4, tail, tail_len);
	assert(send(conn, buf, total + 4, 0) == (ssize_t)(total + 4));
	free(buf);
}

static void expect_invoke_request(int conn, const char *want_fn, const void *want_input, uint32_t want_len,
	uint32_t want_stream)
{
	cur_t c = read_request(conn);
	assert(cur_u32(&c) == 0x45);
	assert(cur_u32(&c) == 0); /* dwReserved */
	char *dll = cur_string(&c);
	char *fn = cur_string(&c);
	assert(strcmp(dll, "\\Windows\\invokeme.dll") == 0);
	assert(strcmp(fn, want_fn) == 0);
	free(dll);
	free(fn);
	assert(cur_u32(&c) == want_len);
	if (want_len) {
		assert(memcmp(c.p + c.off, want_input, want_len) == 0); /* raw bytes, no wrapper */
		c.off += want_len;
	}
	assert(cur_u32(&c) == want_stream);
	assert(c.off == c.size);
	free(c.p);
}

/* --- payload helpers --- */

static void test_pack_helpers(void)
{
	uint8_t b[4];
	rapi_pack_u32(b, 0x12345678u);
	assert(b[0] == 0x78 && b[1] == 0x56 && b[2] == 0x34 && b[3] == 0x12);
	assert(rapi_unpack_u32(b) == 0x12345678u);
	rapi_pack_u16(b, 0xbeef);
	assert(b[0] == 0xef && b[1] == 0xbe && rapi_unpack_u16(b) == 0xbeef);
	printf("ok: little-endian pack/unpack helpers\n");
}

/* --- buffered: several calls on ONE session, one reply frame each --- */

static void *device_buffered_calls(void *arg)
{
	int conn = accept(((struct args *)arg)->listen_fd, NULL, NULL);
	assert(conn >= 0);

	expect_invoke_request(conn, "PingBuffer", "hello", 5, 0);
	uint32_t w1[4] = { 0, 0x57, 0x1234, 5 };
	send_frame(conn, w1, 4, "HELLO", 5);

	expect_invoke_request(conn, "PingResult", "\x78\x56\x34\x12", 4, 0);
	uint32_t w2[4] = { 0, 0, 0x12345678, 0 };
	send_frame(conn, w2, 4, NULL, 0);

	/* missing function: status word only */
	expect_invoke_request(conn, "NoSuchFunction", NULL, 0, 0);
	uint32_t w3[1] = { 0 };
	send_frame(conn, w3, 1, NULL, 0);

	expect_invoke_request(conn, "PingResult", "\x01\x00\x00\x00", 4, 0);
	uint32_t w4[4] = { 0, 0, 1, 0 };
	send_frame(conn, w4, 4, NULL, 0);

	close(conn);
	return NULL;
}

static void test_buffered_persistent_session(void)
{
	int lfd = listen_on_test_port();
	struct args a = { lfd };
	pthread_t t;
	pthread_create(&t, NULL, device_buffered_calls, &a);

	rapi_session_t *s = NULL;
	assert(rapi_session_open_at("127.0.0.1", TEST_PORT, NULL, 0, &s) == RAPI_SESSION_OK);

	rapi_invoke_result_t r;
	assert(rapi_op_invoke_buffered(s, "\\Windows\\invokeme.dll", "PingBuffer", (const uint8_t *)"hello", 5, 5, &r));
	assert(r.executed && r.last_error == 0x57 && r.return_value == 0x1234);
	assert(r.output_len == 5 && memcmp(r.output, "HELLO", 5) == 0);
	rapi_invoke_result_free(&r);

	assert(rapi_op_invoke_buffered(s, "\\Windows\\invokeme.dll", "PingResult",
		(const uint8_t *)"\x78\x56\x34\x12", 4, 5, &r));
	assert(r.executed && r.return_value == 0x12345678 && r.output == NULL && r.output_len == 0);
	rapi_invoke_result_free(&r);

	assert(rapi_op_invoke_buffered(s, "\\Windows\\invokeme.dll", "NoSuchFunction", NULL, 0, 5, &r));
	assert(!r.executed);
	rapi_invoke_result_free(&r);

	assert(rapi_op_invoke_buffered(s, "\\Windows\\invokeme.dll", "PingResult",
		(const uint8_t *)"\x01\x00\x00\x00", 4, 5, &r));
	assert(r.executed && r.return_value == 1); /* still aligned after a short reply */
	rapi_invoke_result_free(&r);

	rapi_session_close(s);
	pthread_join(t, NULL);
	close(lfd);
	printf("ok: four buffered invokes on one session; a missing function doesn't desync it\n");
}

/* --- buffered: output_size larger than the reply is rejected --- */

static void *device_buffered_bad_size(void *arg)
{
	int conn = accept(((struct args *)arg)->listen_fd, NULL, NULL);
	assert(conn >= 0);
	cur_t c = read_request(conn);
	free(c.p);
	uint32_t w1[4] = { 0, 0, 0, 1000 };
	send_frame(conn, w1, 4, "xx", 2);
	close(conn);
	return NULL;
}

static void test_buffered_bad_output_size(void)
{
	int lfd = listen_on_test_port();
	struct args a = { lfd };
	pthread_t t;
	pthread_create(&t, NULL, device_buffered_bad_size, &a);

	rapi_session_t *s = NULL;
	assert(rapi_session_open_at("127.0.0.1", TEST_PORT, NULL, 0, &s) == RAPI_SESSION_OK);

	rapi_invoke_result_t r;
	assert(!rapi_op_invoke_buffered(s, "\\a.dll", "f", NULL, 0, 5, &r));
	assert(!r.executed && r.output == NULL);

	rapi_session_close(s);
	pthread_join(t, NULL);
	close(lfd);
	printf("ok: output_size beyond the reply is rejected without over-reading\n");
}

/* --- stream: ack, echo, then detach and issue an ordinary RAPI call on the same connection --- */

static void *device_stream_then_version(void *arg)
{
	int conn = accept(((struct args *)arg)->listen_fd, NULL, NULL);
	assert(conn >= 0);

	expect_invoke_request(conn, "PingStream", "\x08\x00\x00\x00", 4, 1);

	uint8_t ack[4] = { 0, 0, 0, 0 }; /* RAW, unframed */
	assert(send(conn, ack, 4, 0) == 4);

	uint8_t buf[8];
	assert(recv(conn, buf, 8, MSG_WAITALL) == 8); /* the "function" reads exactly its payload... */
	assert(send(conn, buf, 8, 0) == 8);

	/* ...and then rapisrv is back in its command loop on the same socket. */
	cur_t c = read_request(conn);
	assert(cur_u32(&c) == 0x3b); /* CeGetVersionEx */
	assert(c.off == c.size);
	free(c.p);

	uint8_t body[22];
	memset(body, 0, sizeof(body));
	rapi_pack_u32(body + 0, 276);
	rapi_pack_u32(body + 4, 3);
	rapi_pack_u32(body + 8, 0);
	rapi_pack_u32(body + 12, 126);
	rapi_pack_u32(body + 16, 3);
	uint32_t hdr[4] = { 0, 0, 1, 22 }; /* result_1, last_error, BOOL, size */
	send_frame(conn, hdr, 4, body, sizeof(body));

	usleep(100 * 1000);
	close(conn);
	return NULL;
}

static void test_stream_detach_then_ordinary_call(void)
{
	int lfd = listen_on_test_port();
	struct args a = { lfd };
	pthread_t t;
	pthread_create(&t, NULL, device_stream_then_version, &a);

	rapi_invoke_stream_t *st = NULL;
	uint32_t le = 99;
	uint8_t size_le[4];
	rapi_pack_u32(size_le, 8);
	assert(rapi_invoke_stream_open_at("127.0.0.1", TEST_PORT, NULL, 0, "\\Windows\\invokeme.dll",
		"PingStream", size_le, 4, 5, &st, &le) == RAPI_INVOKE_STREAM_OK);
	assert(le == 0);

	assert(rapi_invoke_stream_write(st, "12345678", 8));
	char back[8];
	assert(rapi_invoke_stream_read(st, back, 8, 5) == RAPI_STREAM_OK);
	assert(memcmp(back, "12345678", 8) == 0);

	/* the caller knows from PingStream's own protocol that it is done */
	rapi_session_t *s = rapi_invoke_stream_detach(st);
	assert(s != NULL);

	rapi_version_info_t v;
	assert(rapi_op_get_version_ex(s, &v, NULL));
	assert(v.major_version == 3 && v.build_number == 126);
	rapi_version_info_free(&v);

	rapi_session_close(s);
	pthread_join(t, NULL);
	close(lfd);
	printf("ok: stream echo -> detach -> CeGetVersionEx on the same connection\n");
}

/* --- stream: read_some, EOF, and writing to a dead peer must not raise SIGPIPE --- */

static void *device_stream_misc(void *arg)
{
	int conn = accept(((struct args *)arg)->listen_fd, NULL, NULL);
	assert(conn >= 0);
	cur_t c = read_request(conn);
	free(c.p);
	uint8_t ack[4] = { 0, 0, 0, 0 };
	assert(send(conn, ack, 4, 0) == 4);
	assert(send(conn, "xyz", 3, 0) == 3);
	usleep(100 * 1000);
	close(conn);
	return NULL;
}

static void test_stream_read_some_eof_and_dead_peer_write(void)
{
	int lfd = listen_on_test_port();
	struct args a = { lfd };
	pthread_t t;
	pthread_create(&t, NULL, device_stream_misc, &a);

	rapi_invoke_stream_t *st = NULL;
	assert(rapi_invoke_stream_open_at("127.0.0.1", TEST_PORT, NULL, 0, "\\Windows\\invokeme.dll", "f", NULL, 0, 5,
		&st, NULL) == RAPI_INVOKE_STREAM_OK);

	char some[16];
	size_t got = 0;
	assert(rapi_invoke_stream_read_some(st, some, sizeof(some), 5, &got) == RAPI_STREAM_OK);
	assert(got == 3 && memcmp(some, "xyz", 3) == 0);
	assert(rapi_invoke_stream_read_some(st, some, sizeof(some), 5, &got) == RAPI_STREAM_CLOSED);

	/* Peer is gone. The first write may still be accepted by the kernel; a
	 * later one must fail — and neither may kill this process (no SIGPIPE
	 * handler is installed here). */
	bool failed = false;
	for (int i = 0; i < 10 && !failed; i++) {
		failed = !rapi_invoke_stream_write(st, "x", 1);
		usleep(50 * 1000);
	}
	assert(failed);

	rapi_invoke_stream_close(st);
	pthread_join(t, NULL);
	close(lfd);
	printf("ok: stream read_some, EOF, and write-to-dead-peer returns false without SIGPIPE\n");
}

/* --- stream: nonzero ack --- */

static void *device_stream_error(void *arg)
{
	int conn = accept(((struct args *)arg)->listen_fd, NULL, NULL);
	assert(conn >= 0);
	cur_t c = read_request(conn);
	free(c.p);
	uint8_t ack[4];
	rapi_pack_u32(ack, 0x78); /* what the Jornada sends for a missing function */
	assert(send(conn, ack, 4, 0) == 4);
	usleep(100 * 1000);
	close(conn);
	return NULL;
}

static void test_stream_device_error(void)
{
	int lfd = listen_on_test_port();
	struct args a = { lfd };
	pthread_t t;
	pthread_create(&t, NULL, device_stream_error, &a);

	rapi_invoke_stream_t *st = NULL;
	uint32_t le = 0;
	assert(rapi_invoke_stream_open_at("127.0.0.1", TEST_PORT, NULL, 0, "\\a.dll", "Nope", NULL, 0, 5, &st, &le) ==
	       RAPI_INVOKE_STREAM_DEVICE_ERROR);
	assert(st == NULL && le == 0x78);

	pthread_join(t, NULL);
	close(lfd);
	printf("ok: nonzero stream ack -> DEVICE_ERROR, no stream handed out\n");
}

int main(void)
{
	test_pack_helpers();
	test_buffered_persistent_session();
	test_buffered_bad_output_size();
	test_stream_detach_then_ordinary_call();
	test_stream_read_some_eof_and_dead_peer_write();
	test_stream_device_error();
	printf("All invoke_ops tests passed.\n");
	return 0;
}
