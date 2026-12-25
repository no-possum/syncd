/* SPDX-License-Identifier: MIT */
/*
 * The DAV front end against a real store in a temp directory.
 *
 * Most cases call the request handler directly (no socket needed); the last
 * part replays the same kind of traffic over a live loopback listener.
 * The "corpus" section sends request bodies in the shape real clients use
 * (DAVx5, Thunderbird, Apple Calendar/Contacts, Evolution): they were written
 * from those clients' documented behaviour, not captured from them, so they
 * check that the shapes are understood, not that the clients are happy.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "../../support/log.h"
#include "../dav_auth.h"
#include "../dav_server.h"
#include "../dav_xml.h"

#include <arpa/inet.h>
#include <assert.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define DEV "Jornada 720"
#define HOME "/dav/devices/Jornada%20720/"
#define CAL HOME "calendar/"
#define TASKS HOME "tasks/"
#define CARDS HOME "contacts/"
#define AUTH_NANA "Basic bmFuYTpvcGVuIHNlc2FtZQ=="   /* nana:open sesame */
#define AUTH_GUEST "Basic Z3Vlc3Q6bG9vayBvbmx5"       /* guest:look only */
#define AUTH_WRONG "Basic bmFuYTp3cm9uZw=="           /* nana:wrong */

static char g_dir[128];
static syncd_store_t *g_store;
static dav_server_t *g_srv;
static int64_t g_cal, g_tasks, g_cards;
static int g_changed_calls;
static int64_t g_changed_last;

typedef struct {
	int status;
	char *body;    /* never NULL */
	char *headers; /* never NULL */
} reply_t;

static void reply_free(reply_t *r)
{
	free(r->body);
	free(r->headers);
}

/* headers: "Name: value" strings, NULL-terminated list (may be NULL). */
static reply_t call_as(dav_server_t *srv, const char *auth, const char *method, const char *target, const char **headers,
	const char *body)
{
	dav_http_request_t req;
	memset(&req, 0, sizeof(req));
	snprintf(req.method, sizeof(req.method), "%s", method);
	req.target = target;
	req.version_minor = 1;
	snprintf(req.peer, sizeof(req.peer), "test");
	char copies[8][512];
	if (auth) {
		req.headers[req.header_count].name = "Authorization";
		req.headers[req.header_count++].value = auth;
	}
	for (int i = 0; headers && headers[i] && i < 8; i++) {
		snprintf(copies[i], sizeof(copies[i]), "%s", headers[i]);
		char *colon = strchr(copies[i], ':');
		*colon = '\0';
		req.headers[req.header_count].name = copies[i];
		req.headers[req.header_count++].value = colon + 2;
	}
	req.body = body ? body : "";
	req.body_len = body ? strlen(body) : 0;
	dav_http_response_t res;
	memset(&res, 0, sizeof(res));
	dav_server_handle(srv, &req, &res);
	assert(!res.body.failed && !res.headers.failed);
	reply_t r = {.status = res.status, .body = strdup(res.body.data ? res.body.data : ""),
		.headers = strdup(res.headers.data ? res.headers.data : "")};
	/* every XML answer must be well-formed XML */
	if (strstr(res.content_type, "xml")) {
		char err[160];
		dav_xml_node_t *root = dav_xml_parse(r.body, strlen(r.body), err, sizeof(err));
		if (!root) {
			fprintf(stderr, "response to %s %s is not well-formed XML: %s\n%s\n", method, target, err, r.body);
			abort();
		}
		dav_xml_free(root);
	}
	dav_buf_free(&res.body);
	dav_buf_free(&res.headers);
	return r;
}

static reply_t call(const char *method, const char *target, const char **headers, const char *body)
{
	return call_as(g_srv, AUTH_NANA, method, target, headers, body);
}

static void fail_reply(const char *what, const char *method, const char *target, const reply_t *r)
{
	fprintf(stderr, "%s\n  %s %s -> %d\n  headers: %s\n  body: %s\n", what, method, target, r->status, r->headers, r->body);
	abort();
}

/* Sends a request and checks the status and that every string in `want` (NULL-terminated) is in the body. */
static reply_t expect(const char *method, const char *target, const char **headers, const char *body, int status,
	const char **want)
{
	reply_t r = call(method, target, headers, body);
	if (r.status != status)
		fail_reply("unexpected status", method, target, &r);
	for (int i = 0; want && want[i]; i++)
		if (!strstr(r.body, want[i])) {
			fprintf(stderr, "missing: %s\n", want[i]);
			fail_reply("expected text not in the response", method, target, &r);
		}
	return r;
}

static void expect_absent(const reply_t *r, const char *text)
{
	if (strstr(r->body, text)) {
		fprintf(stderr, "should not contain: %s\n%s\n", text, r->body);
		abort();
	}
}

#define W(...) ((const char *[]){__VA_ARGS__, NULL})
#define H(...) ((const char *[]){__VA_ARGS__, NULL})

static int count_of(const char *hay, const char *needle)
{
	int n = 0;
	for (const char *p = hay; (p = strstr(p, needle)); p += strlen(needle))
		n++;
	return n;
}

/* The value of an ETag response header, into out. */
static void etag_of(const reply_t *r, char out[40])
{
	const char *p = strstr(r->headers, "ETag: ");
	assert(p);
	size_t n = strcspn(p + 6, "\r\n");
	assert(n < 40);
	memcpy(out, p + 6, n);
	out[n] = '\0';
}

static void on_changed(void *ctx, int64_t collection)
{
	(void)ctx;
	g_changed_calls++;
	g_changed_last = collection;
}

#define EVENT(uid, summary, times) \
	"BEGIN:VCALENDAR\r\nVERSION:2.0\r\nPRODID:-//test//EN\r\nBEGIN:VEVENT\r\nUID:" uid "\r\nDTSTAMP:20261218T000000Z\r\n" times \
	"SUMMARY:" summary "\r\nEND:VEVENT\r\nEND:VCALENDAR\r\n"
#define TODO(uid, summary, extra) \
	"BEGIN:VCALENDAR\r\nVERSION:2.0\r\nPRODID:-//test//EN\r\nBEGIN:VTODO\r\nUID:" uid "\r\nDTSTAMP:20261218T000000Z\r\n" extra \
	"SUMMARY:" summary "\r\nEND:VTODO\r\nEND:VCALENDAR\r\n"
#define VCARD(uid, fn, extra) "BEGIN:VCARD\r\nVERSION:3.0\r\nUID:" uid "\r\nFN:" fn "\r\nN:" fn ";;;;\r\n" extra "END:VCARD\r\n"

/* An object as the device side would deliver it: through a sync transaction. */
static void device_put(int64_t collection, store_kind_t kind, uint32_t object_id, const char *text, const char *summary,
	char uid_out[STORE_UID_SIZE])
{
	syncd_store_sync_t *sync = NULL;
	assert(syncd_store_sync_begin(g_store, DEV, DEV, 0x1234, STORE_CONFLICT_DEVICE_WINS, &sync) == STORE_OK);
	int64_t coll = 0;
	assert(syncd_store_sync_collection(sync, kind, NULL, kind == STORE_KIND_CONTACTS ? "Contact" : kind == STORE_KIND_TASKS ? "Task" : "Appointment",
		10000 + (uint32_t)kind, &coll) == STORE_OK);
	assert(coll == collection);
	uint8_t raw_bytes[8] = {1, 2, 3, 4, (uint8_t)object_id, (uint8_t)(object_id >> 8), (uint8_t)(text ? strlen(text) : 0), 0};
	store_raw_t raw = {.type_id = 10000 + (uint32_t)kind, .object_id = object_id, .payload = raw_bytes, .length = sizeof(raw_bytes)};
	store_decoded_t dec = {.media_type = text ? (kind == STORE_KIND_CONTACTS ? "text/vcard" : "text/calendar") : NULL,
		.body = (const uint8_t *)text, .length = text ? strlen(text) : 0, .summary = summary, .decoder_version = 1,
		.status = STORE_DECODE_OK};
	store_item_info_t info;
	assert(syncd_store_sync_put(sync, coll, &raw, text ? &dec : NULL, NULL, &info, NULL) == STORE_OK);
	if (uid_out)
		snprintf(uid_out, STORE_UID_SIZE, "%s", info.uid);
	assert(syncd_store_sync_commit(sync, "ok", NULL) == STORE_OK);
}

/* ---- tests ---- */

