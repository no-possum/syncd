/* SPDX-License-Identifier: MIT */
/* pim_text.c — see pim_text.h. */
#include "pim_text.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void set_error(char *error, size_t n, const char *msg, size_t line)
{
	if (error && n)
		snprintf(error, n, "%s (content line %zu)", msg, line);
}

static char *dup_upper(const char *s, size_t n)
{
	char *r = malloc(n + 1);
	if (!r)
		return NULL;
	for (size_t i = 0; i < n; i++)
		r[i] = (char)toupper((unsigned char)s[i]);
	r[n] = '\0';
	return r;
}

void pim_text_free(pim_text_t *t)
{
	if (!t)
		return;
	for (size_t i = 0; i < t->count; i++) {
		free(t->lines[i].name);
		free(t->lines[i].params);
		free(t->lines[i].params_raw);
		free(t->lines[i].value);
	}
	free(t->lines);
	t->lines = NULL;
	t->count = 0;
}

/* Splits one unfolded line "NAME;PARAMS:VALUE". A ':' inside a quoted
 * parameter value does not end the name part. */
static pim_status_t add_line(pim_text_t *t, size_t *cap, const char *s, size_t n, int *depth, char *error,
	size_t error_size)
{
	size_t colon = n, semi = n;
	bool quoted = false;
	for (size_t i = 0; i < n; i++) {
		if (s[i] == '"')
			quoted = !quoted;
		else if (!quoted && s[i] == ';' && semi == n)
			semi = i;
		else if (!quoted && s[i] == ':') {
			colon = i;
			break;
		}
	}
	if (colon == n || colon == 0) {
		set_error(error, error_size, "a line has no ':' or no property name", t->count + 1);
		return PIM_ERR_PARSE;
	}
	if (semi > colon)
		semi = colon;
	if (t->count == PIM_TEXT_MAX_LINES) {
		set_error(error, error_size, "too many lines", t->count + 1);
		return PIM_ERR_PARSE;
	}
	if (t->count == *cap) {
		size_t ncap = *cap ? *cap * 2 : 32;
		pim_line_t *nl = realloc(t->lines, ncap * sizeof(*nl));
		if (!nl)
			return PIM_ERR_NOMEM;
		t->lines = nl;
		*cap = ncap;
	}
	/* drop a group prefix: "item1.EMAIL" */
	size_t name_start = 0;
	for (size_t i = 0; i < semi; i++)
		if (s[i] == '.')
			name_start = i + 1;
	pim_line_t *l = &t->lines[t->count];
	memset(l, 0, sizeof(*l));
	l->name = dup_upper(s + name_start, semi - name_start);
	l->params = dup_upper(s + semi, colon - semi);
	l->params_raw = strndup(s + semi, colon - semi);
	l->value = malloc(n - colon);
	if (!l->name || !l->params || !l->params_raw || !l->value) {
		free(l->name);
		free(l->params);
		free(l->params_raw);
		free(l->value);
		return PIM_ERR_NOMEM;
	}
	memcpy(l->value, s + colon + 1, n - colon - 1);
	l->value[n - colon - 1] = '\0';
	t->count++;

	if (strcmp(l->name, "BEGIN") == 0) {
		if (*depth == PIM_TEXT_MAX_DEPTH) {
			set_error(error, error_size, "components nested too deeply", t->count);
			return PIM_ERR_PARSE;
		}
		(*depth)++;
		l->depth = *depth;
	} else if (strcmp(l->name, "END") == 0) {
		if (*depth == 0) {
			set_error(error, error_size, "END without BEGIN", t->count);
			return PIM_ERR_PARSE;
		}
		l->depth = *depth;
		(*depth)--;
	} else {
		l->depth = *depth;
	}
	return PIM_OK;
}

pim_status_t pim_text_parse(const char *text, size_t len, pim_text_t *out, char *error, size_t error_size)
{
	if (!out)
		return PIM_ERR_ARG;
	out->lines = NULL;
	out->count = 0;
	if (error && error_size)
		error[0] = '\0';
	if (!text && len)
		return PIM_ERR_ARG;

	pim_buf_t cur;
	pim_buf_init(&cur);
	size_t cap = 0;
	int depth = 0;
	pim_status_t st = PIM_OK;
	size_t i = 0;
	bool have = false;
	while (st == PIM_OK && i < len) {
		/* one physical line: [i, end), newline at eol */
		size_t eol = i;
		while (eol < len && text[eol] != '\n')
			eol++;
		size_t end = eol;
		if (end > i && text[end - 1] == '\r')
			end--;
		if (have && end > i && (text[i] == ' ' || text[i] == '\t')) {
			pim_buf_addn(&cur, text + i + 1, end - i - 1); /* folded continuation */
		} else {
			if (have)
				st = add_line(out, &cap, cur.data, cur.len, &depth, error, error_size);
			pim_buf_clear(&cur);
			have = end > i;
			if (have)
				pim_buf_addn(&cur, text + i, end - i);
		}
		if (cur.oom)
			st = PIM_ERR_NOMEM;
		i = eol < len ? eol + 1 : len;
	}
	if (st == PIM_OK && have)
		st = add_line(out, &cap, cur.data, cur.len, &depth, error, error_size);
	pim_buf_free(&cur);
	if (st == PIM_OK && depth != 0) {
		set_error(error, error_size, "BEGIN without END", out->count);
		st = PIM_ERR_PARSE;
	}
	if (st != PIM_OK)
		pim_text_free(out);
	return st;
}

