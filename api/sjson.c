/* SPDX-License-Identifier: MIT */
/* sjson.c -- see sjson.h. */
#include "sjson.h"

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---------------- reader ---------------- */

typedef struct {
	const char *p, *end;
	unsigned nodes;
	const char *error;
} parser_t;

static void skip_ws(parser_t *ps)
{
	while (ps->p < ps->end && (*ps->p == ' ' || *ps->p == '\t' || *ps->p == '\n' || *ps->p == '\r'))
		ps->p++;
}

static sjson_value_t *node_new(parser_t *ps, sjson_type_t type)
{
	if (++ps->nodes > SJSON_MAX_NODES) {
		ps->error = "too many values";
		return NULL;
	}
	sjson_value_t *v = calloc(1, sizeof(*v));
	if (!v) {
		ps->error = "out of memory";
		return NULL;
	}
	v->type = type;
	return v;
}

void sjson_free(sjson_value_t *value)
{
	/* iterative on siblings, recursive on depth (bounded by SJSON_MAX_DEPTH) */
	while (value) {
		sjson_value_t *next = value->next;
		sjson_free(value->first_child);
		free(value->string);
		free(value->key);
		free(value);
		value = next;
	}
}

static int hex4(const char *p)
{
	int v = 0;
	for (int i = 0; i < 4; i++) {
		char c = p[i];
		v <<= 4;
		if (c >= '0' && c <= '9')
			v |= c - '0';
		else if (c >= 'a' && c <= 'f')
			v |= c - 'a' + 10;
		else if (c >= 'A' && c <= 'F')
			v |= c - 'A' + 10;
		else
			return -1;
	}
	return v;
}