static void test_discovery(void)
{
	/* RFC 6764: well-known redirects, no login needed */
	reply_t r = call_as(g_srv, NULL, "GET", "/.well-known/caldav", NULL, NULL);
	assert(r.status == 301 && strstr(r.headers, "Location: /dav/\r\n"));
	reply_free(&r);
	r = call_as(g_srv, NULL, "PROPFIND", "/.well-known/carddav", NULL, NULL);
	assert(r.status == 301 && strstr(r.headers, "Location: /dav/\r\n"));
	reply_free(&r);

	r = expect("OPTIONS", "/dav/", NULL, NULL, 200, NULL);
	assert(strstr(r.headers, "DAV: 1, 3, access-control, calendar-access, addressbook\r\n") && strstr(r.headers, "Allow: OPTIONS"));
	reply_free(&r);
	r = expect("OPTIONS", CAL, NULL, NULL, 200, NULL);
	assert(strstr(r.headers, "REPORT"));
	reply_free(&r);

	const char *who = "<propfind xmlns=\"DAV:\"><prop><current-user-principal/></prop></propfind>";
	r = expect("PROPFIND", "/dav/", H("Depth: 0"), who, 207, W("<D:href>/dav/</D:href>",
		"<D:current-user-principal><D:href>/dav/principals/nana/</D:href></D:current-user-principal>", "HTTP/1.1 200 OK"));
	reply_free(&r);
	/* the bare server root answers the same question, under its own href */
	r = expect("PROPFIND", "/", H("Depth: 0"), who, 207, W("<D:href>/</D:href>", "/dav/principals/nana/"));
	reply_free(&r);
	r = call("GET", "/", NULL, NULL);
	assert(r.status == 404);
	reply_free(&r);

	r = expect("PROPFIND", "/dav/principals/nana/", H("Depth: 0"),
		"<propfind xmlns=\"DAV:\" xmlns:C=\"urn:ietf:params:xml:ns:caldav\" xmlns:A=\"urn:ietf:params:xml:ns:carddav\"><prop>"
		"<C:calendar-home-set/><A:addressbook-home-set/><displayname/><resourcetype/><principal-URL/><C:calendar-user-address-set/>"
		"<A:principal-address/></prop></propfind>",
		207, W("<C:calendar-home-set><D:href>" HOME "</D:href></C:calendar-home-set>",
			"<CR:addressbook-home-set><D:href>" HOME "</D:href></CR:addressbook-home-set>", "<D:principal/>",
			"<D:displayname>nana</D:displayname>", "<CR:principal-address/>", "HTTP/1.1 404 Not Found"));
	reply_free(&r);
	/* another user's principal does not exist for this user */
	r = call("PROPFIND", "/dav/principals/guest/", H("Depth: 0"), NULL);
	assert(r.status == 404);
	reply_free(&r);

	/* the home lists the three collections with the types a client filters on */
	r = expect("PROPFIND", HOME, H("Depth: 1"),
		"<propfind xmlns=\"DAV:\" xmlns:C=\"urn:ietf:params:xml:ns:caldav\" xmlns:CS=\"http://calendarserver.org/ns/\"><prop>"
		"<resourcetype/><displayname/><C:supported-calendar-component-set/><CS:getctag/><sync-token/>"
		"<current-user-privilege-set/><supported-report-set/></prop></propfind>",
		207, W("<D:href>" CAL "</D:href>", "<D:href>" TASKS "</D:href>", "<D:href>" CARDS "</D:href>",
			"<D:collection/><C:calendar/>", "<D:collection/><CR:addressbook/>", "<C:comp name=\"VEVENT\"/>",
			"<C:comp name=\"VTODO\"/>", "Jornada 720 Calendar", "Jornada 720 Tasks", "Jornada 720 Contacts", "<CS:getctag>",
			"<D:sync-token>" DAV_SYNC_TOKEN_PREFIX, "<D:write-content/>", "<D:bind/>", "<D:unbind/>", "<C:calendar-query/>",
			"<CR:addressbook-query/>", "<D:sync-collection/>"));
	assert(count_of(r.body, "<D:response>") == 4);
	assert(count_of(r.body, "<C:calendar/>") == 2 && count_of(r.body, "<CR:addressbook/>") == 1);
	reply_free(&r);

	/* Depth 0 on the home: just the home */
	r = expect("PROPFIND", HOME, H("Depth: 0"), NULL, 207, W("<D:displayname>Jornada 720</D:displayname>"));
	assert(count_of(r.body, "<D:response>") == 1);
	reply_free(&r);

	/* allprop (no body) and propname */
	r = expect("PROPFIND", CAL, H("Depth: 0"), NULL, 207, W("<D:resourcetype>", "<D:displayname>"));
	expect_absent(&r, "getctag"); /* allprop gives only the plain WebDAV properties */
	reply_free(&r);
	r = expect("PROPFIND", CAL, H("Depth: 0"), "<propfind xmlns=\"DAV:\"><propname/></propfind>", 207,
		W("<CS:getctag/>", "<D:sync-token/>", "<C:supported-calendar-component-set/>"));
	reply_free(&r);

	/* unknown places */
	const char *missing[] = {"/dav/nothing/", "/dav/devices/Other/", HOME "files/", HOME "calendar/a/b", "/elsewhere", NULL};
	for (int i = 0; missing[i]; i++) {
		r = call("PROPFIND", missing[i], H("Depth: 0"), NULL);
		if (r.status != 404)
			fail_reply("expected 404", "PROPFIND", missing[i], &r);
		reply_free(&r);
	}
	/* malformed paths and bodies */
	r = call("PROPFIND", "/dav/%zz/", NULL, NULL);
	assert(r.status == 400);
	reply_free(&r);
	r = call("PROPFIND", "/dav/devices/%2e%2e/", NULL, NULL);
	assert(r.status == 400);
	reply_free(&r);
	r = call("PROPFIND", "/dav/devices/a%2Fb/", NULL, NULL);
	assert(r.status == 400);
	reply_free(&r);
	r = call("PROPFIND", "/dav/devices/a%00b/", NULL, NULL);
	assert(r.status == 400);
	reply_free(&r);
	r = call("PROPFIND", "/dav/", NULL, "<propfind xmlns=\"DAV:\"><prop>");
	assert(r.status == 400);
	reply_free(&r);
	r = call("PROPFIND", "/dav/", NULL, "<!DOCTYPE x [<!ENTITY a \"b\">]><propfind xmlns=\"DAV:\"/>");
	assert(r.status == 400);
	reply_free(&r);
	r = call("PROPFIND", "/dav/", NULL, "<other xmlns=\"DAV:\"/>");
	assert(r.status == 400);
	reply_free(&r);
	/* an absolute-URI request target (a proxy may send one) */
	r = expect("PROPFIND", "http://pi.local:8008/dav/", H("Depth: 0"), who, 207, W("/dav/principals/nana/"));
	reply_free(&r);
}

