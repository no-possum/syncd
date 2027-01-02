/* SPDX-License-Identifier: MIT */
/* api_core.c -- see api_core.h. */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "api_core.h"

#include "../identity/device_registry.h"
#include "../identity/session_directory.h"
#include "../sync/sync_prefs.h"
#include "sjson.h"

#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <strings.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define JSONRPC_PARSE_ERROR (-32700)
#define JSONRPC_INVALID_REQUEST (-32600)
#define JSONRPC_METHOD_NOT_FOUND (-32601)
#define JSONRPC_INVALID_PARAMS (-32602)
#define JSONRPC_APP_ERROR (-32000)

typedef struct {
	uint64_t seq;
	char topic[64];
	char *line;
} ring_event_t;

struct syncd_api {
	syncd_store_t *store;
	char profile_dir[512];
	char config_path[512];
	char daemon_version[32];
	syncd_api_config_t config;
	time_t started;
	pthread_mutex_t lock; /* conns, ring, event_seq */
	api_conn_t *conns;
	uint64_t event_seq;
	ring_event_t ring[SYNCD_API_EVENT_RING];
	unsigned ring_next;
	/* methods and capabilities registered by the daemon (guarded by lock) */
	struct {
		const char *name;
		api_role_t role;
		const char *summary;
		syncd_api_method_fn fn;
		void *ctx;
	} ext[SYNCD_API_MAX_EXT_METHODS];
	int ext_count;
	char ext_caps[SYNCD_API_MAX_EXT_CAPABILITIES][32];
	int ext_cap_count;
	syncd_api_store_observer_fn store_observer; /* guarded by lock */
	void *store_observer_ctx;
};

typedef struct {
	syncd_api_t *api;
	api_conn_t *conn;
	const sjson_value_t *params;
	sjson_out_t *out; /* the handler writes exactly one JSON value: the result */
	int err_code;    /* 0 = success */
	const char *err_name;
	char err_msg[300];
	bool have_current_rev;
	uint64_t current_rev;
	char err_name_buf[32];
} call_t;

typedef void (*method_fn)(call_t *c);

typedef struct {
	const char *name;
	api_role_t role;
	method_fn fn;
	const char *summary;
} method_t;

const char *api_role_str(api_role_t role)
{
	switch (role) {
	case API_ROLE_NONE: return "none";
	case API_ROLE_READER: return "reader";
	case API_ROLE_USER: return "user";
	case API_ROLE_ADMIN: return "admin";
	}
	return "?";
}

static void fail(call_t *c, int code, const char *name, const char *fmt, ...)
{
	c->err_code = code;
	c->err_name = name;
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(c->err_msg, sizeof(c->err_msg), fmt, ap);
	va_end(ap);
}

static void fail_store(call_t *c, store_status_t s)
{
	const char *name = "store_error";
	switch (s) {
	case STORE_ERR_NOT_FOUND: name = "not_found"; break;
	case STORE_ERR_CONFLICT: name = "conflict"; break;
	case STORE_ERR_INVALID: name = "invalid_params"; break;
	case STORE_ERR_BUSY: name = "busy"; break;
	default: break;
	}
	const char *detail = syncd_store_last_error(c->api->store);
	fail(c, s == STORE_ERR_INVALID ? JSONRPC_INVALID_PARAMS : JSONRPC_APP_ERROR, name, "%s%s%s", store_status_str(s),
		detail && *detail ? ": " : "", detail ? detail : "");
}

static void iso_time(time_t t, char out[32])
{
	struct tm tm;
	gmtime_r(&t, &tm);
	strftime(out, 32, "%Y-%m-%dT%H:%M:%SZ", &tm);
}

static void sjson_kv_time(sjson_out_t *o, const char *key, time_t t)
{
	if (t <= 0) {
		sjson_key(o, key);
		sjson_null(o);
		return;
	}
	char buf[32];
	iso_time(t, buf);
	sjson_kv_string(o, key, buf);
}

/* ---------------- events ---------------- */

static bool topic_matches(const char *pattern, const char *topic)
{
	size_t len = strlen(pattern);
	if (len == 1 && pattern[0] == '*')
		return true;
	if (len >= 2 && pattern[len - 1] == '*' && pattern[len - 2] == '.')
		return strncmp(pattern, topic, len - 1) == 0;
	return strcmp(pattern, topic) == 0;
}

static bool conn_wants(const api_conn_t *conn, const char *topic)
{
	for (int i = 0; i < conn->topic_count; i++)
		if (topic_matches(conn->topics[i], topic))
			return true;
	return false;
}

uint64_t syncd_api_emit(syncd_api_t *api, const char *topic, const char *device, const char *data_json)
{
	if (!api || !topic)
		return 0;
	pthread_mutex_lock(&api->lock);
	uint64_t seq = ++api->event_seq;
	sjson_out_t o;
	sjson_out_init(&o);
	sjson_object_begin(&o);
	sjson_kv_string(&o, "jsonrpc", "2.0");
	sjson_kv_string(&o, "method", "event");
	sjson_key(&o, "params");
	sjson_object_begin(&o);
	sjson_kv_uint(&o, "seq", seq);
	sjson_kv_time(&o, "time", time(NULL));
	sjson_kv_string(&o, "topic", topic);
	if (device && *device)
		sjson_kv_string(&o, "device", device);
	sjson_key(&o, "data");
	sjson_raw(&o, data_json && *data_json ? data_json : "{}");
	sjson_object_end(&o);
	sjson_object_end(&o);
	const char *line = sjson_out_text(&o);
	if (line) {
		ring_event_t *slot = &api->ring[api->ring_next];
		api->ring_next = (api->ring_next + 1) % SYNCD_API_EVENT_RING;
		free(slot->line);
		slot->line = strdup(line);
		slot->seq = seq;
		snprintf(slot->topic, sizeof(slot->topic), "%s", topic);
		for (api_conn_t *conn = api->conns; conn; conn = conn->next)
			if (conn->push && conn_wants(conn, topic))
				conn->push(conn, line);
	}
	sjson_out_free(&o);
	pthread_mutex_unlock(&api->lock);
	return seq;
}

static void emit_store_changed(syncd_api_t *api, const store_collection_info_t *ci)
{
	sjson_out_t o;
	sjson_out_init(&o);
	sjson_object_begin(&o);
	sjson_kv_string(&o, "kind", store_kind_str(ci->kind));
	sjson_kv_string(&o, "collection", ci->name);
	sjson_kv_uint(&o, "seq", ci->seq);
	sjson_object_end(&o);
	syncd_api_emit(api, "store.changed", ci->device_key, sjson_out_text(&o));
	sjson_out_free(&o);
	pthread_mutex_lock(&api->lock);
	syncd_api_store_observer_fn observer = api->store_observer;
	void *observer_ctx = api->store_observer_ctx;
	pthread_mutex_unlock(&api->lock);
	if (observer)
		observer(observer_ctx, ci->device_key);
}

void syncd_api_set_store_observer(syncd_api_t *api, syncd_api_store_observer_fn fn, void *ctx)
{
	if (!api)
		return;
	pthread_mutex_lock(&api->lock);
	api->store_observer = fn;
	api->store_observer_ctx = ctx;
	pthread_mutex_unlock(&api->lock);
}

void syncd_api_notify_store_changed(syncd_api_t *api, int64_t collection)
{
	store_collection_info_t ci;
	if (api && api->store && syncd_store_collection_info(api->store, collection, &ci) == STORE_OK)
		emit_store_changed(api, &ci);
}

void syncd_api_conn_attach(syncd_api_t *api, api_conn_t *conn)
{
	pthread_mutex_lock(&api->lock);
	conn->next = api->conns;
	api->conns = conn;
	pthread_mutex_unlock(&api->lock);
}

