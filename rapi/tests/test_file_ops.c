/* SPDX-License-Identifier: MIT */
#define _DEFAULT_SOURCE
#include "../ops/file_ops.h"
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

/* Same substitution reasoning as rapi/tests/test_rapi_session.c's
 * TEST_PORT: stands in for the real, privileged RAPI_PORT (990). */
#define TEST_PORT 19902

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

/* --- tiny growable byte buffer, test-side only --- */

typedef struct {
	uint8_t *data;
	size_t size;
	size_t cap;
} byte_buf_t;

static void buf_append(byte_buf_t *b, const void *data, size_t len)
{
	if (b->size + len > b->cap) {
		size_t new_cap = b->cap ? b->cap : 64;
		while (new_cap < b->size + len)
			new_cap <<= 1;
		b->data = realloc(b->data, new_cap);
		b->cap = new_cap;
	}
	memcpy(b->data + b->size, data, len);
	b->size += len;
}

static void buf_append_u32(byte_buf_t *b, uint32_t v)
{
	uint32_t le = htole32(v);
	buf_append(b, &le, sizeof(le));
}

/* Appends a NUL-terminated UTF-16LE encoding of `utf8` (no length prefix —
 * this is only for building CE_FIND_DATA's trailing name field, see
 * file_ops.c's read_find_data()). */
static void buf_append_wstr_nul(byte_buf_t *b, const char *utf8)
{
	wchar16_t *wide = wstr_from_utf8(utf8);
	size_t units = wstr_strlen(wide);
	for (size_t i = 0; i < units; i++) {
		uint16_t le = htole16(wide[i]);
		buf_append(b, &le, sizeof(le));
	}
	uint16_t nul_le = 0;
	buf_append(b, &nul_le, sizeof(nul_le));
	wstr_free(wide);
}

static void buf_free(byte_buf_t *b)
{
	free(b->data);
	memset(b, 0, sizeof(*b));
}

/* --- generic one-request/one-reply exchange, used by every fake device --- */

/* Reads a framed request ([u32 size][payload]) from `conn`, asserts its
 * first u32 (the opcode, per rapi_session_begin_command()) matches
 * `expected_opcode`, then sends `reply` framed the same way. */
static void expect_call_and_reply(int conn, uint32_t expected_opcode, const byte_buf_t *reply)
{
	uint32_t size_le = 0;
	assert(recv(conn, &size_le, 4, MSG_WAITALL) == 4);
	uint32_t size = letoh32(size_le);
	assert(size >= 4);

	uint8_t *request = malloc(size);
	assert(recv(conn, request, size, MSG_WAITALL) == (ssize_t)size);

	uint32_t opcode_le;
	memcpy(&opcode_le, request, 4);
	assert(letoh32(opcode_le) == expected_opcode);
	free(request);

	uint32_t reply_size_le = htole32((uint32_t)reply->size);
	assert(send(conn, &reply_size_le, 4, 0) == 4);
	assert(send(conn, reply->data, reply->size, 0) == (ssize_t)reply->size);
}

static rapi_session_t *open_test_session(void)
{
	rapi_session_t *session = NULL;
	rapi_session_open_result_t r = rapi_session_open_at("127.0.0.1", TEST_PORT, NULL, 0, &session);
	assert(r == RAPI_SESSION_OK);
	assert(session != NULL);
	return session;
}

/* --- CeGetFileAttributes --- */

struct thread_args {
	int listen_fd;
};

static void *device_get_file_attributes(void *arg)
{
	struct thread_args *args = arg;
	int conn = accept(args->listen_fd, NULL, NULL);
	assert(conn >= 0);

	byte_buf_t reply = {0};
	buf_append_u32(&reply, 0);              /* result_1: protocol succeeded */
	buf_append_u32(&reply, 0);              /* last_error */
	buf_append_u32(&reply, 0x20 /* FILE_ATTRIBUTE_ARCHIVE */);
	expect_call_and_reply(conn, 0x03, &reply);
	buf_free(&reply);

	close(conn);
	return NULL;
}

static void test_get_file_attributes(void)
{
	int listen_fd = listen_on_test_port();
	struct thread_args args = { .listen_fd = listen_fd };
	pthread_t thread;
	pthread_create(&thread, NULL, device_get_file_attributes, &args);

	rapi_session_t *session = open_test_session();

	uint32_t last_error = 0xdeadbeef;
	uint32_t attrs = rapi_op_get_file_attributes(session, "\\My Documents\\notes.txt", &last_error);
	assert(attrs == 0x20u);
	assert(last_error == 0);

	rapi_session_close(session);
	pthread_join(thread, NULL);
	close(listen_fd);
	printf("ok: CeGetFileAttributes round trip\n");
}