static void test_items(void)
{
	char etag1[40], etag2[40];
	int changed_before = g_changed_calls;

	/* create only if absent */
	reply_t r = expect("PUT", CAL "ev1.ics", H("If-None-Match: *", "Content-Type: text/calendar; charset=utf-8"),
		EVENT("ev1", "Dinner", "DTSTART:20261224T180000Z\r\nDTEND:20261224T190000Z\r\n"), 201, NULL);
	etag_of(&r, etag1);
	reply_free(&r);
	assert(g_changed_calls == changed_before + 1 && g_changed_last == g_cal);

	/* the store has it as a DAV-origin item that is pending for the device */
	store_item_info_t info;
	assert(syncd_store_get(g_store, "ev1", &info) == STORE_OK);
	assert(info.collection == g_cal && info.origin == STORE_ORIGIN_DAV && !strcmp(info.origin_detail, "nana") && info.pending &&
		!info.have_object_id && !strcmp(info.summary, "Dinner") && !strcmp(info.media_type, "text/calendar"));
	assert(info.dt_start == 1798135200 && info.dt_end == 1798138800); /* 2026-12-24 18:00Z and 19:00Z */
	store_collection_info_t ci;
	assert(syncd_store_collection_info(g_store, g_cal, &ci) == STORE_OK && ci.pending_count == 1);

	r = expect("GET", CAL "ev1.ics", NULL, NULL, 200, W("SUMMARY:Dinner", "BEGIN:VCALENDAR"));
	assert(strstr(r.headers, etag1) && strstr(r.headers, "Last-Modified: "));
	reply_free(&r);
	/* conditional GET */
	char inm[64];
	snprintf(inm, sizeof(inm), "If-None-Match: %s", etag1);
	r = call("GET", CAL "ev1.ics", H(inm), NULL);
	assert(r.status == 304 && r.body[0] == '\0');
	reply_free(&r);

	/* creating again must fail; a stale If-Match must fail; the right one works */
	r = call("PUT", CAL "ev1.ics", H("If-None-Match: *"), EVENT("ev1", "Other", "DTSTART:20261224T180000Z\r\n"));
	assert(r.status == 412);
	reply_free(&r);
	r = call("PUT", CAL "ev1.ics", H("If-Match: \"999\""), EVENT("ev1", "Other", "DTSTART:20261224T180000Z\r\n"));
	assert(r.status == 412);
	reply_free(&r);
	char im[64];
	snprintf(im, sizeof(im), "If-Match: %s", etag1);
	r = expect("PUT", CAL "ev1.ics", H(im), EVENT("ev1", "Dinner moved", "DTSTART:20261225T180000Z\r\nDTEND:20261225T190000Z\r\n"), 204, NULL);
	etag_of(&r, etag2);
	assert(strcmp(etag1, etag2) != 0);
	reply_free(&r);
	r = call("PUT", CAL "ev1.ics", H(im), EVENT("ev1", "Lost update", "DTSTART:20261225T180000Z\r\n")); /* the old tag again */
	assert(r.status == 412);
	reply_free(&r);
	r = expect("GET", CAL "ev1.ics", NULL, NULL, 200, W("SUMMARY:Dinner moved"));
	reply_free(&r);
	/* If-Match on something that does not exist */
	r = call("PUT", CAL "nope.ics", H("If-Match: \"1\""), EVENT("nope", "x", "DTSTART:20261225T180000Z\r\n"));
	assert(r.status == 412);
	reply_free(&r);
	/* weak tags and lists are understood */
	char list[96];
	snprintf(list, sizeof(list), "If-Match: \"5\", W/%s", etag2);
	r = expect("PUT", CAL "ev1.ics", H(list), EVENT("ev1", "Dinner moved", "DTSTART:20261225T180000Z\r\nDTEND:20261225T190000Z\r\n"), 204, NULL);
	etag_of(&r, etag2);
	reply_free(&r);

	/* an unconditional PUT creates or replaces */
	r = expect("PUT", TASKS "td1.ics", NULL, TODO("td1", "Buy film", "DUE;VALUE=DATE:20261231\r\nSTATUS:NEEDS-ACTION\r\n"), 201, NULL);
	reply_free(&r);
	r = expect("PUT", TASKS "td1.ics", NULL, TODO("td1", "Buy more film", "DUE;VALUE=DATE:20261231\r\nSTATUS:NEEDS-ACTION\r\n"), 204, NULL);
	reply_free(&r);
	r = expect("PUT", CARDS "c1.vcf", NULL, VCARD("c1", "Ada Lovelace", "EMAIL:ada@example.org\r\n"), 201, NULL);
	reply_free(&r);
	r = expect("GET", CARDS "c1.vcf", NULL, NULL, 200, W("FN:Ada Lovelace"));
	reply_free(&r);
	assert(syncd_store_get(g_store, "td1", &info) == STORE_OK && info.collection == g_tasks && !strcmp(info.summary, "Buy more film"));
	assert(syncd_store_get(g_store, "c1", &info) == STORE_OK && info.collection == g_cards && !strcmp(info.media_type, "text/vcard"));

	/* the wrong kind for the collection is refused with the CalDAV / CardDAV precondition */
	r = expect("PUT", TASKS "wrong.ics", NULL, EVENT("wrong", "x", "DTSTART:20261225T180000Z\r\n"), 403, W("<C:supported-calendar-component/>"));
	reply_free(&r);
	r = expect("PUT", CAL "wrong.ics", NULL, TODO("wrong", "x", ""), 403, W("<C:supported-calendar-component/>"));
	reply_free(&r);
	r = expect("PUT", CAL "wrong.ics", NULL, VCARD("wrong", "x", ""), 403, W("<C:valid-calendar-data/>"));
	reply_free(&r);
	r = expect("PUT", CARDS "wrong.vcf", NULL, EVENT("wrong", "x", "DTSTART:20261225T180000Z\r\n"), 403, W("<CR:valid-address-data/>"));
	reply_free(&r);
	/* an event or task without a UID is not a valid calendar object resource (RFC 4791 4.1) */
	r = expect("PUT", CAL "nouid.ics", NULL,
		"BEGIN:VCALENDAR\r\nVERSION:2.0\r\nPRODID:-//test//EN\r\nBEGIN:VEVENT\r\nDTSTAMP:20261218T000000Z\r\nDTSTART:20261225T180000Z\r\nSUMMARY:x\r\nEND:VEVENT\r\nEND:VCALENDAR\r\n",
		403, W("<C:valid-calendar-object-resource/>"));
	reply_free(&r);
	assert(syncd_store_get(g_store, "nouid", &info) == STORE_ERR_NOT_FOUND);
	r = expect("PUT", CAL "wrong.ics", NULL, "BEGIN:VCALENDAR\r\nBEGIN:VEVENT\r\nUID:x\r\n", 403, W("<C:valid-calendar-data/>"));
	reply_free(&r);
	r = expect("PUT", CAL "wrong.ics", NULL, "just text", 403, W("<C:valid-calendar-data/>"));
	reply_free(&r);
	r = call("PUT", CAL "wrong.ics", NULL, NULL);
	assert(r.status == 400);
	reply_free(&r);
	char *big = malloc(DAV_MAX_RESOURCE_SIZE + 400);
	int n = sprintf(big, "BEGIN:VCALENDAR\r\nBEGIN:VEVENT\r\nUID:big\r\nDESCRIPTION:");
	memset(big + n, 'x', DAV_MAX_RESOURCE_SIZE);
	strcpy(big + n + DAV_MAX_RESOURCE_SIZE, "\r\nEND:VEVENT\r\nEND:VCALENDAR\r\n");
	r = call("PUT", CAL "big.ics", NULL, big);
	assert(r.status == 413 && strstr(r.body, "max-resource-size"));
	reply_free(&r);
	free(big);
	assert(syncd_store_get(g_store, "wrong", &info) == STORE_ERR_NOT_FOUND && syncd_store_get(g_store, "big", &info) == STORE_ERR_NOT_FOUND);

	/* a uid is one item: the same name in another collection is a conflict, not a second copy */
	r = expect("PUT", TASKS "ev1.ics", NULL, TODO("ev1", "clash", ""), 409, W("<C:no-uid-conflict/>"));
	reply_free(&r);
	r = call("GET", TASKS "ev1.ics", NULL, NULL);
	assert(r.status == 404);
	reply_free(&r);

	/* PUT/DELETE on collections; fixed collections */
	r = call("PUT", CAL, NULL, EVENT("x", "x", ""));
	assert(r.status == 405);
	reply_free(&r);
	r = call("DELETE", CAL, NULL, NULL);
	assert(r.status == 403);
	reply_free(&r);
	const char *fixed[] = {"MKCALENDAR", "MKCOL", "MOVE", "COPY", "POST", "LOCK", NULL};
	for (int i = 0; fixed[i]; i++) {
		r = call(fixed[i], HOME "new/", NULL, NULL);
		assert(r.status == 404); /* not even a known place */
		reply_free(&r);
		r = call(fixed[i], CAL, NULL, NULL);
		assert(r.status == 405 && strstr(r.headers, "Allow: "));
		reply_free(&r);
	}
	r = call("BREW", CAL, NULL, NULL);
	assert(r.status == 501);
	reply_free(&r);

	/* DELETE: stale tag refused, then gone, then 404 */
	r = call("DELETE", CAL "ev1.ics", H(im), NULL);
	assert(r.status == 412);
	reply_free(&r);
	snprintf(im, sizeof(im), "If-Match: %s", etag2);
	changed_before = g_changed_calls;
	r = call("DELETE", CAL "ev1.ics", H(im), NULL);
	assert(r.status == 204);
	reply_free(&r);
	assert(g_changed_calls == changed_before + 1);
	r = call("GET", CAL "ev1.ics", NULL, NULL);
	assert(r.status == 404);
	reply_free(&r);
	r = call("DELETE", CAL "ev1.ics", NULL, NULL);
	assert(r.status == 404);
	reply_free(&r);
	assert(syncd_store_get(g_store, "ev1", &info) == STORE_OK && info.deleted); /* a tombstone the device will be told about */
	/* a deleted name can be created again */
	r = expect("PUT", CAL "ev1.ics", H("If-None-Match: *"), EVENT("ev1", "Back again", "DTSTART:20261226T180000Z\r\n"), 201, NULL);
	reply_free(&r);
	r = call("DELETE", CAL "ev1.ics", NULL, NULL);
	assert(r.status == 204);
	reply_free(&r);

	/* resource names that are not valid store ids are mapped, stably, and listed under the mapped name */
	char uid[STORE_UID_SIZE], uid2[STORE_UID_SIZE];
	dav_resource_uid("plain-name.ics", uid);
	assert(!strcmp(uid, "plain-name"));
	dav_resource_uid("no-extension", uid);
	assert(!strcmp(uid, "no-extension"));
	dav_resource_uid("odd name+1%.ics", uid);
	dav_resource_uid("odd name+1%.ics", uid2);
	assert(!strncmp(uid, "x-", 2) && strlen(uid) == 42 && !strcmp(uid, uid2));
	dav_resource_uid("odd name+2%.ics", uid2);
	assert(strcmp(uid, uid2) != 0);
	r = expect("PUT", CAL "odd%20name%2B1%25.ics", NULL, EVENT("odd name+1%", "Odd", "DTSTART:20261226T180000Z\r\n"), 201, NULL);
	reply_free(&r);
	r = expect("GET", CAL "odd%20name%2B1%25.ics", NULL, NULL, 200, W("SUMMARY:Odd"));
	reply_free(&r);
	char mapped[300];
	snprintf(mapped, sizeof(mapped), "%s%s.ics", CAL, uid);
	r = expect("GET", mapped, NULL, NULL, 200, W("SUMMARY:Odd"));
	reply_free(&r);
	r = expect("PROPFIND", CAL, H("Depth: 1"), "<propfind xmlns=\"DAV:\"><prop><getetag/></prop></propfind>", 207, W(mapped));
	reply_free(&r);
	r = call("DELETE", mapped, NULL, NULL);
	assert(r.status == 204);
	reply_free(&r);
}

static void test_device_items(void)
{
	/* items that came from the device are served; ones the codec could not decode are not */
	char uid_ev[STORE_UID_SIZE], uid_raw[STORE_UID_SIZE], uid_c[STORE_UID_SIZE];
	device_put(g_cal, STORE_KIND_CALENDAR, 0x101, EVENT("dev-ev", "From the Jornada", "DTSTART:20261228T150000Z\r\nDTEND:20261228T160000Z\r\n"),
		"From the Jornada", uid_ev);
	device_put(g_cal, STORE_KIND_CALENDAR, 0x102, NULL, NULL, uid_raw);
	device_put(g_cards, STORE_KIND_CONTACTS, 0x201, VCARD("dev-c", "Grace Hopper", "TEL;TYPE=WORK:+1 555 0199\r\n"), "Grace Hopper", uid_c);

	char path[200];
	snprintf(path, sizeof(path), "%s%s.ics", CAL, uid_ev);
	reply_t r = expect("GET", path, NULL, NULL, 200, W("SUMMARY:From the Jornada"));
	reply_free(&r);
	snprintf(path, sizeof(path), "%s%s.ics", CAL, uid_raw);
	r = call("GET", path, NULL, NULL);
	assert(r.status == 404);
	reply_free(&r);
	r = expect("PROPFIND", CAL, H("Depth: 1"), "<propfind xmlns=\"DAV:\"><prop><getetag/><getcontenttype/></prop></propfind>", 207,
		W(uid_ev, "text/calendar; charset=utf-8; component=VEVENT"));
	expect_absent(&r, uid_raw);
	reply_free(&r);

	/* a DAV edit of a device item keeps its device mapping and becomes pending */
	snprintf(path, sizeof(path), "%s%s.vcf", CARDS, uid_c);
	r = expect("PUT", path, NULL, VCARD("dev-c", "Grace Hopper", "TEL;TYPE=WORK:+1 555 0199\r\nNOTE:edited on the host\r\n"), 204, NULL);
	reply_free(&r);
	store_item_info_t info;
	assert(syncd_store_get(g_store, uid_c, &info) == STORE_OK);
	assert(info.pending && info.have_object_id && info.object_id == 0x201 && info.origin == STORE_ORIGIN_DAV && info.have_raw);

	/* the sync engine's view: the work list holds exactly the DAV changes */
	syncd_store_sync_t *sync = NULL;
	assert(syncd_store_sync_begin(g_store, DEV, DEV, 0x1234, STORE_CONFLICT_DEVICE_WINS, &sync) == STORE_OK);
	store_push_t *push = NULL;
	size_t count = 0;
	assert(syncd_store_sync_pending(sync, g_cards, false, &push, &count) == STORE_OK);
	bool saw_update = false, saw_create = false;
	for (size_t i = 0; i < count; i++) {
		if (!strcmp(push[i].item.uid, uid_c) && push[i].op == STORE_PUSH_UPDATE)
			saw_update = true;
		if (!strcmp(push[i].item.uid, "c1") && push[i].op == STORE_PUSH_CREATE)
			saw_create = true;
	}
	assert(saw_update && saw_create);
	free(push);
	syncd_store_sync_abort(sync);
}