static size_t utf8_put(char *out, uint32_t cp)
{
	if (cp < 0x80) {
		out[0] = (char)cp;
		return 1;
	}
	if (cp < 0x800) {
		out[0] = (char)(0xC0 | (cp >> 6));
		out[1] = (char)(0x80 | (cp & 0x3F));
		return 2;
	}
	if (cp < 0x10000) {
		out[0] = (char)(0xE0 | (cp >> 12));
		out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
		out[2] = (char)(0x80 | (cp & 0x3F));
		return 3;
	}
	out[0] = (char)(0xF0 | (cp >> 18));
	out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
	out[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
	out[3] = (char)(0x80 | (cp & 0x3F));
	return 4;
}

/* ps->p is at the opening quote. Returns a malloc'd string. */
static char *parse_string(parser_t *ps, size_t *out_len)
{
	const char *p = ps->p + 1;
	/* the decoded form is never longer than the encoded one */
	char *out = malloc((size_t)(ps->end - p) + 1);
	if (!out) {
		ps->error = "out of memory";
		return NULL;
	}
	size_t n = 0;
	while (p < ps->end) {
		unsigned char c = (unsigned char)*p;
		if (c == '"') {
			out[n] = '\0';
			ps->p = p + 1;
			if (out_len)
				*out_len = n;
			return out;
		}
		if (c < 0x20) {
			ps->error = "control character in a string";
			break;
		}
		if (c != '\\') {
			out[n++] = (char)c;
			p++;
			continue;
		}
		if (++p >= ps->end)
			break;
		char e = *p++;
		switch (e) {
		case '"': out[n++] = '"'; break;
		case '\\': out[n++] = '\\'; break;
		case '/': out[n++] = '/'; break;
		case 'b': out[n++] = '\b'; break;
		case 'f': out[n++] = '\f'; break;
		case 'n': out[n++] = '\n'; break;
		case 'r': out[n++] = '\r'; break;
		case 't': out[n++] = '\t'; break;
		case 'u': {
			if (ps->end - p < 4 || hex4(p) < 0) {
				ps->error = "bad \\u escape";
				goto fail;
			}
			uint32_t cp = (uint32_t)hex4(p);
			p += 4;
			if (cp >= 0xD800 && cp <= 0xDBFF) {
				if (ps->end - p < 6 || p[0] != '\\' || p[1] != 'u' || hex4(p + 2) < 0) {
					ps->error = "unpaired surrogate";
					goto fail;
				}
				uint32_t lo = (uint32_t)hex4(p + 2);
				if (lo < 0xDC00 || lo > 0xDFFF) {
					ps->error = "unpaired surrogate";
					goto fail;
				}
				cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
				p += 6;
			} else if (cp >= 0xDC00 && cp <= 0xDFFF) {
				ps->error = "unpaired surrogate";
				goto fail;
			}
			if (cp == 0) {
				ps->error = "\\u0000 is not accepted";
				goto fail;
			}
			n += utf8_put(out + n, cp);
			break;
		}
		default:
			ps->error = "bad escape";
			goto fail;
		}
	}
	if (!ps->error)
		ps->error = "unterminated string";
fail:
	free(out);
	return NULL;
}

static sjson_value_t *parse_value(parser_t *ps, unsigned depth);

static sjson_value_t *parse_number(parser_t *ps)
{
	const char *start = ps->p, *p = ps->p;
	bool integral = true;
	if (p < ps->end && *p == '-')
		p++;
	if (p >= ps->end || *p < '0' || *p > '9') {
		ps->error = "bad number";
		return NULL;
	}
	if (*p == '0')
		p++;
	else
		while (p < ps->end && *p >= '0' && *p <= '9')
			p++;
	if (p < ps->end && *p == '.') {
		integral = false;
		p++;
		if (p >= ps->end || *p < '0' || *p > '9') {
			ps->error = "bad number";
			return NULL;
		}
		while (p < ps->end && *p >= '0' && *p <= '9')
			p++;
	}
	if (p < ps->end && (*p == 'e' || *p == 'E')) {
		integral = false;
		p++;
		if (p < ps->end && (*p == '+' || *p == '-'))
			p++;
		if (p >= ps->end || *p < '0' || *p > '9') {
			ps->error = "bad number";
			return NULL;
		}
		while (p < ps->end && *p >= '0' && *p <= '9')
			p++;
	}
	char buf[64];
	size_t len = (size_t)(p - start);
	if (len >= sizeof(buf)) {
		ps->error = "number too long";
		return NULL;
	}
	memcpy(buf, start, len);
	buf[len] = '\0';
	sjson_value_t *v = node_new(ps, SJSON_NUMBER);
	if (!v)
		return NULL;
	v->number = strtod(buf, NULL);
	if (integral) {
		errno = 0;
		long long ll = strtoll(buf, NULL, 10);
		if (errno == 0) {
			v->is_integer = true;
			v->integer = ll;
		}
	}
	ps->p = p;
	return v;
}

static bool literal(parser_t *ps, const char *word)
{
	size_t len = strlen(word);
	if ((size_t)(ps->end - ps->p) < len || memcmp(ps->p, word, len) != 0)
		return false;
	ps->p += len;
	return true;
}

static sjson_value_t *parse_container(parser_t *ps, unsigned depth, bool object)
{
	if (depth >= SJSON_MAX_DEPTH) {
		ps->error = "nested too deeply";
		return NULL;
	}
	sjson_value_t *v = node_new(ps, object ? SJSON_OBJECT : SJSON_ARRAY);
	if (!v)
		return NULL;
	char close = object ? '}' : ']';
	sjson_value_t **tail = &v->first_child;
	ps->p++;
	skip_ws(ps);
	if (ps->p < ps->end && *ps->p == close) {
		ps->p++;
		return v;
	}
	for (;;) {
		char *key = NULL;
		skip_ws(ps);
		if (object) {
			if (ps->p >= ps->end || *ps->p != '"') {
				ps->error = "expected a member name";
				break;
			}
			key = parse_string(ps, NULL);
			if (!key)
				break;
			skip_ws(ps);
			if (ps->p >= ps->end || *ps->p != ':') {
				free(key);
				ps->error = "expected ':'";
				break;
			}
			ps->p++;
		}
		sjson_value_t *child = parse_value(ps, depth + 1);
		if (!child) {
			free(key);
			break;
		}
		child->key = key;
		*tail = child;
		tail = &child->next;
		skip_ws(ps);
		if (ps->p < ps->end && *ps->p == ',') {
			ps->p++;
			continue;
		}
		if (ps->p < ps->end && *ps->p == close) {
			ps->p++;
			return v;
		}
		ps->error = object ? "expected ',' or '}'" : "expected ',' or ']'";
		break;
	}
	sjson_free(v);
	return NULL;
}

static sjson_value_t *parse_value(parser_t *ps, unsigned depth)
{
	skip_ws(ps);
	if (ps->p >= ps->end) {
		ps->error = "unexpected end";
		return NULL;
	}
	char c = *ps->p;
	if (c == '{')
		return parse_container(ps, depth, true);
	if (c == '[')
		return parse_container(ps, depth, false);
	if (c == '"') {
		size_t len = 0;
		char *s = parse_string(ps, &len);
		if (!s)
			return NULL;
		sjson_value_t *v = node_new(ps, SJSON_STRING);
		if (!v) {
			free(s);
			return NULL;
		}
		v->string = s;
		v->string_len = len;
		return v;
	}
	if (c == '-' || (c >= '0' && c <= '9'))
		return parse_number(ps);
	sjson_value_t *v = NULL;
	if (literal(ps, "true")) {
		v = node_new(ps, SJSON_BOOL);
		if (v)
			v->boolean = true;
	} else if (literal(ps, "false")) {
		v = node_new(ps, SJSON_BOOL);
	} else if (literal(ps, "null")) {
		v = node_new(ps, SJSON_NULL);
	} else {
		ps->error = "unexpected character";
	}
	return v;
}

sjson_value_t *sjson_parse(const char *text, size_t length, char *err, size_t err_size)
{
	parser_t ps = {.p = text, .end = text + length};
	sjson_value_t *v = text ? parse_value(&ps, 0) : NULL;
	if (v) {
		skip_ws(&ps);
		if (ps.p != ps.end) {
			ps.error = "text after the value";
			sjson_free(v);
			v = NULL;
		}
	}
	if (!v && err && err_size)
		snprintf(err, err_size, "%s at byte %zu", ps.error ? ps.error : "invalid JSON", text ? (size_t)(ps.p - text) : 0);
	return v;
}

const sjson_value_t *sjson_get(const sjson_value_t *object, const char *key)
{
	if (!object || object->type != SJSON_OBJECT)
		return NULL;
	for (const sjson_value_t *c = object->first_child; c; c = c->next)
		if (c->key && strcmp(c->key, key) == 0)
			return c;
	return NULL;
}

const char *sjson_get_string(const sjson_value_t *object, const char *key, const char *fallback)
{
	const sjson_value_t *v = sjson_get(object, key);
	return (v && v->type == SJSON_STRING) ? v->string : fallback;
}

bool sjson_get_int(const sjson_value_t *object, const char *key, int64_t *out)
{
	const sjson_value_t *v = sjson_get(object, key);
	if (!v || v->type != SJSON_NUMBER || !v->is_integer)
		return false;
	*out = v->integer;
	return true;
}

bool sjson_get_bool(const sjson_value_t *object, const char *key, bool fallback)
{
	const sjson_value_t *v = sjson_get(object, key);
	return (v && v->type == SJSON_BOOL) ? v->boolean : fallback;
}

size_t sjson_array_length(const sjson_value_t *array)
{
	size_t n = 0;
	if (array && (array->type == SJSON_ARRAY || array->type == SJSON_OBJECT))
		for (const sjson_value_t *c = array->first_child; c; c = c->next)
			n++;
	return n;
}

/* ---------------- writer ---------------- */

void sjson_out_init(sjson_out_t *o)
{
	memset(o, 0, sizeof(*o));
}

void sjson_out_free(sjson_out_t *o)
{
	free(o->buf);
	memset(o, 0, sizeof(*o));
}

static void out_bytes(sjson_out_t *o, const char *data, size_t n)
{
	if (o->failed)
		return;
	if (o->len + n + 1 > o->cap) {
		size_t cap = o->cap ? o->cap : 256;
		while (cap < o->len + n + 1)
			cap *= 2;
		char *grown = realloc(o->buf, cap);
		if (!grown) {
			o->failed = true;
			return;
		}
		o->buf = grown;
		o->cap = cap;
	}
	memcpy(o->buf + o->len, data, n);
	o->len += n;
	o->buf[o->len] = '\0';
}

static void out_text(sjson_out_t *o, const char *text)
{
	out_bytes(o, text, strlen(text));
}

const char *sjson_out_text(sjson_out_t *o)
{
	if (o->failed || o->depth != 0 || !o->buf)
		return NULL;
	return o->buf;
}

/* Called before every value: writes the separating comma when one is due. */
static void before_value(sjson_out_t *o)
{
	if (o->after_key) {
		o->after_key = false;
		return;
	}
	if (o->need_comma[o->depth])
		out_text(o, ",");
	o->need_comma[o->depth] = true;
}

static void open_container(sjson_out_t *o, const char *bracket)
{
	before_value(o);
	if (o->depth >= SJSON_MAX_DEPTH) {
		o->failed = true;
		return;
	}
	out_text(o, bracket);
	o->depth++;
	o->need_comma[o->depth] = false;
}

static void close_container(sjson_out_t *o, const char *bracket)
{
	if (o->depth == 0) {
		o->failed = true;
		return;
	}
	o->depth--;
	out_text(o, bracket);
}

void sjson_object_begin(sjson_out_t *o) { open_container(o, "{"); }
void sjson_object_end(sjson_out_t *o) { close_container(o, "}"); }
void sjson_array_begin(sjson_out_t *o) { open_container(o, "["); }
void sjson_array_end(sjson_out_t *o) { close_container(o, "]"); }

/* Length of the valid UTF-8 sequence at p (1-4), or 0 if it is not valid. */
static size_t utf8_valid(const unsigned char *p, size_t left)
{
	unsigned char c = p[0];
	if (c < 0x80)
		return 1;
	size_t need;
	uint32_t cp, min;
	if ((c & 0xE0) == 0xC0) {
		need = 2;
		cp = c & 0x1F;
		min = 0x80;
	} else if ((c & 0xF0) == 0xE0) {
		need = 3;
		cp = c & 0x0F;
		min = 0x800;
	} else if ((c & 0xF8) == 0xF0) {
		need = 4;
		cp = c & 0x07;
		min = 0x10000;
	} else {
		return 0;
	}
	if (left < need)
		return 0;
	for (size_t i = 1; i < need; i++) {
		if ((p[i] & 0xC0) != 0x80)
			return 0;
		cp = (cp << 6) | (p[i] & 0x3F);
	}
	if (cp < min || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF))
		return 0;
	return need;
}