/* --- CeFindFirstFile / CeFindNextFile / CeFindClose --- */

static void *device_find_sequence(void *arg)
{
	struct thread_args *args = arg;
	int conn = accept(args->listen_fd, NULL, NULL);
	assert(conn >= 0);

	/* FindFirstFile -> handle=7, one file "boot.ini" */
	{
		byte_buf_t reply = {0};
		buf_append_u32(&reply, 0);  /* result_1 */
		buf_append_u32(&reply, 0);  /* last_error */
		buf_append_u32(&reply, 7);  /* handle */

		byte_buf_t find_data = {0};
		buf_append_u32(&find_data, 0x20);          /* attributes: ARCHIVE */
		buf_append_u32(&find_data, 0); buf_append_u32(&find_data, 0);   /* creation time */
		buf_append_u32(&find_data, 0); buf_append_u32(&find_data, 0);   /* last access time */
		buf_append_u32(&find_data, 0); buf_append_u32(&find_data, 0);   /* last write time */
		buf_append_u32(&find_data, 0);             /* size high */
		buf_append_u32(&find_data, 4096);          /* size low */
		buf_append_u32(&find_data, 0x1001);        /* oid */
		buf_append_wstr_nul(&find_data, "boot.ini");
		buf_append_u32(&reply, (uint32_t)find_data.size);
		buf_append(&reply, find_data.data, find_data.size);
		buf_free(&find_data);

		expect_call_and_reply(conn, 0x00, &reply);
		buf_free(&reply);
	}

	/* FindNextFile -> result=0 (no more entries), empty find_data (size==40, no name) */
	{
		byte_buf_t reply = {0};
		buf_append_u32(&reply, 0);  /* result_1 */
		buf_append_u32(&reply, 18 /* ERROR_NO_MORE_FILES-ish placeholder */); /* last_error */
		buf_append_u32(&reply, 0);  /* result: FALSE, no more files */

		byte_buf_t find_data = {0};
		for (int i = 0; i < 10; i++)
			buf_append_u32(&find_data, 0); /* all-zero fixed fields, no name bytes follow */
		buf_append_u32(&reply, (uint32_t)find_data.size);
		buf_append(&reply, find_data.data, find_data.size);
		buf_free(&find_data);

		expect_call_and_reply(conn, 0x01, &reply);
		buf_free(&reply);
	}

	/* FindClose -> result=TRUE */
	{
		byte_buf_t reply = {0};
		buf_append_u32(&reply, 0);
		buf_append_u32(&reply, 0);
		buf_append_u32(&reply, 1);
		expect_call_and_reply(conn, 0x02, &reply);
		buf_free(&reply);
	}

	close(conn);
	return NULL;
}

static void test_find_first_next_close(void)
{
	int listen_fd = listen_on_test_port();
	struct thread_args args = { .listen_fd = listen_fd };
	pthread_t thread;
	pthread_create(&thread, NULL, device_find_sequence, &args);

	rapi_session_t *session = open_test_session();

	rapi_find_data_t fd1;
	rapi_handle_t handle = rapi_op_find_first_file(session, "\\*.*", &fd1, NULL);
	assert(handle == 7);
	assert(fd1.attributes == 0x20u);
	assert(fd1.file_size_low == 4096);
	assert(fd1.oid == 0x1001u);
	assert(fd1.file_name != NULL);
	assert(strcmp(fd1.file_name, "boot.ini") == 0);
	rapi_find_data_free(&fd1);

	rapi_find_data_t fd2;
	uint32_t last_error = 0;
	bool more = rapi_op_find_next_file(session, handle, &fd2, &last_error);
	assert(!more);
	assert(fd2.file_name == NULL);
	rapi_find_data_free(&fd2);

	bool closed = rapi_op_find_close(session, handle, NULL);
	assert(closed);

	rapi_session_close(session);
	pthread_join(thread, NULL);
	close(listen_fd);
	printf("ok: CeFindFirstFile/CeFindNextFile/CeFindClose sequence\n");
}

/* --- CeCreateFile / CeReadFile / CeCloseHandle --- */

