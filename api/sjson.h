/* SPDX-License-Identifier: MIT */
/*
 * sjson.h -- a small JSON reader and writer for the public API
 * (docs/design/SYNCD_API_AND_STORE_DESIGN.md section 6). No dependencies beyond libc,
 * so the client library can use it too. Every symbol is prefixed sjson_ so that
 * a program linking libsyncd-client together with jansson or json-c does not
 * get duplicate symbols.
 *
 * Reader: builds a tree. Input is treated as hostile: depth and node count are
 * bounded, strings must be valid JSON strings, \u0000 is rejected (values are
 * handed out as C strings), and nothing is evaluated.
 * Writer: appends to a growing buffer and always produces valid JSON; bytes
 * that are not valid UTF-8 in a string are written as U+FFFD.
 */
#ifndef SYNCD_JSON_H
#define SYNCD_JSON_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SJSON_MAX_DEPTH 32
#define SJSON_MAX_NODES 100000

typedef enum { SJSON_NULL = 0, SJSON_BOOL, SJSON_NUMBER, SJSON_STRING, SJSON_ARRAY, SJSON_OBJECT } sjson_type_t;

typedef struct sjson_value {
	sjson_type_t type;
	bool boolean;
	double number;
	bool is_integer;  /* the number had no fraction or exponent and fits int64_t */
	int64_t integer;
	char *string;     /* SJSON_STRING: NUL-terminated UTF-8 */
	size_t string_len;
	char *key;        /* member name when the parent is an object */
	struct sjson_value *first_child; /* arrays and objects, in document order */
	struct sjson_value *next;
} sjson_value_t;

/* Parses exactly one JSON value (surrounding whitespace allowed). NULL on any
 * error, with a short reason in err (may be NULL). */
sjson_value_t *sjson_parse(const char *text, size_t length, char *err, size_t err_size);
void sjson_free(sjson_value_t *value);

/* Object member by name; NULL if `object` is not an object or has no such member. */
const sjson_value_t *sjson_get(const sjson_value_t *object, const char *key);
/* Typed lookups. They return false (or the fallback) when the member is missing or of another type. */
const char *sjson_get_string(const sjson_value_t *object, const char *key, const char *fallback);
bool sjson_get_int(const sjson_value_t *object, const char *key, int64_t *out);
bool sjson_get_bool(const sjson_value_t *object, const char *key, bool fallback);
size_t sjson_array_length(const sjson_value_t *array);

typedef struct sjson_out {
	char *buf;
	size_t len, cap;
	bool failed;              /* out of memory or nesting too deep; the output must be discarded */
	unsigned depth;
	bool need_comma[SJSON_MAX_DEPTH + 1];
	bool after_key;
} sjson_out_t;

void sjson_out_init(sjson_out_t *o);
void sjson_out_free(sjson_out_t *o);
/* The finished text (NUL-terminated), or NULL if the writer failed. Owned by the writer. */
const char *sjson_out_text(sjson_out_t *o);

void sjson_object_begin(sjson_out_t *o);
void sjson_object_end(sjson_out_t *o);
void sjson_array_begin(sjson_out_t *o);
void sjson_array_end(sjson_out_t *o);
void sjson_key(sjson_out_t *o, const char *key);
void sjson_string(sjson_out_t *o, const char *text);            /* NULL writes null */
void sjson_string_n(sjson_out_t *o, const char *text, size_t length);
void sjson_int(sjson_out_t *o, int64_t v);
void sjson_uint(sjson_out_t *o, uint64_t v);
void sjson_bool(sjson_out_t *o, bool v);
void sjson_null(sjson_out_t *o);
void sjson_raw(sjson_out_t *o, const char *sjson_text);          /* already-valid JSON, inserted as a value */
void sjson_hex32(sjson_out_t *o, uint32_t v);                   /* "0x0000002a" */

/* key + value in one call */
void sjson_kv_string(sjson_out_t *o, const char *key, const char *text);
void sjson_kv_int(sjson_out_t *o, const char *key, int64_t v);
void sjson_kv_uint(sjson_out_t *o, const char *key, uint64_t v);
void sjson_kv_bool(sjson_out_t *o, const char *key, bool v);

/* Base64 (RFC 4648, with padding). Encode returns a malloc'd NUL-terminated
 * string. Decode returns a malloc'd buffer, or NULL if the text is not valid
 * base64. */
char *sjson_base64_encode(const uint8_t *data, size_t length);
uint8_t *sjson_base64_decode(const char *text, size_t *length);

#endif /* SYNCD_JSON_H */