void syncd_api_conn_detach(syncd_api_t *api, api_conn_t *conn)
{
	pthread_mutex_lock(&api->lock);
	for (api_conn_t **p = &api->conns; *p; p = &(*p)->next)
		if (*p == conn) {
			*p = conn->next;
			break;
		}
	conn->next = NULL;
	pthread_mutex_unlock(&api->lock);
}

/* ---------------- parameter helpers ---------------- */

static const char *param_string(call_t *c, const char *key, bool required)
{
	const sjson_value_t *v = sjson_get(c->params, key);
	if (v && v->type == SJSON_STRING)
		return v->string;
	if (v && v->type != SJSON_NULL) {
		fail(c, JSONRPC_INVALID_PARAMS, "invalid_params", "'%s' must be a string", key);
		return NULL;
	}
	if (required)
		fail(c, JSONRPC_INVALID_PARAMS, "invalid_params", "'%s' is required", key);
	return NULL;
}

/* Non-negative integer parameter. Returns false and fails the call on a bad value. */
static bool param_uint(call_t *c, const char *key, uint64_t fallback, uint64_t *out)
{
	const sjson_value_t *v = sjson_get(c->params, key);
	*out = fallback;
	if (!v || v->type == SJSON_NULL)
		return true;
	if (v->type != SJSON_NUMBER || !v->is_integer || v->integer < 0) {
		fail(c, JSONRPC_INVALID_PARAMS, "invalid_params", "'%s' must be a non-negative integer", key);
		return false;
	}
	*out = (uint64_t)v->integer;
	return true;
}

static bool need_store(call_t *c)
{
	if (c->api->store)
		return true;
	fail(c, JSONRPC_APP_ERROR, "store_error", "the canonical store is not available");
	return false;
}

/* Resolves {"device", "kind", "collection"?} to a collection id. */
static bool param_collection(call_t *c, bool create, int64_t *collection)
{
	const char *device = param_string(c, "device", true);
	if (!device)
		return false;
	const char *kind_text = param_string(c, "kind", true);
	if (!kind_text)
		return false;
	store_kind_t kind;
	if (!store_kind_parse(kind_text, &kind)) {
		fail(c, JSONRPC_INVALID_PARAMS, "invalid_params", "unknown kind '%s' (files, contacts, calendar, tasks, other)",
			kind_text);
		return false;
	}
	const char *name = param_string(c, "collection", false);
	if (c->err_code)
		return false;
	store_status_t s = create ? syncd_store_collection_ensure(c->api->store, device, NULL, kind, name, collection)
							  : syncd_store_collection_find(c->api->store, device, kind, name, collection);
	if (s == STORE_ERR_NOT_FOUND) {
		fail(c, JSONRPC_APP_ERROR, "not_found", "device '%s' has no %s collection in the store", device, kind_text);
		return false;
	}
	if (s != STORE_OK) {
		fail_store(c, s);
		return false;
	}
	return true;
}

/* ---------------- JSON shapes ---------------- */

static void write_item(sjson_out_t *o, const store_item_info_t *it, const store_collection_info_t *ci)
{
	char etag[40];
	snprintf(etag, sizeof(etag), "\"%llu\"", (unsigned long long)it->rev);
	sjson_object_begin(o);
	sjson_kv_string(o, "uid", it->uid);
	if (ci) {
		sjson_kv_string(o, "device", ci->device_key);
		sjson_kv_string(o, "collection", ci->name);
	}
	sjson_kv_string(o, "kind", store_kind_str(it->kind));
	sjson_kv_uint(o, "rev", it->rev);
	sjson_kv_string(o, "etag", etag);
	sjson_kv_bool(o, "deleted", it->deleted);
	sjson_kv_string(o, "origin", store_origin_str(it->origin));
	if (it->origin_detail[0])
		sjson_kv_string(o, "origin_detail", it->origin_detail);
	sjson_kv_time(o, "modified", it->modified);
	sjson_kv_string(o, "summary", it->summary);
	if (it->kind == STORE_KIND_FILES) {
		sjson_kv_string(o, "path", it->path);
		sjson_kv_bool(o, "is_directory", it->is_directory);
	}
	if (it->dt_start || it->dt_end) {
		sjson_kv_int(o, "dt_start", it->dt_start);
		sjson_kv_int(o, "dt_end", it->dt_end);
	}
	sjson_key(o, "device_state");
	sjson_object_begin(o);
	sjson_key(o, "object_id");
	if (it->have_object_id)
		sjson_hex32(o, it->object_id);
	else
		sjson_null(o);
	sjson_kv_uint(o, "synced_rev", it->device_synced_rev);
	sjson_kv_bool(o, "pending", it->pending);
	sjson_object_end(o);
	sjson_key(o, "decoded");
	if (it->have_decoded) {
		sjson_object_begin(o);
		sjson_kv_string(o, "media_type", it->media_type);
		sjson_kv_string(o, "status", store_decode_status_str(it->decode_status));
		sjson_kv_uint(o, "decoder_version", it->decoder_version);
		sjson_kv_uint(o, "length", it->decoded_length);
		sjson_object_end(o);
	} else {
		sjson_null(o);
	}
	sjson_key(o, "raw");
	if (it->have_raw) {
		sjson_object_begin(o);
		sjson_kv_string(o, "sha256", it->raw_sha256);
		sjson_kv_uint(o, "length", it->raw_length);
		sjson_kv_uint(o, "flags", it->raw_flags);
		sjson_object_end(o);
	} else {
		sjson_null(o);
	}
	sjson_object_end(o);
}

static void write_collection(sjson_out_t *o, const store_collection_info_t *ci)
{
	sjson_object_begin(o);
	sjson_kv_string(o, "device", ci->device_key);
	sjson_kv_string(o, "device_name", ci->device_name);
	sjson_kv_string(o, "kind", store_kind_str(ci->kind));
	sjson_kv_string(o, "collection", ci->name);
	sjson_kv_string(o, "rra_datastore", ci->rra_datastore);
	sjson_kv_uint(o, "seq", ci->seq);
	sjson_kv_uint(o, "items", ci->item_count);
	sjson_kv_uint(o, "pending", ci->pending_count);
	sjson_object_end(o);
}

static const method_t g_methods[];
static const char *const g_topics[] = {"device.connected", "device.disconnected", "device.state",
	"device.password_needed", "store.changed", "prefs.changed", "events.overflow", "sync.started", "sync.progress",
	"sync.finished", "session.started", "session.changed", "session.stopped", "network.changed", "operation.started",
	"operation.progress", "operation.finished", NULL};

static void write_capabilities(sjson_out_t *o, const syncd_api_t *api)
{
	sjson_array_begin(o);
	sjson_string(o, "devices");
	sjson_string(o, "events");
	sjson_string(o, "sync.prefs");
	if (api->store) {
		sjson_string(o, "store");
		sjson_string(o, "store.write");
	}
	for (int i = 0; i < api->ext_cap_count; i++)
		sjson_string(o, api->ext_caps[i]);
	sjson_array_end(o);
}

/* ---------------- methods: syncd.* ---------------- */

