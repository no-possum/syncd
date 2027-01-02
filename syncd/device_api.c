/* SPDX-License-Identifier: MIT */
/* device_api.c -- see device_api.h: the frame around the device methods. */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "device_api.h"

#include "../api/api_runtime.h"
#include "../identity/device_registry.h"
#include "../identity/session_directory.h"
#include "../support/secure.h"
#include "../sync/sync_prefs.h"
#include "device_api_internal.h"
#include "session_service.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define RAPI_DEFAULT_PORT 990
#define OPEN_WAIT_SECONDS 10
#define WAIT_DEFAULT_SECONDS 30

static char g_profile_dir[512];
static int g_rapi_port = RAPI_DEFAULT_PORT;
static int g_open_wait = OPEN_WAIT_SECONDS;

static const dev_method_t *const g_tables[] = {dev_system_methods, dev_file_methods, dev_registry_methods,
	dev_database_methods, dev_partnership_methods, dev_companion_methods, NULL};

const char *dev_profile_dir(void)
{
	return g_profile_dir;
}

/* ---------------- errors ---------------- */

static void set_error(syncd_api_error_t *err, int code, const char *name, const char *fmt, va_list ap)
{
	err->code = code;
	snprintf(err->name, sizeof(err->name), "%s", name);
	vsnprintf(err->message, sizeof(err->message), fmt, ap);
}

bool dev_fail(syncd_api_error_t *err, const char *name, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	set_error(err, 0, name, fmt, ap);
	va_end(ap);
	return false;
}

bool dev_bad(syncd_api_error_t *err, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	set_error(err, -32602, "invalid_params", fmt, ap);
	va_end(ap);
	return false;
}

bool dev_fail_win32(syncd_api_error_t *err, const char *doing, uint32_t code)
{
	static const struct {
		uint32_t code;
		const char *name, *text;
	} known[] = {
		{2, "not_found", "no such file or key"},
		{3, "not_found", "no such path"},
		{5, "access_denied", "the device denied access"},
		{8, "device_full", "the device is out of memory"},
		{14, "device_full", "the device is out of memory"},
		{19, "access_denied", "the medium is write-protected"},
		{32, "busy", "the file is in use on the device"},
		{80, "exists", "it already exists"},
		{87, "device_error", "the device rejected a parameter"},
		{112, "device_full", "the device's storage is full"},
		{123, "invalid_name", "the device does not accept this name"},
		{145, "not_empty", "the directory is not empty"},
		{183, "exists", "it already exists"},
	};
	if (code == 0)
		return dev_fail(err, "device_error", "%s failed and the device gave no error code", doing);
	for (size_t i = 0; i < sizeof(known) / sizeof(known[0]); i++)
		if (known[i].code == code)
			return dev_fail(err, known[i].name, "%s: %s (device error %u)", doing, known[i].text, code);
	return dev_fail(err, "device_error", "%s failed: device error %u (0x%x)", doing, code, code);
}

bool dev_fail_reg(syncd_api_error_t *err, const char *doing, reg_status_t st, const reg_detail_t *d)
{
	if (st == REG_ERR_DEVICE && d && d->status)
		return dev_fail_win32(err, doing, (uint32_t)d->status);
	return dev_fail(err, st == REG_ERR_VERIFY ? "verify_failed" : st == REG_ERR_IO ? "connection_lost" : "device_error",
		"%s: %s", doing, reg_status_str(st));
}

bool dev_fail_cedb(syncd_api_error_t *err, const char *doing, cedb_status_t st, uint32_t code)
{
	if (st == CEDB_ERR_DEVICE)
		return dev_fail_win32(err, doing, code);
	return dev_fail(err, st == CEDB_ERR_VERIFY ? "verify_failed" : st == CEDB_ERR_IO ? "connection_lost" :
		"device_error", "%s: %s", doing, cedb_status_str(st));
}

bool dev_fail_sys(syncd_api_error_t *err, const char *doing, sys_status_t st, uint32_t code)
{
	if (st == SYS_ERR_DEVICE)
		return dev_fail_win32(err, doing, code);
	return dev_fail(err, st == SYS_ERR_IO ? "connection_lost" : "device_error", "%s: %s", doing, sys_status_str(st));
}