static void out_quoted(sjson_out_t *o, const char *text, size_t length)
{
	const unsigned char *p = (const unsigned char *)text;
	out_text(o, "\"");
	size_t i = 0, run = 0;
	while (i < length) {
		unsigned char c = p[i];
		const char *esc = NULL;
		char ubuf[8];
		size_t adv = 1;
		if (c == '"')
			esc = "\\\"";
		else if (c == '\\')
			esc = "\\\\";
		else if (c == '\n')
			esc = "\\n";
		else if (c == '\r')
			esc = "\\r";
		else if (c == '\t')
			esc = "\\t";
		else if (c < 0x20 || c == 0x7F) {
			snprintf(ubuf, sizeof(ubuf), "\\u%04x", c);
			esc = ubuf;
		} else if (c >= 0x80) {
			adv = utf8_valid(p + i, length - i);
			if (adv == 0) {
				esc = "\xEF\xBF\xBD"; /* U+FFFD */
				adv = 1;
			}
		}
		if (esc) {
			out_bytes(o, (const char *)p + run, i - run);
			out_text(o, esc);
			run = i + adv;
		}
		i += adv;
	}
	out_bytes(o, (const char *)p + run, length - run);
	out_text(o, "\"");
}

void sjson_key(sjson_out_t *o, const char *key)
{
	before_value(o);
	out_quoted(o, key, strlen(key));
	out_text(o, ":");
	o->after_key = true;
}