static void m_hello(call_t *c)
{
	const char *client = param_string(c, "client", false);
	if (c->err_code)
		return;
	/* "api": the major version the client was written for, as a string or a number */
	const sjson_value_t *want = sjson_get(c->params, "api");
	long major = SYNCD_API_VERSION_MAJOR;
	if (want && want->type == SJSON_STRING)
		major = strtol(want->string, NULL, 10);
	else if (want && want->type == SJSON_NUMBER && want->is_integer)
		major = (long)want->integer;
	else if (want && want->type != SJSON_NULL) {
		fail(c, JSONRPC_INVALID_PARAMS, "invalid_params", "'api' must be a major version, such as \"%d\"",
			SYNCD_API_VERSION_MAJOR);
		return;
	}
	if (major != SYNCD_API_VERSION_MAJOR) {
		fail(c, JSONRPC_APP_ERROR, "unsupported_api", "this daemon speaks API major version %d only",
			SYNCD_API_VERSION_MAJOR);
		return;
	}
	if (c->conn->role == API_ROLE_NONE) {
		fail(c, JSONRPC_APP_ERROR, "permission_denied",
			"uid %ld has no access to Syncd; add the user to the '%s' group", (long)c->conn->uid,
			c->api->config.socket_group[0] ? c->api->config.socket_group : SYNCD_API_GROUP_DEFAULT);
		return;
	}
	snprintf(c->conn->client, sizeof(c->conn->client), "%s", client ? client : "");
	c->conn->hello_done = true;

	char version[16];
	snprintf(version, sizeof(version), "%d.%d", SYNCD_API_VERSION_MAJOR, SYNCD_API_VERSION_MINOR);
	sjson_object_begin(c->out);
	sjson_kv_string(c->out, "api", version);
	sjson_kv_string(c->out, "daemon", c->api->daemon_version);
	sjson_kv_string(c->out, "role", api_role_str(c->conn->role));
	sjson_key(c->out, "capabilities");
	write_capabilities(c->out, c->api);
	sjson_object_end(c->out);
}

static void m_describe(call_t *c)
{
	sjson_object_begin(c->out);
	sjson_key(c->out, "methods");
	sjson_array_begin(c->out);
	for (const method_t *m = g_methods; m->name; m++) {
		sjson_object_begin(c->out);
		sjson_kv_string(c->out, "name", m->name);
		sjson_kv_string(c->out, "role", api_role_str(m->role));
		sjson_kv_string(c->out, "summary", m->summary);
		sjson_kv_bool(c->out, "allowed", c->conn->role >= m->role);
		sjson_object_end(c->out);
	}
	pthread_mutex_lock(&c->api->lock);
	for (int i = 0; i < c->api->ext_count; i++) {
		sjson_object_begin(c->out);
		sjson_kv_string(c->out, "name", c->api->ext[i].name);
		sjson_kv_string(c->out, "role", api_role_str(c->api->ext[i].role));
		sjson_kv_string(c->out, "summary", c->api->ext[i].summary);
		sjson_kv_bool(c->out, "allowed", c->conn->role >= c->api->ext[i].role);
		sjson_object_end(c->out);
	}
	pthread_mutex_unlock(&c->api->lock);
	sjson_array_end(c->out);
	sjson_key(c->out, "topics");
	sjson_array_begin(c->out);
	for (int i = 0; g_topics[i]; i++)
		sjson_string(c->out, g_topics[i]);
	sjson_array_end(c->out);
	sjson_object_end(c->out);
}

static void m_status(call_t *c)
{
	syncd_api_t *api = c->api;
	session_entry_t sessions[SESSION_DIRECTORY_MAX];
	int live = session_directory_snapshot(sessions, SESSION_DIRECTORY_MAX);
	char version[16];
	snprintf(version, sizeof(version), "%d.%d", SYNCD_API_VERSION_MAJOR, SYNCD_API_VERSION_MINOR);

	sjson_object_begin(c->out);
	sjson_kv_string(c->out, "daemon", api->daemon_version);
	sjson_kv_string(c->out, "api", version);
	sjson_kv_int(c->out, "pid", (int64_t)getpid());
	sjson_kv_time(c->out, "started", api->started);
	sjson_kv_int(c->out, "uptime_seconds", (int64_t)(time(NULL) - api->started));
	sjson_kv_int(c->out, "sessions", live);
	sjson_key(c->out, "capabilities");
	write_capabilities(c->out, api);
	sjson_key(c->out, "store");
	if (api->store) {
		store_collection_info_t *cols = NULL;
		size_t n = 0;
		uint64_t items = 0, pending = 0;
		if (syncd_store_collections(api->store, NULL, &cols, &n) == STORE_OK)
			for (size_t i = 0; i < n; i++) {
				items += cols[i].item_count;
				pending += cols[i].pending_count;
			}
		free(cols);
		sjson_object_begin(c->out);
		sjson_kv_bool(c->out, "available", true);
		sjson_kv_uint(c->out, "collections", n);
		sjson_kv_uint(c->out, "items", items);
		sjson_kv_uint(c->out, "pending", pending);
		sjson_kv_string(c->out, "conflict", store_conflict_policy_str(api->config.conflict));
		if (c->conn->role >= API_ROLE_ADMIN)
			sjson_kv_string(c->out, "path", api->config.store_path);
		sjson_object_end(c->out);
	} else {
		sjson_object_begin(c->out);
		sjson_kv_bool(c->out, "available", false);
		sjson_object_end(c->out);
	}
	sjson_object_end(c->out);
}

/* ---------------- methods: device.* ---------------- */

static const session_entry_t *find_session(const session_entry_t *sessions, int count, const char *device_name)
{
	for (int i = 0; i < count; i++)
		if (strcasecmp(sessions[i].device_name, device_name) == 0)
			return &sessions[i];
	return NULL;
}

/* Never includes the cached password, the password key or the pseudo GUID. */
static void write_device(sjson_out_t *o, const device_profile_t *p, const session_entry_t *live)
{
	sjson_object_begin(o);
	sjson_kv_string(o, "device", p->name);
	sjson_kv_string(o, "name", p->name);
	sjson_kv_string(o, "platform", p->platform_name);
	sjson_kv_string(o, "model", p->model_name);
	sjson_kv_int(o, "os_major", p->os_major);
	sjson_kv_int(o, "os_minor", p->os_minor);
	sjson_key(o, "partner_id");
	sjson_hex32(o, live ? live->current_partner_id : p->current_partner_id);
	sjson_kv_time(o, "last_seen", p->last_seen);
	sjson_kv_string(o, "last_transport", p->last_transport);
	sjson_kv_bool(o, "connected", live != NULL);
	sjson_key(o, "session");
	if (live) {
		sjson_object_begin(o);
		sjson_kv_string(o, "id", live->id);
		sjson_kv_string(o, "state", live->state == SESSION_STATE_NEED_PASSWORD ? "need_password" : "ready");
		sjson_kv_time(o, "since", live->since);
		sjson_kv_string(o, "host_address", live->local_ip);
		sjson_kv_string(o, "device_address", live->remote_ip);
		sjson_kv_bool(o, "password_protected", live->pw_key != 0);
		sjson_object_end(o);
	} else {
		sjson_null(o);
	}
	sjson_object_end(o);
}

static void m_device_list(call_t *c)
{
	session_entry_t sessions[SESSION_DIRECTORY_MAX];
	int live = session_directory_snapshot(sessions, SESSION_DIRECTORY_MAX);
	char (*names)[128] = calloc(256, 128);
	if (!names) {
		fail(c, JSONRPC_APP_ERROR, "internal_error", "out of memory");
		return;
	}
	int n = device_registry_list(c->api->profile_dir, names, 256);
	sjson_object_begin(c->out);
	sjson_key(c->out, "devices");
	sjson_array_begin(c->out);
	bool seen[SESSION_DIRECTORY_MAX] = {false};
	for (int i = 0; i < n; i++) {
		device_profile_t p;
		if (!device_registry_load(c->api->profile_dir, names[i], &p))
			continue;
		const session_entry_t *s = find_session(sessions, live, p.name);
		if (s)
			seen[s - sessions] = true;
		write_device(c->out, &p, s);
	}
	/* a live session whose profile could not be read is still reported */
	for (int i = 0; i < live; i++) {
		if (seen[i])
			continue;
		device_profile_t p;
		memset(&p, 0, sizeof(p));
		snprintf(p.name, sizeof(p.name), "%s", sessions[i].device_name);
		snprintf(p.model_name, sizeof(p.model_name), "%s", sessions[i].model_name);
		write_device(c->out, &p, &sessions[i]);
	}
	sjson_array_end(c->out);
	sjson_object_end(c->out);
	free(names);
}