bool dev_cancelled(dev_call_t *c, syncd_api_error_t *err)
{
	if (!operation_cancelled(c->op))
		return false;
	dev_fail(err, "cancelled", "cancelled on request");
	return true;
}

bool dev_commit(dev_call_t *c, syncd_api_error_t *err)
{
	return operation_commit(c->op) || dev_fail(err, "cancelled", "cancelled on request");
}

/* ---------------- parameters ---------------- */

bool dev_param_uint(const sjson_value_t *params, const char *key, uint64_t min, uint64_t max, uint64_t *out,
	syncd_api_error_t *err)
{
	const sjson_value_t *v = sjson_get(params, key);
	if (!v || v->type == SJSON_NULL)
		return true;
	if (v->type != SJSON_NUMBER || !v->is_integer || v->integer < 0 || (uint64_t)v->integer < min ||
		(uint64_t)v->integer > max)
		return dev_bad(err, "'%s' must be an integer from %llu to %llu", key, (unsigned long long)min,
			(unsigned long long)max);
	*out = (uint64_t)v->integer;
	return true;
}

bool dev_param_bool(const sjson_value_t *params, const char *key, bool *out, syncd_api_error_t *err)
{
	const sjson_value_t *v = sjson_get(params, key);
	if (!v || v->type == SJSON_NULL)
		return true;
	if (v->type != SJSON_BOOL)
		return dev_bad(err, "'%s' must be true or false", key);
	*out = v->boolean;
	return true;
}

size_t dev_utf16_units(const char *utf8)
{
	size_t n = 0;
	for (const unsigned char *p = (const unsigned char *)utf8; *p; p++)
		if ((*p & 0xc0) != 0x80)
			n += *p >= 0xf0 ? 2 : 1;
	return n;
}

bool dev_param_path(const sjson_value_t *params, dev_args_t *a, syncd_api_error_t *err)
{
	const char *text = sjson_get_string(params, "path", NULL);
	if (!text || !*text)
		return dev_bad(err, "'path' is required: an absolute device path such as \\My Documents\\note.txt");
	if (text[0] != '\\' && text[0] != '/')
		return dev_bad(err, "'path' must be absolute (start with \\ or /)");
	if (dev_utf16_units(text) > DEV_PATH_MAX_UNITS)
		return dev_bad(err, "'path' is longer than %u characters", DEV_PATH_MAX_UNITS);
	char *path = malloc(strlen(text) + 1);
	if (!path)
		return dev_fail(err, "internal_error", "out of memory");
	/* one backslash between components, none at the end */
	size_t n = 0;
	for (const char *p = text; *p;) {
		while (*p == '\\' || *p == '/')
			p++;
		size_t len = strcspn(p, "\\/");
		if (len == 0)
			break;
		bool dots = (len == 1 && p[0] == '.') || (len == 2 && p[0] == '.' && p[1] == '.');
		bool bad = dots;
		for (size_t i = 0; i < len && !bad; i++)
			bad = (unsigned char)p[i] < 0x20 || strchr("*?<>|\":", p[i]) != NULL;
		if (bad) {
			free(path);
			return dev_bad(err, dots ? "'path' must not contain . or .. components" :
				"'path' must not contain control characters or any of * ? < > | \" :");
		}
		path[n++] = '\\';
		memcpy(path + n, p, len);
		n += len;
		p += len;
	}
	if (n == 0)
		path[n++] = '\\';
	path[n] = '\0';
	a->path = path;
	snprintf(a->target, sizeof(a->target), "%s", path);
	return true;
}

bool dev_param_data(const sjson_value_t *params, dev_args_t *a, syncd_api_error_t *err)
{
	const char *text = sjson_get_string(params, "data", NULL);
	if (!text)
		return dev_bad(err, "'data' is required (base64)");
	a->data = sjson_base64_decode(text, &a->data_length);
	return a->data || dev_bad(err, "'data' is not valid base64");
}

/* ---------------- output ---------------- */

void dev_filetime(sjson_out_t *o, const char *key, uint32_t lo, uint32_t hi)
{
	uint64_t ticks = ((uint64_t)hi << 32) | lo;
	sjson_key(o, key);
	/* 1601 .. 9999 */
	if (ticks == 0 || ticks >= 2650467744000000000ULL) {
		sjson_null(o);
		return;
	}
	time_t t = (time_t)((int64_t)(ticks / 10000000) - (int64_t)(SYS_FILETIME_UNIX_EPOCH_100NS / 10000000));
	struct tm tm;
	char buf[32];
	gmtime_r(&t, &tm);
	strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm);
	sjson_string(o, buf);
}

