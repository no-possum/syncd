/* SPDX-License-Identifier: MIT */
/*
 * pim_text.h — a small reader for vCard 3.0 / iCalendar 2.0 text, used by the
 * encoders (text -> device record). It only splits the text into content
 * lines and components; what a property means is the encoders' business.
 *
 * Accepts CRLF or LF line ends, folded lines (a line starting with a space or
 * tab continues the previous one), property groups ("item1.EMAIL"), and both
 * "TYPE=WORK,VOICE" and the vCard 2.1 bare form ";WORK;VOICE".
 * Never reads outside the buffer; limits are fixed (see below).
 */
#ifndef SYNCD_PIM_TEXT_H
#define SYNCD_PIM_TEXT_H

#include "pim_buf.h"

#define PIM_TEXT_MAX_LINES 4096
#define PIM_TEXT_MAX_DEPTH 8

typedef struct {
	char *name;    /* owned; upper case, group prefix removed, e.g. "TEL", "BEGIN" */
	char *params;  /* owned; upper case, starts with ';' or is "", e.g. ";TYPE=WORK,VOICE" */
	char *params_raw; /* owned; the same parameters as written (TZID names are case sensitive) */
	char *value;   /* owned; as written (still escaped), unfolded */
	int depth;     /* 0 = outside any component; BEGIN/END carry the depth of their content's parent + 1 */
	bool used;     /* set by an encoder that consumed this line */
} pim_line_t;

typedef struct {
	pim_line_t *lines; /* owned */
	size_t count;
} pim_text_t;

/* PIM_ERR_PARSE: unbalanced BEGIN/END, a line without ':', or too many lines. */
pim_status_t pim_text_parse(const char *text, size_t len, pim_text_t *out, char *error, size_t error_size);
void pim_text_free(pim_text_t *t);

/* The `nth` (0-based) component called `name` at any depth, searched in
 * [from, to). On success `first` and `last` receive the indexes of its BEGIN
 * and END lines; its direct content lines have the BEGIN line's depth. */
bool pim_text_component(const pim_text_t *t, size_t from, size_t to, const char *name, size_t nth, size_t *first,
	size_t *last);

/* The `nth` direct content line called `name` of the component [first,last]. */
pim_line_t *pim_text_line(const pim_text_t *t, size_t first, size_t last, const char *name, size_t nth);

/* True when a parameter value (or bare 2.1 token) equals `token`, case-insensitively.
 * `key` NULL matches any parameter. */
bool pim_param_has(const char *params, const char *key, const char *token);
/* The value of parameter `key` (malloc'd, upper case as stored), or NULL. */
char *pim_param_value(const char *params, const char *key);

/* TEXT value -> UTF-8 with escapes resolved (\n \N -> LF; \, \; \\). malloc'd. */
char *pim_text_unescape(const char *value);
/* Splits on unescaped `sep`, unescaping each part. Returns a malloc'd array of
 * malloc'd strings (free with pim_text_free_parts), *count parts. */
char **pim_text_split(const char *value, char sep, size_t *count);
void pim_text_free_parts(char **parts, size_t count);

#endif /* SYNCD_PIM_TEXT_H */
