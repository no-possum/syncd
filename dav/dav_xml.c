/* SPDX-License-Identifier: MIT */
/* dav_xml.c -- see dav_xml.h. */
#include "dav_xml.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- buffer ---- */

void dav_buf_init(dav_buf_t *b)
{
	memset(b, 0, sizeof(*b));
}

void dav_buf_free(dav_buf_t *b)
{
	free(b->data);
	memset(b, 0, sizeof(*b));
}

static bool buf_reserve(dav_buf_t *b, size_t extra)
{
	if (b->failed)
		return false;
	if (b->len + extra + 1 <= b->cap)
		return true;
	size_t cap = b->cap ? b->cap : 256;
	while (cap < b->len + extra + 1) {
		if (cap > (size_t)-1 / 2) {
			b->failed = true;
			return false;
		}
		cap *= 2;
	}
	char *p = realloc(b->data, cap);
	if (!p) {
		b->failed = true;
		return false;
	}
	b->data = p;
	b->cap = cap;
	return true;
}

void dav_buf_add_n(dav_buf_t *b, const char *text, size_t n)
{
	if (!buf_reserve(b, n))
		return;
	if (n)
		memcpy(b->data + b->len, text, n);
	b->len += n;
	b->data[b->len] = '\0';
}

void dav_buf_add(dav_buf_t *b, const char *text)
{
	if (text)
		dav_buf_add_n(b, text, strlen(text));
}

void dav_buf_addf(dav_buf_t *b, const char *fmt, ...)
{
	char small[512];
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(small, sizeof(small), fmt, ap);
	va_end(ap);
	if (n < 0) {
		b->failed = true;
		return;
	}
	if ((size_t)n < sizeof(small)) {
		dav_buf_add_n(b, small, (size_t)n);
		return;
	}
	if (!buf_reserve(b, (size_t)n))
		return;
	va_start(ap, fmt);
	vsnprintf(b->data + b->len, (size_t)n + 1, fmt, ap);
	va_end(ap);
	b->len += (size_t)n;
}

void dav_buf_add_xml_n(dav_buf_t *b, const char *text, size_t n)
{
	size_t start = 0;
	for (size_t i = 0; i < n; i++) {
		unsigned char c = (unsigned char)text[i];
		const char *rep = NULL;
		if (c == '&')
			rep = "&amp;";
		else if (c == '<')
			rep = "&lt;";
		else if (c == '>')
			rep = "&gt;";
		else if (c == '"')
			rep = "&quot;";
		else if (c == '\r')
			rep = "&#13;"; /* keeps CRLF line ends of iCalendar/vCard intact through XML parsers */
		else if (c < 0x20 && c != '\t' && c != '\n')
			rep = ""; /* not representable in XML 1.0 */
		else
			continue;
		dav_buf_add_n(b, text + start, i - start);
		dav_buf_add(b, rep);
		start = i + 1;
	}
	dav_buf_add_n(b, text + start, n - start);
}

void dav_buf_add_xml(dav_buf_t *b, const char *text)
{
	if (text)
		dav_buf_add_xml_n(b, text, strlen(text));
}

void dav_buf_add_urlseg(dav_buf_t *b, const char *segment)
{
	static const char hex[] = "0123456789ABCDEF";
	for (const unsigned char *p = (const unsigned char *)segment; *p; p++) {
		unsigned char c = *p;
		bool plain = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '.' ||
			c == '_' || c == '~' || c == '@';
		if (plain) {
			dav_buf_add_n(b, (const char *)p, 1);
		} else {
			char enc[3] = {'%', hex[c >> 4], hex[c & 15]};
			dav_buf_add_n(b, enc, 3);
		}
	}
}

/* ---- parser ---- */

typedef struct {
	const char *p, *end;
	char *err;
	size_t err_size;
	size_t nodes;
	bool failed;
} parser_t;

static void fail(parser_t *ps, const char *msg)
{
	if (!ps->failed && ps->err && ps->err_size)
		snprintf(ps->err, ps->err_size, "%s", msg);
	ps->failed = true;
}