void dev_text_or_null(sjson_out_t *o, const char *key, const char *text)
{
	sjson_kv_string(o, key, text && *text ? text : NULL);
}

void dev_base64(sjson_out_t *o, const char *key, const uint8_t *data, size_t length)
{
	char *text = sjson_base64_encode(data ? data : (const uint8_t *)"", length);
	sjson_kv_string(o, key, text);
	free(text);
}

void dev_next(sjson_out_t *o, bool more, uint64_t value)
{
	sjson_key(o, "next");
	if (more)
		sjson_uint(o, value);
	else
		sjson_null(o);
}

/* ---------------- running a method on the device ---------------- */

static void free_call(void *ctx)
{
	dev_call_t *c = ctx;
	free(c->a.path);
	free(c->a.name);
	if (c->a.data)
		sr_secure_zero(c->a.data, c->a.data_length);
	free(c->a.data);
	for (uint16_t i = 0; c->a.props && i < c->a.prop_count; i++) {
		free((char *)(uintptr_t)c->a.props[i].str);
		free((uint8_t *)(uintptr_t)c->a.props[i].blob);
	}
	free(c->a.props);
	free(c);
}

static bool open_rapi(dev_call_t *c, syncd_api_error_t *err)
{
	session_entry_t session;
	if (session_directory_find(c->session_id, SESSION_STATE_READY, &session) != 1)
		return dev_fail(err, "device_disconnected", "'%s' is no longer connected", c->device);
	device_profile_t profile;
	memset(&profile, 0, sizeof(profile));
	device_registry_load(g_profile_dir, c->device, &profile);

	operation_progress(c->op, "connect", 0, 0);
	rapi_session_open_result_t r;
	time_t deadline = time(NULL) + g_open_wait;
	for (;;) {
		r = rapi_session_open_at(session.remote_ip, (uint16_t)g_rapi_port,
			profile.cached_password[0] ? profile.cached_password : NULL, session.pw_key, &c->rapi);
		/* only a refused connection is retried: the device may still be starting its RAPI server */
		if (r != RAPI_SESSION_CONNECT_FAILED || time(NULL) >= deadline || operation_cancelled(c->op) ||
			operation_aborted(c->op))
			break;
		usleep(500 * 1000);
	}
	sr_secure_zero(&profile, sizeof(profile));
	if (r == RAPI_SESSION_OK) {
		session_service_rapi_result(c->session_id, NULL);
		return true;
	}
	c->rapi = NULL;
	if (dev_cancelled(c, err))
		return false;
	if (r == RAPI_SESSION_ACCESS_DENIED)
		dev_fail(err, "password_rejected", "the device rejected the stored password; provide it again");
	else
		dev_fail(err, "device_unreachable", "cannot open a RAPI connection to '%s': %s", c->device,
			r == RAPI_SESSION_CONNECT_FAILED ? "the device is not accepting connections" : "I/O error");
	session_service_rapi_result(c->session_id, err->message);
	return false;
}

static bool run_call(operation_t *op, void *ctx, sjson_out_t *out, syncd_api_error_t *err)
{
	dev_call_t *c = ctx;
	c->op = op;
	if (!open_rapi(c, err))
		return false;
	operation_set_abort_fd(op, rapi_session_fd(c->rapi));
	operation_progress(op, "run", 0, 0);
	bool ok = c->method->run(c, out, err);
	operation_set_abort_fd(op, -1);
	rapi_session_close(c->rapi);
	c->rapi = NULL;
	return ok;
}