static void test_reports(void)
{
	reply_t r;
	/* fixtures: three events (one recurring), two tasks, three contacts (c1 and the device's exist already) */
	const char *puts[][2] = {
		{CAL "r-dinner.ics", EVENT("r-dinner", "Dinner", "DTSTART:20261224T180000Z\r\nDTEND:20261224T190000Z\r\n")},
		{CAL "r-weekly.ics", EVENT("r-weekly", "Standup", "DTSTART:20260105T090000Z\r\nDTEND:20260105T093000Z\r\nRRULE:FREQ=WEEKLY;COUNT=4\r\n")},
		{CAL "r-allday.ics", EVENT("r-allday", "Holiday", "DTSTART;VALUE=DATE:20270301\r\nDTEND;VALUE=DATE:20270302\r\n")},
		{TASKS "r-due.ics", TODO("r-due", "Pay rent", "DUE:20261231T170000Z\r\n")},
		{TASKS "r-someday.ics", TODO("r-someday", "Learn Forth", "")},
		{CARDS "r-alan.vcf", VCARD("r-alan", "Alan Turing", "EMAIL:alan@bletchley.example\r\nNICKNAME:Prof\r\n")},
		{CARDS "r-edsger.vcf", VCARD("r-edsger", "Edsger Dijkstra", "EMAIL:ewd@example.nl\r\n")},
	};
	for (size_t i = 0; i < sizeof(puts) / sizeof(puts[0]); i++) {
		r = call("PUT", puts[i][0], NULL, puts[i][1]);
		assert(r.status == 201);
		reply_free(&r);
	}

#define CQ_OPEN "<C:calendar-query xmlns:D=\"DAV:\" xmlns:C=\"urn:ietf:params:xml:ns:caldav\"><D:prop><D:getetag/><C:calendar-data/></D:prop><C:filter><C:comp-filter name=\"VCALENDAR\">"
#define CQ_CLOSE "</C:comp-filter></C:filter></C:calendar-query>"
	/* everything of the component, with data */
	r = expect("REPORT", CAL, H("Depth: 1"), CQ_OPEN "<C:comp-filter name=\"VEVENT\"/>" CQ_CLOSE, 207,
		W("r-dinner.ics", "r-weekly.ics", "r-allday.ics", "SUMMARY:Dinner&#13;\n", "<D:getetag>\""));
	reply_free(&r);
	/* a task query against the event calendar finds nothing (Thunderbird asks every calendar for both) */
	r = expect("REPORT", CAL, H("Depth: 1"), CQ_OPEN "<C:comp-filter name=\"VTODO\"/>" CQ_CLOSE, 207, NULL);
	assert(count_of(r.body, "<D:response>") == 0);
	reply_free(&r);
	r = expect("REPORT", TASKS, H("Depth: 1"), CQ_OPEN "<C:comp-filter name=\"VTODO\"/>" CQ_CLOSE, 207, W("r-due.ics", "r-someday.ics", "td1.ics"));
	expect_absent(&r, "r-dinner");
	reply_free(&r);
	r = expect("REPORT", TASKS, H("Depth: 1"), CQ_OPEN "<C:comp-filter name=\"VEVENT\"/>" CQ_CLOSE, 207, NULL);
	assert(count_of(r.body, "<D:response>") == 0);
	reply_free(&r);

	/* time ranges */
	r = expect("REPORT", CAL, NULL, CQ_OPEN "<C:comp-filter name=\"VEVENT\"><C:time-range start=\"20261224T000000Z\" end=\"20261225T000000Z\"/></C:comp-filter>" CQ_CLOSE,
		207, W("r-dinner.ics"));
	assert(count_of(r.body, "<D:response>") == 1);
	reply_free(&r);
	r = expect("REPORT", CAL, NULL, CQ_OPEN "<C:comp-filter name=\"VEVENT\"><C:time-range start=\"20260119T000000Z\" end=\"20260120T000000Z\"/></C:comp-filter>" CQ_CLOSE,
		207, W("r-weekly.ics"));
	assert(count_of(r.body, "<D:response>") == 1);
	reply_free(&r);
	r = expect("REPORT", CAL, NULL, CQ_OPEN "<C:comp-filter name=\"VEVENT\"><C:time-range start=\"20260209T000000Z\" end=\"20260210T000000Z\"/></C:comp-filter>" CQ_CLOSE,
		207, NULL);
	assert(count_of(r.body, "<D:response>") == 0);
	reply_free(&r);
	/* open-ended start only (DAVx5 "events from 90 days ago on") */
	r = expect("REPORT", CAL, NULL, CQ_OPEN "<C:comp-filter name=\"VEVENT\"><C:time-range start=\"20270101T000000Z\"/></C:comp-filter>" CQ_CLOSE,
		207, W("r-allday.ics"));
	expect_absent(&r, "r-dinner");
	expect_absent(&r, "r-weekly");
	reply_free(&r);
	r = expect("REPORT", TASKS, NULL, CQ_OPEN "<C:comp-filter name=\"VTODO\"><C:time-range start=\"20270601T000000Z\" end=\"20270701T000000Z\"/></C:comp-filter>" CQ_CLOSE,
		207, W("r-someday.ics")); /* an undated task matches any range; the two with a due date in 2026 do not */
	expect_absent(&r, "td1.ics");
	expect_absent(&r, "r-due.ics");
	reply_free(&r);
	/* bad time-range */
	r = call("REPORT", CAL, NULL, CQ_OPEN "<C:comp-filter name=\"VEVENT\"><C:time-range start=\"yesterday\"/></C:comp-filter>" CQ_CLOSE);
	assert(r.status == 400 && strstr(r.body, "valid-filter"));
	reply_free(&r);
	r = call("REPORT", CAL, NULL, "<C:calendar-query xmlns:D=\"DAV:\" xmlns:C=\"urn:ietf:params:xml:ns:caldav\"><D:prop><D:getetag/></D:prop></C:calendar-query>");
	assert(r.status == 400);
	reply_free(&r);
	/* property filters */
	r = expect("REPORT", CAL, NULL, CQ_OPEN "<C:comp-filter name=\"VEVENT\"><C:prop-filter name=\"SUMMARY\"><C:text-match>stand</C:text-match></C:prop-filter></C:comp-filter>" CQ_CLOSE,
		207, W("r-weekly.ics"));
	assert(count_of(r.body, "<D:response>") == 1);
	reply_free(&r);
	r = expect("REPORT", CAL, NULL, CQ_OPEN "<C:comp-filter name=\"VEVENT\"><C:prop-filter name=\"RRULE\"><C:is-not-defined/></C:prop-filter></C:comp-filter>" CQ_CLOSE,
		207, W("r-dinner.ics", "r-allday.ics"));
	expect_absent(&r, "r-weekly");
	reply_free(&r);
	/* open tasks only (the query task apps send) */
	r = call("PUT", TASKS "r-done.ics", NULL, TODO("r-done", "Done thing", "STATUS:COMPLETED\r\nCOMPLETED:20261201T000000Z\r\n"));
	assert(r.status == 201);
	reply_free(&r);
	r = expect("REPORT", TASKS, NULL, CQ_OPEN "<C:comp-filter name=\"VTODO\"><C:prop-filter name=\"COMPLETED\"><C:is-not-defined/></C:prop-filter>"
		"<C:prop-filter name=\"STATUS\"><C:text-match negate-condition=\"yes\">CANCELLED</C:text-match></C:prop-filter></C:comp-filter>" CQ_CLOSE,
		207, W("r-due.ics", "r-someday.ics", "td1.ics")); /* tasks without a STATUS line count as open */
	expect_absent(&r, "r-done");
	reply_free(&r);

	/* multiget: found, missing, foreign, absolute URL, and an escaped href */
	r = expect("REPORT", CAL, NULL,
		"<C:calendar-multiget xmlns:D=\"DAV:\" xmlns:C=\"urn:ietf:params:xml:ns:caldav\"><D:prop><D:getetag/><C:calendar-data/></D:prop>"
		"<D:href>" CAL "r-dinner.ics</D:href><D:href>" CAL "gone.ics</D:href><D:href>" TASKS "r-due.ics</D:href>"
		"<D:href>http://pi.local:8008" CAL "r-weekly.ics</D:href><D:href>/dav/devices/Jornada 720/calendar/r-allday.ics</D:href>"
		"<D:href>/somewhere/else.ics</D:href></C:calendar-multiget>",
		207, W("SUMMARY:Dinner", "SUMMARY:Standup", "SUMMARY:Holiday",
			"<D:href>" CAL "gone.ics</D:href><D:status>HTTP/1.1 404 Not Found</D:status>",
			"<D:href>" TASKS "r-due.ics</D:href><D:status>HTTP/1.1 404 Not Found</D:status>",
			"<D:href>/somewhere/else.ics</D:href><D:status>HTTP/1.1 404 Not Found</D:status>"));
	expect_absent(&r, "Pay rent");
	assert(count_of(r.body, "<D:response>") == 6);
	reply_free(&r);

	/* address book */
#define AQ_OPEN "<A:addressbook-query xmlns:D=\"DAV:\" xmlns:A=\"urn:ietf:params:xml:ns:carddav\"><D:prop><D:getetag/><A:address-data/></D:prop>"
	r = expect("REPORT", CARDS, H("Depth: 1"), AQ_OPEN "</A:addressbook-query>", 207, W("FN:Alan Turing", "FN:Edsger Dijkstra", "FN:Ada Lovelace", "FN:Grace Hopper"));
	reply_free(&r);
	r = expect("REPORT", CARDS, NULL, AQ_OPEN "<A:filter><A:prop-filter name=\"FN\"><A:text-match collation=\"i;unicode-casemap\" match-type=\"contains\">turing</A:text-match></A:prop-filter></A:filter></A:addressbook-query>",
		207, W("FN:Alan Turing"));
	assert(count_of(r.body, "<D:response>") == 1);
	reply_free(&r);
	/* anyof across properties (a search box: name or e-mail or nickname) */
	r = expect("REPORT", CARDS, NULL, AQ_OPEN "<A:filter test=\"anyof\">"
		"<A:prop-filter name=\"FN\"><A:text-match match-type=\"starts-with\">eds</A:text-match></A:prop-filter>"
		"<A:prop-filter name=\"NICKNAME\"><A:text-match match-type=\"equals\">prof</A:text-match></A:prop-filter></A:filter></A:addressbook-query>",
		207, W("FN:Alan Turing", "FN:Edsger Dijkstra"));
	assert(count_of(r.body, "<D:response>") == 2);
	reply_free(&r);
	r = expect("REPORT", CARDS, NULL, AQ_OPEN "<A:filter test=\"allof\">"
		"<A:prop-filter name=\"EMAIL\"><A:text-match match-type=\"ends-with\">.example</A:text-match></A:prop-filter>"
		"<A:prop-filter name=\"NICKNAME\"><A:is-not-defined/></A:prop-filter></A:filter></A:addressbook-query>",
		207, NULL);
	assert(count_of(r.body, "<D:response>") == 0); /* only Alan has a .example address, and he has a nickname */
	reply_free(&r);
	/* limit */
	r = expect("REPORT", CARDS, NULL, AQ_OPEN "<A:limit><A:nresults>2</A:nresults></A:limit></A:addressbook-query>", 207,
		W("507 Insufficient Storage", "<D:number-of-matches-within-limits/>"));
	assert(count_of(r.body, "<A:address-data") == 0 && count_of(r.body, "<CR:address-data>") == 2);
	reply_free(&r);
	r = expect("REPORT", CARDS, NULL,
		"<A:addressbook-multiget xmlns:D=\"DAV:\" xmlns:A=\"urn:ietf:params:xml:ns:carddav\"><D:prop><D:getetag/><A:address-data/></D:prop>"
		"<D:href>" CARDS "r-alan.vcf</D:href></A:addressbook-multiget>", 207, W("FN:Alan Turing"));
	reply_free(&r);

	/* reports the collection does not have, and reports on non-collections */
	r = call("REPORT", CARDS, NULL, CQ_OPEN "<C:comp-filter name=\"VEVENT\"/>" CQ_CLOSE);
	assert(r.status == 403 && strstr(r.body, "supported-report"));
	reply_free(&r);
	r = call("REPORT", CAL, NULL, AQ_OPEN "</A:addressbook-query>");
	assert(r.status == 403);
	reply_free(&r);
	r = call("REPORT", CAL, NULL, "<C:free-busy-query xmlns:C=\"urn:ietf:params:xml:ns:caldav\"><C:time-range start=\"20260101T000000Z\" end=\"20260201T000000Z\"/></C:free-busy-query>");
	assert(r.status == 403);
	reply_free(&r);
	r = call("REPORT", HOME, NULL, "<D:sync-collection xmlns:D=\"DAV:\"><D:sync-token/><D:prop><D:getetag/></D:prop></D:sync-collection>");
	assert(r.status == 403);
	reply_free(&r);
	r = call("REPORT", CAL, NULL, NULL);
	assert(r.status == 400);
	reply_free(&r);
}