void sjson_string_n(sjson_out_t *o, const char *text, size_t length)
{
	before_value(o);
	out_quoted(o, text, length);
}

void sjson_string(sjson_out_t *o, const char *text)
{
	if (!text) {
		sjson_null(o);
		return;
	}
	sjson_string_n(o, text, strlen(text));
}

void sjson_int(sjson_out_t *o, int64_t v)
{
	char buf[32];
	snprintf(buf, sizeof(buf), "%" PRId64, v);
	before_value(o);
	out_text(o, buf);
}

void sjson_uint(sjson_out_t *o, uint64_t v)
{
	char buf[32];
	snprintf(buf, sizeof(buf), "%" PRIu64, v);
	before_value(o);
	out_text(o, buf);
}

void sjson_bool(sjson_out_t *o, bool v)
{
	before_value(o);
	out_text(o, v ? "true" : "false");
}

void sjson_null(sjson_out_t *o)
{
	before_value(o);
	out_text(o, "null");
}

void sjson_raw(sjson_out_t *o, const char *sjson_text)
{
	before_value(o);
	out_text(o, sjson_text && *sjson_text ? sjson_text : "null");
}

void sjson_hex32(sjson_out_t *o, uint32_t v)
{
	char buf[16];
	snprintf(buf, sizeof(buf), "0x%08x", v);
	sjson_string(o, buf);
}