/* The connected device a call means. */
static bool select_session(const sjson_value_t *params, session_entry_t *out, syncd_api_error_t *err)
{
	const char *device = sjson_get_string(params, "device", NULL);
	if (!device || !*device) {
		session_entry_t all[SESSION_DIRECTORY_MAX];
		int n = session_directory_snapshot(all, SESSION_DIRECTORY_MAX), ready = 0, locked = 0;
		for (int i = 0; i < n; i++) {
			if (all[i].state != SESSION_STATE_READY) {
				locked++;
				continue;
			}
			*out = all[i];
			ready++;
		}
		if (ready == 1)
			return true;
		if (ready > 1)
			return dev_bad(err, "several devices are connected; name one in 'device'");
		if (locked)
			return dev_fail(err, "password_needed", "the connected device is waiting for its password "
				"(device.password.provide)");
		return dev_fail(err, "not_connected", "no device is connected");
	}
	if (session_directory_find(device, SESSION_STATE_READY, out) == 1)
		return true;
	if (session_directory_find(device, SESSION_STATE_NEED_PASSWORD, out) == 1)
		return dev_fail(err, "password_needed", "'%s' is waiting for its password (device.password.provide)", device);
	return dev_fail(err, "not_connected", "device '%s' is not connected", device);
}

/* Every method that works on the device goes through here. */
static bool m_start(void *ctx, const sjson_value_t *params, api_role_t role, sjson_out_t *out, syncd_api_error_t *err)
{
	const dev_method_t *m = ctx;
	(void)role; /* checked by the core */
	if (m->write && !syncd_api_runtime_device_writes())
		return dev_fail(err, "disabled", "changing the device through the API is switched off; "
			"set device_writes = true in [api] of syncd.conf and restart syncd");
	bool wait = false;
	uint64_t timeout = WAIT_DEFAULT_SECONDS;
	if (!dev_param_bool(params, "wait", &wait, err) ||
		!dev_param_uint(params, "timeout_seconds", 1, OPERATION_WAIT_MAX_SECONDS, &timeout, err))
		return false;

	dev_call_t *c = calloc(1, sizeof(*c));
	if (!c)
		return dev_fail(err, "internal_error", "out of memory");
	c->method = m;
	session_entry_t session;
	if ((m->parse && !m->parse(params, &c->a, err)) || !select_session(params, &session, err)) {
		free_call(c);
		return false;
	}
	snprintf(c->device, sizeof(c->device), "%s", session.device_name);
	snprintf(c->session_id, sizeof(c->session_id), "%s", session.id);

	operation_request_t req = {.type = m->name, .device = c->device, .session_id = c->session_id,
		.target = c->a.target[0] ? c->a.target : NULL, .cancellable = m->cancellable, .run = run_call, .ctx = c,
		.free_ctx = free_call};
	char id[OPERATION_ID_SIZE];
	if (!operations_submit(&req, id, err)) /* c is gone either way */
		return false;
	if (wait)
		operations_wait(id, (int)timeout);
	sjson_object_begin(out);
	sjson_key(out, "operation");
	if (!operations_write(out, id, wait))
		sjson_null(out);
	sjson_object_end(out);
	return true;
}

/* ---------------- device.inspect, device.capabilities: no traffic to the device ---------------- */

static bool device_param(const sjson_value_t *params, char *out, size_t size, bool *connected, session_entry_t *session,
	syncd_api_error_t *err)
{
	const char *device = sjson_get_string(params, "device", NULL);
	*connected = select_session(params, session, err);
	if (*connected) {
		snprintf(out, size, "%s", session->device_name);
	} else if (device && *device) {
		snprintf(out, size, "%s", device); /* a known device that is away is fine */
	} else {
		return false;
	}
	memset(err, 0, sizeof(*err));
	return true;
}