/* Pulls the text of the single <D:sync-token> from a multistatus. */
static void token_of(const reply_t *r, char out[160])
{
	const char *p = strstr(r->body, "<D:sync-token>");
	assert(p);
	p += 14;
	const char *e = strstr(p, "</D:sync-token>");
	assert(e && (size_t)(e - p) < 160);
	memcpy(out, p, (size_t)(e - p));
	out[e - p] = '\0';
}

static reply_t sync_report(const char *collection, const char *token, const char *extra, int status)
{
	char body[600];
	snprintf(body, sizeof(body), "<D:sync-collection xmlns:D=\"DAV:\"><D:sync-token>%s</D:sync-token><D:sync-level>1</D:sync-level>"
		"<D:prop><D:getetag/></D:prop>%s</D:sync-collection>", token, extra ? extra : "");
	reply_t r = call("REPORT", collection, NULL, body);
	if (r.status != status)
		fail_reply("sync-collection status", "REPORT", collection, &r);
	return r;
}

static void test_sync_collection(void)
{
	char t0[160], t1[160], t2[160], ctag0[200];
	/* the token a PROPFIND advertises is the one sync-collection hands out */
	reply_t r = expect("PROPFIND", TASKS, H("Depth: 0"), "<propfind xmlns=\"DAV:\" xmlns:CS=\"http://calendarserver.org/ns/\"><prop><sync-token/><CS:getctag/></prop></propfind>", 207, NULL);
	token_of(&r, t0);
	const char *ct = strstr(r.body, "<CS:getctag>");
	snprintf(ctag0, sizeof(ctag0), "%.60s", ct);
	reply_free(&r);

	/* initial sync: every live item, no tombstones, same token */
	r = sync_report(TASKS, "", NULL, 207);
	assert(strstr(r.body, "td1.ics") && strstr(r.body, "r-due.ics") && strstr(r.body, "r-someday.ics") && strstr(r.body, "r-done.ics"));
	assert(count_of(r.body, "404 Not Found") == 0);
	token_of(&r, t1);
	assert(!strcmp(t0, t1));
	reply_free(&r);

	/* nothing changed: an empty answer and the same token */
	r = sync_report(TASKS, t1, NULL, 207);
	assert(count_of(r.body, "<D:response>") == 0);
	token_of(&r, t2);
	assert(!strcmp(t1, t2));
	reply_free(&r);

	/* one edit, one new, one delete */
	reply_t p = call("PUT", TASKS "td1.ics", NULL, TODO("td1", "Buy film today", "STATUS:NEEDS-ACTION\r\n"));
	assert(p.status == 204);
	reply_free(&p);
	p = call("PUT", TASKS "s-new.ics", NULL, TODO("s-new", "Brand new", ""));
	assert(p.status == 201);
	reply_free(&p);
	p = call("DELETE", TASKS "r-done.ics", NULL, NULL);
	assert(p.status == 204);
	reply_free(&p);
	r = sync_report(TASKS, t1, NULL, 207);
	assert(count_of(r.body, "<D:response>") == 3);
	assert(strstr(r.body, "td1.ics</D:href><D:propstat>") && strstr(r.body, "s-new.ics</D:href><D:propstat>"));
	assert(strstr(r.body, "<D:href>" TASKS "r-done.ics</D:href><D:status>HTTP/1.1 404 Not Found</D:status>"));
	token_of(&r, t2);
	assert(strcmp(t1, t2) != 0);
	reply_free(&r);
	/* ctag moved too */
	r = expect("PROPFIND", TASKS, H("Depth: 0"), "<propfind xmlns=\"DAV:\" xmlns:CS=\"http://calendarserver.org/ns/\"><prop><CS:getctag/></prop></propfind>", 207, NULL);
	assert(strncmp(strstr(r.body, "<CS:getctag>"), ctag0, strlen(ctag0)) != 0);
	reply_free(&r);
	/* a change in another collection does not disturb this one */
	p = call("PUT", CAL "s-other.ics", NULL, EVENT("s-other", "Elsewhere", "DTSTART:20261229T100000Z\r\n"));
	assert(p.status == 201);
	reply_free(&p);
	r = sync_report(TASKS, t2, NULL, 207);
	assert(count_of(r.body, "<D:response>") == 0);
	reply_free(&r);

	/* a device-side change shows up for DAV clients the same way */
	char dev_uid[STORE_UID_SIZE];
	device_put(g_tasks, STORE_KIND_TASKS, 0x301, TODO("dev-task", "Typed on the Jornada", ""), "Typed on the Jornada", dev_uid);
	r = sync_report(TASKS, t2, NULL, 207);
	assert(count_of(r.body, "<D:response>") == 1 && strstr(r.body, dev_uid));
	reply_free(&r);

	/* paging with a limit: walk the whole history two at a time and see every live item exactly once */
	char token[160] = "";
	int seen_live = 0, pages = 0;
	for (;;) {
		r = sync_report(TASKS, token, "<D:limit><D:nresults>2</D:nresults></D:limit>", 207);
		seen_live += count_of(r.body, "<D:propstat>");
		bool more = strstr(r.body, "507 Insufficient Storage") != NULL;
		token_of(&r, token);
		reply_free(&r);
		pages++;
		assert(pages < 20);
		if (!more)
			break;
	}
	r = sync_report(TASKS, "", NULL, 207);
	assert(seen_live == count_of(r.body, "<D:propstat>") && pages > 1);
	reply_free(&r);

	/* tokens that are not ours, are for another collection, or are from the future are refused: the client starts over */
	const char *bad[] = {"garbage", "http://example.org/sync/1", DAV_SYNC_TOKEN_PREFIX "abc", DAV_SYNC_TOKEN_PREFIX "1/2/3",
		DAV_SYNC_TOKEN_PREFIX "999999/1", NULL};
	for (int i = 0; bad[i]; i++) {
		r = sync_report(TASKS, bad[i], NULL, 403);
		assert(strstr(r.body, "<D:valid-sync-token/>"));
		reply_free(&r);
	}
	char future[160];
	snprintf(future, sizeof(future), DAV_SYNC_TOKEN_PREFIX "%lld/99999999", (long long)g_tasks);
	r = sync_report(TASKS, future, NULL, 403);
	reply_free(&r);
	char cal_token[160];
	r = sync_report(CAL, "", NULL, 207);
	token_of(&r, cal_token);
	reply_free(&r);
	r = sync_report(TASKS, cal_token, NULL, 403); /* the calendar's token on the task list */
	reply_free(&r);
	r = call("REPORT", TASKS, NULL, "<D:sync-collection xmlns:D=\"DAV:\"><D:sync-token/><D:sync-level>infinite</D:sync-level><D:prop><D:getetag/></D:prop></D:sync-collection>");
	assert(r.status == 403);
	reply_free(&r);
}

