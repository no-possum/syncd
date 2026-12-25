/* SPDX-License-Identifier: MIT */
/* session_service.c -- see session_service.h. */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "session_service.h"

#include "../api/api_runtime.h"
#include "../api/sjson.h"
#include "../identity/session_directory.h"
#include "operations.h"

#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#define MAX_RECORDS 32 /* live ones plus the last ended session of each adapter */
#define NETWORK_POLL_SECONDS 2

typedef struct {
	bool used;
	bool live;
	char id[128];
	char state[32];
	char ended_in[32]; /* the state it was in when teardown began */
	char device[128];
	char host_address[46];
	char device_address[46];
	time_t started, since, ended;
	time_t rapi_checked;
	char rapi_error[160]; /* "" with rapi_checked set = it worked */
	bool network_known;
	network_link_status_t network;
} record_t;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER; /* the table; taken before the API's locks */
static pthread_cond_t g_wake = PTHREAD_COND_INITIALIZER;
static record_t g_records[MAX_RECORDS];
static session_service_sources_t g_sources;
static bool g_running;
static pthread_t g_thread;

static bool fail(syncd_api_error_t *err, int code, const char *name, const char *fmt, const char *a)
{
	err->code = code;
	snprintf(err->name, sizeof(err->name), "%s", name);
	snprintf(err->message, sizeof(err->message), fmt, a ? a : "");
	return false;
}

static void kv_time(sjson_out_t *o, const char *key, time_t t)
{
	if (t <= 0) {
		sjson_key(o, key);
		sjson_null(o);
		return;
	}
	char buf[32];
	struct tm tm;
	gmtime_r(&t, &tm);
	strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm);
	sjson_kv_string(o, key, buf);
}

static void kv_text(sjson_out_t *o, const char *key, const char *text)
{
	sjson_key(o, key);
	if (text && *text)
		sjson_string(o, text);
	else
		sjson_null(o);
}

static void write_network(sjson_out_t *o, const network_link_status_t *n)
{
	sjson_object_begin(o);
	sjson_kv_bool(o, "forwarding", n->forwarding_active);
	sjson_kv_bool(o, "masquerade", n->masquerade_active);
	sjson_kv_bool(o, "dns", n->dns_active);
	sjson_kv_bool(o, "firewall_managed", n->firewall_managed);
	kv_text(o, "upstream_interface", n->upstream_if);
	kv_text(o, "dns_upstream", n->dns_active ? n->dns_upstream : "");
	sjson_key(o, "dns_port");
	if (n->dns_active)
		sjson_int(o, n->dns_port);
	else
		sjson_null(o);
	kv_text(o, "detail", n->detail); /* why something asked for is not active */
	sjson_object_end(o);
}

static bool find_link(const char *id, connectivity_link_info_t *out)
{
	connectivity_link_info_t links[CONNECTIVITY_MANAGER_MAX_LINKS];
	if (!g_sources.connectivity)
		return false;
	size_t n = connectivity_manager_snapshot(g_sources.connectivity, links, CONNECTIVITY_MANAGER_MAX_LINKS);
	for (size_t i = 0; i < n && i < CONNECTIVITY_MANAGER_MAX_LINKS; i++)
		if (strcmp(links[i].key, id) == 0) {
			*out = links[i];
			return true;
		}
	return false;
}

/* Works on a copy: the managers are never called with g_lock held. */
static void write_session(sjson_out_t *o, const record_t *r)
{
	connectivity_link_info_t link;
	bool have_link = r->live && find_link(r->id, &link);
	session_entry_t entry;
	bool have_entry = r->live && session_directory_find(r->id, -1, &entry) == 1;

	sjson_object_begin(o);
	sjson_kv_string(o, "id", r->id);
	kv_text(o, "device", r->device);
	sjson_kv_string(o, "state", r->state);
	sjson_kv_bool(o, "active", r->live);
	sjson_kv_bool(o, "ready", r->live && strcmp(r->state, "ready") == 0);
	kv_time(o, "started", r->started);
	kv_time(o, "since", r->since);
	kv_time(o, "ended", r->ended);
	kv_text(o, "ended_in", r->ended_in);
	kv_text(o, "transport", have_link ? syncd_transport_name(link.connection.type) : "");
	kv_text(o, "provider", have_link ? link.connection.provider_id : "");
	kv_text(o, "interface", have_link ? link.connection.interface_name : "");
	kv_text(o, "host_address", r->host_address);
	kv_text(o, "device_address", r->device_address);
	sjson_key(o, "password_protected");
	if (have_entry)
		sjson_bool(o, entry.pw_key != 0);
	else
		sjson_null(o);
	sjson_kv_bool(o, "waiting_for_password", have_entry && entry.state == SESSION_STATE_NEED_PASSWORD);
	sjson_key(o, "rapi");
	sjson_object_begin(o);
	sjson_kv_string(o, "status", !r->live || !r->rapi_checked ? "unknown" : r->rapi_error[0] ? "unavailable" : "available");
	kv_time(o, "checked", r->rapi_checked);
	kv_text(o, "error", r->rapi_error);
	sjson_object_end(o);
	sjson_kv_int(o, "active_operations", r->device[0] ? operations_active(r->device) : 0);
	sjson_object_end(o);
}