bool syncd_api_write_device(syncd_api_t *api, const char *device, sjson_out_t *out)
{
	session_entry_t sessions[SESSION_DIRECTORY_MAX];
	int live = session_directory_snapshot(sessions, SESSION_DIRECTORY_MAX);
	device_profile_t p;
	if (!device_registry_load(api->profile_dir, device, &p)) {
		const session_entry_t *s = find_session(sessions, live, device);
		if (!s)
			return false;
		memset(&p, 0, sizeof(p));
		snprintf(p.name, sizeof(p.name), "%s", s->device_name);
		snprintf(p.model_name, sizeof(p.model_name), "%s", s->model_name);
	}
	write_device(out, &p, find_session(sessions, live, p.name));
	return true;
}

static void m_device_get(call_t *c)
{
	const char *device = param_string(c, "device", true);
	if (device && !syncd_api_write_device(c->api, device, c->out))
		fail(c, JSONRPC_APP_ERROR, "not_found", "no device named '%s'", device);
}

static void m_device_password_provide(call_t *c)
{
	const char *password = param_string(c, "password", true);
	if (!password)
		return;
	const char *selector = param_string(c, "device", false);
	if (c->err_code)
		return;
	if (strlen(password) >= SESSION_PASSWORD_MAX) {
		fail(c, JSONRPC_INVALID_PARAMS, "invalid_params", "password too long");
		return;
	}
	session_pw_result_t r = session_directory_offer_password(selector, password, 20000);
	switch (r) {
	case SESSION_PW_ACCEPTED:
	case SESSION_PW_REJECTED:
		sjson_object_begin(c->out);
		sjson_kv_bool(c->out, "accepted", r == SESSION_PW_ACCEPTED);
		sjson_object_end(c->out);
		return;
	case SESSION_PW_NO_SESSION:
		fail(c, JSONRPC_APP_ERROR, "not_found", "no device is waiting for a password");
		return;
	case SESSION_PW_AMBIGUOUS:
		fail(c, JSONRPC_INVALID_PARAMS, "invalid_params", "several devices are waiting for a password; name one in 'device'");
		return;
	case SESSION_PW_BUSY:
		fail(c, JSONRPC_APP_ERROR, "busy", "another password is being tried for that device");
		return;
	case SESSION_PW_TIMEOUT:
		fail(c, JSONRPC_APP_ERROR, "timeout", "the device did not answer the password in time");
		return;
	default:
		fail(c, JSONRPC_APP_ERROR, "device_error", "the device went away while the password was being tried");
		return;
	}
}

/* ---------------- methods: sync.prefs.* ---------------- */

static bool load_global_prefs(call_t *c, sync_global_config_t *global)
{
	char err[256] = "";
	sync_global_defaults(global);
	if (sync_global_load_file(global, c->api->config_path, err, sizeof(err)) < 0) {
		fail(c, JSONRPC_APP_ERROR, "config_error", "%s", err);
		return false;
	}
	return true;
}

static void write_prefs(call_t *c, const sync_global_config_t *global, const char *device,
	const sync_device_prefs_t *prefs)
{
	sjson_object_begin(c->out);
	sjson_key(c->out, "global");
	sjson_object_begin(c->out);
	sjson_kv_bool(c->out, "replication", global->rra_enabled);
	sjson_kv_bool(c->out, "automatic", global->automatic);
	sjson_key(c->out, "streams");
	sjson_object_begin(c->out);
	for (int s = 0; s < SYNC_STREAM_COUNT; s++)
		sjson_kv_bool(c->out, sync_stream_name((sync_stream_t)s), global->stream[s]);
	sjson_object_end(c->out);
	sjson_kv_string(c->out, "conflict", store_conflict_policy_str(c->api->config.conflict));
	sjson_object_end(c->out);
	if (device && prefs) {
		sjson_key(c->out, "device");
		sjson_object_begin(c->out);
		sjson_kv_string(c->out, "device", device);
		sjson_kv_string(c->out, "automatic", sync_pref_str(prefs->automatic));
		sync_effective_t ea = sync_prefs_effective_automatic(global, prefs);
		sjson_kv_bool(c->out, "automatic_effective", ea.enabled);
		sjson_key(c->out, "streams");
		sjson_object_begin(c->out);
		for (int s = 0; s < SYNC_STREAM_COUNT; s++) {
			sync_effective_t e = sync_prefs_effective_stream(global, prefs, (sync_stream_t)s);
			sjson_key(c->out, sync_stream_name((sync_stream_t)s));
			sjson_object_begin(c->out);
			sjson_kv_string(c->out, "setting", sync_pref_str(prefs->stream[s]));
			sjson_kv_bool(c->out, "effective", e.enabled);
			sjson_kv_string(c->out, "why", e.reason);
			sjson_object_end(c->out);
		}
		sjson_object_end(c->out);
		sjson_object_end(c->out);
	}
	sjson_object_end(c->out);
}

static void m_prefs_get(call_t *c)
{
	const char *device = param_string(c, "device", false);
	if (c->err_code)
		return;
	sync_global_config_t global;
	if (!load_global_prefs(c, &global))
		return;
	sync_device_prefs_t prefs;
	if (device && !sync_device_prefs_load(c->api->profile_dir, device, &prefs)) {
		fail(c, JSONRPC_APP_ERROR, "config_error", "cannot read the sync preferences of '%s'", device);
		return;
	}
	write_prefs(c, &global, device, device ? &prefs : NULL);
}

static bool parse_pref_value(call_t *c, const sjson_value_t *v, const char *what, sync_pref_t *out)
{
	if (v->type == SJSON_BOOL) {
		*out = v->boolean ? SYNC_PREF_ON : SYNC_PREF_OFF;
		return true;
	}
	if (v->type == SJSON_STRING) {
		if (!strcmp(v->string, "on")) {
			*out = SYNC_PREF_ON;
			return true;
		}
		if (!strcmp(v->string, "off")) {
			*out = SYNC_PREF_OFF;
			return true;
		}
		if (!strcmp(v->string, "default")) {
			*out = SYNC_PREF_DEFAULT;
			return true;
		}
	}
	fail(c, JSONRPC_INVALID_PARAMS, "invalid_params", "'%s' must be \"on\", \"off\" or \"default\"", what);
	return false;
}

/* Per-device preferences only. The global switches live in syncd.conf and are
 * changed by editing it: the API never rewrites the configuration file. */
static void m_prefs_set(call_t *c)
{
	const char *device = param_string(c, "device", true);
	if (!device)
		return;
	device_profile_t profile;
	if (!device_registry_load(c->api->profile_dir, device, &profile)) {
		fail(c, JSONRPC_APP_ERROR, "not_found", "no device named '%s'", device);
		return;
	}
	sync_global_config_t global;
	if (!load_global_prefs(c, &global))
		return;
	sync_device_prefs_t prefs;
	if (!sync_device_prefs_load(c->api->profile_dir, profile.name, &prefs)) {
		fail(c, JSONRPC_APP_ERROR, "config_error", "cannot read the sync preferences of '%s'", device);
		return;
	}
	const sjson_value_t *automatic = sjson_get(c->params, "automatic");
	if (automatic && !parse_pref_value(c, automatic, "automatic", &prefs.automatic))
		return;
	const sjson_value_t *streams = sjson_get(c->params, "streams");
	if (streams && streams->type != SJSON_OBJECT) {
		fail(c, JSONRPC_INVALID_PARAMS, "invalid_params", "'streams' must be an object");
		return;
	}
	for (const sjson_value_t *m = streams ? streams->first_child : NULL; m; m = m->next) {
		sync_stream_t stream;
		if (!sync_stream_parse(m->key, &stream)) {
			fail(c, JSONRPC_INVALID_PARAMS, "invalid_params", "unknown stream '%s'", m->key);
			return;
		}
		if (!parse_pref_value(c, m, m->key, &prefs.stream[stream]))
			return;
	}
	if (!sync_device_prefs_save(c->api->profile_dir, profile.name, &prefs)) {
		fail(c, JSONRPC_APP_ERROR, "config_error", "cannot save the sync preferences of '%s'", device);
		return;
	}
	write_prefs(c, &global, profile.name, &prefs);
	syncd_api_emit(c->api, "prefs.changed", profile.name, NULL);
}