void sjson_kv_string(sjson_out_t *o, const char *key, const char *text)
{
	sjson_key(o, key);
	sjson_string(o, text);
}

void sjson_kv_int(sjson_out_t *o, const char *key, int64_t v)
{
	sjson_key(o, key);
	sjson_int(o, v);
}

void sjson_kv_uint(sjson_out_t *o, const char *key, uint64_t v)
{
	sjson_key(o, key);
	sjson_uint(o, v);
}

void sjson_kv_bool(sjson_out_t *o, const char *key, bool v)
{
	sjson_key(o, key);
	sjson_bool(o, v);
}

/* ---------------- base64 ---------------- */

static const char g_b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

char *sjson_base64_encode(const uint8_t *data, size_t length)
{
	size_t out_len = ((length + 2) / 3) * 4;
	char *out = malloc(out_len + 1);
	if (!out)
		return NULL;
	size_t o = 0;
	for (size_t i = 0; i < length; i += 3) {
		uint32_t v = (uint32_t)data[i] << 16;
		if (i + 1 < length)
			v |= (uint32_t)data[i + 1] << 8;
		if (i + 2 < length)
			v |= data[i + 2];
		out[o++] = g_b64[(v >> 18) & 63];
		out[o++] = g_b64[(v >> 12) & 63];
		out[o++] = (i + 1 < length) ? g_b64[(v >> 6) & 63] : '=';
		out[o++] = (i + 2 < length) ? g_b64[v & 63] : '=';
	}
	out[o] = '\0';
	return out;
}

static int b64_value(char c)
{
	if (c >= 'A' && c <= 'Z')
		return c - 'A';
	if (c >= 'a' && c <= 'z')
		return c - 'a' + 26;
	if (c >= '0' && c <= '9')
		return c - '0' + 52;
	if (c == '+')
		return 62;
	if (c == '/')
		return 63;
	return -1;
}

uint8_t *sjson_base64_decode(const char *text, size_t *length)
{
	size_t len = text ? strlen(text) : 0;
	if (len % 4 != 0)
		return NULL;
	uint8_t *out = malloc(len / 4 * 3 + 1);
	if (!out)
		return NULL;
	size_t o = 0;
	for (size_t i = 0; i < len; i += 4) {
		int v[4];
		int pad = 0;
		for (int k = 0; k < 4; k++) {
			char c = text[i + k];
			if (c == '=' && i + 4 == len && k >= 2) {
				v[k] = 0;
				pad++;
			} else {
				v[k] = pad ? -1 : b64_value(c); /* nothing may follow padding */
				if (v[k] < 0) {
					free(out);
					return NULL;
				}
			}
		}
		uint32_t w = ((uint32_t)v[0] << 18) | ((uint32_t)v[1] << 12) | ((uint32_t)v[2] << 6) | (uint32_t)v[3];
		out[o++] = (uint8_t)(w >> 16);
		if (pad < 2)
			out[o++] = (uint8_t)(w >> 8);
		if (pad < 1)
			out[o++] = (uint8_t)w;
	}
	*length = o;
	return out;
}