static void emit_state(const char *topic, const record_t *r)
{
	syncd_api_t *api = syncd_api_runtime_api();
	if (!api)
		return;
	sjson_out_t o;
	sjson_out_init(&o);
	sjson_object_begin(&o);
	sjson_kv_string(&o, "session", r->id);
	sjson_kv_string(&o, "state", r->state);
	kv_text(&o, "host_address", r->host_address);
	kv_text(&o, "device_address", r->device_address);
	if (!r->live)
		kv_text(&o, "ended_in", r->ended_in);
	sjson_object_end(&o);
	syncd_api_emit(api, topic, r->device, sjson_out_text(&o));
	sjson_out_free(&o);
}

/* g_lock held. */
static record_t *find_record(const char *id)
{
	for (int i = 0; i < MAX_RECORDS; i++)
		if (g_records[i].used && strcmp(g_records[i].id, id) == 0)
			return &g_records[i];
	return NULL;
}

void session_service_device_state(const char *session_id, const char *state, const char *device_name,
	const char *host_address, const char *device_address)
{
	if (!session_id || !*session_id || !state)
		return;
	pthread_mutex_lock(&g_lock);
	record_t *r = find_record(session_id);
	bool started = !r || !r->live;
	bool closed = strcmp(state, "closed") == 0;
	time_t now = time(NULL);
	if (!r) {
		record_t *oldest = NULL;
		for (int i = 0; i < MAX_RECORDS && !r; i++) {
			if (!g_records[i].used)
				r = &g_records[i];
			else if (!g_records[i].live && (!oldest || g_records[i].ended < oldest->ended))
				oldest = &g_records[i];
		}
		if (!r)
			r = oldest;
		if (!r) { /* cannot happen: the daemon has fewer session slots than this table */
			pthread_mutex_unlock(&g_lock);
			return;
		}
	}
	if (started) {
		memset(r, 0, sizeof(*r));
		r->used = r->live = true;
		r->started = now;
		snprintf(r->id, sizeof(r->id), "%s", session_id);
	}
	if (strcmp(state, "closing") == 0 || (closed && !r->ended_in[0]))
		snprintf(r->ended_in, sizeof(r->ended_in), "%s", r->state);
	snprintf(r->state, sizeof(r->state), "%s", state);
	r->since = now;
	if (device_name && *device_name)
		snprintf(r->device, sizeof(r->device), "%s", device_name);
	if (host_address && *host_address)
		snprintf(r->host_address, sizeof(r->host_address), "%s", host_address);
	if (device_address && *device_address)
		snprintf(r->device_address, sizeof(r->device_address), "%s", device_address);
	if (closed) {
		r->live = false;
		r->ended = now;
	}
	emit_state(started ? "session.started" : closed ? "session.stopped" : "session.changed", r);
	pthread_mutex_unlock(&g_lock);
}

void session_service_rapi_result(const char *session_id, const char *error)
{
	pthread_mutex_lock(&g_lock);
	record_t *r = find_record(session_id);
	if (r && r->live) {
		r->rapi_checked = time(NULL);
		snprintf(r->rapi_error, sizeof(r->rapi_error), "%s", error ? error : "");
	}
	pthread_mutex_unlock(&g_lock);
}

/* ---------------- network.changed ---------------- */

static bool same_network(const network_link_status_t *a, const network_link_status_t *b)
{
	return a->forwarding_active == b->forwarding_active && a->masquerade_active == b->masquerade_active &&
		a->dns_active == b->dns_active && a->firewall_managed == b->firewall_managed && a->dns_port == b->dns_port &&
		!strcmp(a->upstream_if, b->upstream_if) && !strcmp(a->dns_upstream, b->dns_upstream) && !strcmp(a->detail, b->detail);
}

