/* SPDX-License-Identifier: MIT */
/* dav_server.c -- see dav_server.h. */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "dav_server.h"

#include "../rra/store/rra_sha256.h"
#include "../support/log.h"
#include "dav_auth.h"
#include "dav_ical.h"
#include "dav_xml.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

#define MAX_SEGMENTS 8
#define SEGMENT_SIZE 300
#define LIST_PAGE 500
#define DAV_COMPLIANCE "1, 3, access-control, calendar-access, addressbook"
#define MULTISTATUS_OPEN \
	"<?xml version=\"1.0\" encoding=\"utf-8\"?>\n" \
	"<D:multistatus xmlns:D=\"DAV:\" xmlns:C=\"urn:ietf:params:xml:ns:caldav\" " \
	"xmlns:CR=\"urn:ietf:params:xml:ns:carddav\" xmlns:CS=\"http://calendarserver.org/ns/\">\n"
#define ERROR_OPEN \
	"<?xml version=\"1.0\" encoding=\"utf-8\"?>\n" \
	"<D:error xmlns:D=\"DAV:\" xmlns:C=\"urn:ietf:params:xml:ns:caldav\" " \
	"xmlns:CR=\"urn:ietf:params:xml:ns:carddav\">"

struct dav_server {
	syncd_store_t *store;
	dav_config_t config;
	dav_users_t *users;
	dav_http_server_t *http;
	void (*changed)(void *ctx, int64_t collection);
	void *changed_ctx;
	int auth_fail_delay_ms;
	char base_segments[MAX_SEGMENTS][64];
	int base_count;
};

typedef enum { RES_ROOT, RES_PRINCIPALS, RES_PRINCIPAL, RES_DEVICES, RES_HOME, RES_COLLECTION, RES_ITEM } res_type_t;

typedef struct {
	res_type_t type;
	bool alias_root;                /* the server root "/" answering as the DAV root */
	char principal[DAV_AUTH_NAME_MAX];
	char device_key[128];
	char device_name[128];
	store_kind_t kind;
	store_collection_info_t coll;   /* RES_COLLECTION, RES_ITEM */
	char uid[STORE_UID_SIZE];       /* RES_ITEM */
	bool have_item;                 /* RES_ITEM: a live, servable item exists */
	bool uid_elsewhere;             /* RES_ITEM: the uid is taken by an item of another collection */
	store_item_info_t item;
} resource_t;

/* One request being answered. */
typedef struct {
	dav_server_t *srv;
	const dav_http_request_t *req;
	dav_http_response_t *res;
	char user[DAV_AUTH_NAME_MAX];
	dav_access_t access;
} rq_t;

/* The decoded body of the item being answered, read at most once. */
typedef struct {
	uint8_t *data;
	size_t len;
	bool tried;
} body_cache_t;

/* ---- small helpers ---- */

static const char *kind_segment(store_kind_t k)
{
	switch (k) {
	case STORE_KIND_CALENDAR: return "calendar";
	case STORE_KIND_TASKS: return "tasks";
	case STORE_KIND_CONTACTS: return "contacts";
	default: return NULL;
	}
}

static bool kind_from_segment(const char *seg, store_kind_t *out)
{
	for (int k = 0; k < STORE_KIND_COUNT; k++) {
		const char *name = kind_segment((store_kind_t)k);
		if (name && !strcmp(seg, name)) {
			*out = (store_kind_t)k;
			return true;
		}
	}
	return false;
}

static const char *kind_extension(store_kind_t k)
{
	return k == STORE_KIND_CONTACTS ? ".vcf" : ".ics";
}

static const char *kind_media_type(store_kind_t k)
{
	return k == STORE_KIND_CONTACTS ? "text/vcard" : "text/calendar";
}

static const char *kind_component(store_kind_t k)
{
	return k == STORE_KIND_TASKS ? "VTODO" : "VEVENT";
}

static const char *kind_title(store_kind_t k)
{
	return k == STORE_KIND_CALENDAR ? "Calendar" : k == STORE_KIND_TASKS ? "Tasks" : "Contacts";
}

static bool store_uid_valid(const char *uid)
{
	if (!uid || !*uid || uid[0] == '.')
		return false;
	size_t n = 0;
	for (const char *p = uid; *p; p++, n++) {
		char c = *p;
		bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '_' ||
			c == '@' || c == '-';
		if (!ok)
			return false;
	}
	return n < STORE_UID_SIZE;
}

void dav_resource_uid(const char *resource_name, char uid[STORE_UID_SIZE])
{
	char stem[SEGMENT_SIZE];
	snprintf(stem, sizeof(stem), "%s", resource_name);
	size_t len = strlen(stem);
	if (len > 4 && (!strcasecmp(stem + len - 4, ".ics") || !strcasecmp(stem + len - 4, ".vcf")))
		stem[len - 4] = '\0';
	if (store_uid_valid(stem)) {
		snprintf(uid, STORE_UID_SIZE, "%.128s", stem);
		return;
	}
	char hex[RRA_SHA256_HEX_SIZE];
	rra_sha256_hex(stem, strlen(stem), hex);
	snprintf(uid, STORE_UID_SIZE, "x-%.40s", hex);
}

static bool servable(const store_item_info_t *item, const store_collection_info_t *coll)
{
	return !item->deleted && item->have_decoded && item->collection == coll->id &&
		!strncmp(item->media_type, kind_media_type(coll->kind), strlen(kind_media_type(coll->kind)));
}

static void etag_text(uint64_t rev, char out[32])
{
	snprintf(out, 32, "\"%llu\"", (unsigned long long)rev);
}

static void sync_token_text(const store_collection_info_t *coll, char *out, size_t size)
{
	snprintf(out, size, DAV_SYNC_TOKEN_PREFIX "%lld/%llu", (long long)coll->id, (unsigned long long)coll->seq);
}

static void http_date(time_t t, char out[64])
{
	struct tm tm;
	gmtime_r(&t, &tm);
	strftime(out, 64, "%a, %d %b %Y %H:%M:%S GMT", &tm);
}

static void reply_text(rq_t *rq, int status, const char *text)
{
	rq->res->status = status;
	snprintf(rq->res->content_type, sizeof(rq->res->content_type), "text/plain; charset=utf-8");
	dav_buf_add(&rq->res->body, text);
	dav_buf_add(&rq->res->body, "\n");
}

/* An error with a DAV precondition element, e.g. "<C:valid-calendar-data/>". */
static void reply_precondition(rq_t *rq, int status, const char *element)
{
	rq->res->status = status;
	snprintf(rq->res->content_type, sizeof(rq->res->content_type), "application/xml; charset=utf-8");
	dav_buf_add(&rq->res->body, ERROR_OPEN);
	dav_buf_add(&rq->res->body, element);
	dav_buf_add(&rq->res->body, "</D:error>\n");
}

static void reply_store_error(rq_t *rq, store_status_t s)
{
	sr_error("dav: store error: %s: %s", store_status_str(s), syncd_store_last_error(rq->srv->store));
	reply_text(rq, s == STORE_ERR_BUSY ? 503 : 500, "The store could not complete the request.");
}

/* ---- paths and hrefs ---- */