/* ---------------- methods: store.* ---------------- */

static void m_store_collections(call_t *c)
{
	if (!need_store(c))
		return;
	const char *device = param_string(c, "device", false);
	if (c->err_code)
		return;
	store_collection_info_t *cols = NULL;
	size_t n = 0;
	store_status_t s = syncd_store_collections(c->api->store, device, &cols, &n);
	if (s != STORE_OK) {
		fail_store(c, s);
		return;
	}
	sjson_object_begin(c->out);
	sjson_key(c->out, "collections");
	sjson_array_begin(c->out);
	for (size_t i = 0; i < n; i++)
		write_collection(c->out, &cols[i]);
	sjson_array_end(c->out);
	sjson_object_end(c->out);
	free(cols);
}

static void m_store_list(call_t *c)
{
	int64_t collection = 0;
	uint64_t limit, start, end;
	if (!need_store(c) || !param_collection(c, false, &collection) || !param_uint(c, "limit", 200, &limit) ||
		!param_uint(c, "range_start", 0, &start) || !param_uint(c, "range_end", 0, &end))
		return;
	const char *after = param_string(c, "after", false);
	if (c->err_code)
		return;
	if (limit == 0 || limit > 1000)
		limit = 1000;
	store_collection_info_t ci;
	store_item_info_t *items = NULL;
	size_t n = 0;
	store_status_t s = syncd_store_collection_info(c->api->store, collection, &ci);
	/* one more than asked for tells us whether another page exists */
	if (s == STORE_OK)
		s = syncd_store_list(c->api->store, collection, after, (size_t)limit + 1, (int64_t)start, (int64_t)end, &items, &n);
	if (s != STORE_OK) {
		fail_store(c, s);
		return;
	}
	bool more = n > limit;
	if (more)
		n = (size_t)limit;
	sjson_object_begin(c->out);
	sjson_key(c->out, "items");
	sjson_array_begin(c->out);
	for (size_t i = 0; i < n; i++)
		write_item(c->out, &items[i], &ci);
	sjson_array_end(c->out);
	sjson_key(c->out, "next");
	if (more)
		sjson_string(c->out, items[n - 1].uid);
	else
		sjson_null(c->out);
	sjson_kv_uint(c->out, "seq", ci.seq);
	sjson_object_end(c->out);
	free(items);
}

static void m_store_changes(call_t *c)
{
	int64_t collection = 0;
	uint64_t since, limit;
	if (!need_store(c) || !param_collection(c, false, &collection) || !param_uint(c, "since", 0, &since) ||
		!param_uint(c, "limit", 500, &limit))
		return;
	if (limit == 0 || limit > 1000)
		limit = 1000;
	store_collection_info_t ci;
	store_item_info_t *items = NULL;
	size_t n = 0;
	uint64_t cursor = 0;
	store_status_t s = syncd_store_collection_info(c->api->store, collection, &ci);
	if (s == STORE_OK)
		s = syncd_store_changes(c->api->store, collection, since, (size_t)limit, &items, &n, &cursor);
	if (s != STORE_OK) {
		fail_store(c, s);
		return;
	}
	sjson_object_begin(c->out);
	sjson_key(c->out, "items");
	sjson_array_begin(c->out);
	for (size_t i = 0; i < n; i++)
		write_item(c->out, &items[i], &ci);
	sjson_array_end(c->out);
	sjson_kv_uint(c->out, "cursor", cursor);
	sjson_kv_bool(c->out, "more", n == limit);
	sjson_object_end(c->out);
	free(items);
}

static bool media_is_text(const char *media_type)
{
	return strncmp(media_type, "text/", 5) == 0;
}

/* The item object, with "text" (text media) or "data" (base64) added to
 * decoded, and "data" added to raw, when asked for and small enough. */
static void write_item_full(call_t *c, const store_item_info_t *it, bool want_decoded, bool want_raw)
{
	store_collection_info_t ci;
	bool have_ci = syncd_store_collection_info(c->api->store, it->collection, &ci) == STORE_OK;
	sjson_out_t item;
	sjson_out_init(&item);
	write_item(&item, it, have_ci ? &ci : NULL);
	const char *base = sjson_out_text(&item);
	if (!base) {
		sjson_out_free(&item);
		fail(c, JSONRPC_APP_ERROR, "internal_error", "out of memory");
		return;
	}
	/* re-open the object: everything but its closing brace, then the extras */
	sjson_out_t *o = c->out;
	sjson_object_begin(o);
	sjson_key(o, "item");
	sjson_raw(o, base);
	sjson_out_free(&item);

	/* A tombstone keeps the content of its last version (device and host deletes both leave
	 * the blobs referenced), so deleted items are readable here too: that is how a deleted
	 * contact or file is recovered. */
	if (want_decoded && it->have_decoded) {
		if (it->decoded_length > SYNCD_API_BLOB_CHUNK_MAX) {
			sjson_kv_bool(o, "decoded_too_large", true); /* use store.blob.read */
		} else {
			uint8_t *body = NULL;
			size_t len = 0;
			store_status_t s = syncd_store_read_decoded(c->api->store, it->uid, 0, SIZE_MAX, &body, &len);
			if (s != STORE_OK) {
				fail_store(c, s);
				return;
			}
			if (media_is_text(it->media_type)) {
				sjson_key(o, "text");
				sjson_string_n(o, (const char *)body, len);
			} else {
				char *b64 = sjson_base64_encode(body, len);
				sjson_kv_string(o, "data", b64 ? b64 : "");
				free(b64);
			}
			free(body);
		}
	}
	if (want_raw && it->have_raw) {
		if (it->raw_length > SYNCD_API_BLOB_CHUNK_MAX) {
			sjson_kv_bool(o, "raw_too_large", true);
		} else {
			uint8_t *payload = NULL;
			size_t len = 0;
			store_status_t s = syncd_store_read_raw(c->api->store, it->uid, 0, SIZE_MAX, &payload, &len);
			if (s != STORE_OK) {
				fail_store(c, s);
				return;
			}
			char *b64 = sjson_base64_encode(payload, len);
			sjson_kv_string(o, "raw_data", b64 ? b64 : "");
			free(b64);
			free(payload);
		}
	}
	sjson_object_end(o);
}

static void m_store_get(call_t *c)
{
	if (!need_store(c))
		return;
	const char *uid = param_string(c, "uid", true);
	if (!uid)
		return;
	store_item_info_t it;
	store_status_t s = syncd_store_get(c->api->store, uid, &it);
	if (s != STORE_OK) {
		fail_store(c, s);
		return;
	}
	write_item_full(c, &it, sjson_get_bool(c->params, "decoded", true), sjson_get_bool(c->params, "raw", false));
}