static void check_network(void)
{
	char ids[MAX_RECORDS][128];
	int n = 0;
	pthread_mutex_lock(&g_lock);
	for (int i = 0; i < MAX_RECORDS; i++)
		if (g_records[i].used && g_records[i].live)
			snprintf(ids[n++], sizeof(ids[0]), "%s", g_records[i].id);
	pthread_mutex_unlock(&g_lock);
	for (int i = 0; i < n; i++) {
		network_link_status_t now;
		memset(&now, 0, sizeof(now));
		bool known = g_sources.network && network_manager_link_status(g_sources.network, ids[i], &now);
		pthread_mutex_lock(&g_lock);
		record_t *r = find_record(ids[i]);
		if (r && r->live && (known != r->network_known || (known && !same_network(&now, &r->network)))) {
			r->network_known = known;
			r->network = now;
			syncd_api_t *api = syncd_api_runtime_api();
			sjson_out_t o;
			sjson_out_init(&o);
			sjson_object_begin(&o);
			sjson_kv_string(&o, "session", r->id);
			sjson_key(&o, "network");
			if (known)
				write_network(&o, &now);
			else
				sjson_null(&o);
			sjson_object_end(&o);
			if (api)
				syncd_api_emit(api, "network.changed", r->device, sjson_out_text(&o));
			sjson_out_free(&o);
		}
		pthread_mutex_unlock(&g_lock);
	}
}

static void *network_thread(void *arg)
{
	(void)arg;
	pthread_mutex_lock(&g_lock);
	while (g_running) {
		pthread_mutex_unlock(&g_lock);
		check_network();
		pthread_mutex_lock(&g_lock);
		struct timespec until;
		clock_gettime(CLOCK_REALTIME, &until);
		until.tv_sec += NETWORK_POLL_SECONDS;
		if (g_running)
			pthread_cond_timedwait(&g_wake, &g_lock, &until);
	}
	pthread_mutex_unlock(&g_lock);
	return NULL;
}

/* ---------------- methods ---------------- */

static int snapshot(record_t out[MAX_RECORDS])
{
	int n = 0;
	pthread_mutex_lock(&g_lock);
	for (int i = 0; i < MAX_RECORDS; i++)
		if (g_records[i].used)
			out[n++] = g_records[i];
	pthread_mutex_unlock(&g_lock);
	return n;
}

static bool m_list(void *ctx, const sjson_value_t *params, api_role_t role, sjson_out_t *out, syncd_api_error_t *err)
{
	(void)ctx;
	(void)role;
	(void)err;
	bool ended = sjson_get_bool(params, "ended", false);
	record_t all[MAX_RECORDS];
	int n = snapshot(all);
	sjson_object_begin(out);
	sjson_key(out, "sessions");
	sjson_array_begin(out);
	for (int i = 0; i < n; i++)
		if (all[i].live || ended)
			write_session(out, &all[i]);
	sjson_array_end(out);
	sjson_object_end(out);
	return true;
}

/* {"session": ID} or {"device": NAME}; neither = the only active session. */
static bool select_session(const sjson_value_t *params, record_t *out, syncd_api_error_t *err)
{
	const char *id = sjson_get_string(params, "session", NULL), *device = sjson_get_string(params, "device", NULL);
	record_t all[MAX_RECORDS];
	int n = snapshot(all), found = 0;
	/* an active session wins over an ended one of the same device */
	for (int pass = 0; pass < 2 && !found; pass++)
		for (int i = 0; i < n; i++) {
			if (all[i].live != (pass == 0) || (id && strcmp(all[i].id, id) != 0) ||
				(device && strcasecmp(all[i].device, device) != 0) || (!id && !device && !all[i].live))
				continue;
			*out = all[i];
			found++;
		}
	if (!found)
		return fail(err, 0, "not_found", id || device ? "no session for '%s'" : "no device is connected%s", id ? id : device);
	if (found > 1 && !id && !device)
		return fail(err, -32602, "invalid_params", "several sessions are active; name one in 'session' or 'device'%s", NULL);
	return true;
}

static bool m_get(void *ctx, const sjson_value_t *params, api_role_t role, sjson_out_t *out, syncd_api_error_t *err)
{
	(void)ctx;
	(void)role;
	record_t r;
	if (!select_session(params, &r, err))
		return false;
	sjson_object_begin(out);
	sjson_key(out, "session");
	write_session(out, &r);
	sjson_object_end(out);
	return true;
}

