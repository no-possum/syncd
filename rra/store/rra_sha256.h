/* SPDX-License-Identifier: MIT */
/*
 * rra_sha256.h — SHA-256 (FIPS 180-4), self-contained.
 *
 * The tree has no crypto dependency and this is the only digest it needs (the
 * raw capture store records one per payload), so a small local implementation
 * beats pulling in OpenSSL for a daemon that otherwise links nothing but libc.
 * Tested against the FIPS vectors in rra/tests/test_rra_sha256.c.
 */
#ifndef SYNCD_RRA_SHA256_H
#define SYNCD_RRA_SHA256_H

#include <stddef.h>
#include <stdint.h>

#define RRA_SHA256_SIZE 32
#define RRA_SHA256_HEX_SIZE 65 /* 64 hex digits + NUL */

typedef struct {
	uint32_t state[8];
	uint64_t bit_count;
	uint8_t block[64];
	size_t block_len;
} rra_sha256_t;

void rra_sha256_init(rra_sha256_t *ctx);
void rra_sha256_update(rra_sha256_t *ctx, const void *data, size_t len);
void rra_sha256_final(rra_sha256_t *ctx, uint8_t out[RRA_SHA256_SIZE]);

/* One-shot, lowercase hex. */
void rra_sha256_hex(const void *data, size_t len, char out[RRA_SHA256_HEX_SIZE]);

#endif /* SYNCD_RRA_SHA256_H */
