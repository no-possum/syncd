/* SPDX-License-Identifier: MIT */
/*
 * pim_buf.h — text building for the PIM decoders: a growable byte buffer,
 * UTF-16LE and code-page input to UTF-8, RFC 5545 / RFC 2426 value escaping
 * and content-line folding.
 */
#ifndef SYNCD_PIM_BUF_H
#define SYNCD_PIM_BUF_H

#include "pim_status.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
	char *data;   /* always NUL-terminated once anything was added; NULL when empty */
	size_t len;
	size_t cap;
	bool oom;     /* an allocation failed; the content is incomplete */
} pim_buf_t;

void pim_buf_init(pim_buf_t *b);
void pim_buf_free(pim_buf_t *b);
void pim_buf_clear(pim_buf_t *b);
void pim_buf_addn(pim_buf_t *b, const char *s, size_t n);
void pim_buf_add(pim_buf_t *b, const char *s);
void pim_buf_addc(pim_buf_t *b, char c);
void pim_buf_printf(pim_buf_t *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
/* Hands the text to the caller (malloc'd, NUL-terminated; "" when empty).
 * NULL if an allocation failed. The buffer is left empty. */
char *pim_buf_steal(pim_buf_t *b, size_t *len);

/* Appends one Unicode scalar value as UTF-8 (invalid values become U+FFFD). */
void pim_buf_add_codepoint(pim_buf_t *b, uint32_t cp);

/* Appends `units` UTF-16LE code units as UTF-8. Surrogate pairs are combined;
 * a lone surrogate becomes U+FFFD and is counted in the return value. Stops at
 * the first NUL unit. */
unsigned pim_buf_add_utf16le(pim_buf_t *b, const uint8_t *p, size_t units);

/* Appends Windows-1252 bytes as UTF-8. The five byte values Windows-1252
 * leaves undefined become U+FFFD and are counted in the return value. */
unsigned pim_buf_add_cp1252(pim_buf_t *b, const uint8_t *p, size_t len);

/* Appends UTF-8 text as an escaped TEXT value: backslash, ';' and ',' get a
 * backslash, a line break (CRLF, CR or LF) becomes "\n". Other control
 * characters are dropped (they are not allowed in a content line). */
void pim_buf_add_escaped(pim_buf_t *b, const char *utf8);
/* Same, but ',' is kept as a list separator and blanks after it are dropped
 * (for CATEGORIES, whose device form is "a, b, c"). */
void pim_buf_add_escaped_list(pim_buf_t *b, const char *utf8);

/* Appends `line` (one logical content line, no line break) to `out`, folded
 * at 75 octets without splitting a UTF-8 sequence, terminated by CRLF. */
void pim_buf_add_folded_line(pim_buf_t *out, const char *line);

/* Convenience: "<name>:<escaped utf8 value>" as one folded line. */
void pim_buf_add_text_property(pim_buf_t *out, const char *name, const char *utf8_value);

/* UTF-8 -> UTF-16LE code units (no terminator). Returns the number of invalid
 * UTF-8 sequences, each written as U+FFFD. The buffer then holds binary data:
 * use .len, not strlen. */
unsigned pim_buf_add_utf8_as_utf16le(pim_buf_t *b, const char *utf8);
/* UTF-8 -> Windows-1252 bytes. Returns how many characters have no
 * Windows-1252 form; each is written as '?'. */
unsigned pim_buf_add_utf8_as_cp1252(pim_buf_t *b, const char *utf8);

#endif /* SYNCD_PIM_BUF_H */