static bool m_status(void *ctx, const sjson_value_t *params, api_role_t role, sjson_out_t *out, syncd_api_error_t *err)
{
	(void)ctx;
	(void)params;
	(void)role;
	(void)err;
	record_t all[MAX_RECORDS];
	int n = snapshot(all), active = 0, ready = 0, waiting = 0;
	for (int i = 0; i < n; i++) {
		session_entry_t e;
		active += all[i].live;
		ready += all[i].live && strcmp(all[i].state, "ready") == 0;
		waiting += all[i].live && session_directory_find(all[i].id, SESSION_STATE_NEED_PASSWORD, &e) == 1;
	}
	sjson_object_begin(out);
	sjson_kv_int(out, "active", active);
	sjson_kv_int(out, "ready", ready);
	sjson_kv_int(out, "waiting_for_password", waiting);
	sjson_kv_bool(out, "can_reconnect", g_sources.reconnect != NULL);
	sjson_key(out, "network");
	const network_config_t *c = g_sources.network ? network_manager_config(g_sources.network) : NULL;
	if (c) { /* what the configuration asks for; session.network says what is active */
		sjson_object_begin(out);
		sjson_kv_bool(out, "enabled", c->enabled);
		sjson_kv_bool(out, "forwarding", c->enabled && c->forwarding);
		sjson_kv_bool(out, "masquerade", c->enabled && c->forwarding && c->masquerade);
		sjson_kv_bool(out, "dns_forwarding", c->enabled && c->dns_forwarding);
		sjson_kv_string(out, "address_pool", c->address_pool);
		sjson_kv_uint(out, "links", network_manager_link_count(g_sources.network));
		sjson_object_end(out);
	} else {
		sjson_null(out);
	}
	sjson_object_end(out);
	return true;
}

static bool m_network(void *ctx, const sjson_value_t *params, api_role_t role, sjson_out_t *out, syncd_api_error_t *err)
{
	(void)ctx;
	(void)role;
	record_t r;
	if (!select_session(params, &r, err))
		return false;
	connectivity_link_info_t link;
	bool have_link = r.live && find_link(r.id, &link);
	network_link_status_t st;
	bool known = r.live && g_sources.network && network_manager_link_status(g_sources.network, r.id, &st);
	sjson_object_begin(out);
	sjson_kv_string(out, "session", r.id);
	kv_text(out, "device", r.device);
	kv_text(out, "interface", have_link ? link.connection.interface_name : "");
	kv_text(out, "host_address", r.live ? r.host_address : "");
	kv_text(out, "device_address", r.live ? r.device_address : "");
	sjson_kv_bool(out, "link_up", have_link && link.connection.has_ip);
	sjson_key(out, "network"); /* null until the device is authenticated */
	if (known)
		write_network(out, &st);
	else
		sjson_null(out);
	sjson_object_end(out);
	return true;
}

static bool m_reconnect(void *ctx, const sjson_value_t *params, api_role_t role, sjson_out_t *out, syncd_api_error_t *err)
{
	(void)ctx;
	(void)role;
	record_t r;
	if (!g_sources.reconnect)
		return fail(err, 0, "unavailable", "sessions can only be restarted when syncd runs as a daemon%s", NULL);
	if (!select_session(params, &r, err))
		return false;
	if (!r.live)
		return fail(err, 0, "not_connected", "the session on '%s' has ended; dock the device again", r.id);
	if (r.device[0] && !sjson_get_bool(params, "force", false) && operations_active(r.device) > 0)
		return fail(err, 0, "busy", "operations are active on '%s'; wait for them, or pass 'force'", r.device);
	switch (g_sources.reconnect(r.id)) {
	case SESSION_RECONNECT_NO_SESSION:
		return fail(err, 0, "not_connected", "the session on '%s' has just ended", r.id);
	case SESSION_RECONNECT_BUSY:
		return fail(err, 0, "busy", "the session on '%s' is already stopping", r.id);
	case SESSION_RECONNECT_OK:
		break;
	}
	sjson_object_begin(out);
	sjson_kv_string(out, "session", r.id);
	sjson_kv_bool(out, "restarting", true);
	sjson_object_end(out);
	return true;
}

/* ---------------- lifecycle ---------------- */

bool session_service_start(const session_service_sources_t *sources)
{
	syncd_api_t *api = syncd_api_runtime_api();
	if (!api || g_running)
		return g_running;
	g_sources = *sources;
	g_running = true;
	if (pthread_create(&g_thread, NULL, network_thread, NULL) != 0) {
		g_running = false;
		return false;
	}
	syncd_api_register_method(api, "session.list", API_ROLE_READER, "Device sessions: link, lifecycle state, addresses",
		m_list, NULL);
	syncd_api_register_method(api, "session.get", API_ROLE_READER, "One session, by session id or device", m_get, NULL);
	syncd_api_register_method(api, "session.status", API_ROLE_READER, "Session counts and the configured network services",
		m_status, NULL);
	syncd_api_register_method(api, "session.network", API_ROLE_READER,
		"A session's interface, addresses, forwarding and DNS as active now", m_network, NULL);
	syncd_api_register_method(api, "session.reconnect", API_ROLE_ADMIN,
		"Experimental: end a session and start it again on the same adapter", m_reconnect, NULL);
	syncd_api_add_capability(api, "sessions");
	return true;
}

void session_service_stop(void)
{
	pthread_mutex_lock(&g_lock);
	bool was = g_running;
	g_running = false;
	pthread_cond_broadcast(&g_wake);
	pthread_mutex_unlock(&g_lock);
	if (was)
		pthread_join(g_thread, NULL);
}