static void m_store_blob_read(call_t *c)
{
	if (!need_store(c))
		return;
	const char *uid = param_string(c, "uid", true);
	if (!uid)
		return;
	const char *form = param_string(c, "form", false);
	uint64_t offset, length;
	if (c->err_code || !param_uint(c, "offset", 0, &offset) || !param_uint(c, "length", SYNCD_API_BLOB_CHUNK_MAX, &length))
		return;
	bool raw = form && strcmp(form, "raw") == 0;
	if (form && !raw && strcmp(form, "decoded") != 0) {
		fail(c, JSONRPC_INVALID_PARAMS, "invalid_params", "'form' must be \"decoded\" or \"raw\"");
		return;
	}
	if (length > SYNCD_API_BLOB_CHUNK_MAX)
		length = SYNCD_API_BLOB_CHUNK_MAX;
	store_item_info_t it;
	store_status_t s = syncd_store_get(c->api->store, uid, &it);
	uint8_t *data = NULL;
	size_t got = 0;
	if (s == STORE_OK)
		s = raw ? syncd_store_read_raw(c->api->store, uid, offset, (size_t)length, &data, &got)
				: syncd_store_read_decoded(c->api->store, uid, offset, (size_t)length, &data, &got);
	if (s != STORE_OK) {
		fail_store(c, s);
		return;
	}
	uint64_t total = raw ? it.raw_length : it.decoded_length;
	char *b64 = sjson_base64_encode(data, got);
	free(data);
	sjson_object_begin(c->out);
	sjson_kv_uint(c->out, "offset", offset > total ? total : offset);
	sjson_kv_uint(c->out, "length", got);
	sjson_kv_uint(c->out, "total", total);
	sjson_kv_bool(c->out, "eof", offset + got >= total);
	sjson_kv_string(c->out, "data", b64 ? b64 : "");
	sjson_object_end(c->out);
	free(b64);
}

/* expected_rev: absent = do not check, "new" = must not exist, a number = must match. */
static bool param_expected_rev(call_t *c, uint64_t *out)
{
	const sjson_value_t *v = sjson_get(c->params, "expected_rev");
	*out = STORE_REV_ANY;
	if (!v || v->type == SJSON_NULL)
		return true;
	if (v->type == SJSON_STRING && strcmp(v->string, "new") == 0) {
		*out = STORE_REV_NEW;
		return true;
	}
	if (v->type == SJSON_NUMBER && v->is_integer && v->integer > 0) {
		*out = (uint64_t)v->integer;
		return true;
	}
	fail(c, JSONRPC_INVALID_PARAMS, "invalid_params", "'expected_rev' must be a revision number or \"new\"");
	return false;
}

/* FN: (vCard) or SUMMARY: (iCalendar) of a text body, for listings, when the
 * caller gave no summary. A convenience only; codecs set it properly. */
static void guess_summary(const char *text, size_t len, char *out, size_t size)
{
	out[0] = '\0';
	const char *p = text, *end = text + len;
	while (p < end) {
		const char *eol = memchr(p, '\n', (size_t)(end - p));
		size_t n = eol ? (size_t)(eol - p) : (size_t)(end - p);
		const char *value = NULL;
		if (n > 3 && strncasecmp(p, "FN", 2) == 0 && (p[2] == ':' || p[2] == ';'))
			value = memchr(p, ':', n);
		else if (n > 8 && strncasecmp(p, "SUMMARY", 7) == 0 && (p[7] == ':' || p[7] == ';'))
			value = memchr(p, ':', n);
		if (value) {
			value++;
			size_t vn = n - (size_t)(value - p);
			while (vn > 0 && (value[vn - 1] == '\r' || value[vn - 1] == ' '))
				vn--;
			if (vn >= size)
				vn = size - 1;
			memcpy(out, value, vn);
			out[vn] = '\0';
			return;
		}
		if (!eol)
			break;
		p = eol + 1;
	}
}

static void finish_write(call_t *c, const store_item_info_t *it)
{
	store_collection_info_t ci;
	bool have_ci = syncd_store_collection_info(c->api->store, it->collection, &ci) == STORE_OK;
	sjson_object_begin(c->out);
	sjson_key(c->out, "item");
	write_item(c->out, it, have_ci ? &ci : NULL);
	sjson_object_end(c->out);
	if (have_ci)
		emit_store_changed(c->api, &ci);
}

static void m_store_put(call_t *c)
{
	int64_t collection = 0;
	uint64_t expected, dt_start, dt_end;
	if (!need_store(c) || !param_expected_rev(c, &expected) || !param_uint(c, "dt_start", 0, &dt_start) ||
		!param_uint(c, "dt_end", 0, &dt_end))
		return;
	const char *uid = param_string(c, "uid", false);
	const char *media = param_string(c, "media_type", true);
	const char *text = param_string(c, "text", false);
	const char *data = param_string(c, "data", false);
	const char *summary = param_string(c, "summary", false);
	const char *path = param_string(c, "path", false);
	if (c->err_code)
		return;
	if ((text != NULL) == (data != NULL)) {
		fail(c, JSONRPC_INVALID_PARAMS, "invalid_params", "give exactly one of 'text' or 'data' (base64)");
		return;
	}
	if (strlen(media) >= 64) {
		fail(c, JSONRPC_INVALID_PARAMS, "invalid_params", "'media_type' too long");
		return;
	}
	uint8_t *decoded_data = NULL;
	size_t length = text ? strlen(text) : 0;
	if (data) {
		decoded_data = sjson_base64_decode(data, &length);
		if (!decoded_data) {
			fail(c, JSONRPC_INVALID_PARAMS, "invalid_params", "'data' is not valid base64");
			return;
		}
	}
	if (!param_collection(c, true, &collection)) {
		free(decoded_data);
		return;
	}
	char guessed[160];
	if (!summary && text) {
		guess_summary(text, length, guessed, sizeof(guessed));
		summary = guessed;
	}
	store_decoded_t d = {.media_type = media, .body = text ? (const uint8_t *)text : decoded_data, .length = length,
		.path = path, .is_directory = sjson_get_bool(c->params, "is_directory", false), .summary = summary,
		.dt_start = (int64_t)dt_start, .dt_end = (int64_t)dt_end, .status = STORE_DECODE_OK};
	store_item_info_t it;
	memset(&it, 0, sizeof(it));
	store_status_t s = syncd_store_put(c->api->store, collection, uid, &d, STORE_ORIGIN_API, c->conn->client, expected, &it);
	free(decoded_data);
	if (s != STORE_OK) {
		if (s == STORE_ERR_CONFLICT && it.uid[0]) {
			c->have_current_rev = true;
			c->current_rev = it.rev;
		}
		fail_store(c, s);
		return;
	}
	finish_write(c, &it);
}

static void m_store_delete(call_t *c)
{
	uint64_t expected;
	if (!need_store(c) || !param_expected_rev(c, &expected))
		return;
	const char *uid = param_string(c, "uid", true);
	if (!uid)
		return;
	if (expected == STORE_REV_NEW) {
		fail(c, JSONRPC_INVALID_PARAMS, "invalid_params", "'expected_rev' must be a revision number here");
		return;
	}
	store_item_info_t it;
	memset(&it, 0, sizeof(it));
	store_status_t s = syncd_store_delete(c->api->store, uid, STORE_ORIGIN_API, c->conn->client, expected, &it);
	if (s != STORE_OK) {
		if (s == STORE_ERR_CONFLICT && it.uid[0]) {
			c->have_current_rev = true;
			c->current_rev = it.rev;
		}
		fail_store(c, s);
		return;
	}
	finish_write(c, &it);
}

