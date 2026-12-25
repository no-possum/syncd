/* SPDX-License-Identifier: MIT */
/* The XML reader and the text buffer: what DAV clients send, and what a hostile client might. */
#include "../dav_xml.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static dav_xml_node_t *parse(const char *text)
{
	char err[160];
	dav_xml_node_t *root = dav_xml_parse(text, strlen(text), err, sizeof(err));
	if (!root)
		fprintf(stderr, "parse failed: %s\n", err);
	return root;
}

static void expect_fail(const char *text, const char *why)
{
	char err[160] = "";
	dav_xml_node_t *root = dav_xml_parse(text, strlen(text), err, sizeof(err));
	if (root) {
		fprintf(stderr, "should have failed (%s): %s\n", why, text);
		abort();
	}
	assert(err[0]);
}

static void test_propfind(void)
{
	/* DAVx5 style: prefixes declared on the root */
	dav_xml_node_t *root = parse(
		"<?xml version='1.0' encoding='UTF-8' ?>"
		"<propfind xmlns=\"DAV:\" xmlns:CAL=\"urn:ietf:params:xml:ns:caldav\" xmlns:CARD=\"urn:ietf:params:xml:ns:carddav\">"
		"<prop><current-user-principal /><CAL:calendar-home-set/><CARD:addressbook-home-set /></prop></propfind>");
	assert(root && dav_xml_is(root, DAV_NS_DAV, "propfind"));
	dav_xml_node_t *prop = dav_xml_child(root, DAV_NS_DAV, "prop");
	assert(prop);
	assert(dav_xml_child(prop, DAV_NS_DAV, "current-user-principal"));
	assert(dav_xml_child(prop, DAV_NS_CALDAV, "calendar-home-set"));
	assert(dav_xml_child(prop, DAV_NS_CARDDAV, "addressbook-home-set"));
	assert(!dav_xml_child(prop, DAV_NS_DAV, "calendar-home-set"));
	dav_xml_free(root);

	/* Apple / Thunderbird style: prefix per element, default namespace redeclared inside */
	root = parse("<A:propfind xmlns:A=\"DAV:\"><A:prop><B:getctag xmlns:B=\"http://calendarserver.org/ns/\"/>"
				 "<x xmlns=\"urn:other\"><y/></x><plain xmlns=\"\"/></A:prop></A:propfind>");
	assert(root);
	prop = dav_xml_child(root, DAV_NS_DAV, "prop");
	assert(dav_xml_child(prop, DAV_NS_CS, "getctag"));
	dav_xml_node_t *x = dav_xml_child(prop, "urn:other", "x");
	assert(x && dav_xml_child(x, "urn:other", "y"));
	assert(dav_xml_child(prop, "", "plain"));
	dav_xml_free(root);
}

static void test_text_and_attrs(void)
{
	dav_xml_node_t *root = parse(
		"<!-- lead --><C:calendar-query xmlns:D=\"DAV:\" xmlns:C=\"urn:ietf:params:xml:ns:caldav\">\n"
		" <C:filter><C:comp-filter name=\"VCALENDAR\"><C:comp-filter name='VEVENT'>"
		"<C:time-range start=\"20260101T000000Z\" end=\"20270101T000000Z\"/>"
		"<C:prop-filter name=\"SUMMARY\"><C:text-match negate-condition=\"yes\">a &amp; b &lt;c&gt; &#65;&#x42; <![CDATA[<raw>&amp;]]></C:text-match>"
		"</C:prop-filter></C:comp-filter></C:comp-filter></C:filter>\n"
		" <D:href>/dav/a%20b.ics</D:href><D:href>/dav/c.ics</D:href></C:calendar-query>");
	assert(root);
	dav_xml_node_t *vcal = dav_xml_child(dav_xml_child(root, DAV_NS_CALDAV, "filter"), DAV_NS_CALDAV, "comp-filter");
	assert(vcal && !strcmp(dav_xml_attr(vcal, "name"), "VCALENDAR"));
	dav_xml_node_t *vev = dav_xml_child(vcal, DAV_NS_CALDAV, "comp-filter");
	assert(!strcmp(dav_xml_attr(vev, "name"), "VEVENT"));
	dav_xml_node_t *tr = dav_xml_child(vev, DAV_NS_CALDAV, "time-range");
	assert(!strcmp(dav_xml_attr(tr, "start"), "20260101T000000Z") && !dav_xml_attr(tr, "nope"));
	dav_xml_node_t *tm = dav_xml_child(dav_xml_child(vev, DAV_NS_CALDAV, "prop-filter"), DAV_NS_CALDAV, "text-match");
	assert(!strcmp(tm->text, "a & b <c> AB <raw>&amp;"));
	dav_xml_node_t *h = dav_xml_child(root, DAV_NS_DAV, "href");
	assert(h && !strcmp(h->text, "/dav/a%20b.ics"));
	h = dav_xml_next(h, DAV_NS_DAV, "href");
	assert(h && !strcmp(h->text, "/dav/c.ics"));
	assert(!dav_xml_next(h, DAV_NS_DAV, "href"));
	dav_xml_free(root);

	root = parse("\xEF\xBB\xBF<a xmlns='DAV:' v=\"1 &quot;2&quot;\">  </a>  ");
	assert(root && !strcmp(dav_xml_attr(root, "v"), "1 \"2\"") && !strcmp(root->text, "  "));
	dav_xml_free(root);
}