static void *device_create_read_close(void *arg)
{
	struct thread_args *args = arg;
	int conn = accept(args->listen_fd, NULL, NULL);
	assert(conn >= 0);

	const char *file_contents = "Hello, CE!";
	size_t contents_len = strlen(file_contents);

	/* CreateFile -> handle=42 */
	{
		byte_buf_t reply = {0};
		buf_append_u32(&reply, 0);
		buf_append_u32(&reply, 0);   /* last_error */
		buf_append_u32(&reply, 42);  /* handle */
		expect_call_and_reply(conn, 0x05, &reply);
		buf_free(&reply);
	}

	/* ReadFile -> return TRUE, bytes_read=contents_len, then the payload */
	{
		byte_buf_t reply = {0};
		buf_append_u32(&reply, 0);
		buf_append_u32(&reply, 0);                       /* last_error */
		buf_append_u32(&reply, 1);                       /* return value: TRUE */
		buf_append_u32(&reply, (uint32_t)contents_len);  /* bytes_read */
		buf_append(&reply, file_contents, contents_len);
		expect_call_and_reply(conn, 0x06, &reply);
		buf_free(&reply);
	}

	/* CloseHandle -> TRUE */
	{
		byte_buf_t reply = {0};
		buf_append_u32(&reply, 0);
		buf_append_u32(&reply, 0);
		buf_append_u32(&reply, 1);
		expect_call_and_reply(conn, 0x08, &reply);
		buf_free(&reply);
	}

	close(conn);
	return NULL;
}

static void test_create_read_close(void)
{
	int listen_fd = listen_on_test_port();
	struct thread_args args = { .listen_fd = listen_fd };
	pthread_t thread;
	pthread_create(&thread, NULL, device_create_read_close, &args);

	rapi_session_t *session = open_test_session();

	rapi_handle_t handle = rapi_op_create_file(session, "\\My Documents\\greeting.txt",
		RAPI_GENERIC_READ, RAPI_FILE_SHARE_READ, RAPI_OPEN_EXISTING, RAPI_FILE_ATTRIBUTE_NORMAL,
		RAPI_INVALID_HANDLE, NULL);
	assert(handle == 42);

	char buffer[64] = {0};
	uint32_t bytes_read = 0;
	bool ok = rapi_op_read_file(session, handle, buffer, sizeof(buffer), &bytes_read, NULL);
	assert(ok);
	assert(bytes_read == strlen("Hello, CE!"));
	assert(memcmp(buffer, "Hello, CE!", bytes_read) == 0);

	bool closed = rapi_op_close_handle(session, handle, NULL);
	assert(closed);

	rapi_session_close(session);
	pthread_join(thread, NULL);
	close(listen_fd);
	printf("ok: CeCreateFile/CeReadFile/CeCloseHandle round trip\n");
}

/* --- CeGetFileSize --- */

static void *device_get_file_size(void *arg)
{
	struct thread_args *args = arg;
	int conn = accept(args->listen_fd, NULL, NULL);
	assert(conn >= 0);

	byte_buf_t reply = {0};
	buf_append_u32(&reply, 0);            /* result_1 */
	buf_append_u32(&reply, 0);            /* last_error */
	buf_append_u32(&reply, 123456);       /* size low */
	/* optional size-high: present, value 0 (matches the write_optional_inout
	 * wire shape rapi_buffer_read_optional_u32() expects: presence, size,
	 * have_value, data) */
	buf_append_u32(&reply, 1);
	buf_append_u32(&reply, 4);
	buf_append_u32(&reply, 1);
	buf_append_u32(&reply, 0);

	expect_call_and_reply(conn, 0x1d, &reply);
	buf_free(&reply);

	close(conn);
	return NULL;
}

static void test_get_file_size(void)
{
	int listen_fd = listen_on_test_port();
	struct thread_args args = { .listen_fd = listen_fd };
	pthread_t thread;
	pthread_create(&thread, NULL, device_get_file_size, &args);

	rapi_session_t *session = open_test_session();

	uint32_t size_high = 0xdeadbeef;
	uint32_t last_error = 0;
	uint32_t size_low = rapi_op_get_file_size(session, 42, &size_high, &last_error);
	assert(size_low == 123456u);
	assert(size_high == 0u);
	assert(last_error == 0u);

	rapi_session_close(session);
	pthread_join(thread, NULL);
	close(listen_fd);
	printf("ok: CeGetFileSize round trip (with high dword requested)\n");
}

int main(void)
{
	test_get_file_attributes();
	test_find_first_next_close();
	test_create_read_close();
	test_get_file_size();
	printf("All file_ops tests passed.\n");
	return 0;
}
