/* SPDX-License-Identifier: MIT */
/*
 * wstr.h — UTF-8 <-> UTF-16LE conversion.
 *
 * Reference: wstr.c in the original tree. CE's Win32 API surface is UTF-16LE
 * throughout (LPCWSTR / WCHAR everywhere in rapi.h), so every string that
 * crosses the RAPI wire needs this conversion in one direction or the other.
 *
 * Scope note: this implementation covers the BMP (no surrogate pairs). Every
 * string actually observed crossing the wire in the reference implementation
 * (device names, paths, passwords) is well within that range; revisit if a
 * real device response ever needs full UTF-16 surrogate handling.
 */
#ifndef SYNCD_WSTR_H
#define SYNCD_WSTR_H

#include <stddef.h>
#include <stdint.h>

typedef uint16_t wchar16_t; /* stand-in for CE's WCHAR; avoids clashing with libc wchar_t */

/* Number of wchar16_t units before the NUL terminator. */
size_t wstr_strlen(const wchar16_t *s);

/*
 * Convert a NUL-terminated UTF-8 string to a newly malloc'd, NUL-terminated
 * UTF-16LE string. Caller frees with wstr_free(). Returns NULL on allocation
 * failure or invalid UTF-8.
 */
wchar16_t *wstr_from_utf8(const char *utf8);

/*
 * Convert `count` UTF-16LE code units (NOT necessarily NUL-terminated) to a
 * newly malloc'd, NUL-terminated UTF-8 string. Caller frees with free().
 */
char *wstr_to_utf8(const wchar16_t *utf16le, size_t count);

void wstr_free(wchar16_t *s);

#endif /* SYNCD_WSTR_H */
