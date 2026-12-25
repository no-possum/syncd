/* SPDX-License-Identifier: MIT */
#define _DEFAULT_SOURCE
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

#define TEST_PORT 19903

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

struct thread_args {
	int listen_fd;
};

static void *device_get_version_ex(void *arg)
{
	struct thread_args *args = arg;
	int conn = accept(args->listen_fd, NULL, NULL);
	assert(conn >= 0);

	uint32_t size_le = 0;
	assert(recv(conn, &size_le, 4, MSG_WAITALL) == 4);
	uint32_t req_size = letoh32(size_le);
	uint8_t *req = malloc(req_size);
	assert(recv(conn, req, req_size, MSG_WAITALL) == (ssize_t)req_size);
	uint32_t opcode_le;
	memcpy(&opcode_le, req, 4);
	assert(letoh32(opcode_le) == 0x3bu);
	free(req);

	wchar16_t *csd = wstr_from_utf8("Service Pack 1");
	size_t csd_units = wstr_strlen(csd) + 1; /* incl. NUL */

	uint32_t body_size = 20 + (uint32_t)(csd_units * sizeof(wchar16_t));
	uint8_t *body = calloc(1, body_size);
	uint32_t f[5] = {
		htole32(148), htole32(3), htole32(0), htole32(126), htole32(3),
	};
	memcpy(body, f, sizeof(f));
	for (size_t i = 0; i < csd_units; i++) {
		uint16_t c_le = htole16(csd[i]);
		memcpy(body + 20 + i * 2, &c_le, 2);
	}
	wstr_free(csd);

	uint8_t reply[4096];
	size_t off = 0;
	uint32_t result1_le = 0; memcpy(reply + off, &result1_le, 4); off += 4;
	uint32_t last_error_le = 0; memcpy(reply + off, &last_error_le, 4); off += 4;
	uint32_t ce_result_le = htole32(1); memcpy(reply + off, &ce_result_le, 4); off += 4;
	uint32_t body_size_le = htole32(body_size); memcpy(reply + off, &body_size_le, 4); off += 4;
	memcpy(reply + off, body, body_size); off += body_size;
	free(body);

	uint32_t reply_size_le = htole32((uint32_t)off);
	assert(send(conn, &reply_size_le, 4, 0) == 4);
	assert(send(conn, reply, off, 0) == (ssize_t)off);

	close(conn);
	return NULL;
}

static void test_get_version_ex(void)
{
	int listen_fd = listen_on_test_port();
	struct thread_args args = { .listen_fd = listen_fd };
	pthread_t thread;
	pthread_create(&thread, NULL, device_get_version_ex, &args);

	rapi_session_t *session = NULL;
	assert(rapi_session_open_at("127.0.0.1", TEST_PORT, NULL, 0, &session) == RAPI_SESSION_OK);

	rapi_version_info_t info;
	uint32_t last_error = 0xdeadbeef;
	bool ok = rapi_op_get_version_ex(session, &info, &last_error);
	assert(ok);
	assert(last_error == 0);
	assert(info.major_version == 3);
	assert(info.minor_version == 0);
	assert(info.build_number == 126);
	assert(info.platform_id == RAPI_VER_PLATFORM_WIN32_CE);
	assert(info.ce_result);
	assert(info.csd_version != NULL);
	assert(strcmp(info.csd_version, "Service Pack 1") == 0);
	rapi_version_info_free(&info);

	rapi_session_close(session);
	pthread_join(thread, NULL);
	close(listen_fd);
	printf("ok: CeGetVersionEx round trip (CE 3.0 build 126)\n");
}

int main(void)
{
	test_get_version_ex();
	printf("All version_ops tests passed.\n");
	return 0;
}
