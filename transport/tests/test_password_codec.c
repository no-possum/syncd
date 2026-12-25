/* SPDX-License-Identifier: MIT */
#define _DEFAULT_SOURCE
#include "../auth/password_codec.h"
#include "../../support/byteorder.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static void test_send_wire_shape_and_xor(void)
{
	int fds[2];
	assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
	int sender = fds[0];
	int receiver = fds[1];

	uint8_t key = 0x42;
	assert(password_codec_send(sender, "pw", key));

	uint16_t size_le;
	ssize_t n = recv(receiver, &size_le, sizeof(size_le), MSG_WAITALL);
	assert(n == (ssize_t)sizeof(size_le));
	uint16_t size = letoh16(size_le);
	assert(size == 3 * sizeof(uint16_t)); /* "pw" + NUL, as wchar16_t units */

	uint8_t *encoded = malloc(size);
	n = recv(receiver, encoded, size, MSG_WAITALL);
	assert(n == (ssize_t)size);

	for (uint16_t i = 0; i < size; i++)
		encoded[i] ^= key;

	/* decoded should now be the UTF-16LE units 'p','w',0 */
	uint16_t units[3];
	memcpy(units, encoded, size);
	assert(letoh16(units[0]) == 'p');
	assert(letoh16(units[1]) == 'w');
	assert(letoh16(units[2]) == 0);

	free(encoded);
	close(sender);
	close(receiver);
	printf("ok: send wire shape and XOR round-trip\n");
}

static void test_recv_reply_1_byte(void)
{
	int fds[2];
	assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);

	uint8_t byte = 1;
	assert(send(fds[0], &byte, 1, 0) == 1);

	bool correct = false;
	assert(password_codec_recv_reply(fds[1], 1, 2, &correct));
	assert(correct);

	close(fds[0]);
	close(fds[1]);
	printf("ok: 1-byte reply (port-990 shape)\n");
}

static void test_recv_reply_2_byte(void)
{
	int fds[2];
	assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);

	uint16_t word_le = htole16(0);
	assert(send(fds[0], &word_le, 2, 0) == 2);

	bool correct = true;
	assert(password_codec_recv_reply(fds[1], 2, 2, &correct));
	assert(!correct);

	close(fds[0]);
	close(fds[1]);
	printf("ok: 2-byte reply (port-5679 shape)\n");
}

static void test_recv_reply_rejects_bad_size(void)
{
	int fds[2];
	assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);

	bool correct = false;
	assert(!password_codec_recv_reply(fds[1], 3, 1, &correct));

	close(fds[0]);
	close(fds[1]);
	printf("ok: rejects a reply_size other than 1 or 2\n");
}

int main(void)
{
	test_send_wire_shape_and_xor();
	test_recv_reply_1_byte();
	test_recv_reply_2_byte();
	test_recv_reply_rejects_bad_size();
	printf("All password_codec tests passed.\n");
	return 0;
}
