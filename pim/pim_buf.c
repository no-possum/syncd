/* SPDX-License-Identifier: MIT */
#include "pim_buf.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const char *pim_status_str(pim_status_t status)
{
	switch (status) {
	case PIM_OK: return "ok";
	case PIM_ERR_ARG: return "bad argument";
	case PIM_ERR_NOMEM: return "out of memory";
	case PIM_ERR_PARSE: return "does not parse";
	case PIM_ERR_UNSUPPORTED: return "unsupported form";
	}
	return "unknown";
}

void pim_buf_init(pim_buf_t *b)
{
	memset(b, 0, sizeof(*b));
}

void pim_buf_free(pim_buf_t *b)
{
	free(b->data);
	memset(b, 0, sizeof(*b));
}

void pim_buf_clear(pim_buf_t *b)
{
	b->len = 0;
	if (b->data)
		b->data[0] = '\0';
}

static bool reserve(pim_buf_t *b, size_t extra)
{
	if (b->oom)
		return false;
	if (extra > (size_t)-1 - b->len - 1) {
		b->oom = true;
		return false;
	}
	size_t need = b->len + extra + 1;
	if (need <= b->cap)
		return true;
	size_t cap = b->cap ? b->cap : 128;
	while (cap < need) {
		if (cap > (size_t)-1 / 2) {
			b->oom = true;
			return false;
		}
		cap *= 2;
	}
	char *p = realloc(b->data, cap);
	if (!p) {
		b->oom = true;
		return false;
	}
	b->data = p;
	b->cap = cap;
	return true;
}

void pim_buf_addn(pim_buf_t *b, const char *s, size_t n)
{
	if (!n || !reserve(b, n))
		return;
	memcpy(b->data + b->len, s, n);
	b->len += n;
	b->data[b->len] = '\0';
}

void pim_buf_add(pim_buf_t *b, const char *s)
{
	if (s)
		pim_buf_addn(b, s, strlen(s));
}

void pim_buf_addc(pim_buf_t *b, char c)
{
	pim_buf_addn(b, &c, 1);
}

void pim_buf_printf(pim_buf_t *b, const char *fmt, ...)
{
	char tmp[512];
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
	va_end(ap);
	if (n < 0)
		return;
	if ((size_t)n < sizeof(tmp)) {
		pim_buf_addn(b, tmp, (size_t)n);
		return;
	}
	if (!reserve(b, (size_t)n))
		return;
	va_start(ap, fmt);
	vsnprintf(b->data + b->len, (size_t)n + 1, fmt, ap);
	va_end(ap);
	b->len += (size_t)n;
}

char *pim_buf_steal(pim_buf_t *b, size_t *len)
{
	if (b->oom) {
		pim_buf_free(b);
		return NULL;
	}
	char *p = b->data;
	if (!p) {
		p = calloc(1, 1);
		if (!p)
			return NULL;
	}
	if (len)
		*len = b->len;
	memset(b, 0, sizeof(*b));
	return p;
}

void pim_buf_add_codepoint(pim_buf_t *b, uint32_t cp)
{
	if (cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff))
		cp = 0xfffd;
	char u[4];
	if (cp < 0x80) {
		u[0] = (char)cp;
		pim_buf_addn(b, u, 1);
	} else if (cp < 0x800) {
		u[0] = (char)(0xc0 | (cp >> 6));
		u[1] = (char)(0x80 | (cp & 0x3f));
		pim_buf_addn(b, u, 2);
	} else if (cp < 0x10000) {
		u[0] = (char)(0xe0 | (cp >> 12));
		u[1] = (char)(0x80 | ((cp >> 6) & 0x3f));
		u[2] = (char)(0x80 | (cp & 0x3f));
		pim_buf_addn(b, u, 3);
	} else {
		u[0] = (char)(0xf0 | (cp >> 18));
		u[1] = (char)(0x80 | ((cp >> 12) & 0x3f));
		u[2] = (char)(0x80 | ((cp >> 6) & 0x3f));
		u[3] = (char)(0x80 | (cp & 0x3f));
		pim_buf_addn(b, u, 4);
	}
}

unsigned pim_buf_add_utf16le(pim_buf_t *b, const uint8_t *p, size_t units)
{
	unsigned bad = 0;
	for (size_t i = 0; i < units; i++) {
		uint32_t u = (uint32_t)p[2 * i] | ((uint32_t)p[2 * i + 1] << 8);
		if (!u)
			break;
		if (u >= 0xd800 && u <= 0xdbff && i + 1 < units) {
			uint32_t lo = (uint32_t)p[2 * i + 2] | ((uint32_t)p[2 * i + 3] << 8);
			if (lo >= 0xdc00 && lo <= 0xdfff) {
				pim_buf_add_codepoint(b, 0x10000 + ((u - 0xd800) << 10) + (lo - 0xdc00));
				i++;
				continue;
			}
		}
		if (u >= 0xd800 && u <= 0xdfff) {
			bad++;
			u = 0xfffd;
		}
		pim_buf_add_codepoint(b, u);
	}
	return bad;
}

/* Windows-1252 0x80..0x9f; 0 marks the five undefined positions. */
static const uint16_t cp1252_high[32] = {
	0x20ac, 0,      0x201a, 0x0192, 0x201e, 0x2026, 0x2020, 0x2021, 0x02c6, 0x2030, 0x0160, 0x2039, 0x0152, 0,      0x017d, 0,
	0,      0x2018, 0x2019, 0x201c, 0x201d, 0x2022, 0x2013, 0x2014, 0x02dc, 0x2122, 0x0161, 0x203a, 0x0153, 0,      0x017e, 0x0178,
};