bool pim_text_component(const pim_text_t *t, size_t from, size_t to, const char *name, size_t nth, size_t *first,
	size_t *last)
{
	if (to > t->count)
		to = t->count;
	for (size_t i = from; i < to; i++) {
		const pim_line_t *l = &t->lines[i];
		if (strcmp(l->name, "BEGIN") != 0 || strcasecmp(l->value, name) != 0)
			continue;
		if (nth) {
			nth--;
			continue;
		}
		for (size_t j = i + 1; j < t->count; j++)
			if (strcmp(t->lines[j].name, "END") == 0 && t->lines[j].depth == l->depth) {
				*first = i;
				*last = j;
				return true;
			}
		return false;
	}
	return false;
}

pim_line_t *pim_text_line(const pim_text_t *t, size_t first, size_t last, const char *name, size_t nth)
{
	if (first >= t->count || last >= t->count)
		return NULL;
	int depth = t->lines[first].depth;
	for (size_t i = first + 1; i < last; i++) {
		pim_line_t *l = &t->lines[i];
		if (l->depth != depth || strcmp(l->name, name) != 0)
			continue;
		if (nth) {
			nth--;
			continue;
		}
		return l;
	}
	return NULL;
}

/* Walks ";KEY=V1,V2;BARE;KEY2=..." calling back for each (key, value) pair. */
bool pim_param_has(const char *params, const char *key, const char *token)
{
	size_t tlen = strlen(token);
	const char *p = params;
	while (p && *p == ';') {
		p++;
		const char *end = p;
		bool quoted = false;
		while (*end && (quoted || *end != ';')) {
			if (*end == '"')
				quoted = !quoted;
			end++;
		}
		const char *eq = memchr(p, '=', (size_t)(end - p));
		const char *vals = eq ? eq + 1 : p;
		bool key_ok = !key || (eq && (size_t)(eq - p) == strlen(key) && strncasecmp(p, key, strlen(key)) == 0) ||
			(!eq && strcasecmp(key, "TYPE") == 0);
		if (key_ok) {
			const char *v = vals;
			while (v < end) {
				const char *ve = v;
				while (ve < end && *ve != ',')
					ve++;
				const char *a = v, *b = ve;
				if (b - a >= 2 && *a == '"' && b[-1] == '"') {
					a++;
					b--;
				}
				if ((size_t)(b - a) == tlen && strncasecmp(a, token, tlen) == 0)
					return true;
				v = ve < end ? ve + 1 : end;
			}
		}
		p = end;
	}
	return false;
}

char *pim_param_value(const char *params, const char *key)
{
	size_t klen = strlen(key);
	const char *p = params;
	while (p && *p == ';') {
		p++;
		const char *end = p;
		bool quoted = false;
		while (*end && (quoted || *end != ';')) {
			if (*end == '"')
				quoted = !quoted;
			end++;
		}
		if ((size_t)(end - p) > klen && p[klen] == '=' && strncasecmp(p, key, klen) == 0) {
			const char *a = p + klen + 1, *b = end;
			if (b - a >= 2 && *a == '"' && b[-1] == '"') {
				a++;
				b--;
			}
			char *r = malloc((size_t)(b - a) + 1);
			if (r) {
				memcpy(r, a, (size_t)(b - a));
				r[b - a] = '\0';
			}
			return r;
		}
		p = end;
	}
	return NULL;
}

static char *unescape_n(const char *v, size_t n)
{
	char *r = malloc(n + 1);
	if (!r)
		return NULL;
	size_t o = 0;
	for (size_t i = 0; i < n; i++) {
		if (v[i] == '\\' && i + 1 < n) {
			char c = v[++i];
			r[o++] = (c == 'n' || c == 'N') ? '\n' : c;
		} else {
			r[o++] = v[i];
		}
	}
	r[o] = '\0';
	return r;
}

char *pim_text_unescape(const char *value)
{
	return value ? unescape_n(value, strlen(value)) : NULL;
}

void pim_text_free_parts(char **parts, size_t count)
{
	if (!parts)
		return;
	for (size_t i = 0; i < count; i++)
		free(parts[i]);
	free(parts);
}

char **pim_text_split(const char *value, char sep, size_t *count)
{
	*count = 0;
	if (!value)
		return NULL;
	size_t n = 1;
	for (const char *p = value; *p; p++) {
		if (*p == '\\' && p[1])
			p++;
		else if (*p == sep)
			n++;
	}
	char **parts = calloc(n, sizeof(*parts));
	if (!parts)
		return NULL;
	const char *start = value;
	size_t k = 0;
	for (const char *p = value;; p++) {
		if (*p == '\\' && p[1]) {
			p++;
			continue;
		}
		if (*p == sep || !*p) {
			parts[k] = unescape_n(start, (size_t)(p - start));
			if (!parts[k]) {
				pim_text_free_parts(parts, k);
				return NULL;
			}
			k++;
			start = p + 1;
			if (!*p)
				break;
		}
	}
	*count = k;
	return parts;
}
