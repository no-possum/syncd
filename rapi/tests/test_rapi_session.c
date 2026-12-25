/* SPDX-License-Identifier: MIT */
#define _DEFAULT_SOURCE
#include "../session/rapi_session.h"
#include "../../support/byteorder.h"

#include <arpa/inet.h>
#include <assert.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/socket.h>
#include <unistd.h>

/* A high, unprivileged loopback port stands in for RAPI_PORT (990), which
 * this test can't bind without root. rapi_session_open_at() exists
 * specifically so this substitution is possible without touching
 * production code paths (rapi_session_open() still hardcodes RAPI_PORT). */
#define TEST_PORT 19900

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

/* --- Test 1: no password, then one CeGetVersionEx-shaped round trip --- */

struct device_thread_args {
	int listen_fd;
};

static void *fake_device_no_password(void *arg)
{
	struct device_thread_args *args = arg;
	int conn = accept(args->listen_fd, NULL, NULL);
	assert(conn >= 0);

	/* Read the framed request: [u32 size][u32 opcode]. */
	uint32_t size_le, opcode_le;
	assert(recv(conn, &size_le, 4, MSG_WAITALL) == 4);
	assert(letoh32(size_le) == 4); /* just the opcode, no params, in this fixture */
	assert(recv(conn, &opcode_le, 4, MSG_WAITALL) == 4);
	assert(letoh32(opcode_le) == 0x99); /* arbitrary stand-in opcode */

	/* Reply: [u32 size][u32 result_1=0][u32 fake_version=0x00030000]. */
	uint32_t payload[2] = { htole32(0), htole32(0x00030000) };
	uint32_t reply_size_le = htole32(sizeof(payload));
	assert(send(conn, &reply_size_le, 4, 0) == 4);
	assert(send(conn, payload, sizeof(payload), 0) == (ssize_t)sizeof(payload));

	close(conn);
	return NULL;
}

static void test_open_no_password_and_one_call(void)
{
	int listen_fd = listen_on_test_port();
	struct device_thread_args args = { .listen_fd = listen_fd };

	pthread_t thread;
	pthread_create(&thread, NULL, fake_device_no_password, &args);

	rapi_session_t *session = NULL;
	rapi_session_open_result_t r = rapi_session_open_at("127.0.0.1", TEST_PORT, NULL, 0, &session);
	assert(r == RAPI_SESSION_OK);
	assert(session != NULL);

	assert(rapi_session_begin_command(session, 0x99));
	rapi_response_header_t header;
	assert(rapi_session_call(session, 5, &header));
	assert(!header.protocol_failed);

	uint32_t version = 0;
	assert(rapi_buffer_read_u32(rapi_session_recv_buffer(session), &version));
	assert(version == 0x00030000);

	rapi_session_close(session);
	pthread_join(thread, NULL);
	close(listen_fd);
	printf("ok: open with no password, one begin/call round trip\n");
}

/* --- Test 2: password required and correct --- */

static void *fake_device_password_correct(void *arg)
{
	struct device_thread_args *args = arg;
	int conn = accept(args->listen_fd, NULL, NULL);
	assert(conn >= 0);

	uint16_t size_le;
	assert(recv(conn, &size_le, 2, MSG_WAITALL) == 2);
	uint16_t enc_size = letoh16(size_le);
	uint8_t *enc = malloc(enc_size);
	assert(recv(conn, enc, enc_size, MSG_WAITALL) == (ssize_t)enc_size);
	free(enc); /* not re-verifying the XOR here — password_codec's own tests cover that */

	uint8_t reply = 1; /* correct, 1-byte reply on this (session) connection */
	assert(send(conn, &reply, 1, 0) == 1);

	close(conn);
	return NULL;
}

static void test_open_with_correct_password(void)
{
	int listen_fd = listen_on_test_port();
	struct device_thread_args args = { .listen_fd = listen_fd };

	pthread_t thread;
	pthread_create(&thread, NULL, fake_device_password_correct, &args);

	rapi_session_t *session = NULL;
	rapi_session_open_result_t r = rapi_session_open_at("127.0.0.1", TEST_PORT, "hunter2", 0x5a, &session);
	assert(r == RAPI_SESSION_OK);
	assert(session != NULL);

	rapi_session_close(session);
	pthread_join(thread, NULL);
	close(listen_fd);
	printf("ok: open with correct password\n");
}

/* --- Test 3: password required and rejected --- */