static bool m_inspect(void *ctx, const sjson_value_t *params, api_role_t role, sjson_out_t *out, syncd_api_error_t *err)
{
	(void)ctx;
	(void)role;
	char device[128];
	bool connected;
	session_entry_t session;
	if (!device_param(params, device, sizeof(device), &connected, &session, err))
		return false;
	device_profile_t profile;
	bool known = device_registry_load(g_profile_dir, device, &profile);
	if (known)
		snprintf(device, sizeof(device), "%s", profile.name);
	sr_secure_zero(&profile, sizeof(profile));
	if (!known && !connected)
		return dev_fail(err, "not_found", "no device named '%s'", device);

	sjson_object_begin(out);
	sjson_key(out, "device");
	if (!syncd_api_write_device(syncd_api_runtime_api(), device, out))
		sjson_null(out);
	sjson_kv_bool(out, "connected", connected);
	sjson_kv_string(out, "session", connected ? session.id : NULL);
	sjson_kv_int(out, "active_operations", operations_active(device));
	sjson_kv_bool(out, "device_writes", syncd_api_runtime_device_writes());
	/* what this host remembers; partnership.list asks the device */
	sjson_key(out, "partnership_records");
	sjson_array_begin(out);
	sync_device_prefs_t prefs;
	if (sync_device_prefs_load(g_profile_dir, device, &prefs))
		for (int i = 0; i < prefs.partner_count; i++) {
			uint64_t created = (uint64_t)prefs.partners[i].created * 10000000ULL + SYS_FILETIME_UNIX_EPOCH_100NS;
			sjson_object_begin(out);
			sjson_key(out, "id");
			sjson_hex32(out, prefs.partners[i].id);
			sjson_kv_int(out, "slot", prefs.partners[i].slot);
			sjson_kv_string(out, "name", prefs.partners[i].name);
			dev_filetime(out, "created", (uint32_t)created, (uint32_t)(created >> 32));
			sjson_object_end(out);
		}
	sjson_array_end(out);
	sjson_object_end(out);
	return true;
}

static bool m_capabilities(void *ctx, const sjson_value_t *params, api_role_t role, sjson_out_t *out,
	syncd_api_error_t *err)
{
	(void)ctx;
	char device[128];
	bool connected;
	session_entry_t session;
	if (!device_param(params, device, sizeof(device), &connected, &session, err))
		return false;
	bool writes = syncd_api_runtime_device_writes();
	sjson_object_begin(out);
	sjson_kv_string(out, "device", device);
	sjson_kv_bool(out, "connected", connected);
	sjson_kv_string(out, "role", api_role_str(role));
	sjson_key(out, "methods");
	sjson_array_begin(out);
	for (int t = 0; g_tables[t]; t++)
		for (const dev_method_t *m = g_tables[t]; m->name; m++) {
			const char *why = role < m->role ? "role" : m->write && !writes ? "disabled" : !connected ? "not_connected" : NULL;
			sjson_object_begin(out);
			sjson_kv_string(out, "method", m->name);
			sjson_kv_string(out, "role", api_role_str(m->role));
			sjson_kv_bool(out, "changes_device", m->role > API_ROLE_READER);
			sjson_kv_bool(out, "cancellable", m->cancellable);
			sjson_kv_bool(out, "available", !why);
			sjson_kv_string(out, "reason", why); /* why it would be refused right now */
			sjson_object_end(out);
		}
	sjson_array_end(out);
	/* RAPI on this family of devices has no call for these */
	sjson_key(out, "unsupported");
	sjson_array_begin(out);
	sjson_string(out, "device.system.processes.list");
	sjson_array_end(out);
	sjson_object_end(out);
	return true;
}

/* ---------------- lifecycle ---------------- */

void device_api_set_test_rapi(int port, int open_wait_seconds)
{
	g_rapi_port = port ? port : RAPI_DEFAULT_PORT;
	g_open_wait = open_wait_seconds ? open_wait_seconds : OPEN_WAIT_SECONDS;
}

bool device_api_start(const char *profile_dir)
{
	syncd_api_t *api = syncd_api_runtime_api();
	if (!api)
		return false;
	snprintf(g_profile_dir, sizeof(g_profile_dir), "%s", profile_dir ? profile_dir : "");
	bool ok = syncd_api_register_method(api, "device.inspect", API_ROLE_READER,
		"What the host knows about a device: profile, session, partnership records", m_inspect, NULL);
	ok &= syncd_api_register_method(api, "device.capabilities", API_ROLE_READER,
		"Which device operations the caller could start now, and why not", m_capabilities, NULL);
	for (int t = 0; g_tables[t]; t++)
		for (const dev_method_t *m = g_tables[t]; m->name; m++)
			ok &= syncd_api_register_method(api, m->name, m->role, m->summary, m_start, (void *)(uintptr_t)m);
	syncd_api_add_capability(api, "device.inspect");
	syncd_api_add_capability(api, "device.files");
	syncd_api_add_capability(api, "device.registry");
	syncd_api_add_capability(api, "device.databases");
	syncd_api_add_capability(api, "device.system");
	syncd_api_add_capability(api, "partnerships");
	if (syncd_api_runtime_device_writes())
		syncd_api_add_capability(api, "device.write");
	return ok;
}