unsigned pim_buf_add_cp1252(pim_buf_t *b, const uint8_t *p, size_t len)
{
	unsigned bad = 0;
	for (size_t i = 0; i < len; i++) {
		uint32_t cp = p[i];
		if (cp >= 0x80 && cp <= 0x9f) {
			cp = cp1252_high[cp - 0x80];
			if (!cp) {
				bad++;
				cp = 0xfffd;
			}
		}
		pim_buf_add_codepoint(b, cp);
	}
	return bad;
}

static void add_escaped(pim_buf_t *b, const char *s, bool list)
{
	if (!s)
		return;
	for (; *s; s++) {
		unsigned char c = (unsigned char)*s;
		if (c == '\r') {
			pim_buf_add(b, "\\n");
			if (s[1] == '\n')
				s++;
		} else if (c == '\n') {
			pim_buf_add(b, "\\n");
		} else if (c == '\\' || c == ';') {
			pim_buf_addc(b, '\\');
			pim_buf_addc(b, (char)c);
		} else if (c == ',') {
			if (list) {
				pim_buf_addc(b, ',');
				while (s[1] == ' ')
					s++;
			} else {
				pim_buf_add(b, "\\,");
			}
		} else if (c == '\t' || c >= 0x20) {
			if (c != 0x7f)
				pim_buf_addc(b, (char)c);
		}
	}
}

void pim_buf_add_escaped(pim_buf_t *b, const char *utf8)
{
	add_escaped(b, utf8, false);
}

void pim_buf_add_escaped_list(pim_buf_t *b, const char *utf8)
{
	add_escaped(b, utf8, true);
}

void pim_buf_add_folded_line(pim_buf_t *out, const char *line)
{
	size_t len = strlen(line), pos = 0;
	size_t room = 75;
	while (len - pos > room) {
		size_t cut = pos + room;
		/* never split a UTF-8 sequence: back up to a lead byte */
		while (cut > pos + 1 && ((unsigned char)line[cut] & 0xc0) == 0x80)
			cut--;
		pim_buf_addn(out, line + pos, cut - pos);
		pim_buf_add(out, "\r\n ");
		pos = cut;
		room = 74; /* the continuation's leading space counts */
	}
	pim_buf_addn(out, line + pos, len - pos);
	pim_buf_add(out, "\r\n");
}

void pim_buf_add_text_property(pim_buf_t *out, const char *name, const char *utf8_value)
{
	pim_buf_t line;
	pim_buf_init(&line);
	pim_buf_add(&line, name);
	pim_buf_addc(&line, ':');
	pim_buf_add_escaped(&line, utf8_value);
	if (line.oom)
		out->oom = true;
	else
		pim_buf_add_folded_line(out, line.data ? line.data : "");
	pim_buf_free(&line);
}

/* ---- UTF-8 -> device encodings (used by the encoders) ---- */

/* Decodes one code point; invalid input yields U+FFFD and consumes one byte. */
static uint32_t utf8_next(const unsigned char **pp, bool *bad)
{
	const unsigned char *p = *pp;
	uint32_t c = *p;
	int n = 0;
	if (c < 0x80) {
		*pp = p + 1;
		return c;
	} else if ((c & 0xe0) == 0xc0) {
		c &= 0x1f;
		n = 1;
	} else if ((c & 0xf0) == 0xe0) {
		c &= 0x0f;
		n = 2;
	} else if ((c & 0xf8) == 0xf0) {
		c &= 0x07;
		n = 3;
	} else {
		*bad = true;
		*pp = p + 1;
		return 0xfffd;
	}
	for (int i = 1; i <= n; i++) {
		if ((p[i] & 0xc0) != 0x80) {
			*bad = true;
			*pp = p + 1;
			return 0xfffd;
		}
		c = (c << 6) | (p[i] & 0x3f);
	}
	static const uint32_t min[4] = { 0, 0x80, 0x800, 0x10000 };
	if (c < min[n] || c > 0x10ffff || (c >= 0xd800 && c <= 0xdfff)) {
		*bad = true;
		*pp = p + 1;
		return 0xfffd;
	}
	*pp = p + n + 1;
	return c;
}

unsigned pim_buf_add_utf8_as_utf16le(pim_buf_t *b, const char *utf8)
{
	unsigned bad_count = 0;
	const unsigned char *p = (const unsigned char *)utf8;
	while (*p) {
		bool bad = false;
		uint32_t c = utf8_next(&p, &bad);
		if (bad)
			bad_count++;
		if (c >= 0x10000) {
			c -= 0x10000;
			uint16_t hi = (uint16_t)(0xd800 + (c >> 10)), lo = (uint16_t)(0xdc00 + (c & 0x3ff));
			char u[4] = { (char)(hi & 0xff), (char)(hi >> 8), (char)(lo & 0xff), (char)(lo >> 8) };
			pim_buf_addn(b, u, 4);
		} else {
			char u[2] = { (char)(c & 0xff), (char)(c >> 8) };
			pim_buf_addn(b, u, 2);
		}
	}
	return bad_count;
}

unsigned pim_buf_add_utf8_as_cp1252(pim_buf_t *b, const char *utf8)
{
	unsigned lost = 0;
	const unsigned char *p = (const unsigned char *)utf8;
	while (*p) {
		bool bad = false;
		uint32_t c = utf8_next(&p, &bad);
		int out = -1;
		if (c < 0x80 || (c >= 0xa0 && c <= 0xff)) {
			out = (int)c;
		} else {
			for (int i = 0; i < 32; i++)
				if (cp1252_high[i] && cp1252_high[i] == c)
					out = 0x80 + i;
		}
		if (out < 0 || bad) {
			lost++;
			out = '?';
		}
		pim_buf_addc(b, (char)out);
	}
	return lost;
}
