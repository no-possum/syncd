/* SPDX-License-Identifier: MIT */
/* SHA-256 against the FIPS 180-4 / NIST example vectors. */
#include "../store/rra_sha256.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

int main(void)
{
	char hex[RRA_SHA256_HEX_SIZE];

	rra_sha256_hex("", 0, hex);
	assert(strcmp(hex, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855") == 0);

	rra_sha256_hex("abc", 3, hex);
	assert(strcmp(hex, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad") == 0);

	const char *two_blocks = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
	rra_sha256_hex(two_blocks, strlen(two_blocks), hex);
	assert(strcmp(hex, "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1") == 0);

	/* one million 'a', fed in uneven pieces to exercise the block buffering */
	rra_sha256_t ctx;
	rra_sha256_init(&ctx);
	char chunk[997];
	memset(chunk, 'a', sizeof(chunk));
	size_t left = 1000000;
	while (left) {
		size_t n = left < sizeof(chunk) ? left : sizeof(chunk);
		rra_sha256_update(&ctx, chunk, n);
		left -= n;
	}
	uint8_t digest[RRA_SHA256_SIZE];
	rra_sha256_final(&ctx, digest);
	static const uint8_t million[RRA_SHA256_SIZE] = { 0xcd, 0xc7, 0x6e, 0x5c, 0x99, 0x14, 0xfb, 0x92, 0x81, 0xa1, 0xc7,
		0xe2, 0x84, 0xd7, 0x3e, 0x67, 0xf1, 0x80, 0x9a, 0x48, 0xa4, 0x97, 0x20, 0x0e, 0x04, 0x6d, 0x39, 0xcc, 0xc7,
		0x11, 0x2c, 0xd0 };
	assert(memcmp(digest, million, sizeof(million)) == 0);

	/* lengths around the padding boundary must not crash or collide */
	char prev[RRA_SHA256_HEX_SIZE] = "";
	for (size_t n = 54; n <= 66; n++) {
		rra_sha256_hex(chunk, n, hex);
		assert(strcmp(hex, prev) != 0);
		strcpy(prev, hex);
	}
	printf("ok: SHA-256 matches the FIPS vectors (empty, abc, two-block, one million 'a')\n");
	return 0;
}