static void test_auth_and_roles(void)
{
	/* no credentials, wrong password, unknown user, another scheme: 401 with a challenge, and nothing leaks */
	const char *creds[] = {NULL, AUTH_WRONG, "Basic bm9ib2R5Om9wZW4gc2VzYW1l" /* nobody:open sesame */, "Bearer abc", "Basic", NULL};
	for (int i = 0; i < 5; i++) {
		reply_t r = call_as(g_srv, creds[i], "PROPFIND", "/dav/", NULL, NULL);
		assert(r.status == 401 && strstr(r.headers, "WWW-Authenticate: Basic realm=\"Syncd\", charset=\"UTF-8\"\r\n"));
		assert(!strstr(r.body, "principals") && !strstr(r.body, "Jornada"));
		reply_free(&r);
		r = call_as(g_srv, creds[i], "GET", CARDS "c1.vcf", NULL, NULL);
		assert(r.status == 401 && !strstr(r.body, "Ada"));
		reply_free(&r);
		r = call_as(g_srv, creds[i], "PUT", CAL "intruder.ics", NULL, EVENT("intruder", "x", "DTSTART:20261226T180000Z\r\n"));
		assert(r.status == 401);
		reply_free(&r);
		r = call_as(g_srv, creds[i], "OPTIONS", "/dav/", NULL, NULL);
		assert(r.status == 401);
		reply_free(&r);
	}
	store_item_info_t info;
	assert(syncd_store_get(g_store, "intruder", &info) == STORE_ERR_NOT_FOUND);

	/* the read-only user reads everything and changes nothing */
	reply_t r = call_as(g_srv, AUTH_GUEST, "PROPFIND", "/dav/", H("Depth: 0"), "<propfind xmlns=\"DAV:\"><prop><current-user-principal/></prop></propfind>");
	assert(r.status == 207 && strstr(r.body, "/dav/principals/guest/"));
	reply_free(&r);
	r = call_as(g_srv, AUTH_GUEST, "GET", CARDS "c1.vcf", NULL, NULL);
	assert(r.status == 200 && strstr(r.body, "Ada"));
	reply_free(&r);
	r = call_as(g_srv, AUTH_GUEST, "PROPFIND", CAL, H("Depth: 0"), "<propfind xmlns=\"DAV:\"><prop><current-user-privilege-set/></prop></propfind>");
	assert(r.status == 207 && strstr(r.body, "<D:read/>") && !strstr(r.body, "write-content") && !strstr(r.body, "<D:bind/>"));
	reply_free(&r);
	r = call_as(g_srv, AUTH_GUEST, "PUT", CAL "guest.ics", NULL, EVENT("guest", "x", "DTSTART:20261226T180000Z\r\n"));
	assert(r.status == 403 && strstr(r.body, "need-privileges"));
	reply_free(&r);
	r = call_as(g_srv, AUTH_GUEST, "DELETE", CARDS "c1.vcf", NULL, NULL);
	assert(r.status == 403);
	reply_free(&r);
	assert(syncd_store_get(g_store, "guest", &info) == STORE_ERR_NOT_FOUND);
	assert(syncd_store_get(g_store, "c1", &info) == STORE_OK && !info.deleted);
	r = call_as(g_srv, AUTH_GUEST, "PROPFIND", "/dav/principals/nana/", NULL, NULL);
	assert(r.status == 404);
	reply_free(&r);

	/* PROPPATCH (colour, name): understood, refused per property, nothing stored */
	r = expect("PROPPATCH", CAL, NULL,
		"<D:propertyupdate xmlns:D=\"DAV:\" xmlns:I=\"http://apple.com/ns/ical/\"><D:set><D:prop><I:calendar-color>#FF0000FF</I:calendar-color>"
		"<D:displayname>Mine</D:displayname></D:prop></D:set></D:propertyupdate>",
		207, W("403 Forbidden", "<calendar-color xmlns=\"http://apple.com/ns/ical/\"/>", "<D:displayname/>"));
	reply_free(&r);

	/* a server configured read_only turns every user into a reader; auth none refuses a non-loopback bind */
	char err[300];
	dav_config_t cfg;
	dav_config_defaults(&cfg);
	snprintf(cfg.users_file, sizeof(cfg.users_file), "%s/users", g_dir);
	cfg.read_only = true;
	dav_server_options_t opt = {.store = g_store, .config = &cfg};
	dav_server_t *ro = dav_server_create(&opt, err, sizeof(err));
	assert(ro);
	r = call_as(ro, AUTH_NANA, "PUT", CAL "ro.ics", NULL, EVENT("ro", "x", "DTSTART:20261226T180000Z\r\n"));
	assert(r.status == 403);
	reply_free(&r);
	r = call_as(ro, AUTH_NANA, "GET", CARDS "c1.vcf", NULL, NULL);
	assert(r.status == 200);
	reply_free(&r);
	dav_server_stop(ro);

	dav_config_defaults(&cfg);
	cfg.auth = DAV_AUTH_NONE;
	snprintf(cfg.bind, sizeof(cfg.bind), "0.0.0.0");
	assert(!dav_server_create(&opt, err, sizeof(err)) && strstr(err, "loopback"));
	snprintf(cfg.bind, sizeof(cfg.bind), "127.0.0.1");
	dav_server_t *open = dav_server_create(&opt, err, sizeof(err));
	assert(open);
	r = call_as(open, NULL, "PROPFIND", "/dav/", H("Depth: 0"), "<propfind xmlns=\"DAV:\"><prop><current-user-principal/></prop></propfind>");
	assert(r.status == 207 && strstr(r.body, "/dav/principals/anonymous/"));
	reply_free(&r);
	dav_server_stop(open);

	/* another base path, including the server root */
	dav_config_defaults(&cfg);
	cfg.auth = DAV_AUTH_NONE;
	snprintf(cfg.base_path, sizeof(cfg.base_path), "/syncd/dav");
	dav_server_t *moved = dav_server_create(&opt, err, sizeof(err));
	assert(moved);
	r = call_as(moved, NULL, "PROPFIND", "/syncd/dav/devices/Jornada%20720/calendar/", H("Depth: 0"), NULL);
	assert(r.status == 207 && strstr(r.body, "<D:href>/syncd/dav/devices/Jornada%20720/calendar/</D:href>"));
	reply_free(&r);
	r = call_as(moved, NULL, "PROPFIND", CAL, H("Depth: 0"), NULL);
	assert(r.status == 404);
	reply_free(&r);
	r = call_as(moved, NULL, "GET", "/.well-known/caldav", NULL, NULL);
	assert(r.status == 301 && strstr(r.headers, "Location: /syncd/dav/\r\n"));
	reply_free(&r);
	dav_server_stop(moved);
	cfg.base_path[0] = '\0';
	dav_server_t *rooted = dav_server_create(&opt, err, sizeof(err));
	assert(rooted);
	r = call_as(rooted, NULL, "PROPFIND", "/devices/Jornada%20720/", H("Depth: 0"), NULL);
	assert(r.status == 207 && strstr(r.body, "<D:href>/devices/Jornada%20720/</D:href>"));
	reply_free(&r);
	dav_server_stop(rooted);
}

/* ---- request corpus: bodies in the shapes real clients send ---- */

typedef struct {
	const char *client;
	const char *method, *target, *depth;
	const char *body;
	int status;
	const char *want[6];
} corpus_t;