static void test_rejects(void)
{
	expect_fail("", "empty");
	expect_fail("   ", "blank");
	expect_fail("hello", "text only");
	expect_fail("<a>", "unclosed");
	expect_fail("<a></b>", "mismatched end tag");
	expect_fail("<a><b></a></b>", "crossed tags");
	expect_fail("<a b=c/>", "unquoted attribute");
	expect_fail("<a b=\"c/>", "unterminated attribute");
	expect_fail("<p:a/>", "undeclared prefix");
	expect_fail("<a>&nbsp;</a>", "unknown entity");
	expect_fail("<a>&#0;</a>", "NUL reference");
	expect_fail("<a>&#xD800;</a>", "surrogate reference");
	expect_fail("<a>&#99999999999;</a>", "huge reference");
	expect_fail("<a>&amp</a>", "unterminated entity");
	expect_fail("<a><!-- x </a>", "unterminated comment");
	expect_fail("<a><![CDATA[x</a>", "unterminated CDATA");
	/* the classic entity-expansion and external-entity attacks need a DOCTYPE: refused outright */
	expect_fail("<!DOCTYPE lolz [<!ENTITY lol \"lol\"><!ENTITY lol2 \"&lol;&lol;\">]><a>&lol2;</a>", "DOCTYPE");
	expect_fail("<!DOCTYPE a SYSTEM \"file:///etc/passwd\"><a/>", "external DOCTYPE");
	expect_fail("<a><!ENTITY x \"y\"></a>", "declaration inside");

	/* depth bound */
	char deep[DAV_XML_MAX_DEPTH * 8 + 64];
	size_t o = 0;
	for (int i = 0; i < DAV_XML_MAX_DEPTH + 1; i++)
		o += (size_t)sprintf(deep + o, "<a>");
	for (int i = 0; i < DAV_XML_MAX_DEPTH + 1; i++)
		o += (size_t)sprintf(deep + o, "</a>");
	expect_fail(deep, "too deep");
	o = 0;
	for (int i = 0; i < DAV_XML_MAX_DEPTH; i++)
		o += (size_t)sprintf(deep + o, "<a>");
	for (int i = 0; i < DAV_XML_MAX_DEPTH; i++)
		o += (size_t)sprintf(deep + o, "</a>");
	dav_xml_node_t *root = parse(deep);
	assert(root);
	dav_xml_free(root);

	/* every prefix of a valid document either parses or fails cleanly (run under ASan) */
	const char *doc = "<?xml version=\"1.0\"?><D:propfind xmlns:D=\"DAV:\"><D:prop><D:getetag a='b'/>t&amp;<![CDATA[x]]><!--c--></D:prop></D:propfind>";
	for (size_t n = 0; n <= strlen(doc); n++) {
		char err[100];
		dav_xml_node_t *r = dav_xml_parse(doc, n, err, sizeof(err));
		assert(r == NULL || n == strlen(doc));
		dav_xml_free(r);
	}
}

static void test_buffer(void)
{
	dav_buf_t b;
	dav_buf_init(&b);
	dav_buf_add(&b, "a");
	dav_buf_addf(&b, "%d-%s", 42, "x");
	dav_buf_add_xml(&b, "<&>\"\r\n\x01\tok");
	assert(!strcmp(b.data, "a42-x&lt;&amp;&gt;&quot;&#13;\n\tok"));
	dav_buf_free(&b);

	dav_buf_init(&b);
	char big[2000];
	memset(big, 'z', sizeof(big) - 1);
	big[sizeof(big) - 1] = '\0';
	dav_buf_addf(&b, "[%s]", big);
	assert(b.len == sizeof(big) + 1 && b.data[0] == '[' && b.data[b.len - 1] == ']' && !b.failed);
	dav_buf_free(&b);

	dav_buf_init(&b);
	dav_buf_add_urlseg(&b, "My Jornada/720 \xC3\xA9@x_y-z.~");
	assert(!strcmp(b.data, "My%20Jornada%2F720%20%C3%A9@x_y-z.~"));
	dav_buf_free(&b);
}

int main(void)
{
	test_propfind();
	test_text_and_attrs();
	test_rejects();
	test_buffer();
	printf("dav_xml: all tests passed\n");
	return 0;
}
