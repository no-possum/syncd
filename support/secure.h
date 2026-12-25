/* SPDX-License-Identifier: MIT */
/*
 * secure.h — zero secrets in a way the optimizer can't delete.
 *
 * A plain memset() on a buffer that's about to be freed or go out of scope is
 * a dead store the compiler is allowed to drop. Header-only and portable (no
 * dependence on glibc's explicit_bzero or C11 Annex K): the volatile function
 * pointer forces a real call. Use it on password buffers after use and before
 * free (roadmap WP2d).
 */
#ifndef SYNCD_SECURE_H
#define SYNCD_SECURE_H

#include <stddef.h>
#include <string.h>

static inline void sr_secure_zero(void *p, size_t n)
{
	static void *(*volatile memset_fn)(void *, int, size_t) = memset;
	if (p && n)
		memset_fn(p, 0, n);
}

/* Zeroes the C string's bytes (including the terminator) and nothing past
 * it. Safe on NULL. */
static inline void sr_secure_zero_str(char *s)
{
	if (s)
		sr_secure_zero(s, strlen(s) + 1);
}

#endif /* SYNCD_SECURE_H */