static const corpus_t g_corpus[] = {
	/* DAVx5 (at.bitfire.dav4jvm): default namespace DAV:, CAL/CARD prefixes on the root */
	{"DAVx5 service detection", "PROPFIND", "/dav/", "0",
		"<?xml version='1.0' encoding='UTF-8' ?><propfind xmlns=\"DAV:\" xmlns:CAL=\"urn:ietf:params:xml:ns:caldav\" xmlns:CARD=\"urn:ietf:params:xml:ns:carddav\">"
		"<prop><current-user-principal /></prop></propfind>",
		207, {"<D:current-user-principal><D:href>/dav/principals/nana/</D:href>"}},
	{"DAVx5 principal", "PROPFIND", "/dav/principals/nana/", "0",
		"<?xml version='1.0' encoding='UTF-8' ?><propfind xmlns=\"DAV:\" xmlns:CAL=\"urn:ietf:params:xml:ns:caldav\" xmlns:CARD=\"urn:ietf:params:xml:ns:carddav\">"
		"<prop><CARD:addressbook-home-set /><CAL:calendar-home-set /><CAL:calendar-user-address-set /><group-membership /><displayname /><resourcetype /></prop></propfind>",
		207, {"<CR:addressbook-home-set><D:href>" HOME, "<C:calendar-home-set><D:href>" HOME, "<D:principal/>"}},
	{"DAVx5 home set listing", "PROPFIND", HOME, "1",
		"<?xml version='1.0' encoding='UTF-8' ?><propfind xmlns=\"DAV:\" xmlns:CAL=\"urn:ietf:params:xml:ns:caldav\" xmlns:CARD=\"urn:ietf:params:xml:ns:carddav\" xmlns:CS=\"http://calendarserver.org/ns/\" xmlns:ICAL=\"http://apple.com/ns/ical/\">"
		"<prop><resourcetype /><displayname /><current-user-privilege-set /><owner /><CARD:addressbook-description /><CAL:calendar-description />"
		"<ICAL:calendar-color /><CAL:calendar-timezone /><CAL:supported-calendar-component-set /><CS:source /><supported-report-set /></prop></propfind>",
		207, {"<C:comp name=\"VTODO\"/>", "<CR:addressbook/>", "<D:write-content/>", "<D:owner><D:href>/dav/principals/nana/</D:href></D:owner>",
			"<calendar-color xmlns=\"http://apple.com/ns/ical/\"/>", "Contacts on Jornada 720"}},
	{"DAVx5 collection state", "PROPFIND", CAL, "0",
		"<?xml version='1.0' encoding='UTF-8' ?><propfind xmlns=\"DAV:\" xmlns:CS=\"http://calendarserver.org/ns/\"><prop><CS:getctag /><sync-token /></prop></propfind>",
		207, {"<CS:getctag>", "<D:sync-token>" DAV_SYNC_TOKEN_PREFIX}},
	{"DAVx5 initial sync-collection", "REPORT", CAL, "0",
		"<?xml version='1.0' encoding='UTF-8' ?><sync-collection xmlns=\"DAV:\"><sync-token /><sync-level>1</sync-level><prop><getetag /></prop></sync-collection>",
		207, {"r-dinner.ics", "<D:getetag>\"", "<D:sync-token>"}},
	{"DAVx5 event listing by time", "REPORT", CAL, "1",
		"<?xml version='1.0' encoding='UTF-8' ?><CAL:calendar-query xmlns=\"DAV:\" xmlns:CAL=\"urn:ietf:params:xml:ns:caldav\"><prop><getetag /></prop>"
		"<CAL:filter><CAL:comp-filter name=\"VCALENDAR\"><CAL:comp-filter name=\"VEVENT\"><CAL:time-range start=\"20260920T000000Z\" /></CAL:comp-filter></CAL:comp-filter></CAL:filter></CAL:calendar-query>",
		207, {"r-dinner.ics", "r-allday.ics"}},
	{"DAVx5 download", "REPORT", CAL, "0",
		"<?xml version='1.0' encoding='UTF-8' ?><CAL:calendar-multiget xmlns=\"DAV:\" xmlns:CAL=\"urn:ietf:params:xml:ns:caldav\"><prop><getetag /><CAL:calendar-data /></prop>"
		"<href>" CAL "r-dinner.ics</href><href>" CAL "r-weekly.ics</href></CAL:calendar-multiget>",
		207, {"SUMMARY:Dinner", "RRULE:FREQ=WEEKLY;COUNT=4"}},
	{"DAVx5 contacts listing", "PROPFIND", CARDS, "1",
		"<?xml version='1.0' encoding='UTF-8' ?><propfind xmlns=\"DAV:\"><prop><resourcetype /><getetag /></prop></propfind>",
		207, {"r-alan.vcf", "<D:resourcetype></D:resourcetype>", "<D:resourcetype><D:collection/><CR:addressbook/></D:resourcetype>"}},
	{"DAVx5 contacts download (asks for vCard 4.0, gets what the book holds)", "REPORT", CARDS, "0",
		"<?xml version='1.0' encoding='UTF-8' ?><CARD:addressbook-multiget xmlns=\"DAV:\" xmlns:CARD=\"urn:ietf:params:xml:ns:carddav\"><prop><getetag />"
		"<CARD:address-data content-type=\"text/vcard\" version=\"4.0\" /></prop><href>" CARDS "r-alan.vcf</href></CARD:addressbook-multiget>",
		207, {"FN:Alan Turing", "VERSION:3.0"}},
	{"DAVx5 supported address data", "PROPFIND", CARDS, "0",
		"<?xml version='1.0' encoding='UTF-8' ?><propfind xmlns=\"DAV:\" xmlns:CARD=\"urn:ietf:params:xml:ns:carddav\"><prop><CARD:supported-address-data /><CARD:max-resource-size /></prop></propfind>",
		207, {"<CR:address-data-type content-type=\"text/vcard\" version=\"3.0\"/>", "<CR:max-resource-size>1048576"}},

	/* Thunderbird (CalDAV calendar provider, CardDAV address book): D:/C: prefixes */
	{"Thunderbird detection", "PROPFIND", CAL, "0",
		"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<D:propfind xmlns:D=\"DAV:\" xmlns:CS=\"http://calendarserver.org/ns/\" xmlns:C=\"urn:ietf:params:xml:ns:caldav\"><D:prop>"
		"<D:resourcetype/><D:owner/><D:current-user-principal/><D:current-user-privilege-set/><D:supported-report-set/><C:supported-calendar-component-set/><CS:getctag/></D:prop></D:propfind>",
		207, {"<C:calendar/>", "<C:comp name=\"VEVENT\"/>", "<D:sync-collection/>", "<C:calendar-multiget/>"}},
	{"Thunderbird principal properties", "PROPFIND", "/dav/principals/nana/", "0",
		"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<D:propfind xmlns:D=\"DAV:\" xmlns:C=\"urn:ietf:params:xml:ns:caldav\" xmlns:CS=\"http://calendarserver.org/ns/\"><D:prop>"
		"<C:calendar-home-set/><C:calendar-user-address-set/><C:schedule-inbox-URL/><C:schedule-outbox-URL/></D:prop></D:propfind>",
		207, {"<C:calendar-home-set>", "<C:schedule-inbox-URL/>", "404 Not Found"}},
	{"Thunderbird full sync (WebDAV sync)", "REPORT", CAL, "1",
		"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<sync-collection xmlns=\"DAV:\"><sync-token/><sync-level>1</sync-level><prop><getcontenttype/><getetag/></prop></sync-collection>",
		207, {"text/calendar; charset=utf-8; component=VEVENT", "<D:sync-token>"}},
	{"Thunderbird etag listing", "PROPFIND", CAL, "1",
		"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<D:propfind xmlns:D=\"DAV:\"><D:prop><D:getcontenttype/><D:resourcetype/><D:getetag/></D:prop></D:propfind>",
		207, {"r-weekly.ics", "<D:getetag>\""}},
	{"Thunderbird multiget", "REPORT", TASKS, "1",
		"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<C:calendar-multiget xmlns:D=\"DAV:\" xmlns:C=\"urn:ietf:params:xml:ns:caldav\"><D:prop><D:getetag/><C:calendar-data/></D:prop>"
		"<D:href>" TASKS "r-due.ics</D:href></C:calendar-multiget>",
		207, {"BEGIN:VTODO", "SUMMARY:Pay rent"}},
	{"Thunderbird address book sync", "REPORT", CARDS, "1",
		"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<sync-collection xmlns=\"DAV:\"><sync-token/><sync-level>1</sync-level><prop><getetag/></prop></sync-collection>",
		207, {"r-edsger.vcf"}},
	{"Thunderbird address book detection", "PROPFIND", HOME, "1",
		"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<propfind xmlns=\"DAV:\" xmlns:card=\"urn:ietf:params:xml:ns:carddav\" xmlns:cs=\"http://calendarserver.org/ns/\"><prop>"
		"<resourcetype/><displayname/><current-user-privilege-set/><cs:getctag/></prop></propfind>",
		207, {"<CR:addressbook/>", "Jornada 720 Contacts"}},

	/* Apple Calendar / Contacts (dataaccessd): A: prefix per element, long property lists, Brief header */
	{"Apple principal lookup at the server root", "PROPFIND", "/", "0",
		"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<A:propfind xmlns:A=\"DAV:\"><A:prop><A:current-user-principal/><A:principal-URL/><A:resourcetype/></A:prop></A:propfind>",
		207, {"<D:href>/</D:href>", "<D:current-user-principal><D:href>/dav/principals/nana/</D:href>", "<D:principal-URL/>"}},
	{"Apple principal properties", "PROPFIND", "/dav/principals/nana/", "0",
		"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<A:propfind xmlns:A=\"DAV:\"><A:prop><B:calendar-home-set xmlns:B=\"urn:ietf:params:xml:ns:caldav\"/>"
		"<B:calendar-user-address-set xmlns:B=\"urn:ietf:params:xml:ns:caldav\"/><A:current-user-principal/><A:displayname/>"
		"<C:dropbox-home-URL xmlns:C=\"http://calendarserver.org/ns/\"/><C:email-address-set xmlns:C=\"http://calendarserver.org/ns/\"/>"
		"<C:notification-URL xmlns:C=\"http://calendarserver.org/ns/\"/><A:principal-collection-set/><A:principal-URL/><A:resource-id/>"
		"<B:schedule-inbox-URL xmlns:B=\"urn:ietf:params:xml:ns:caldav\"/><B:schedule-outbox-URL xmlns:B=\"urn:ietf:params:xml:ns:caldav\"/><A:supported-report-set/></A:prop></A:propfind>",
		207, {"<C:calendar-home-set><D:href>" HOME, "<D:principal-collection-set><D:href>/dav/principals/</D:href>", "<CS:email-address-set/>", "<D:resource-id/>"}},
	{"Apple calendar home listing", "PROPFIND", HOME, "1",
		"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<A:propfind xmlns:A=\"DAV:\"><A:prop><A:add-member/><C:allowed-sharing-modes xmlns:C=\"http://calendarserver.org/ns/\"/>"
		"<D:calendar-color xmlns:D=\"http://apple.com/ns/ical/\"/><B:calendar-description xmlns:B=\"urn:ietf:params:xml:ns:caldav\"/>"
		"<D:calendar-order xmlns:D=\"http://apple.com/ns/ical/\"/><B:calendar-timezone xmlns:B=\"urn:ietf:params:xml:ns:caldav\"/><A:current-user-privilege-set/>"
		"<A:displayname/><C:getctag xmlns:C=\"http://calendarserver.org/ns/\"/><A:owner/><A:quota-available-bytes/><A:resourcetype/>"
		"<B:supported-calendar-component-set xmlns:B=\"urn:ietf:params:xml:ns:caldav\"/><A:supported-report-set/><A:sync-token/></A:prop></A:propfind>",
		207, {"<C:calendar/>", "<D:sync-token>", "<CS:getctag>", "<D:add-member/>", "<D:quota-available-bytes/>"}},
	{"Apple ctag + etag listing", "PROPFIND", CAL, "1",
		"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<A:propfind xmlns:A=\"DAV:\"><A:prop><A:getcontenttype/><A:getetag/></A:prop></A:propfind>",
		207, {"r-allday.ics", "text/calendar"}},
	{"Apple contacts multiget", "REPORT", CARDS, "1",
		"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<F:addressbook-multiget xmlns:F=\"urn:ietf:params:xml:ns:carddav\"><A:prop xmlns:A=\"DAV:\"><A:getetag/><F:address-data/></A:prop>"
		"<A:href xmlns:A=\"DAV:\">" CARDS "r-alan.vcf</A:href><A:href xmlns:A=\"DAV:\">" CARDS "r-edsger.vcf</A:href></F:addressbook-multiget>",
		207, {"FN:Alan Turing", "FN:Edsger Dijkstra"}},
	{"Apple sync-collection with a limit", "REPORT", CARDS, "1",
		"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<A:sync-collection xmlns:A=\"DAV:\"><A:sync-token/><A:sync-level>1</A:sync-level><A:limit><A:nresults>100</A:nresults></A:limit>"
		"<A:prop><A:getetag/><A:getcontenttype/></A:prop></A:sync-collection>",
		207, {"text/vcard; charset=utf-8", "<D:sync-token>"}},

	/* Evolution / GNOME (libedataserver): expects supported-report-set and the etag listing by calendar-query */
	{"Evolution etag listing by calendar-query", "REPORT", TASKS, "1",
		"<?xml version=\"1.0\" encoding=\"utf-8\"?>\n<C:calendar-query xmlns:D=\"DAV:\" xmlns:C=\"urn:ietf:params:xml:ns:caldav\"><D:prop><D:getetag/></D:prop>"
		"<C:filter><C:comp-filter name=\"VCALENDAR\"><C:comp-filter name=\"VTODO\"/></C:comp-filter></C:filter></C:calendar-query>",
		207, {"r-due.ics", "r-someday.ics"}},
	{"Evolution address book search", "REPORT", CARDS, "1",
		"<?xml version=\"1.0\" encoding=\"utf-8\"?>\n<C:addressbook-query xmlns:D=\"DAV:\" xmlns:C=\"urn:ietf:params:xml:ns:carddav\"><D:prop><D:getetag/><C:address-data/></D:prop>"
		"<C:filter><C:prop-filter name=\"FN\"/></C:filter></C:addressbook-query>",
		207, {"FN:Alan Turing", "FN:Ada Lovelace"}},
};

static void test_corpus(void)
{
	for (size_t i = 0; i < sizeof(g_corpus) / sizeof(g_corpus[0]); i++) {
		const corpus_t *c = &g_corpus[i];
		char depth[32];
		snprintf(depth, sizeof(depth), "Depth: %s", c->depth);
		reply_t r = call(c->method, c->target, H(depth, "Content-Type: application/xml; charset=utf-8", "Brief: t", "Prefer: return=minimal"), c->body);
		if (r.status != c->status) {
			fprintf(stderr, "corpus case: %s\n", c->client);
			fail_reply("unexpected status", c->method, c->target, &r);
		}
		for (int k = 0; k < 6 && c->want[k]; k++)
			if (!strstr(r.body, c->want[k])) {
				fprintf(stderr, "corpus case: %s\nmissing: %s\n", c->client, c->want[k]);
				fail_reply("expected text not in the response", c->method, c->target, &r);
			}
		reply_free(&r);
	}
	printf("dav_server: %zu corpus requests answered as expected\n", sizeof(g_corpus) / sizeof(g_corpus[0]));
}

/* ---- the same over a real socket ---- */