static int hex_digit(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

/* Splits a request target or an href into percent-decoded path segments.
 * Returns the count, or -1 if it is malformed. An absolute URI's scheme and
 * authority are dropped; query and fragment are cut. */
static int split_path(const char *target, char segs[MAX_SEGMENTS][SEGMENT_SIZE])
{
	const char *p = target;
	const char *scheme = strstr(p, "://");
	if (scheme && p[0] != '/') {
		p = strchr(scheme + 3, '/');
		if (!p)
			return 0;
	}
	if (*p != '/')
		return -1;
	int count = 0;
	while (*p && *p != '?' && *p != '#') {
		while (*p == '/')
			p++;
		if (!*p || *p == '?' || *p == '#')
			break;
		if (count >= MAX_SEGMENTS)
			return -1;
		size_t o = 0;
		while (*p && *p != '/' && *p != '?' && *p != '#') {
			char c = *p++;
			if (c == '%') {
				int hi = hex_digit(p[0]);
				int lo = hi >= 0 ? hex_digit(p[1]) : -1;
				if (lo < 0)
					return -1;
				c = (char)(hi << 4 | lo);
				p += 2;
				if (c == '\0' || c == '/')
					return -1;
			}
			if (o + 1 >= SEGMENT_SIZE)
				return -1;
			segs[count][o++] = c;
		}
		segs[count][o] = '\0';
		if (!strcmp(segs[count], ".") || !strcmp(segs[count], ".."))
			return -1;
		count++;
	}
	return count;
}

static void href_base(const rq_t *rq, dav_buf_t *b)
{
	dav_buf_add(b, rq->srv->config.base_path);
	dav_buf_add(b, "/");
}

static void href_principal(const rq_t *rq, dav_buf_t *b)
{
	href_base(rq, b);
	dav_buf_add(b, "principals/");
	dav_buf_add_urlseg(b, rq->user);
	dav_buf_add(b, "/");
}

static void href_home(const rq_t *rq, const char *device_key, dav_buf_t *b)
{
	href_base(rq, b);
	dav_buf_add(b, "devices/");
	dav_buf_add_urlseg(b, device_key);
	dav_buf_add(b, "/");
}

static void href_resource(const rq_t *rq, const resource_t *r, dav_buf_t *b)
{
	if (r->alias_root) {
		dav_buf_add(b, "/");
		return;
	}
	switch (r->type) {
	case RES_ROOT:
		href_base(rq, b);
		break;
	case RES_PRINCIPALS:
		href_base(rq, b);
		dav_buf_add(b, "principals/");
		break;
	case RES_PRINCIPAL:
		href_principal(rq, b);
		break;
	case RES_DEVICES:
		href_base(rq, b);
		dav_buf_add(b, "devices/");
		break;
	case RES_HOME:
		href_home(rq, r->device_key, b);
		break;
	case RES_COLLECTION:
	case RES_ITEM:
		href_home(rq, r->device_key, b);
		dav_buf_add(b, kind_segment(r->kind));
		dav_buf_add(b, "/");
		if (r->type == RES_ITEM) {
			dav_buf_add_urlseg(b, r->uid);
			dav_buf_add(b, kind_extension(r->kind));
		}
		break;
	}
}

/* Adds <D:href>...</D:href> with the href XML-escaped. */
static void add_href_element(dav_buf_t *out, const dav_buf_t *href)
{
	dav_buf_add(out, "<D:href>");
	dav_buf_add_xml_n(out, href->data ? href->data : "", href->len);
	dav_buf_add(out, "</D:href>");
}

/* ---- resolving a path to a resource ---- */

/* Fills device and collection data. Returns false if the device (or, when
 * want_collection, its collection of r->kind) is not in the store. */
static bool load_device(rq_t *rq, resource_t *r, bool want_collection)
{
	store_collection_info_t *list = NULL;
	size_t count = 0;
	if (syncd_store_collections(rq->srv->store, r->device_key, &list, &count) != STORE_OK)
		return false;
	bool found_device = false, found_coll = false;
	for (size_t i = 0; i < count; i++) {
		if (strcmp(list[i].device_key, r->device_key) != 0)
			continue;
		found_device = true;
		snprintf(r->device_name, sizeof(r->device_name), "%s", list[i].device_name);
		if (want_collection && list[i].kind == r->kind && !strcmp(list[i].name, STORE_DEFAULT_COLLECTION)) {
			r->coll = list[i];
			found_coll = true;
		}
	}
	free(list);
	return found_device && (!want_collection || found_coll);
}

static void load_item(rq_t *rq, resource_t *r)
{
	r->have_item = false;
	r->uid_elsewhere = false;
	store_status_t s = syncd_store_get(rq->srv->store, r->uid, &r->item);
	if (s != STORE_OK)
		return;
	if (r->item.collection != r->coll.id)
		r->uid_elsewhere = true;
	else
		r->have_item = servable(&r->item, &r->coll);
}

/* Maps path segments (already below the base path) to a resource. */
static bool resolve(rq_t *rq, char segs[MAX_SEGMENTS][SEGMENT_SIZE], int n, resource_t *r)
{
	memset(r, 0, sizeof(*r));
	if (n == 0) {
		r->type = RES_ROOT;
		return true;
	}
	if (!strcmp(segs[0], "principals")) {
		if (n == 1) {
			r->type = RES_PRINCIPALS;
			return true;
		}
		/* a user sees only their own principal */
		if (n != 2 || strcmp(segs[1], rq->user) != 0)
			return false;
		r->type = RES_PRINCIPAL;
		snprintf(r->principal, sizeof(r->principal), "%s", rq->user);
		return true;
	}
	if (strcmp(segs[0], "devices") != 0)
		return false;
	if (n == 1) {
		r->type = RES_DEVICES;
		return true;
	}
	if (strlen(segs[1]) >= sizeof(r->device_key))
		return false;
	snprintf(r->device_key, sizeof(r->device_key), "%s", segs[1]);
	if (n == 2) {
		r->type = RES_HOME;
		return load_device(rq, r, false);
	}
	if (n > 4 || !kind_from_segment(segs[2], &r->kind) || !load_device(rq, r, true))
		return false;
	if (n == 3) {
		r->type = RES_COLLECTION;
		return true;
	}
	r->type = RES_ITEM;
	dav_resource_uid(segs[3], r->uid);
	load_item(rq, r);
	return true;
}

/* Resolves an href from a request body to an item of `coll`. */
static bool resolve_href_item(rq_t *rq, const char *href, const resource_t *coll, resource_t *out)
{
	char segs[MAX_SEGMENTS][SEGMENT_SIZE];
	while (*href == ' ' || *href == '\t' || *href == '\r' || *href == '\n')
		href++;
	char copy[1024];
	snprintf(copy, sizeof(copy), "%s", href);
	size_t len = strlen(copy);
	while (len && (copy[len - 1] == ' ' || copy[len - 1] == '\t' || copy[len - 1] == '\r' || copy[len - 1] == '\n'))
		copy[--len] = '\0';
	int n = split_path(copy, segs);
	int base = rq->srv->base_count;
	if (n < base + 4)
		return false;
	for (int i = 0; i < base; i++)
		if (strcmp(segs[i], rq->srv->base_segments[i]) != 0)
			return false;
	if (n != base + 4 || strcmp(segs[base], "devices") != 0 || strcmp(segs[base + 1], coll->device_key) != 0 ||
		strcmp(segs[base + 2], kind_segment(coll->kind)) != 0)
		return false;
	*out = *coll;
	out->type = RES_ITEM;
	dav_resource_uid(segs[base + 3], out->uid);
	load_item(rq, out);
	return out->have_item;
}

/* ---- properties ---- */

typedef struct {
	const char *ns, *name;
} prop_name_t;

typedef enum { PROPS_LIST = 0, PROPS_ALL, PROPS_NAMES } props_mode_t;

typedef struct {
	props_mode_t mode;
	prop_name_t *list; /* points into the request tree */
	size_t count;
} prop_request_t;

static const char *ns_prefix(const char *ns)
{
	if (!strcmp(ns, DAV_NS_DAV))
		return "D";
	if (!strcmp(ns, DAV_NS_CALDAV))
		return "C";
	if (!strcmp(ns, DAV_NS_CARDDAV))
		return "CR";
	if (!strcmp(ns, DAV_NS_CS))
		return "CS";
	return NULL;
}

static bool xml_name_ok(const char *name)
{
	if (!*name || (*name >= '0' && *name <= '9') || *name == '-' || *name == '.')
		return false;
	for (const char *p = name; *p; p++) {
		char c = *p;
		bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-' ||
			c == '.';
		if (!ok)
			return false;
	}
	return true;
}

/* Adds an empty element for a property name (404 lists, propname). */
static void add_empty_prop(dav_buf_t *out, const char *ns, const char *name)
{
	if (!xml_name_ok(name))
		return;
	const char *prefix = ns_prefix(ns);
	if (prefix) {
		dav_buf_addf(out, "<%s:%s/>", prefix, name);
	} else {
		dav_buf_addf(out, "<%s xmlns=\"", name);
		dav_buf_add_xml(out, ns);
		dav_buf_add(out, "\"/>");
	}
}

static bool can_write(const rq_t *rq)
{
	return rq->access == DAV_ACCESS_WRITE;
}

static const uint8_t *item_body(rq_t *rq, const resource_t *r, body_cache_t *cache, size_t *len)
{
	if (!cache->tried) {
		cache->tried = true;
		if (syncd_store_read_decoded(rq->srv->store, r->uid, 0, SIZE_MAX, &cache->data, &cache->len) != STORE_OK) {
			sr_warning("dav: cannot read %s: %s", r->uid, syncd_store_last_error(rq->srv->store));
			cache->data = NULL;
			cache->len = 0;
		}
	}
	*len = cache->len;
	return cache->data;
}

/* One <D:href> per device that has a collection of one of the kinds. */
static void add_home_set(rq_t *rq, dav_buf_t *out, bool calendars)
{
	store_collection_info_t *list = NULL;
	size_t count = 0;
	if (syncd_store_collections(rq->srv->store, NULL, &list, &count) != STORE_OK)
		return;
	char last[128] = "";
	for (size_t i = 0; i < count; i++) {
		bool wanted = calendars ? (list[i].kind == STORE_KIND_CALENDAR || list[i].kind == STORE_KIND_TASKS)
								: list[i].kind == STORE_KIND_CONTACTS;
		if (!wanted || strcmp(list[i].name, STORE_DEFAULT_COLLECTION) != 0 || !strcmp(last, list[i].device_key))
			continue;
		snprintf(last, sizeof(last), "%s", list[i].device_key);
		dav_buf_t href;
		dav_buf_init(&href);
		href_home(rq, list[i].device_key, &href);
		add_href_element(out, &href);
		dav_buf_free(&href);
	}
	free(list);
}

static void add_report(dav_buf_t *out, const char *element)
{
	dav_buf_addf(out, "<D:supported-report><D:report><%s/></D:report></D:supported-report>", element);
}

/* The property table: name, the resource types that have it, and whether
 * allprop includes it. */
#define T(x) (1u << (x))
#define T_ANY (T(RES_ROOT) | T(RES_PRINCIPALS) | T(RES_PRINCIPAL) | T(RES_DEVICES) | T(RES_HOME) | T(RES_COLLECTION) | T(RES_ITEM))
#define T_COLLECTIONS (T_ANY & ~T(RES_ITEM))
typedef struct {
	const char *ns, *name;
	unsigned types;
	bool allprop;
} prop_def_t;

static const prop_def_t g_props[] = {
	{DAV_NS_DAV, "resourcetype", T_ANY, true},
	{DAV_NS_DAV, "displayname", T_COLLECTIONS, true},
	{DAV_NS_DAV, "getetag", T(RES_ITEM), true},
	{DAV_NS_DAV, "getcontenttype", T(RES_ITEM), true},
	{DAV_NS_DAV, "getcontentlength", T(RES_ITEM), true},
	{DAV_NS_DAV, "getlastmodified", T(RES_ITEM), true},
	{DAV_NS_DAV, "current-user-principal", T_ANY, false},
	{DAV_NS_DAV, "principal-URL", T(RES_PRINCIPAL), false},
	{DAV_NS_DAV, "principal-collection-set", T_ANY, false},
	{DAV_NS_DAV, "owner", T(RES_HOME) | T(RES_COLLECTION) | T(RES_ITEM), false},
	{DAV_NS_DAV, "current-user-privilege-set", T_ANY, false},
	{DAV_NS_DAV, "supported-report-set", T_ANY, false},
	{DAV_NS_DAV, "sync-token", T(RES_COLLECTION), false},
	{DAV_NS_DAV, "group-membership", T(RES_PRINCIPAL), false},
	{DAV_NS_CS, "getctag", T(RES_COLLECTION), false},
	{DAV_NS_CALDAV, "calendar-home-set", T(RES_PRINCIPAL), false},
	{DAV_NS_CALDAV, "calendar-user-address-set", T(RES_PRINCIPAL), false},
	{DAV_NS_CALDAV, "supported-calendar-component-set", T(RES_COLLECTION), false},
	{DAV_NS_CALDAV, "supported-calendar-data", T(RES_COLLECTION), false},
	{DAV_NS_CALDAV, "calendar-description", T(RES_COLLECTION), false},
	{DAV_NS_CALDAV, "max-resource-size", T(RES_COLLECTION), false},
	{DAV_NS_CALDAV, "calendar-data", T(RES_ITEM), false},
	{DAV_NS_CARDDAV, "addressbook-home-set", T(RES_PRINCIPAL), false},
	{DAV_NS_CARDDAV, "supported-address-data", T(RES_COLLECTION), false},
	{DAV_NS_CARDDAV, "addressbook-description", T(RES_COLLECTION), false},
	{DAV_NS_CARDDAV, "max-resource-size", T(RES_COLLECTION), false},
	{DAV_NS_CARDDAV, "address-data", T(RES_ITEM), false},
};
#define PROP_COUNT (sizeof(g_props) / sizeof(g_props[0]))

/* Appends the property element to `out`. False if this resource does not have it. */
static bool emit_prop(rq_t *rq, const resource_t *r, body_cache_t *cache, const char *ns, const char *name, dav_buf_t *out)
{
	const prop_def_t *def = NULL;
	for (size_t i = 0; i < PROP_COUNT; i++)
		if (!strcmp(g_props[i].name, name) && !strcmp(g_props[i].ns, ns) && (g_props[i].types & T(r->type)))
			def = &g_props[i];
	if (!def)
		return false;
	bool is_cal = r->kind == STORE_KIND_CALENDAR || r->kind == STORE_KIND_TASKS;
	bool dav = !strcmp(ns, DAV_NS_DAV), caldav = !strcmp(ns, DAV_NS_CALDAV), carddav = !strcmp(ns, DAV_NS_CARDDAV);

	if (dav && !strcmp(name, "resourcetype")) {
		dav_buf_add(out, "<D:resourcetype>");
		if (r->type != RES_ITEM)
			dav_buf_add(out, "<D:collection/>");
		if (r->type == RES_PRINCIPAL)
			dav_buf_add(out, "<D:principal/>");
		if (r->type == RES_COLLECTION)
			dav_buf_add(out, is_cal ? "<C:calendar/>" : "<CR:addressbook/>");
		dav_buf_add(out, "</D:resourcetype>");
	} else if (dav && !strcmp(name, "displayname")) {
		dav_buf_add(out, "<D:displayname>");
		switch (r->type) {
		case RES_PRINCIPAL:
			dav_buf_add_xml(out, r->principal);
			break;
		case RES_HOME:
			dav_buf_add_xml(out, r->device_name[0] ? r->device_name : r->device_key);
			break;
		case RES_COLLECTION:
			dav_buf_add_xml(out, r->device_name[0] ? r->device_name : r->device_key);
			dav_buf_add(out, " ");
			dav_buf_add(out, kind_title(r->kind));
			break;
		case RES_PRINCIPALS:
			dav_buf_add(out, "Users");
			break;
		case RES_DEVICES:
			dav_buf_add(out, "Devices");
			break;
		default:
			dav_buf_add(out, "Syncd");
			break;
		}
		dav_buf_add(out, "</D:displayname>");
	} else if (dav && !strcmp(name, "getetag")) {
		dav_buf_addf(out, "<D:getetag>\"%llu\"</D:getetag>", (unsigned long long)r->item.rev);
	} else if (dav && !strcmp(name, "getcontenttype")) {
		dav_buf_addf(out, "<D:getcontenttype>%s; charset=utf-8%s</D:getcontenttype>", kind_media_type(r->kind),
			is_cal ? (r->kind == STORE_KIND_TASKS ? "; component=VTODO" : "; component=VEVENT") : "");
	} else if (dav && !strcmp(name, "getcontentlength")) {
		dav_buf_addf(out, "<D:getcontentlength>%llu</D:getcontentlength>", (unsigned long long)r->item.decoded_length);
	} else if (dav && !strcmp(name, "getlastmodified")) {
		char date[64];
		http_date(r->item.modified, date);
		dav_buf_addf(out, "<D:getlastmodified>%s</D:getlastmodified>", date);
	} else if (dav && (!strcmp(name, "current-user-principal") || !strcmp(name, "principal-URL") || !strcmp(name, "owner"))) {
		dav_buf_t href;
		dav_buf_init(&href);
		href_principal(rq, &href);
		dav_buf_addf(out, "<D:%s>", name);
		add_href_element(out, &href);
		dav_buf_addf(out, "</D:%s>", name);
		dav_buf_free(&href);
	} else if (dav && !strcmp(name, "principal-collection-set")) {
		dav_buf_t href;
		dav_buf_init(&href);
		href_base(rq, &href);
		dav_buf_add(&href, "principals/");
		dav_buf_add(out, "<D:principal-collection-set>");
		add_href_element(out, &href);
		dav_buf_add(out, "</D:principal-collection-set>");
		dav_buf_free(&href);
	} else if (dav && !strcmp(name, "current-user-privilege-set")) {
		dav_buf_add(out, "<D:current-user-privilege-set><D:privilege><D:read/></D:privilege>"
			"<D:privilege><D:read-current-user-privilege-set/></D:privilege>");
		/* content can be changed; the collections themselves cannot be renamed, created or removed */
		if (can_write(rq) && r->type == RES_COLLECTION)
			dav_buf_add(out, "<D:privilege><D:write-content/></D:privilege><D:privilege><D:bind/></D:privilege>"
				"<D:privilege><D:unbind/></D:privilege>");
		else if (can_write(rq) && r->type == RES_ITEM)
			dav_buf_add(out, "<D:privilege><D:write-content/></D:privilege>");
		dav_buf_add(out, "</D:current-user-privilege-set>");
	} else if (dav && !strcmp(name, "supported-report-set")) {
		dav_buf_add(out, "<D:supported-report-set>");
		if (r->type == RES_COLLECTION) {
			add_report(out, "D:sync-collection");
			if (is_cal) {
				add_report(out, "C:calendar-query");
				add_report(out, "C:calendar-multiget");
			} else {
				add_report(out, "CR:addressbook-query");
				add_report(out, "CR:addressbook-multiget");
			}
		}
		dav_buf_add(out, "</D:supported-report-set>");
	} else if (dav && !strcmp(name, "sync-token")) {
		char token[128];
		sync_token_text(&r->coll, token, sizeof(token));
		dav_buf_addf(out, "<D:sync-token>%s</D:sync-token>", token);
	} else if (dav && !strcmp(name, "group-membership")) {
		dav_buf_add(out, "<D:group-membership/>");
	} else if (!strcmp(ns, DAV_NS_CS) && !strcmp(name, "getctag")) {
		dav_buf_addf(out, "<CS:getctag>%lld-%llu</CS:getctag>", (long long)r->coll.id, (unsigned long long)r->coll.seq);
	} else if (caldav && !strcmp(name, "calendar-home-set")) {
		dav_buf_add(out, "<C:calendar-home-set>");
		add_home_set(rq, out, true);
		dav_buf_add(out, "</C:calendar-home-set>");
	} else if (carddav && !strcmp(name, "addressbook-home-set")) {
		dav_buf_add(out, "<CR:addressbook-home-set>");
		add_home_set(rq, out, false);
		dav_buf_add(out, "</CR:addressbook-home-set>");
	} else if (caldav && !strcmp(name, "calendar-user-address-set")) {
		dav_buf_t href;
		dav_buf_init(&href);
		href_principal(rq, &href);
		dav_buf_add(out, "<C:calendar-user-address-set>");
		add_href_element(out, &href);
		dav_buf_add(out, "</C:calendar-user-address-set>");
		dav_buf_free(&href);
	} else if (caldav && !strcmp(name, "supported-calendar-component-set")) {
		if (!is_cal)
			return false;
		dav_buf_addf(out, "<C:supported-calendar-component-set><C:comp name=\"%s\"/></C:supported-calendar-component-set>",
			kind_component(r->kind));
	} else if (caldav && !strcmp(name, "supported-calendar-data")) {
		if (!is_cal)
			return false;
		dav_buf_add(out, "<C:supported-calendar-data><C:calendar-data content-type=\"text/calendar\" version=\"2.0\"/>"
			"</C:supported-calendar-data>");
	} else if (caldav && !strcmp(name, "calendar-description")) {
		if (!is_cal)
			return false;
		dav_buf_add(out, "<C:calendar-description>");
		dav_buf_add(out, r->kind == STORE_KIND_TASKS ? "Tasks on " : "Appointments on ");
		dav_buf_add_xml(out, r->device_name[0] ? r->device_name : r->device_key);
		dav_buf_add(out, ", synchronised by Syncd</C:calendar-description>");
	} else if (carddav && !strcmp(name, "addressbook-description")) {
		if (is_cal)
			return false;
		dav_buf_add(out, "<CR:addressbook-description>Contacts on ");
		dav_buf_add_xml(out, r->device_name[0] ? r->device_name : r->device_key);
		dav_buf_add(out, ", synchronised by Syncd</CR:addressbook-description>");
	} else if (!strcmp(name, "max-resource-size")) {
		if (caldav != is_cal)
			return false;
		dav_buf_addf(out, "<%s:max-resource-size>%d</%s:max-resource-size>", caldav ? "C" : "CR", DAV_MAX_RESOURCE_SIZE,
			caldav ? "C" : "CR");
	} else if (carddav && !strcmp(name, "supported-address-data")) {
		if (is_cal)
			return false;
		dav_buf_add(out, "<CR:supported-address-data><CR:address-data-type content-type=\"text/vcard\" version=\"3.0\"/>"
			"</CR:supported-address-data>");
	} else if ((caldav && !strcmp(name, "calendar-data")) || (carddav && !strcmp(name, "address-data"))) {
		if (caldav != is_cal)
			return false;
		size_t len = 0;
		const uint8_t *body = item_body(rq, r, cache, &len);
		if (!body)
			return false;
		dav_buf_addf(out, "<%s>", caldav ? "C:calendar-data" : "CR:address-data");
		dav_buf_add_xml_n(out, (const char *)body, len);
		dav_buf_addf(out, "</%s>", caldav ? "C:calendar-data" : "CR:address-data");
	} else {
		return false;
	}
	return true;
}

/* Reads <D:prop>, <D:allprop> or <D:propname> below `root` (NULL root = allprop). */
static bool parse_prop_request(const dav_xml_node_t *root, prop_request_t *pr)
{
	memset(pr, 0, sizeof(*pr));
	pr->mode = PROPS_ALL;
	if (!root)
		return true;
	if (dav_xml_child(root, DAV_NS_DAV, "propname")) {
		pr->mode = PROPS_NAMES;
		return true;
	}
	const dav_xml_node_t *prop = dav_xml_child(root, DAV_NS_DAV, "prop");
	if (!prop)
		return true;
	pr->mode = PROPS_LIST;
	size_t n = 0;
	for (const dav_xml_node_t *c = prop->first_child; c; c = c->next)
		n++;
	pr->list = calloc(n ? n : 1, sizeof(*pr->list));
	if (!pr->list)
		return false;
	for (const dav_xml_node_t *c = prop->first_child; c; c = c->next) {
		pr->list[pr->count].ns = c->ns;
		pr->list[pr->count].name = c->name;
		pr->count++;
	}
	return true;
}

/* Appends one <D:response> for the resource. */
static void add_response(rq_t *rq, const resource_t *r, const prop_request_t *pr, dav_buf_t *out)
{
	dav_buf_t href, found, missing;
	dav_buf_init(&href);
	dav_buf_init(&found);
	dav_buf_init(&missing);
	body_cache_t cache = {0};
	href_resource(rq, r, &href);

	if (pr->mode == PROPS_LIST) {
		for (size_t i = 0; i < pr->count; i++)
			if (!emit_prop(rq, r, &cache, pr->list[i].ns, pr->list[i].name, &found))
				add_empty_prop(&missing, pr->list[i].ns, pr->list[i].name);
	} else {
		for (size_t i = 0; i < PROP_COUNT; i++) {
			if (!(g_props[i].types & T(r->type)))
				continue;
			if (pr->mode == PROPS_NAMES) {
				add_empty_prop(&found, g_props[i].ns, g_props[i].name);
			} else if (g_props[i].allprop) {
				emit_prop(rq, r, &cache, g_props[i].ns, g_props[i].name, &found);
			}
		}
	}
	dav_buf_add(out, "<D:response>");
	add_href_element(out, &href);
	if (found.len || !missing.len) {
		dav_buf_add(out, "<D:propstat><D:prop>");
		dav_buf_add_n(out, found.data ? found.data : "", found.len);
		dav_buf_add(out, "</D:prop><D:status>HTTP/1.1 200 OK</D:status></D:propstat>");
	}
	if (missing.len) {
		dav_buf_add(out, "<D:propstat><D:prop>");
		dav_buf_add_n(out, missing.data, missing.len);
		dav_buf_add(out, "</D:prop><D:status>HTTP/1.1 404 Not Found</D:status></D:propstat>");
	}
	dav_buf_add(out, "</D:response>\n");
	if (found.failed || missing.failed || href.failed)
		out->failed = true;
	free(cache.data);
	dav_buf_free(&href);
	dav_buf_free(&found);
	dav_buf_free(&missing);
}

static void add_status_response(rq_t *rq, const resource_t *r, const char *status_line, dav_buf_t *out)
{
	dav_buf_t href;
	dav_buf_init(&href);
	href_resource(rq, r, &href);
	dav_buf_add(out, "<D:response>");
	add_href_element(out, &href);
	dav_buf_addf(out, "<D:status>HTTP/1.1 %s</D:status></D:response>\n", status_line);
	dav_buf_free(&href);
}

static void begin_multistatus(rq_t *rq)
{
	rq->res->status = 207;
	snprintf(rq->res->content_type, sizeof(rq->res->content_type), "application/xml; charset=utf-8");
	dav_buf_add(&rq->res->body, MULTISTATUS_OPEN);
}

static void end_multistatus(rq_t *rq)
{
	dav_buf_add(&rq->res->body, "</D:multistatus>\n");
}

/* Parses the request body as XML. An empty body gives *root = NULL and true.
 * On a malformed body a 400 is written and false returned. */
static bool parse_body(rq_t *rq, dav_xml_node_t **root)
{
	*root = NULL;
	const char *p = rq->req->body;
	size_t len = rq->req->body_len;
	while (len && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) {
		p++;
		len--;
	}
	if (!len)
		return true;
	char err[160];
	*root = dav_xml_parse(p, len, err, sizeof(err));
	if (!*root) {
		char msg[220];
		snprintf(msg, sizeof(msg), "The request body is not acceptable XML: %s.", err);
		reply_text(rq, 400, msg);
		return false;
	}
	return true;
}

/* ---- walking children ---- */

typedef void (*item_fn)(rq_t *rq, const resource_t *item, void *ctx);

/* Calls fn for every servable item of the collection. False on a store error. */
static bool for_each_item(rq_t *rq, const resource_t *coll, item_fn fn, void *ctx)
{
	char after[STORE_UID_SIZE] = "";
	for (;;) {
		store_item_info_t *items = NULL;
		size_t count = 0;
		store_status_t s = syncd_store_list(rq->srv->store, coll->coll.id, after[0] ? after : NULL, LIST_PAGE, 0, 0,
			&items, &count);
		if (s != STORE_OK) {
			free(items);
			return false;
		}
		for (size_t i = 0; i < count; i++) {
			if (!servable(&items[i], &coll->coll))
				continue;
			resource_t r = *coll;
			r.type = RES_ITEM;
			snprintf(r.uid, sizeof(r.uid), "%s", items[i].uid);
			r.item = items[i];
			r.have_item = true;
			fn(rq, &r, ctx);
		}
		if (count)
			snprintf(after, sizeof(after), "%s", items[count - 1].uid);
		free(items);
		if (count < LIST_PAGE)
			return true;
	}
}

typedef struct {
	const prop_request_t *pr;
} propfind_ctx_t;

static void propfind_item(rq_t *rq, const resource_t *item, void *ctx)
{
	add_response(rq, item, ((propfind_ctx_t *)ctx)->pr, &rq->res->body);
}

/* Adds the depth-1 children of a resource. */
static bool add_children(rq_t *rq, const resource_t *r, const prop_request_t *pr)
{
	dav_buf_t *out = &rq->res->body;
	if (r->type == RES_ROOT) {
		resource_t c = {.type = RES_PRINCIPALS};
		add_response(rq, &c, pr, out);
		c.type = RES_DEVICES;
		add_response(rq, &c, pr, out);
		return true;
	}
	if (r->type == RES_PRINCIPALS) {
		resource_t c = {.type = RES_PRINCIPAL};
		snprintf(c.principal, sizeof(c.principal), "%s", rq->user);
		add_response(rq, &c, pr, out);
		return true;
	}
	if (r->type == RES_DEVICES || r->type == RES_HOME) {
		store_collection_info_t *list = NULL;
		size_t count = 0;
		if (syncd_store_collections(rq->srv->store, r->type == RES_HOME ? r->device_key : NULL, &list, &count) != STORE_OK)
			return false;
		char last[128] = "";
		for (size_t i = 0; i < count; i++) {
			resource_t c;
			memset(&c, 0, sizeof(c));
			snprintf(c.device_key, sizeof(c.device_key), "%s", list[i].device_key);
			snprintf(c.device_name, sizeof(c.device_name), "%s", list[i].device_name);
			if (r->type == RES_DEVICES) {
				if (!strcmp(last, list[i].device_key))
					continue;
				snprintf(last, sizeof(last), "%s", list[i].device_key);
				c.type = RES_HOME;
			} else {
				if (!kind_segment(list[i].kind) || strcmp(list[i].name, STORE_DEFAULT_COLLECTION) != 0 ||
					strcmp(list[i].device_key, r->device_key) != 0)
					continue;
				c.type = RES_COLLECTION;
				c.kind = list[i].kind;
				c.coll = list[i];
			}
			add_response(rq, &c, pr, out);
		}
		free(list);
		return true;
	}
	if (r->type == RES_COLLECTION) {
		propfind_ctx_t ctx = {.pr = pr};
		return for_each_item(rq, r, propfind_item, &ctx);
	}
	return true;
}

/* ---- methods ---- */

static const char *allow_for(const resource_t *r)
{
	if (r->type == RES_ITEM)
		return "OPTIONS, GET, HEAD, PUT, DELETE, PROPFIND, REPORT";
	if (r->type == RES_COLLECTION)
		return "OPTIONS, GET, HEAD, PROPFIND, REPORT";
	return "OPTIONS, GET, HEAD, PROPFIND";
}

static void do_options(rq_t *rq, const resource_t *r)
{
	rq->res->status = 200;
	dav_http_add_header(rq->res, "Allow", allow_for(r));
}

static void do_propfind(rq_t *rq, const resource_t *r)
{
	if (r->type == RES_ITEM && !r->have_item) {
		reply_text(rq, 404, "No such item.");
		return;
	}
	dav_xml_node_t *root = NULL;
	if (!parse_body(rq, &root))
		return;
	if (root && !dav_xml_is(root, DAV_NS_DAV, "propfind")) {
		dav_xml_free(root);
		reply_text(rq, 400, "PROPFIND needs a DAV:propfind body.");
		return;
	}
	prop_request_t pr;
	if (!parse_prop_request(root, &pr)) {
		dav_xml_free(root);
		reply_text(rq, 500, "Out of memory.");
		return;
	}
	const char *depth = dav_http_header(rq->req, "Depth");
	bool children = !depth || strcmp(depth, "0") != 0; /* "1" and "infinity" both list one level */
	begin_multistatus(rq);
	add_response(rq, r, &pr, &rq->res->body);
	if (children && r->type != RES_ITEM && !add_children(rq, r, &pr)) {
		dav_buf_free(&rq->res->body);
		dav_buf_init(&rq->res->body);
		reply_store_error(rq, STORE_ERR_IO);
	} else {
		end_multistatus(rq);
	}
	free(pr.list);
	dav_xml_free(root);
}

/* True if the header value (a list of entity tags, or "*") names this rev. */
static bool etag_list_has(const char *header, uint64_t rev)
{
	char want[32];
	snprintf(want, sizeof(want), "%llu", (unsigned long long)rev);
	const char *p = header;
	while (*p) {
		while (*p == ' ' || *p == '\t' || *p == ',')
			p++;
		if (*p == '*')
			return true;
		if (p[0] == 'W' && p[1] == '/')
			p += 2;
		if (*p != '"')
			break;
		const char *end = strchr(p + 1, '"');
		if (!end)
			break;
		if ((size_t)(end - p - 1) == strlen(want) && !memcmp(p + 1, want, strlen(want)))
			return true;
		p = end + 1;
	}
	return false;
}

static bool header_is_star(const char *header)
{
	while (*header == ' ' || *header == '\t')
		header++;
	return header[0] == '*';
}

static void do_get(rq_t *rq, const resource_t *r)
{
	if (r->type != RES_ITEM) {
		rq->res->status = 200;
		snprintf(rq->res->content_type, sizeof(rq->res->content_type), "text/plain; charset=utf-8");
		dav_buf_add(&rq->res->body, "Syncd CalDAV/CardDAV server.\n"
			"Point a CalDAV or CardDAV client at this address; it finds the calendars, task lists and\n"
			"address books of each synchronised device by itself.\n");
		return;
	}
	if (!r->have_item) {
		reply_text(rq, 404, "No such item.");
		return;
	}
	char etag[32], date[64];
	etag_text(r->item.rev, etag);
	http_date(r->item.modified, date);
	const char *inm = dav_http_header(rq->req, "If-None-Match");
	if (inm && etag_list_has(inm, r->item.rev)) {
		rq->res->status = 304;
		dav_http_add_header(rq->res, "ETag", etag);
		return;
	}
	body_cache_t cache = {0};
	size_t len = 0;
	const uint8_t *body = item_body(rq, r, &cache, &len);
	if (!body) {
		reply_text(rq, 500, "The item's content could not be read.");
		return;
	}
	rq->res->status = 200;
	snprintf(rq->res->content_type, sizeof(rq->res->content_type), "%s; charset=utf-8", kind_media_type(r->kind));
	dav_http_add_header(rq->res, "ETag", etag);
	dav_http_add_header(rq->res, "Last-Modified", date);
	dav_buf_add_n(&rq->res->body, (const char *)body, len);
	free(cache.data);
}

static void notify_changed(rq_t *rq, int64_t collection)
{
	if (rq->srv->changed)
		rq->srv->changed(rq->srv->changed_ctx, collection);
}

static void do_put(rq_t *rq, resource_t *r)
{
	if (r->type != RES_ITEM) {
		dav_http_add_header(rq->res, "Allow", allow_for(r));
		reply_text(rq, 405, "Only items can be written.");
		return;
	}
	if (!can_write(rq)) {
		reply_precondition(rq, 403, "<D:need-privileges/>");
		return;
	}
	bool is_cal = r->kind != STORE_KIND_CONTACTS;
	if (rq->req->body_len == 0 || rq->req->body_len > DAV_MAX_RESOURCE_SIZE) {
		reply_precondition(rq, rq->req->body_len ? 413 : 400, is_cal ? "<C:max-resource-size/>" : "<CR:max-resource-size/>");
		return;
	}
	if (memchr(rq->req->body, '\0', rq->req->body_len)) {
		reply_precondition(rq, 403, is_cal ? "<C:valid-calendar-data/>" : "<CR:valid-address-data/>");
		return;
	}
	dav_object_info_t info;
	dav_object_inspect(rq->req->body, rq->req->body_len, &info);
	if (is_cal) {
		if (!info.well_formed || !info.is_calendar) {
			reply_precondition(rq, 403, "<C:valid-calendar-data/>");
			return;
		}
		unsigned wanted = r->kind == STORE_KIND_TASKS ? info.vtodos : info.vevents;
		unsigned unwanted = (r->kind == STORE_KIND_TASKS ? info.vevents : info.vtodos) + info.other_components;
		if (wanted == 0 || unwanted != 0) {
			/* events go to .../calendar/, tasks to .../tasks/; one kind per object */
			reply_precondition(rq, 403, "<C:supported-calendar-component/>");
			return;
		}
		if (!info.uid[0]) {
			/* RFC 4791 4.1: a calendar object resource has a UID; without one a client cannot tell it from another */
			reply_precondition(rq, 403, "<C:valid-calendar-object-resource/>");
			return;
		}
	} else if (!info.well_formed || !info.is_vcard || info.vcards != 1) {
		reply_precondition(rq, 403, "<CR:valid-address-data/>");
		return;
	}
	if (r->uid_elsewhere) {
		reply_precondition(rq, 409, is_cal ? "<C:no-uid-conflict/>" : "<CR:no-uid-conflict/>");
		return;
	}

	const char *if_match = dav_http_header(rq->req, "If-Match");
	const char *if_none = dav_http_header(rq->req, "If-None-Match");
	uint64_t expected = STORE_REV_ANY;
	if (if_match) {
		if (!r->have_item || !etag_list_has(if_match, r->item.rev)) {
			reply_text(rq, 412, "The item changed or no longer exists.");
			return;
		}
		expected = r->item.rev;
	} else if (if_none && header_is_star(if_none)) {
		if (r->have_item) {
			reply_text(rq, 412, "The item already exists.");
			return;
		}
		expected = STORE_REV_NEW;
	}

	store_decoded_t dec = {
		.media_type = kind_media_type(r->kind),
		.body = (const uint8_t *)rq->req->body,
		.length = rq->req->body_len,
		.summary = info.summary[0] ? info.summary : NULL,
		.dt_start = info.dt_start,
		.dt_end = info.dt_end,
		.decoder_version = 0,
		.status = STORE_DECODE_OK,
	};
	store_item_info_t saved;
	memset(&saved, 0, sizeof(saved));
	store_status_t s = syncd_store_put(rq->srv->store, r->coll.id, r->uid, &dec, STORE_ORIGIN_DAV, rq->user, expected, &saved);
	if (s == STORE_ERR_CONFLICT || s == STORE_ERR_NOT_FOUND) {
		reply_text(rq, 412, "The item changed while it was being written.");
		return;
	}
	if (s == STORE_ERR_INVALID) {
		reply_text(rq, 400, "The store refused the item.");
		return;
	}
	if (s != STORE_OK) {
		reply_store_error(rq, s);
		return;
	}
	char etag[32];
	etag_text(saved.rev, etag);
	rq->res->status = r->have_item ? 204 : 201;
	dav_http_add_header(rq->res, "ETag", etag);
	sr_info("dav: %s %s %s/%s by %s from %s (rev %llu)", r->have_item ? "updated" : "created", saved.uid, r->device_key,
		kind_segment(r->kind), rq->user, rq->req->peer, (unsigned long long)saved.rev);
	notify_changed(rq, r->coll.id);
}

static void do_delete(rq_t *rq, resource_t *r)
{
	if (r->type != RES_ITEM) {
		reply_precondition(rq, 403, "<D:cannot-modify-protected-property/>");
		return;
	}
	if (!can_write(rq)) {
		reply_precondition(rq, 403, "<D:need-privileges/>");
		return;
	}
	if (!r->have_item) {
		reply_text(rq, 404, "No such item.");
		return;
	}
	const char *if_match = dav_http_header(rq->req, "If-Match");
	uint64_t expected = STORE_REV_ANY;
	if (if_match) {
		if (!etag_list_has(if_match, r->item.rev)) {
			reply_text(rq, 412, "The item changed.");
			return;
		}
		expected = r->item.rev;
	}
	store_item_info_t gone;
	store_status_t s = syncd_store_delete(rq->srv->store, r->uid, STORE_ORIGIN_DAV, rq->user, expected, &gone);
	if (s == STORE_ERR_CONFLICT) {
		reply_text(rq, 412, "The item changed while it was being deleted.");
		return;
	}
	if (s == STORE_ERR_NOT_FOUND) {
		reply_text(rq, 404, "No such item.");
		return;
	}
	if (s != STORE_OK) {
		reply_store_error(rq, s);
		return;
	}
	rq->res->status = 204;
	sr_info("dav: deleted %s %s/%s by %s from %s", r->uid, r->device_key, kind_segment(r->kind), rq->user, rq->req->peer);
	notify_changed(rq, r->coll.id);
}

static void do_proppatch(rq_t *rq, const resource_t *r)
{
	if (r->type == RES_ITEM && !r->have_item) {
		reply_text(rq, 404, "No such item.");
		return;
	}
	dav_xml_node_t *root = NULL;
	if (!parse_body(rq, &root))
		return;
	if (!root || !dav_xml_is(root, DAV_NS_DAV, "propertyupdate")) {
		dav_xml_free(root);
		reply_text(rq, 400, "PROPPATCH needs a DAV:propertyupdate body.");
		return;
	}
	/* Names, colours and descriptions are computed from the device; none can be stored. */
	dav_buf_t props, href;
	dav_buf_init(&props);
	dav_buf_init(&href);
	for (const dav_xml_node_t *op = root->first_child; op; op = op->next) {
		const dav_xml_node_t *prop = dav_xml_child(op, DAV_NS_DAV, "prop");
		for (const dav_xml_node_t *p = prop ? prop->first_child : NULL; p; p = p->next)
			add_empty_prop(&props, p->ns, p->name);
	}
	href_resource(rq, r, &href);
	begin_multistatus(rq);
	dav_buf_add(&rq->res->body, "<D:response>");
	add_href_element(&rq->res->body, &href);
	dav_buf_add(&rq->res->body, "<D:propstat><D:prop>");
	dav_buf_add_n(&rq->res->body, props.data ? props.data : "", props.len);
	dav_buf_add(&rq->res->body, "</D:prop><D:status>HTTP/1.1 403 Forbidden</D:status></D:propstat></D:response>\n");
	end_multistatus(rq);
	dav_buf_free(&props);
	dav_buf_free(&href);
	dav_xml_free(root);
}

/* ---- REPORT ---- */

static dav_match_type_t match_type_from(const char *text)
{
	if (text && !strcmp(text, "equals"))
		return DAV_MATCH_EQUALS;
	if (text && !strcmp(text, "starts-with"))
		return DAV_MATCH_STARTS_WITH;
	if (text && !strcmp(text, "ends-with"))
		return DAV_MATCH_ENDS_WITH;
	return DAV_MATCH_CONTAINS;
}

static bool attr_yes(const dav_xml_node_t *node, const char *name)
{
	const char *v = dav_xml_attr(node, name);
	return v && !strcmp(v, "yes");
}

/* One prop-filter (CalDAV or CardDAV, `ns` says which) against an object. */
static bool prop_filter_match(const dav_xml_node_t *pf, const char *ns, const char *component, const char *body, size_t len)
{
	const char *name = dav_xml_attr(pf, "name");
	if (!name)
		return true;
	if (dav_xml_child(pf, ns, "is-not-defined"))
		return !dav_text_prop_match(body, len, component, name, NULL);
	const dav_xml_node_t *tm = dav_xml_child(pf, ns, "text-match");
	if (!tm)
		return dav_text_prop_match(body, len, component, name, NULL);
	/* several text-match children (CardDAV): combined by the prop-filter's own test attribute */
	const char *test = dav_xml_attr(pf, "test");
	bool all = test && !strcmp(test, "allof");
	bool result = all;
	for (; tm; tm = dav_xml_next(tm, ns, "text-match")) {
		dav_text_match_t m = {.needle = tm->text, .type = match_type_from(dav_xml_attr(tm, "match-type")),
			.negate = attr_yes(tm, "negate-condition")};
		bool hit = dav_text_prop_match(body, len, component, name, &m);
		if (all && !hit)
			return false;
		if (!all && hit)
			return true;
	}
	return result;
}

typedef struct {
	bool needs_body;
	bool never; /* the filter can match nothing in this collection */
	const dav_xml_node_t *comp; /* the comp-filter for this collection's component, or NULL */
	bool have_range;
	int64_t range_start, range_end;
} cal_filter_t;

/* Reads C:filter once. False = malformed (400 already written). */
static bool cal_filter_prepare(rq_t *rq, const dav_xml_node_t *filter, store_kind_t kind, cal_filter_t *f)
{
	memset(f, 0, sizeof(*f));
	const dav_xml_node_t *vcal = dav_xml_child(filter, DAV_NS_CALDAV, "comp-filter");
	if (!vcal)
		return true;
	const char *vname = dav_xml_attr(vcal, "name");
	if (!vname || strcasecmp(vname, "VCALENDAR") != 0 || dav_xml_child(vcal, DAV_NS_CALDAV, "is-not-defined")) {
		f->never = true;
		return true;
	}
	for (const dav_xml_node_t *cf = dav_xml_child(vcal, DAV_NS_CALDAV, "comp-filter"); cf;
		cf = dav_xml_next(cf, DAV_NS_CALDAV, "comp-filter")) {
		const char *name = dav_xml_attr(cf, "name");
		bool not_defined = dav_xml_child(cf, DAV_NS_CALDAV, "is-not-defined") != NULL;
		bool ours = name && !strcasecmp(name, kind_component(kind));
		if (!ours) {
			/* every object here has exactly this collection's component and no other */
			if (!not_defined && !(name && !strcasecmp(name, "VTIMEZONE")))
				f->never = true;
			continue;
		}
		if (not_defined) {
			f->never = true;
			continue;
		}
		f->comp = cf;
		const dav_xml_node_t *tr = dav_xml_child(cf, DAV_NS_CALDAV, "time-range");
		if (tr) {
			const char *start = dav_xml_attr(tr, "start"), *end = dav_xml_attr(tr, "end");
			f->range_start = DAV_TIME_MIN;
			f->range_end = DAV_TIME_MAX;
			if ((start && !dav_ical_parse_utc(start, &f->range_start)) || (end && !dav_ical_parse_utc(end, &f->range_end)) ||
				(!start && !end)) {
				reply_precondition(rq, 400, "<C:valid-filter/>");
				return false;
			}
			f->have_range = true;
			f->needs_body = true;
		}
		if (dav_xml_child(cf, DAV_NS_CALDAV, "prop-filter"))
			f->needs_body = true;
	}
	return true;
}

static bool cal_filter_match(const cal_filter_t *f, store_kind_t kind, const char *body, size_t len)
{
	if (f->never)
		return false;
	if (!f->comp)
		return true;
	if (f->have_range && !dav_ical_in_range(body, len, kind_component(kind), f->range_start, f->range_end))
		return false;
	for (const dav_xml_node_t *pf = dav_xml_child(f->comp, DAV_NS_CALDAV, "prop-filter"); pf;
		pf = dav_xml_next(pf, DAV_NS_CALDAV, "prop-filter"))
		if (!prop_filter_match(pf, DAV_NS_CALDAV, kind_component(kind), body, len))
			return false;
	return true;
}

static bool card_filter_match(const dav_xml_node_t *filter, const char *body, size_t len)
{
	const dav_xml_node_t *pf = dav_xml_child(filter, DAV_NS_CARDDAV, "prop-filter");
	if (!pf)
		return true;
	const char *test = dav_xml_attr(filter, "test");
	bool all = test && !strcmp(test, "allof");
	for (; pf; pf = dav_xml_next(pf, DAV_NS_CARDDAV, "prop-filter")) {
		bool hit = prop_filter_match(pf, DAV_NS_CARDDAV, NULL, body, len);
		if (all && !hit)
			return false;
		if (!all && hit)
			return true;
	}
	return all;
}

typedef struct {
	const prop_request_t *pr;
	const dav_xml_node_t *filter;
	cal_filter_t cal;
	bool is_cal;
	size_t limit, matched;
	bool truncated;
} query_ctx_t;

static void query_item(rq_t *rq, const resource_t *item, void *vctx)
{
	query_ctx_t *q = vctx;
	bool needs_body = q->is_cal ? q->cal.needs_body : (q->filter && q->filter->first_child);
	bool match = true;
	if (q->is_cal && q->cal.never)
		match = false;
	else if (needs_body) {
		body_cache_t cache = {0};
		size_t len = 0;
		const uint8_t *body = item_body(rq, item, &cache, &len);
		if (body)
			match = q->is_cal ? cal_filter_match(&q->cal, item->kind, (const char *)body, len)
							  : card_filter_match(q->filter, (const char *)body, len);
		free(cache.data);
	}
	if (!match)
		return;
	if (q->limit && q->matched >= q->limit) {
		q->truncated = true;
		return;
	}
	q->matched++;
	add_response(rq, item, q->pr, &rq->res->body);
}

/* <limit><nresults>N</nresults></limit> in either namespace; 0 = none. */
static size_t parse_limit(const dav_xml_node_t *root, const char *ns)
{
	const dav_xml_node_t *limit = dav_xml_child(root, ns, "limit");
	const dav_xml_node_t *n = limit ? dav_xml_child(limit, ns, "nresults") : NULL;
	if (!n)
		return 0;
	long v = strtol(n->text, NULL, 10);
	return v > 0 ? (size_t)v : 0;
}

static void add_truncation_notice(rq_t *rq, const resource_t *coll)
{
	dav_buf_t href;
	dav_buf_init(&href);
	href_resource(rq, coll, &href);
	dav_buf_add(&rq->res->body, "<D:response>");
	add_href_element(&rq->res->body, &href);
	dav_buf_add(&rq->res->body, "<D:status>HTTP/1.1 507 Insufficient Storage</D:status>"
		"<D:error><D:number-of-matches-within-limits/></D:error></D:response>\n");
	dav_buf_free(&href);
}

static void report_query(rq_t *rq, const resource_t *coll, const dav_xml_node_t *root, bool is_cal)
{
	const char *ns = is_cal ? DAV_NS_CALDAV : DAV_NS_CARDDAV;
	prop_request_t pr;
	if (!parse_prop_request(root, &pr)) {
		reply_text(rq, 500, "Out of memory.");
		return;
	}
	query_ctx_t q = {.pr = &pr, .filter = dav_xml_child(root, ns, "filter"), .is_cal = is_cal,
		.limit = parse_limit(root, ns)};
	if (is_cal && !q.filter) {
		free(pr.list);
		reply_precondition(rq, 400, "<C:valid-filter/>");
		return;
	}
	if (is_cal && !cal_filter_prepare(rq, q.filter, coll->kind, &q.cal)) {
		free(pr.list);
		return;
	}
	begin_multistatus(rq);
	if (!for_each_item(rq, coll, query_item, &q)) {
		dav_buf_free(&rq->res->body);
		dav_buf_init(&rq->res->body);
		reply_store_error(rq, STORE_ERR_IO);
	} else {
		if (q.truncated)
			add_truncation_notice(rq, coll);
		end_multistatus(rq);
	}
	free(pr.list);
}

static void report_multiget(rq_t *rq, const resource_t *coll, const dav_xml_node_t *root)
{
	prop_request_t pr;
	if (!parse_prop_request(root, &pr)) {
		reply_text(rq, 500, "Out of memory.");
		return;
	}
	begin_multistatus(rq);
	for (const dav_xml_node_t *h = dav_xml_child(root, DAV_NS_DAV, "href"); h; h = dav_xml_next(h, DAV_NS_DAV, "href")) {
		resource_t item;
		if (resolve_href_item(rq, h->text, coll, &item)) {
			add_response(rq, &item, &pr, &rq->res->body);
		} else {
			/* echo the href exactly as asked, so the client can match it */
			dav_buf_add(&rq->res->body, "<D:response><D:href>");
			dav_buf_add_xml(&rq->res->body, h->text);
			dav_buf_add(&rq->res->body, "</D:href><D:status>HTTP/1.1 404 Not Found</D:status></D:response>\n");
		}
	}
	end_multistatus(rq);
	free(pr.list);
}

static void report_sync(rq_t *rq, const resource_t *coll, const dav_xml_node_t *root)
{
	const dav_xml_node_t *token_node = dav_xml_child(root, DAV_NS_DAV, "sync-token");
	const dav_xml_node_t *level = dav_xml_child(root, DAV_NS_DAV, "sync-level");
	if (level && strcmp(level->text, "1") != 0) {
		reply_precondition(rq, 403, "<D:sync-traversal-supported/>");
		return;
	}
	uint64_t since = 0;
	const char *token = token_node ? token_node->text : "";
	while (*token == ' ' || *token == '\n' || *token == '\r' || *token == '\t')
		token++;
	if (*token) {
		long long id = -1;
		unsigned long long seq = 0;
		int used = 0;
		size_t prefix = strlen(DAV_SYNC_TOKEN_PREFIX);
		bool ok = !strncmp(token, DAV_SYNC_TOKEN_PREFIX, prefix) &&
			sscanf(token + prefix, "%lld/%llu%n", &id, &seq, &used) == 2;
		if (ok) {
			const char *rest = token + prefix + used;
			while (*rest == ' ' || *rest == '\n' || *rest == '\r' || *rest == '\t')
				rest++;
			ok = *rest == '\0' && id == (long long)coll->coll.id && seq <= coll->coll.seq;
		}
		if (!ok) {
			/* the client then starts over with an empty token */
			reply_precondition(rq, 403, "<D:valid-sync-token/>");
			return;
		}
		since = seq;
	}
	prop_request_t pr;
	if (!parse_prop_request(root, &pr)) {
		reply_text(rq, 500, "Out of memory.");
		return;
	}
	size_t limit = parse_limit(root, DAV_NS_DAV);
	store_item_info_t *items = NULL;
	size_t count = 0;
	uint64_t cursor = since;
	store_status_t s = syncd_store_changes(rq->srv->store, coll->coll.id, since, limit, &items, &count, &cursor);
	if (s != STORE_OK) {
		free(pr.list);
		reply_store_error(rq, s);
		return;
	}
	begin_multistatus(rq);
	for (size_t i = 0; i < count; i++) {
		resource_t r = *coll;
		r.type = RES_ITEM;
		snprintf(r.uid, sizeof(r.uid), "%s", items[i].uid);
		r.item = items[i];
		if (servable(&items[i], &coll->coll)) {
			r.have_item = true;
			add_response(rq, &r, &pr, &rq->res->body);
		} else if (since > 0) {
			/* deleted, or no longer servable: the client drops it (a 404 for an href it never had is harmless) */
			add_status_response(rq, &r, "404 Not Found", &rq->res->body);
		}
	}
	free(items);
	/* the token says where the client is now; a truncated answer hands out the cursor of the last change sent */
	store_collection_info_t now = coll->coll;
	bool truncated = limit && count == limit && cursor < coll->coll.seq;
	now.seq = truncated ? cursor : (cursor > coll->coll.seq ? cursor : coll->coll.seq);
	if (truncated)
		add_truncation_notice(rq, coll);
	char out_token[128];
	sync_token_text(&now, out_token, sizeof(out_token));
	dav_buf_addf(&rq->res->body, "<D:sync-token>%s</D:sync-token>\n", out_token);
	end_multistatus(rq);
	free(pr.list);
}

static void do_report(rq_t *rq, const resource_t *r)
{
	if (r->type != RES_COLLECTION) {
		reply_precondition(rq, 403, "<D:supported-report/>");
		return;
	}
	dav_xml_node_t *root = NULL;
	if (!parse_body(rq, &root))
		return;
	if (!root) {
		reply_text(rq, 400, "REPORT needs a body.");
		return;
	}
	bool is_cal = r->kind != STORE_KIND_CONTACTS;
	if (dav_xml_is(root, DAV_NS_DAV, "sync-collection"))
		report_sync(rq, r, root);
	else if (is_cal && dav_xml_is(root, DAV_NS_CALDAV, "calendar-query"))
		report_query(rq, r, root, true);
	else if (is_cal && dav_xml_is(root, DAV_NS_CALDAV, "calendar-multiget"))
		report_multiget(rq, r, root);
	else if (!is_cal && dav_xml_is(root, DAV_NS_CARDDAV, "addressbook-query"))
		report_query(rq, r, root, false);
	else if (!is_cal && dav_xml_is(root, DAV_NS_CARDDAV, "addressbook-multiget"))
		report_multiget(rq, r, root);
	else
		reply_precondition(rq, 403, "<D:supported-report/>");
	dav_xml_free(root);
}

/* ---- the handler ---- */

static bool authenticate(rq_t *rq)
{
	dav_server_t *srv = rq->srv;
	if (srv->config.auth == DAV_AUTH_NONE) {
		snprintf(rq->user, sizeof(rq->user), "anonymous");
		rq->access = DAV_ACCESS_WRITE;
	} else {
		const char *header = dav_http_header(rq->req, "Authorization");
		char password[DAV_AUTH_PASSWORD_MAX];
		rq->access = DAV_ACCESS_NONE;
		if (header && dav_basic_parse(header, rq->user, password)) {
			rq->access = dav_users_check(srv->users, rq->user, password);
			explicit_bzero(password, sizeof(password));
			if (rq->access == DAV_ACCESS_NONE) {
				sr_warning("dav: failed login for '%.63s' from %s", dav_user_name_valid(rq->user) ? rq->user : "?",
					rq->req->peer);
				if (srv->auth_fail_delay_ms > 0)
					usleep((useconds_t)srv->auth_fail_delay_ms * 1000);
			}
		}
		if (rq->access == DAV_ACCESS_NONE) {
			char challenge[160];
			snprintf(challenge, sizeof(challenge), "Basic realm=\"%s\", charset=\"UTF-8\"", srv->config.realm);
			dav_http_add_header(rq->res, "WWW-Authenticate", challenge);
			reply_text(rq, 401, "Log in with a Syncd DAV user name and password.");
			return false;
		}
	}
	if (srv->config.read_only && rq->access > DAV_ACCESS_READ)
		rq->access = DAV_ACCESS_READ;
	return true;
}

static bool dav_allow_body(void *ctx, const dav_http_request_t *req, dav_http_response_t *res)
{
	rq_t rq = {.srv = ctx, .req = req, .res = res};
	return authenticate(&rq);
}

void dav_server_handle(void *ctx, const dav_http_request_t *req, dav_http_response_t *res)
{
	dav_server_t *srv = ctx;
	rq_t rq = {.srv = srv, .req = req, .res = res};
	const char *method = req->method;
	sr_trace("dav: %s %s from %s", method, req->target, req->peer);
	dav_http_add_header(res, "DAV", DAV_COMPLIANCE);

	char segs[MAX_SEGMENTS][SEGMENT_SIZE];
	int n = split_path(req->target, segs);
	if (n < 0) {
		reply_text(&rq, 400, "Malformed request path.");
		return;
	}
	/* RFC 6764 discovery: no login needed to be told where the service lives */
	if (n == 2 && !strcmp(segs[0], ".well-known") && (!strcmp(segs[1], "caldav") || !strcmp(segs[1], "carddav"))) {
		char location[128];
		snprintf(location, sizeof(location), "%s/", srv->config.base_path);
		dav_http_add_header(res, "Location", location);
		reply_text(&rq, 301, "The DAV service is at the Location given.");
		return;
	}
	if (!authenticate(&rq))
		return;

	resource_t r;
	bool found = false;
	bool under_base = n >= srv->base_count;
	for (int i = 0; under_base && i < srv->base_count; i++)
		under_base = !strcmp(segs[i], srv->base_segments[i]);
	if (under_base) {
		found = resolve(&rq, segs + srv->base_count, n - srv->base_count, &r);
	} else if (n == 0 && (!strcmp(method, "PROPFIND") || !strcmp(method, "OPTIONS"))) {
		/* clients that skip /.well-known ask the server root who they are */
		memset(&r, 0, sizeof(r));
		r.type = RES_ROOT;
		r.alias_root = true;
		found = true;
	}
	if (!found) {
		reply_text(&rq, 404, "No such resource.");
		return;
	}

	if (!strcmp(method, "OPTIONS"))
		do_options(&rq, &r);
	else if (!strcmp(method, "PROPFIND"))
		do_propfind(&rq, &r);
	else if (!strcmp(method, "GET") || !strcmp(method, "HEAD"))
		do_get(&rq, &r);
	else if (!strcmp(method, "PUT"))
		do_put(&rq, &r);
	else if (!strcmp(method, "DELETE"))
		do_delete(&rq, &r);
	else if (!strcmp(method, "REPORT"))
		do_report(&rq, &r);
	else if (!strcmp(method, "PROPPATCH"))
		do_proppatch(&rq, &r);
	else if (!strcmp(method, "MKCALENDAR") || !strcmp(method, "MKCOL") || !strcmp(method, "MOVE") || !strcmp(method, "COPY") ||
		!strcmp(method, "POST") || !strcmp(method, "LOCK") || !strcmp(method, "UNLOCK")) {
		/* collections mirror the device's datastores: they cannot be made, moved or copied */
		dav_http_add_header(res, "Allow", allow_for(&r));
		reply_text(&rq, 405, "Not supported: collections are fixed, one per device datastore.");
	} else {
		reply_text(&rq, 501, "Method not implemented.");
	}
}

/* ---- lifecycle ---- */

dav_server_t *dav_server_create(const dav_server_options_t *options, char *err, size_t err_size)
{
	if (err && err_size)
		err[0] = '\0';
	if (!options || !options->store || !options->config) {
		if (err && err_size)
			snprintf(err, err_size, "the DAV server needs a store and a configuration");
		return NULL;
	}
	char check[300];
	if (!dav_config_check(options->config, check, sizeof(check))) {
		if (err && err_size)
			snprintf(err, err_size, "%s", check);
		return NULL;
	}
	dav_server_t *srv = calloc(1, sizeof(*srv));
	if (!srv) {
		if (err && err_size)
			snprintf(err, err_size, "out of memory");
		return NULL;
	}
	srv->store = options->store;
	srv->config = *options->config;
	srv->changed = options->changed;
	srv->changed_ctx = options->changed_ctx;
	srv->auth_fail_delay_ms = options->auth_fail_delay_ms < 0 ? 500 : options->auth_fail_delay_ms;

	char base[sizeof(srv->config.base_path)];
	snprintf(base, sizeof(base), "%s", srv->config.base_path);
	char *save = NULL;
	for (char *seg = strtok_r(base, "/", &save); seg; seg = strtok_r(NULL, "/", &save)) {
		if (srv->base_count >= MAX_SEGMENTS - 4) {
			if (err && err_size)
				snprintf(err, err_size, "[services.dav] base_path has too many segments");
			free(srv);
			return NULL;
		}
		snprintf(srv->base_segments[srv->base_count++], sizeof(srv->base_segments[0]), "%s", seg);
	}
	if (srv->config.auth == DAV_AUTH_BASIC) {
		srv->users = dav_users_open(srv->config.users_file);
		if (!srv->users) {
			if (err && err_size)
				snprintf(err, err_size, "cannot set up the DAV user list");
			free(srv);
			return NULL;
		}
	}
	return srv;
}

dav_server_t *dav_server_start(const dav_server_options_t *options, char *err, size_t err_size)
{
	dav_server_t *srv = dav_server_create(options, err, err_size);
	if (!srv)
		return NULL;
	dav_http_options_t http = {.bind = srv->config.bind, .port = srv->config.port, .handler = dav_server_handle,
		.handler_ctx = srv, .allow_body = dav_allow_body};
	srv->http = dav_http_server_start(&http, err, err_size);
	if (!srv->http) {
		dav_server_stop(srv);
		return NULL;
	}
	return srv;
}

int dav_server_port(const dav_server_t *server)
{
	return server && server->http ? dav_http_server_port(server->http) : 0;
}

void dav_server_stop(dav_server_t *server)
{
	if (!server)
		return;
	dav_http_server_stop(server->http);
	dav_users_close(server->users);
	free(server);
}
