/* SPDX-License-Identifier: MIT */
#include "wstr.h"
#include "byteorder.h"

#include <stdlib.h>
#include <string.h>

size_t wstr_strlen(const wchar16_t *s)
{
	size_t n = 0;
	if (!s)
		return 0;
	while (s[n] != 0)
		n++;
	return n;
}

wchar16_t *wstr_from_utf8(const char *utf8)
{
	if (!utf8)
		return NULL;

	size_t len = strlen(utf8);
	/* Worst case: one UTF-16 unit per input byte, plus NUL. Good enough for
	 * ASCII-heavy device names/paths/passwords; multi-byte UTF-8 sequences
	 * only ever shrink the unit count relative to byte count. */
	wchar16_t *out = malloc((len + 1) * sizeof(wchar16_t));
	if (!out)
		return NULL;

	size_t oi = 0;
	size_t i = 0;
	while (i < len) {
		unsigned char c = (unsigned char)utf8[i];
		uint32_t cp;
		size_t extra;

		if (c < 0x80) {
			cp = c;
			extra = 0;
		} else if ((c & 0xE0) == 0xC0) {
			cp = c & 0x1F;
			extra = 1;
		} else if ((c & 0xF0) == 0xE0) {
			cp = c & 0x0F;
			extra = 2;
		} else if ((c & 0xF8) == 0xF0) {
			cp = c & 0x07;
			extra = 3;
		} else {
			/* invalid leading byte */
			free(out);
			return NULL;
		}

		if (i + extra >= len + 1 && extra > (len - i - 1)) {
			free(out);
			return NULL;
		}

		for (size_t k = 1; k <= extra; k++) {
			unsigned char cc = (unsigned char)utf8[i + k];
			if ((cc & 0xC0) != 0x80) {
				free(out);
				return NULL;
			}
			cp = (cp << 6) | (cc & 0x3F);
		}
		i += extra + 1;

		if (cp <= 0xFFFF) {
			out[oi++] = (wchar16_t)cp;
		} else if (cp <= 0x10FFFF) {
			/* surrogate pair — outside the documented scope above but handled
			 * rather than silently corrupting data */
			cp -= 0x10000;
			out[oi++] = (wchar16_t)(0xD800 + (cp >> 10));
			out[oi++] = (wchar16_t)(0xDC00 + (cp & 0x3FF));
		} else {
			free(out);
			return NULL;
		}
	}

	out[oi] = 0;
	return out;
}

char *wstr_to_utf8(const wchar16_t *utf16le, size_t count)
{
	if (!utf16le && count > 0)
		return NULL;

	/* Worst case: 3 bytes per BMP unit, 4 for a surrogate pair (still <=4
	 * per 2 units) + NUL. */
	char *out = malloc(count * 3 + 1);
	if (!out)
		return NULL;

	size_t oi = 0;
	for (size_t i = 0; i < count; i++) {
		uint32_t cp = utf16le[i];

		if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < count) {
			uint32_t low = utf16le[i + 1];
			if (low >= 0xDC00 && low <= 0xDFFF) {
				cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
				i++;
			}
		}

		if (cp < 0x80) {
			out[oi++] = (char)cp;
		} else if (cp < 0x800) {
			out[oi++] = (char)(0xC0 | (cp >> 6));
			out[oi++] = (char)(0x80 | (cp & 0x3F));
		} else if (cp < 0x10000) {
			out[oi++] = (char)(0xE0 | (cp >> 12));
			out[oi++] = (char)(0x80 | ((cp >> 6) & 0x3F));
			out[oi++] = (char)(0x80 | (cp & 0x3F));
		} else {
			out[oi++] = (char)(0xF0 | (cp >> 18));
			out[oi++] = (char)(0x80 | ((cp >> 12) & 0x3F));
			out[oi++] = (char)(0x80 | ((cp >> 6) & 0x3F));
			out[oi++] = (char)(0x80 | (cp & 0x3F));
		}
	}

	out[oi] = '\0';
	return out;
}

void wstr_free(wchar16_t *s)
{
	free(s);
}