static bool is_space(char c)
{
	return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

static bool is_name_char(char c)
{
	return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-' ||
		c == '.' || c == ':' || ((unsigned char)c >= 0x80);
}

static void skip_space(parser_t *ps)
{
	while (ps->p < ps->end && is_space(*ps->p))
		ps->p++;
}

static bool starts(parser_t *ps, const char *lit)
{
	size_t n = strlen(lit);
	return (size_t)(ps->end - ps->p) >= n && memcmp(ps->p, lit, n) == 0;
}

/* Moves past the next occurrence of `lit`. */
static bool skip_past(parser_t *ps, const char *lit)
{
	size_t n = strlen(lit);
	for (const char *q = ps->p; (size_t)(ps->end - q) >= n; q++) {
		if (memcmp(q, lit, n) == 0) {
			ps->p = q + n;
			return true;
		}
	}
	return false;
}

static void add_utf8(dav_buf_t *b, unsigned long cp)
{
	char out[4];
	size_t n;
	if (cp < 0x80) {
		out[0] = (char)cp;
		n = 1;
	} else if (cp < 0x800) {
		out[0] = (char)(0xC0 | (cp >> 6));
		out[1] = (char)(0x80 | (cp & 0x3F));
		n = 2;
	} else if (cp < 0x10000) {
		out[0] = (char)(0xE0 | (cp >> 12));
		out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
		out[2] = (char)(0x80 | (cp & 0x3F));
		n = 3;
	} else {
		out[0] = (char)(0xF0 | (cp >> 18));
		out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
		out[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
		out[3] = (char)(0x80 | (cp & 0x3F));
		n = 4;
	}
	dav_buf_add_n(b, out, n);
}

/* Appends [s, e) to out with the predefined and numeric entities resolved. */
static void add_unescaped(parser_t *ps, dav_buf_t *out, const char *s, const char *e)
{
	while (s < e) {
		if (*s != '&') {
			const char *amp = memchr(s, '&', (size_t)(e - s));
			size_t n = amp ? (size_t)(amp - s) : (size_t)(e - s);
			dav_buf_add_n(out, s, n);
			s += n;
			continue;
		}
		const char *semi = memchr(s, ';', (size_t)(e - s));
		if (!semi || semi - s > 10) {
			fail(ps, "malformed entity reference");
			return;
		}
		size_t n = (size_t)(semi - s - 1);
		const char *name = s + 1;
		if (n == 2 && !memcmp(name, "lt", 2))
			dav_buf_add(out, "<");
		else if (n == 2 && !memcmp(name, "gt", 2))
			dav_buf_add(out, ">");
		else if (n == 3 && !memcmp(name, "amp", 3))
			dav_buf_add(out, "&");
		else if (n == 4 && !memcmp(name, "quot", 4))
			dav_buf_add(out, "\"");
		else if (n == 4 && !memcmp(name, "apos", 4))
			dav_buf_add(out, "'");
		else if (n >= 2 && name[0] == '#') {
			char digits[12];
			bool hexa = name[1] == 'x' || name[1] == 'X';
			size_t dn = n - (hexa ? 2 : 1);
			if (dn == 0 || dn >= sizeof(digits)) {
				fail(ps, "malformed character reference");
				return;
			}
			memcpy(digits, name + (hexa ? 2 : 1), dn);
			digits[dn] = '\0';
			char *stop = NULL;
			unsigned long cp = strtoul(digits, &stop, hexa ? 16 : 10);
			if (*stop || cp == 0 || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
				fail(ps, "malformed character reference");
				return;
			}
			add_utf8(out, cp);
		} else {
			fail(ps, "unknown entity (only the five predefined XML entities are accepted)");
			return;
		}
		s = semi + 1;
	}
}

static char *dup_n(const char *s, size_t n)
{
	char *d = malloc(n + 1);
	if (d) {
		memcpy(d, s, n);
		d[n] = '\0';
	}
	return d;
}

static const char *lookup_ns(const dav_xml_node_t *node, const char *prefix, size_t prefix_len)
{
	for (; node; node = node->parent) {
		for (const dav_xml_attr_t *a = node->attrs; a; a = a->next) {
			if (prefix_len == 0) {
				if (!strcmp(a->name, "xmlns"))
					return a->value;
			} else if (!strncmp(a->name, "xmlns:", 6) && strlen(a->name + 6) == prefix_len &&
				!memcmp(a->name + 6, prefix, prefix_len)) {
				return a->value;
			}
		}
	}
	return NULL;
}

static dav_xml_node_t *parse_element(parser_t *ps, dav_xml_node_t *parent, int depth);

/* Parses the content of `node` up to and including its end tag. */
static void parse_content(parser_t *ps, dav_xml_node_t *node, const char *qname, size_t qname_len, int depth)
{
	dav_buf_t text;
	dav_buf_init(&text);
	while (!ps->failed) {
		if (ps->p >= ps->end) {
			fail(ps, "document ends inside an element");
			break;
		}
		if (*ps->p != '<') {
			const char *lt = memchr(ps->p, '<', (size_t)(ps->end - ps->p));
			const char *stop = lt ? lt : ps->end;
			add_unescaped(ps, &text, ps->p, stop);
			ps->p = stop;
			continue;
		}
		if (starts(ps, "<!--")) {
			if (!skip_past(ps, "-->"))
				fail(ps, "unterminated comment");
		} else if (starts(ps, "<![CDATA[")) {
			const char *s = ps->p + 9;
			if (!skip_past(ps, "]]>"))
				fail(ps, "unterminated CDATA section");
			else
				dav_buf_add_n(&text, s, (size_t)(ps->p - 3 - s));
		} else if (starts(ps, "<?")) {
			if (!skip_past(ps, "?>"))
				fail(ps, "unterminated processing instruction");
		} else if (starts(ps, "</")) {
			ps->p += 2;
			if ((size_t)(ps->end - ps->p) < qname_len || memcmp(ps->p, qname, qname_len) != 0) {
				fail(ps, "end tag does not match its start tag");
				break;
			}
			ps->p += qname_len;
			skip_space(ps);
			if (ps->p >= ps->end || *ps->p != '>') {
				fail(ps, "malformed end tag");
				break;
			}
			ps->p++;
			break;
		} else if (starts(ps, "<!")) {
			fail(ps, "DOCTYPE and other declarations are not accepted");
		} else {
			parse_element(ps, node, depth + 1);
		}
	}
	if (text.failed)
		fail(ps, "out of memory");
	node->text = text.data ? text.data : dup_n("", 0);
	if (!node->text)
		fail(ps, "out of memory");
}

static dav_xml_node_t *parse_element(parser_t *ps, dav_xml_node_t *parent, int depth)
{
	if (depth > DAV_XML_MAX_DEPTH) {
		fail(ps, "elements are nested too deeply");
		return NULL;
	}
	if (++ps->nodes > DAV_XML_MAX_NODES) {
		fail(ps, "too many elements");
		return NULL;
	}
	ps->p++; /* '<' */
	const char *qname = ps->p;
	while (ps->p < ps->end && is_name_char(*ps->p))
		ps->p++;
	size_t qname_len = (size_t)(ps->p - qname);
	if (qname_len == 0) {
		fail(ps, "malformed start tag");
		return NULL;
	}
	dav_xml_node_t *node = calloc(1, sizeof(*node));
	if (!node) {
		fail(ps, "out of memory");
		return NULL;
	}
	node->parent = parent;
	if (parent) {
		if (parent->last_child)
			parent->last_child->next = node;
		else
			parent->first_child = node;
		parent->last_child = node;
	}
	bool empty = false;
	dav_xml_attr_t **tail = &node->attrs;
	for (;;) {
		skip_space(ps);
		if (ps->p >= ps->end) {
			fail(ps, "document ends inside a tag");
			break;
		}
		if (*ps->p == '>') {
			ps->p++;
			break;
		}
		if (*ps->p == '/') {
			if (ps->p + 1 >= ps->end || ps->p[1] != '>') {
				fail(ps, "malformed empty-element tag");
				break;
			}
			ps->p += 2;
			empty = true;
			break;
		}
		const char *an = ps->p;
		while (ps->p < ps->end && is_name_char(*ps->p))
			ps->p++;
		size_t an_len = (size_t)(ps->p - an);
		skip_space(ps);
		if (an_len == 0 || ps->p >= ps->end || *ps->p != '=') {
			fail(ps, "malformed attribute");
			break;
		}
		ps->p++;
		skip_space(ps);
		if (ps->p >= ps->end || (*ps->p != '"' && *ps->p != '\'')) {
			fail(ps, "attribute value is not quoted");
			break;
		}
		char quote = *ps->p++;
		const char *av = ps->p;
		const char *close = memchr(av, quote, (size_t)(ps->end - av));
		if (!close) {
			fail(ps, "unterminated attribute value");
			break;
		}
		ps->p = close + 1;
		dav_buf_t value;
		dav_buf_init(&value);
		add_unescaped(ps, &value, av, close);
		dav_xml_attr_t *attr = calloc(1, sizeof(*attr));
		if (!attr || value.failed) {
			free(attr);
			dav_buf_free(&value);
			fail(ps, "out of memory");
			break;
		}
		attr->name = dup_n(an, an_len);
		attr->value = value.data ? value.data : dup_n("", 0);
		*tail = attr;
		tail = &attr->next;
		if (!attr->name || !attr->value) {
			fail(ps, "out of memory");
			break;
		}
	}
	if (!ps->failed) {
		const char *colon = memchr(qname, ':', qname_len);
		const char *local = colon ? colon + 1 : qname;
		size_t prefix_len = colon ? (size_t)(colon - qname) : 0;
		const char *ns = lookup_ns(node, qname, prefix_len);
		if (!ns && prefix_len) {
			fail(ps, "element uses an undeclared namespace prefix");
		} else {
			node->ns = dup_n(ns ? ns : "", ns ? strlen(ns) : 0);
			node->name = dup_n(local, qname_len - (size_t)(local - qname));
			if (!node->ns || !node->name)
				fail(ps, "out of memory");
		}
	}
	if (!ps->failed) {
		if (empty) {
			node->text = dup_n("", 0);
			if (!node->text)
				fail(ps, "out of memory");
		} else {
			parse_content(ps, node, qname, qname_len, depth);
		}
	}
	return node;
}

dav_xml_node_t *dav_xml_parse(const char *text, size_t length, char *err, size_t err_size)
{
	parser_t ps = {.p = text, .end = text + length, .err = err, .err_size = err_size};
	if (err && err_size)
		err[0] = '\0';
	if (length >= 3 && !memcmp(text, "\xEF\xBB\xBF", 3))
		ps.p += 3;
	dav_xml_node_t *root = NULL;
	while (!ps.failed) {
		skip_space(&ps);
		if (ps.p >= ps.end) {
			fail(&ps, "no root element");
		} else if (starts(&ps, "<?")) {
			if (!skip_past(&ps, "?>"))
				fail(&ps, "unterminated processing instruction");
		} else if (starts(&ps, "<!--")) {
			if (!skip_past(&ps, "-->"))
				fail(&ps, "unterminated comment");
		} else if (starts(&ps, "<!")) {
			fail(&ps, "DOCTYPE and other declarations are not accepted");
		} else if (*ps.p == '<') {
			root = parse_element(&ps, NULL, 1);
			break;
		} else {
			fail(&ps, "text before the root element");
		}
	}
	if (ps.failed) {
		dav_xml_free(root);
		return NULL;
	}
	return root;
}

void dav_xml_free(dav_xml_node_t *root)
{
	/* iterative: a hostile document must not be able to overflow the stack here either */
	dav_xml_node_t *node = root;
	while (node) {
		if (node->first_child) {
			dav_xml_node_t *child = node->first_child;
			node->first_child = child->next;
			node = child;
			continue;
		}
		dav_xml_node_t *up = node->parent;
		for (dav_xml_attr_t *a = node->attrs; a;) {
			dav_xml_attr_t *n = a->next;
			free(a->name);
			free(a->value);
			free(a);
			a = n;
		}
		free(node->ns);
		free(node->name);
		free(node->text);
		bool was_root = node == root;
		free(node);
		node = was_root ? NULL : up;
	}
}

bool dav_xml_is(const dav_xml_node_t *node, const char *ns, const char *name)
{
	return node && node->ns && node->name && !strcmp(node->name, name) && !strcmp(node->ns, ns);
}

dav_xml_node_t *dav_xml_child(const dav_xml_node_t *node, const char *ns, const char *name)
{
	if (!node)
		return NULL;
	for (dav_xml_node_t *c = node->first_child; c; c = c->next)
		if (dav_xml_is(c, ns, name))
			return c;
	return NULL;
}

dav_xml_node_t *dav_xml_next(const dav_xml_node_t *node, const char *ns, const char *name)
{
	for (dav_xml_node_t *c = node ? node->next : NULL; c; c = c->next)
		if (dav_xml_is(c, ns, name))
			return c;
	return NULL;
}

const char *dav_xml_attr(const dav_xml_node_t *node, const char *name)
{
	if (!node)
		return NULL;
	for (const dav_xml_attr_t *a = node->attrs; a; a = a->next)
		if (!strcmp(a->name, name))
			return a->value;
	return NULL;
}