static void m_store_check(call_t *c)
{
	if (!need_store(c))
		return;
	store_check_report_t r;
	store_status_t s = syncd_store_check(c->api->store, sjson_get_bool(c->params, "remove_orphans", false), &r);
	if (s != STORE_OK) {
		fail_store(c, s);
		return;
	}
	sjson_object_begin(c->out);
	sjson_kv_bool(c->out, "ok", store_check_clean(&r));
	sjson_kv_bool(c->out, "index_ok", r.db_ok);
	if (!r.db_ok)
		sjson_kv_string(c->out, "index_message", r.db_message);
	sjson_kv_uint(c->out, "orphan_rows", r.orphan_rows);
	if (r.orphan_rows)
		sjson_kv_string(c->out, "orphan_detail", r.orphan_detail);
	sjson_kv_uint(c->out, "length_mismatches", r.length_mismatches);
	sjson_kv_uint(c->out, "tmp_files", r.tmp_files);
	sjson_kv_uint(c->out, "blobs_referenced", r.blobs_referenced);
	sjson_kv_uint(c->out, "blobs_ok", r.blobs_ok);
	sjson_kv_uint(c->out, "blobs_missing", r.blobs_missing);
	sjson_kv_uint(c->out, "blobs_corrupt", r.blobs_corrupt);
	sjson_kv_uint(c->out, "bytes_referenced", r.bytes_referenced);
	sjson_kv_uint(c->out, "orphans_found", r.orphans_found);
	sjson_kv_uint(c->out, "orphans_removed", r.orphans_removed);
	sjson_object_end(c->out);
}

/* ---------------- methods: events.* ---------------- */

static void write_subscription(call_t *c)
{
	sjson_object_begin(c->out);
	sjson_key(c->out, "topics");
	sjson_array_begin(c->out);
	for (int i = 0; i < c->conn->topic_count; i++)
		sjson_string(c->out, c->conn->topics[i]);
	sjson_array_end(c->out);
	sjson_kv_uint(c->out, "seq", c->api->event_seq);
	sjson_object_end(c->out);
}

static void m_events_subscribe(call_t *c)
{
	const sjson_value_t *topics = sjson_get(c->params, "topics");
	uint64_t since;
	if (!topics || topics->type != SJSON_ARRAY) {
		fail(c, JSONRPC_INVALID_PARAMS, "invalid_params", "'topics' must be an array of topic names");
		return;
	}
	if (!param_uint(c, "since", UINT64_MAX, &since))
		return;
	for (const sjson_value_t *t = topics->first_child; t; t = t->next)
		if (t->type != SJSON_STRING || !t->string[0] || t->string_len >= sizeof(c->conn->topics[0])) {
			fail(c, JSONRPC_INVALID_PARAMS, "invalid_params", "each topic must be a short non-empty string");
			return;
		}
	syncd_api_t *api = c->api;
	pthread_mutex_lock(&api->lock);
	bool full = false;
	for (const sjson_value_t *t = topics->first_child; t && !full; t = t->next) {
		bool have = false;
		for (int i = 0; i < c->conn->topic_count; i++)
			if (strcmp(c->conn->topics[i], t->string) == 0)
				have = true;
		if (have)
			continue;
		if (c->conn->topic_count == SYNCD_API_MAX_TOPICS) {
			full = true;
			break;
		}
		snprintf(c->conn->topics[c->conn->topic_count++], sizeof(c->conn->topics[0]), "%s", t->string);
	}
	/* replay what the ring still holds after `since`, oldest first */
	if (!full && since != UINT64_MAX && c->conn->push)
		for (unsigned k = 0; k < SYNCD_API_EVENT_RING; k++) {
			const ring_event_t *e = &api->ring[(api->ring_next + k) % SYNCD_API_EVENT_RING];
			if (e->line && e->seq > since && conn_wants(c->conn, e->topic))
				c->conn->push(c->conn, e->line);
		}
	if (!full)
		write_subscription(c);
	pthread_mutex_unlock(&api->lock);
	if (full)
		fail(c, JSONRPC_INVALID_PARAMS, "invalid_params", "at most %d topic patterns per connection", SYNCD_API_MAX_TOPICS);
}

static void m_events_unsubscribe(call_t *c)
{
	const sjson_value_t *topics = sjson_get(c->params, "topics");
	if (topics && topics->type != SJSON_ARRAY) {
		fail(c, JSONRPC_INVALID_PARAMS, "invalid_params", "'topics' must be an array of topic names");
		return;
	}
	pthread_mutex_lock(&c->api->lock);
	if (!topics) {
		c->conn->topic_count = 0; /* no list: drop everything */
	} else {
		for (const sjson_value_t *t = topics->first_child; t; t = t->next) {
			if (t->type != SJSON_STRING)
				continue;
			for (int i = 0; i < c->conn->topic_count; i++)
				if (strcmp(c->conn->topics[i], t->string) == 0) {
					memmove(c->conn->topics[i], c->conn->topics[i + 1],
						(size_t)(c->conn->topic_count - i - 1) * sizeof(c->conn->topics[0]));
					c->conn->topic_count--;
					break;
				}
		}
	}
	write_subscription(c);
	pthread_mutex_unlock(&c->api->lock);
}

/* ---------------- dispatch ---------------- */

static const method_t g_methods[] = {
	{"syncd.hello", API_ROLE_NONE, m_hello, "Handshake: must be the first call on a connection"},
	{"syncd.describe", API_ROLE_READER, m_describe, "Methods and event topics of this daemon"},
	{"syncd.status", API_ROLE_READER, m_status, "Daemon status"},
	{"device.list", API_ROLE_READER, m_device_list, "Known devices and their live sessions"},
	{"device.get", API_ROLE_READER, m_device_get, "One device"},
	{"device.password.provide", API_ROLE_ADMIN, m_device_password_provide, "Give a password to a locked device that is waiting"},
	{"sync.prefs.get", API_ROLE_READER, m_prefs_get, "Global and per-device sync preferences"},
	{"sync.prefs.set", API_ROLE_ADMIN, m_prefs_set, "Change a device's stream and automatic-sync preferences"},
	{"store.collections", API_ROLE_READER, m_store_collections, "Collections in the canonical store"},
	{"store.list", API_ROLE_READER, m_store_list, "Items of a collection, paged, optional time range"},
	{"store.changes", API_ROLE_READER, m_store_changes, "Items changed after a cursor, tombstones included"},
	{"store.get", API_ROLE_READER, m_store_get, "One item with its decoded text and optionally its raw payload"},
	{"store.blob.read", API_ROLE_READER, m_store_blob_read, "A chunk of an item's decoded or raw content"},
	{"store.put", API_ROLE_USER, m_store_put, "Create or replace an item from the host side"},
	{"store.delete", API_ROLE_USER, m_store_delete, "Delete an item from the host side"},
	{"store.check", API_ROLE_ADMIN, m_store_check, "Verify stored content against its digests"},
	{"events.subscribe", API_ROLE_READER, m_events_subscribe, "Receive events for topic patterns"},
	{"events.unsubscribe", API_ROLE_READER, m_events_unsubscribe, "Stop receiving events"},
	{NULL, API_ROLE_NONE, NULL, NULL},
};

/* The request id, echoed back verbatim: a string, a number or null. */
static void write_id(sjson_out_t *o, const sjson_value_t *id)
{
	sjson_key(o, "id");
	if (id && id->type == SJSON_STRING)
		sjson_string(o, id->string);
	else if (id && id->type == SJSON_NUMBER && id->is_integer)
		sjson_int(o, id->integer);
	else
		sjson_null(o);
}

static char *error_response(const sjson_value_t *id, int code, const char *name, const char *message, const call_t *c)
{
	sjson_out_t o;
	sjson_out_init(&o);
	sjson_object_begin(&o);
	sjson_kv_string(&o, "jsonrpc", "2.0");
	write_id(&o, id);
	sjson_key(&o, "error");
	sjson_object_begin(&o);
	sjson_kv_int(&o, "code", code);
	sjson_kv_string(&o, "message", message);
	sjson_key(&o, "data");
	sjson_object_begin(&o);
	sjson_kv_string(&o, "code", name);
	if (c && c->have_current_rev)
		sjson_kv_uint(&o, "current_rev", c->current_rev);
	sjson_object_end(&o);
	sjson_object_end(&o);
	sjson_object_end(&o);
	const char *text = sjson_out_text(&o);
	char *copy = text ? strdup(text) : NULL;
	sjson_out_free(&o);
	return copy;
}