static void *fake_device_password_incorrect(void *arg)
{
	struct device_thread_args *args = arg;
	int conn = accept(args->listen_fd, NULL, NULL);
	assert(conn >= 0);

	uint16_t size_le;
	assert(recv(conn, &size_le, 2, MSG_WAITALL) == 2);
	uint16_t enc_size = letoh16(size_le);
	uint8_t *enc = malloc(enc_size);
	assert(recv(conn, enc, enc_size, MSG_WAITALL) == (ssize_t)enc_size);
	free(enc);

	uint8_t reply = 0; /* incorrect */
	assert(send(conn, &reply, 1, 0) == 1);

	close(conn);
	return NULL;
}

static void test_open_with_incorrect_password(void)
{
	int listen_fd = listen_on_test_port();
	struct device_thread_args args = { .listen_fd = listen_fd };

	pthread_t thread;
	pthread_create(&thread, NULL, fake_device_password_incorrect, &args);

	rapi_session_t *session = NULL;
	rapi_session_open_result_t r = rapi_session_open_at("127.0.0.1", TEST_PORT, "wrong", 0x5a, &session);
	assert(r == RAPI_SESSION_ACCESS_DENIED);
	assert(session == NULL);

	pthread_join(thread, NULL);
	close(listen_fd);
	printf("ok: open with incorrect password -> RAPI_SESSION_ACCESS_DENIED\n");
}

/* --- Test 4: protocol failure (result_1 == 1) on a call --- */

static void *fake_device_call_fails(void *arg)
{
	struct device_thread_args *args = arg;
	int conn = accept(args->listen_fd, NULL, NULL);
	assert(conn >= 0);

	uint32_t size_le, opcode_le;
	assert(recv(conn, &size_le, 4, MSG_WAITALL) == 4);
	assert(recv(conn, &opcode_le, 4, MSG_WAITALL) == 4);

	/* Reply: [u32 size][u32 result_1=1][u32 result_2=E_FAIL], per the
	 * response-header shape confirmed in connection.c's rapi_context_call(). */
	uint32_t payload[2] = { htole32(1), htole32(0x80004005u) };
	uint32_t reply_size_le = htole32(sizeof(payload));
	assert(send(conn, &reply_size_le, 4, 0) == 4);
	assert(send(conn, payload, sizeof(payload), 0) == (ssize_t)sizeof(payload));

	close(conn);
	return NULL;
}

static void test_call_protocol_failure(void)
{
	int listen_fd = listen_on_test_port();
	struct device_thread_args args = { .listen_fd = listen_fd };

	pthread_t thread;
	pthread_create(&thread, NULL, fake_device_call_fails, &args);

	rapi_session_t *session = NULL;
	rapi_session_open_result_t r = rapi_session_open_at("127.0.0.1", TEST_PORT, NULL, 0, &session);
	assert(r == RAPI_SESSION_OK);

	assert(rapi_session_begin_command(session, 0x42));
	rapi_response_header_t header;
	assert(rapi_session_call(session, 5, &header)); /* I/O succeeded even though the RAPI call itself failed */
	assert(header.protocol_failed);
	assert((uint32_t)header.hresult == 0x80004005u);

	rapi_session_close(session);
	pthread_join(thread, NULL);
	close(listen_fd);
	printf("ok: protocol failure surfaces via response header, not a false success\n");
}

static void test_connect_to_unreachable_host_is_bounded(void)
{
	/* TEST-NET-3 (RFC 5737): nothing answers. Whether the kernel fails fast
	 * (ENETUNREACH) or the SYN is simply never answered, the call must return
	 * within the connect timeout instead of hanging for ~2 minutes. */
	time_t t0 = time(NULL);
	rapi_session_t *s = NULL;
	rapi_session_open_result_t r = rapi_session_open_at("203.0.113.42", 990, NULL, 0, &s);
	time_t took = time(NULL) - t0;
	assert(r == RAPI_SESSION_CONNECT_FAILED);
	assert(s == NULL);
	assert(took <= 6);
	printf("ok: connect to an unreachable host fails within the timeout (%lds)\n", (long)took);
}

int main(void)
{
	test_connect_to_unreachable_host_is_bounded();
	test_open_no_password_and_one_call();
	test_open_with_correct_password();
	test_open_with_incorrect_password();
	test_call_protocol_failure();
	printf("All rapi_session tests passed.\n");
	return 0;
}
