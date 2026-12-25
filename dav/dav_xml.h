/* SPDX-License-Identifier: MIT */
/*
 * dav_xml.h -- the small XML reader and the text buffer the DAV server uses.
 *
 * The reader is written for exactly what WebDAV clients send: small,
 * namespace-qualified request bodies (PROPFIND, REPORT, PROPPATCH). It builds
 * a tree of elements with resolved namespaces. It deliberately refuses
 * DOCTYPE declarations, so there are no external or user-defined entities to
 * expand, and it bounds depth and node count. libc only.
 */
#ifndef SYNCD_DAV_XML_H
#define SYNCD_DAV_XML_H

#include <stdbool.h>
#include <stddef.h>

#define DAV_NS_DAV "DAV:"
#define DAV_NS_CALDAV "urn:ietf:params:xml:ns:caldav"
#define DAV_NS_CARDDAV "urn:ietf:params:xml:ns:carddav"
#define DAV_NS_CS "http://calendarserver.org/ns/"
#define DAV_NS_APPLE "http://apple.com/ns/ical/"

#define DAV_XML_MAX_DEPTH 48
#define DAV_XML_MAX_NODES 200000

/* ---- growable text buffer ---- */

typedef struct {
	char *data; /* always NUL-terminated once anything was added */
	size_t len, cap;
	bool failed; /* an allocation failed; the content is incomplete */
} dav_buf_t;

void dav_buf_init(dav_buf_t *b);
void dav_buf_free(dav_buf_t *b);
void dav_buf_add_n(dav_buf_t *b, const char *text, size_t n);
void dav_buf_add(dav_buf_t *b, const char *text);
void dav_buf_addf(dav_buf_t *b, const char *fmt, ...)
#if defined(__GNUC__)
	__attribute__((format(printf, 2, 3)))
#endif
	;
/* Adds text with & < > " escaped and characters XML 1.0 cannot carry dropped. */
void dav_buf_add_xml_n(dav_buf_t *b, const char *text, size_t n);
void dav_buf_add_xml(dav_buf_t *b, const char *text);
/* Adds a URL path segment, percent-encoding everything but unreserved characters. */
void dav_buf_add_urlseg(dav_buf_t *b, const char *segment);

/* ---- XML tree ---- */

typedef struct dav_xml_attr {
	char *name;  /* local name for unprefixed attributes, "prefix:name" otherwise */
	char *value;
	struct dav_xml_attr *next;
} dav_xml_attr_t;

typedef struct dav_xml_node {
	char *ns;   /* resolved namespace URI, "" when the element has none */
	char *name; /* local name */
	char *text; /* concatenated character data directly inside this element, "" if none */
	dav_xml_attr_t *attrs;
	struct dav_xml_node *parent, *first_child, *last_child, *next;
} dav_xml_node_t;

/* Parses a document. Returns the root element, or NULL with a message in err. */
dav_xml_node_t *dav_xml_parse(const char *text, size_t length, char *err, size_t err_size);
void dav_xml_free(dav_xml_node_t *root);

bool dav_xml_is(const dav_xml_node_t *node, const char *ns, const char *name);
/* First child element with that name, or NULL. */
dav_xml_node_t *dav_xml_child(const dav_xml_node_t *node, const char *ns, const char *name);
/* Next sibling with the same test, for loops over repeated children. */
dav_xml_node_t *dav_xml_next(const dav_xml_node_t *node, const char *ns, const char *name);
/* Attribute value by (unprefixed) name, or NULL. */
const char *dav_xml_attr(const dav_xml_node_t *node, const char *name);

#endif /* SYNCD_DAV_XML_H */