/* the caller whose registered method is running on this thread */
static _Thread_local const api_conn_t *t_caller;

bool syncd_api_current_caller(syncd_api_caller_t *out)
{
	if (!t_caller)
		return false;
	out->uid = t_caller->uid;
	out->pid = t_caller->pid;
	out->role = t_caller->role;
	snprintf(out->client, sizeof(out->client), "%s", t_caller->client);
	return true;
}

char *syncd_api_handle(syncd_api_t *api, api_conn_t *conn, const char *text, size_t length)
{
	char perr[96];
	if (length > SYNCD_API_MAX_MESSAGE)
		return error_response(NULL, JSONRPC_INVALID_REQUEST, "invalid_request", "message too large", NULL);
	sjson_value_t *req = sjson_parse(text, length, perr, sizeof(perr));
	if (!req) {
		char msg[160];
		snprintf(msg, sizeof(msg), "not valid JSON: %s", perr);
		return error_response(NULL, JSONRPC_PARSE_ERROR, "parse_error", msg, NULL);
	}
	const sjson_value_t *id = sjson_get(req, "id");
	const char *method = sjson_get_string(req, "method", NULL);
	const sjson_value_t *params = sjson_get(req, "params");
	bool notification = req->type == SJSON_OBJECT && id == NULL;
	char *response = NULL;

	if (req->type != SJSON_OBJECT || !method || strcmp(sjson_get_string(req, "jsonrpc", ""), "2.0") != 0 ||
		(id && id->type != SJSON_STRING && id->type != SJSON_NULL && !(id->type == SJSON_NUMBER && id->is_integer)) ||
		(params && params->type != SJSON_OBJECT && params->type != SJSON_NULL)) {
		response = error_response(id, JSONRPC_INVALID_REQUEST, "invalid_request",
			"expected {\"jsonrpc\":\"2.0\",\"id\":...,\"method\":\"...\",\"params\":{...}}", NULL);
		sjson_free(req);
		return response;
	}

	const method_t *m = g_methods;
	while (m->name && strcmp(m->name, method) != 0)
		m++;
	/* a method the daemon registered at run time? */
	method_t ext_method = {0};
	syncd_api_method_fn ext_fn = NULL;
	void *ext_ctx = NULL;
	if (!m->name) {
		pthread_mutex_lock(&api->lock);
		for (int i = 0; i < api->ext_count; i++)
			if (strcmp(api->ext[i].name, method) == 0) {
				ext_method.name = api->ext[i].name;
				ext_method.role = api->ext[i].role;
				ext_fn = api->ext[i].fn;
				ext_ctx = api->ext[i].ctx;
				m = &ext_method;
				break;
			}
		pthread_mutex_unlock(&api->lock);
	}
	if (!m->name) {
		char msg[160];
		snprintf(msg, sizeof(msg), "no such method: %.100s", method);
		response = error_response(id, JSONRPC_METHOD_NOT_FOUND, "method_not_found", msg, NULL);
	} else if (m->fn != m_hello && !conn->hello_done) {
		response = error_response(id, JSONRPC_APP_ERROR, "hello_required", "call syncd.hello first", NULL);
	} else if (conn->role < m->role) {
		char msg[160];
		snprintf(msg, sizeof(msg), "%s needs the %s role; this connection has %s", m->name, api_role_str(m->role),
			api_role_str(conn->role));
		response = error_response(id, JSONRPC_APP_ERROR, "permission_denied", msg, NULL);
	} else {
		sjson_out_t result;
		sjson_out_init(&result);
		call_t call = {.api = api, .conn = conn, .params = params, .out = &result};
		if (ext_fn) {
			syncd_api_error_t xe;
			memset(&xe, 0, sizeof(xe));
			t_caller = conn;
			bool ok = ext_fn(ext_ctx, params && params->type == SJSON_OBJECT ? params : NULL, conn->role, &result, &xe);
			t_caller = NULL;
			if (!ok)
				fail(&call, xe.code ? xe.code : JSONRPC_APP_ERROR, "ext", "%s", xe.message[0] ? xe.message : "failed");
			if (call.err_code) {
				snprintf(call.err_name_buf, sizeof(call.err_name_buf), "%s", xe.name[0] ? xe.name : "error");
				call.err_name = call.err_name_buf;
			}
		} else {
			m->fn(&call);
		}
		const char *result_text = call.err_code ? NULL : sjson_out_text(&result);
		if (call.err_code) {
			response = error_response(id, call.err_code, call.err_name, call.err_msg, &call);
		} else if (!result_text) {
			response = error_response(id, JSONRPC_APP_ERROR, "internal_error", "could not build the reply", NULL);
		} else {
			sjson_out_t o;
			sjson_out_init(&o);
			sjson_object_begin(&o);
			sjson_kv_string(&o, "jsonrpc", "2.0");
			write_id(&o, id);
			sjson_key(&o, "result");
			sjson_raw(&o, result_text);
			sjson_object_end(&o);
			const char *full = sjson_out_text(&o);
			response = full ? strdup(full) : NULL;
			sjson_out_free(&o);
		}
		sjson_out_free(&result);
	}
	sjson_free(req);
	if (notification) {
		free(response);
		return NULL;
	}
	return response;
}

syncd_api_t *syncd_api_create(const syncd_api_options_t *options)
{
	syncd_api_t *api = calloc(1, sizeof(*api));
	if (!api)
		return NULL;
	api->store = options->store;
	snprintf(api->profile_dir, sizeof(api->profile_dir), "%s", options->profile_dir ? options->profile_dir : "");
	snprintf(api->config_path, sizeof(api->config_path), "%s",
		options->config_path ? options->config_path : SYNC_PREFS_DEFAULT_CONFIG_PATH);
	snprintf(api->daemon_version, sizeof(api->daemon_version), "%s",
		options->daemon_version ? options->daemon_version : "unknown");
	if (options->config)
		api->config = *options->config;
	else
		syncd_api_config_defaults(&api->config);
	api->started = time(NULL);
	pthread_mutex_init(&api->lock, NULL);
	return api;
}

bool syncd_api_register_method(syncd_api_t *api, const char *name, api_role_t role, const char *summary,
	syncd_api_method_fn fn, void *ctx)
{
	if (!api || !name || !fn)
		return false;
	for (const method_t *m = g_methods; m->name; m++)
		if (strcmp(m->name, name) == 0)
			return false;
	bool ok = false;
	pthread_mutex_lock(&api->lock);
	bool taken = false;
	for (int i = 0; i < api->ext_count; i++)
		taken |= strcmp(api->ext[i].name, name) == 0;
	if (!taken && api->ext_count < SYNCD_API_MAX_EXT_METHODS) {
		api->ext[api->ext_count].name = name;
		api->ext[api->ext_count].role = role;
		api->ext[api->ext_count].summary = summary ? summary : "";
		api->ext[api->ext_count].fn = fn;
		api->ext[api->ext_count].ctx = ctx;
		api->ext_count++;
		ok = true;
	}
	pthread_mutex_unlock(&api->lock);
	return ok;
}

void syncd_api_add_capability(syncd_api_t *api, const char *capability)
{
	if (!api || !capability)
		return;
	pthread_mutex_lock(&api->lock);
	if (api->ext_cap_count < SYNCD_API_MAX_EXT_CAPABILITIES)
		snprintf(api->ext_caps[api->ext_cap_count++], sizeof(api->ext_caps[0]), "%s", capability);
	pthread_mutex_unlock(&api->lock);
}

void syncd_api_destroy(syncd_api_t *api)
{
	if (!api)
		return;
	for (unsigned i = 0; i < SYNCD_API_EVENT_RING; i++)
		free(api->ring[i].line);
	pthread_mutex_destroy(&api->lock);
	free(api);
}