static char *http_exchange(int port, const char *request)
{
	int fd = socket(AF_INET, SOCK_STREAM, 0);
	struct sockaddr_in sa = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port)};
	inet_pton(AF_INET, "127.0.0.1", &sa.sin_addr);
	assert(connect(fd, (struct sockaddr *)&sa, sizeof(sa)) == 0);
	assert(send(fd, request, strlen(request), MSG_NOSIGNAL) == (ssize_t)strlen(request));
	size_t cap = 1 << 20, len = 0;
	char *buf = malloc(cap);
	ssize_t n;
	while ((n = recv(fd, buf + len, cap - 1 - len, 0)) > 0)
		len += (size_t)n;
	buf[len] = '\0';
	close(fd);
	return buf;
}

static void test_live(void)
{
	char err[300];
	dav_config_t cfg;
	dav_config_defaults(&cfg);
	cfg.port = 0;
	snprintf(cfg.users_file, sizeof(cfg.users_file), "%s/users", g_dir);
	dav_server_options_t opt = {.store = g_store, .config = &cfg, .changed = on_changed};
	dav_server_t *live = dav_server_start(&opt, err, sizeof(err));
	if (!live)
		fprintf(stderr, "live server: %s\n", err);
	assert(live);
	int port = dav_server_port(live);
	assert(port > 0);

	char *r = http_exchange(port, "GET /.well-known/caldav HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n");
	assert(!strncmp(r, "HTTP/1.1 301 ", 13) && strstr(r, "\r\nLocation: /dav/\r\n"));
	free(r);
	r = http_exchange(port, "PROPFIND /dav/ HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n");
	assert(!strncmp(r, "HTTP/1.1 401 ", 13) && strstr(r, "\r\nWWW-Authenticate: Basic realm=\"Syncd\""));
	free(r);
	const char *body = EVENT("live-1", "Over the wire", "DTSTART:20261230T120000Z\r\nDTEND:20261230T130000Z\r\n");
	char req[2048];
	snprintf(req, sizeof(req), "PUT %slive-1.ics HTTP/1.1\r\nHost: x\r\nAuthorization: %s\r\nContent-Type: text/calendar\r\n"
		"If-None-Match: *\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n%s", CAL, AUTH_NANA, strlen(body), body);
	r = http_exchange(port, req);
	assert(!strncmp(r, "HTTP/1.1 201 ", 13) && strstr(r, "\r\nETag: \""));
	free(r);
	r = http_exchange(port, "GET " CAL "live-1.ics HTTP/1.1\r\nHost: x\r\nAuthorization: " AUTH_NANA "\r\nConnection: close\r\n\r\n");
	assert(!strncmp(r, "HTTP/1.1 200 ", 13) && strstr(r, "Content-Type: text/calendar; charset=utf-8\r\n") && strstr(r, "SUMMARY:Over the wire"));
	free(r);
	const char *pf = "<propfind xmlns=\"DAV:\"><prop><getetag/></prop></propfind>";
	snprintf(req, sizeof(req), "PROPFIND %s HTTP/1.1\r\nHost: x\r\nAuthorization: %s\r\nDepth: 1\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n%s",
		CAL, AUTH_NANA, strlen(pf), pf);
	r = http_exchange(port, req);
	assert(!strncmp(r, "HTTP/1.1 207 ", 13) && strstr(r, "Content-Type: application/xml; charset=utf-8\r\n") && strstr(r, "live-1.ics"));
	assert(strstr(r, "\r\nDAV: 1, 3, access-control, calendar-access, addressbook\r\n"));
	free(r);
	r = http_exchange(port, "DELETE " CAL "live-1.ics HTTP/1.1\r\nHost: x\r\nAuthorization: " AUTH_NANA "\r\nConnection: close\r\n\r\n");
	assert(!strncmp(r, "HTTP/1.1 204 ", 13));
	free(r);
	/* the port is in use now: a second server says so instead of dying */
	cfg.port = port;
	assert(!dav_server_start(&opt, err, sizeof(err)) && strstr(err, "cannot listen"));
	dav_server_stop(live);
}

static void test_config(void)
{
	char path[200], err[300];
	snprintf(path, sizeof(path), "%s/syncd.conf", g_dir);
	dav_config_t cfg;
	dav_config_defaults(&cfg);
	assert(!cfg.enabled && !strcmp(cfg.bind, "127.0.0.1") && cfg.port == 8008 && !strcmp(cfg.base_path, "/dav") &&
		cfg.auth == DAV_AUTH_BASIC && !strcmp(cfg.users_file, "/etc/syncd/dav-users") && !cfg.read_only);
	assert(dav_config_load_file(&cfg, path, err, sizeof(err)) == 1); /* no file: defaults stand */

	FILE *f = fopen(path, "w");
	fprintf(f, "[network]\nenabled = true\nbogus_key_of_another_owner = 1\n\n[services.sync]\nautomatic = false\n\n"
			   "[services.dav]   # the DAV server\nenabled = true\nbind = \"0.0.0.0\"   # the LAN\nport = 8443\nbase_path = \"/cal/\"\n"
			   "users_file = \"/tmp/u\"\nrealm = \"Home PDA\"\nread_only = yes\nauth = \"basic\"\n\n[store]\npath = \"/x\"\n");
	fclose(f);
	assert(dav_config_load_file(&cfg, path, err, sizeof(err)) == 0);
	assert(cfg.enabled && !strcmp(cfg.bind, "0.0.0.0") && cfg.port == 8443 && !strcmp(cfg.base_path, "/cal") &&
		!strcmp(cfg.users_file, "/tmp/u") && !strcmp(cfg.realm, "Home PDA") && cfg.read_only && cfg.auth == DAV_AUTH_BASIC);
	assert(dav_config_check(&cfg, err, sizeof(err)));
	cfg.auth = DAV_AUTH_NONE;
	assert(!dav_config_check(&cfg, err, sizeof(err)) && strstr(err, "loopback"));

	const char *bad[] = {"enabled = maybe", "port = 0", "port = 70000", "port = 80x", "auth = \"digest\"", "base_path = \"dav\"",
		"base_path = \"/a/../b\"", "base_path = \"/.well-known\"", "base_path = \"/a b\"", "bind = \"\"", "realm = \"a\\\"b\"",
		"typo_key = 1", "enabled", NULL};
	for (int i = 0; bad[i]; i++) {
		f = fopen(path, "w");
		fprintf(f, "[services.dav]\n%s\n", bad[i]);
		fclose(f);
		dav_config_t c2;
		dav_config_defaults(&c2);
		if (dav_config_load_file(&c2, path, err, sizeof(err)) != -1) {
			fprintf(stderr, "config line accepted: %s\n", bad[i]);
			abort();
		}
		assert(err[0] && !c2.enabled); /* a rejected file changes nothing */
	}
	f = fopen(path, "w");
	fprintf(f, "[services.dav]\nbase_path = \"/\"\n");
	fclose(f);
	dav_config_defaults(&cfg);
	assert(dav_config_load_file(&cfg, path, err, sizeof(err)) == 0 && !strcmp(cfg.base_path, ""));
}

int main(void)
{
	sr_log_set_level(SR_LOG_ERROR); /* failed logins and writes are logged; keep the test output readable */
	snprintf(g_dir, sizeof(g_dir), "/tmp/syncd-dav-test-XXXXXX");
	assert(mkdtemp(g_dir));
	char path[200], err[300];
	snprintf(path, sizeof(path), "%s/store", g_dir);
	assert(syncd_store_open(path, &g_store) == STORE_OK);

	test_config();

	snprintf(path, sizeof(path), "%s/users", g_dir);
	assert(dav_users_file_set(path, "nana", "open sesame", 0, DAV_AUTH_ITERATIONS_MIN, err, sizeof(err)));
	assert(dav_users_file_set(path, "guest", "look only", 1, DAV_AUTH_ITERATIONS_MIN, err, sizeof(err)));

	dav_config_t cfg;
	dav_config_defaults(&cfg);
	snprintf(cfg.users_file, sizeof(cfg.users_file), "%s", path);
	dav_server_options_t opt = {.store = g_store, .config = &cfg, .changed = on_changed};
	g_srv = dav_server_create(&opt, err, sizeof(err));
	assert(g_srv);

	/* before any sync the store knows no device: a client logs in and finds nothing, without errors */
	reply_t r = call("PROPFIND", "/dav/principals/nana/", H("Depth: 0"),
		"<propfind xmlns=\"DAV:\" xmlns:C=\"urn:ietf:params:xml:ns:caldav\"><prop><C:calendar-home-set/></prop></propfind>");
	assert(r.status == 207 && strstr(r.body, "<C:calendar-home-set></C:calendar-home-set>"));
	reply_free(&r);
	r = call("PROPFIND", "/dav/devices/", H("Depth: 1"), NULL);
	assert(r.status == 207 && count_of(r.body, "<D:response>") == 1);
	reply_free(&r);
	r = call("PROPFIND", HOME, NULL, NULL);
	assert(r.status == 404);
	reply_free(&r);

	/* a device with only File sync has a home but no PIM collections */
	int64_t files = 0;
	assert(syncd_store_collection_ensure(g_store, DEV, DEV, STORE_KIND_FILES, NULL, &files) == STORE_OK);
	r = call("PROPFIND", HOME, H("Depth: 1"), NULL);
	assert(r.status == 207 && count_of(r.body, "<D:response>") == 1);
	reply_free(&r);
	r = call("PROPFIND", CAL, NULL, NULL);
	assert(r.status == 404);
	reply_free(&r);
	r = call("PUT", CAL "early.ics", NULL, EVENT("early", "x", "DTSTART:20261226T180000Z\r\n"));
	assert(r.status == 404);
	reply_free(&r);

	assert(syncd_store_collection_ensure(g_store, DEV, DEV, STORE_KIND_CALENDAR, NULL, &g_cal) == STORE_OK);
	assert(syncd_store_collection_ensure(g_store, DEV, DEV, STORE_KIND_TASKS, NULL, &g_tasks) == STORE_OK);
	assert(syncd_store_collection_ensure(g_store, DEV, DEV, STORE_KIND_CONTACTS, NULL, &g_cards) == STORE_OK);

	test_discovery();
	test_items();
	test_device_items();
	test_reports();
	test_sync_collection();
	test_auth_and_roles();
	test_corpus();
	test_live();

	dav_server_stop(g_srv);
	syncd_store_close(g_store);
	printf("dav_server: all tests passed\n");
	return 0;
}
