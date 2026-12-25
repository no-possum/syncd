/* SPDX-License-Identifier: MIT */
/* syncd_client_device.c -- the operation and device half of syncd_client.h,
 * written on top of syncd_client_call(). */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "syncd_client_internal.h"

#include "../api/sjson.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define RUN_TIMEOUT_SECONDS 300

static void copy(char *dst, size_t size, const sjson_value_t *object, const char *key)
{
	snprintf(dst, size, "%s", sjson_get_string(object, key, ""));
}

static uint64_t number(const sjson_value_t *object, const char *key)
{
	int64_t v = 0;
	return sjson_get_int(object, key, &v) && v > 0 ? (uint64_t)v : 0;
}

static int no_memory(syncd_client_t *c)
{
	syncd_client_internal_error(c, "io", "out of memory");
	return -1;
}

/* ---------------- requests ---------------- */

static void begin(sjson_out_t *o, const char *device)
{
	sjson_out_init(o);
	sjson_object_begin(o);
	if (device)
		sjson_kv_string(o, "device", device);
}

/* Ends the params, calls, and returns the parsed result (sjson_free it). */
static sjson_value_t *call(syncd_client_t *c, const char *method, sjson_out_t *params)
{
	sjson_object_end(params);
	const char *text = sjson_out_text(params);
	char *json = NULL;
	int rc = text ? syncd_client_call(c, method, text, &json) : no_memory(c);
	sjson_out_free(params);
	if (rc != 0)
		return NULL;
	sjson_value_t *v = sjson_parse(json, strlen(json), NULL, 0);
	free(json);
	if (!v)
		no_memory(c);
	return v;
}

/* ---------------- operations ---------------- */

static void write_value(sjson_out_t *o, const sjson_value_t *v)
{
	char buf[40];
	switch (v->type) {
	case SJSON_NULL: sjson_null(o); break;
	case SJSON_BOOL: sjson_bool(o, v->boolean); break;
	case SJSON_STRING: sjson_string_n(o, v->string, v->string_len); break;
	case SJSON_NUMBER:
		if (v->is_integer) {
			sjson_int(o, v->integer);
		} else {
			snprintf(buf, sizeof(buf), "%.17g", v->number);
			sjson_raw(o, buf);
		}
		break;
	case SJSON_ARRAY:
		sjson_array_begin(o);
		for (const sjson_value_t *e = v->first_child; e; e = e->next)
			write_value(o, e);
		sjson_array_end(o);
		break;
	case SJSON_OBJECT:
		sjson_object_begin(o);
		for (const sjson_value_t *e = v->first_child; e; e = e->next) {
			sjson_key(o, e->key ? e->key : "");
			write_value(o, e);
		}
		sjson_object_end(o);
		break;
	}
}

static char *text_of(const sjson_value_t *v)
{
	sjson_out_t o;
	sjson_out_init(&o);
	write_value(&o, v);
	const char *text = sjson_out_text(&o);
	char *copied = text ? strdup(text) : NULL;
	sjson_out_free(&o);
	return copied;
}

static void operation_from(const sjson_value_t *v, syncd_operation_t *op)
{
	memset(op, 0, sizeof(*op));
	copy(op->id, sizeof(op->id), v, "id");
	copy(op->type, sizeof(op->type), v, "type");
	copy(op->device, sizeof(op->device), v, "device");
	copy(op->target, sizeof(op->target), v, "target");
	copy(op->client, sizeof(op->client), v, "client");
	copy(op->state, sizeof(op->state), v, "state");
	op->succeeded = strcmp(op->state, "succeeded") == 0;
	op->finished = op->succeeded || strcmp(op->state, "failed") == 0 || strcmp(op->state, "cancelled") == 0;
	op->cancellable = sjson_get_bool(v, "cancellable", false);
	const sjson_value_t *p = sjson_get(v, "progress"), *out = sjson_get(v, "output"), *e = sjson_get(v, "error");
	copy(op->phase, sizeof(op->phase), p, "phase");
	op->completed = number(p, "completed");
	op->total = number(p, "total");
	copy(op->created, sizeof(op->created), v, "created");
	copy(op->started, sizeof(op->started), v, "started");
	copy(op->ended, sizeof(op->ended), v, "finished");
	op->output_available = sjson_get_bool(out, "available", false);
	op->output_length = number(out, "length");
	copy(op->error_code, sizeof(op->error_code), e, "code");
	copy(op->error_message, sizeof(op->error_message), e, "message");
	const sjson_value_t *r = sjson_get(v, "result");
	if (r)
		op->result_json = text_of(r);
}

void syncd_operation_release(syncd_operation_t *op)
{
	if (op) {
		free(op->result_json);
		op->result_json = NULL;
	}
}

/* Takes ownership of `reply`. */
static int operation_reply(syncd_client_t *c, sjson_value_t *reply, syncd_operation_t *out)
{
	memset(out, 0, sizeof(*out));
	if (!reply)
		return -1;
	const sjson_value_t *op = sjson_get(reply, "operation");
	bool ok = op && op->type == SJSON_OBJECT;
	if (ok)
		operation_from(op, out);
	else
		syncd_client_internal_error(c, "no_operation", "this method did not start an operation");
	sjson_free(reply);
	return ok ? 0 : -1;
}

int syncd_client_operation_start(syncd_client_t *c, const char *method, const char *params_json, syncd_operation_t *out)
{
	char *json = NULL;
	memset(out, 0, sizeof(*out));
	if (syncd_client_call(c, method, params_json, &json) != 0)
		return -1;
	sjson_value_t *v = sjson_parse(json, strlen(json), NULL, 0);
	free(json);
	return v ? operation_reply(c, v, out) : no_memory(c);
}

int syncd_client_operation_get(syncd_client_t *c, const char *id, int wait_seconds, syncd_operation_t *out)
{
	sjson_out_t o;
	begin(&o, NULL);
	sjson_kv_string(&o, "id", id);
	if (wait_seconds > 0)
		sjson_kv_int(&o, "wait_seconds", wait_seconds > 50 ? 50 : wait_seconds);
	return operation_reply(c, call(c, "operation.get", &o), out);
}

int syncd_client_operation_wait(syncd_client_t *c, const char *id, int timeout_seconds, syncd_progress_fn progress,
	void *ctx, syncd_operation_t *out)
{
	struct timespec start, now;
	clock_gettime(CLOCK_MONOTONIC, &start);
	for (;;) {
		if (syncd_client_operation_get(c, id, 1, out) != 0)
			return -1;
		if (progress)
			progress(ctx, out);
		if (out->finished)
			return 0;
		clock_gettime(CLOCK_MONOTONIC, &now);
		if (timeout_seconds > 0 && now.tv_sec - start.tv_sec >= timeout_seconds) {
			syncd_client_internal_error(c, "timeout", "the operation is still running");
			return -1;
		}
	}
}

int syncd_client_operation_cancel(syncd_client_t *c, const char *id)
{
	sjson_out_t o;
	begin(&o, NULL);
	sjson_kv_string(&o, "id", id);
	sjson_value_t *v = call(c, "operation.cancel", &o);
	sjson_free(v);
	return v ? 0 : -1;
}

/* Converts result[key][] into a calloc'd array of `size`-byte structs. */
static int to_array(syncd_client_t *c, const sjson_value_t *result, const char *key, size_t size,
	void (*convert)(const sjson_value_t *v, void *item), void *out, size_t *count)
{
	const sjson_value_t *list = sjson_get(result, key);
	size_t n = sjson_array_length(list), i = 0;
	char *items = calloc(n ? n : 1, size);
	if (!items)
		return no_memory(c);
	for (const sjson_value_t *v = n ? list->first_child : NULL; v; v = v->next)
		convert(v, items + size * i++);
	memcpy(out, &items, sizeof(items));
	*count = n;
	return 0;
}

static void convert_operation(const sjson_value_t *v, void *item)
{
	operation_from(v, item);
}

int syncd_client_operations(syncd_client_t *c, const char *device, bool active_only, syncd_operation_t **out, size_t *count)
{
	*out = NULL;
	*count = 0;
	sjson_out_t o;
	begin(&o, device);
	sjson_kv_bool(&o, "active", active_only);
	sjson_kv_int(&o, "limit", 256);
	sjson_value_t *v = call(c, "operation.list", &o);
	int rc = v ? to_array(c, v, "operations", sizeof(**out), convert_operation, out, count) : -1;
	sjson_free(v);
	return rc;
}

int syncd_client_operation_output(syncd_client_t *c, const char *id, uint8_t **data, size_t *length)
{
	uint8_t *buf = NULL;
	size_t have = 0;
	*data = NULL;
	*length = 0;
	for (;;) {
		sjson_out_t o;
		begin(&o, NULL);
		sjson_kv_string(&o, "id", id);
		sjson_kv_uint(&o, "offset", have);
		sjson_value_t *v = call(c, "operation.read", &o);
		if (!v) {
			free(buf);
			return -1;
		}
		size_t n = 0, total = (size_t)number(v, "total");
		uint8_t *part = sjson_base64_decode(sjson_get_string(v, "data", ""), &n);
		bool eof = sjson_get_bool(v, "eof", false);
		sjson_free(v);
		if (!buf)
			buf = malloc(total + 1);
		if (!buf || !part || n > total - have || (n == 0 && !eof)) {
			bool memory = !buf;
			free(buf);
			free(part);
			if (memory)
				return no_memory(c);
			syncd_client_internal_error(c, "io", "the daemon sent an impossible piece of output");
			return -1;
		}
		memcpy(buf + have, part, n);
		free(part);
		have += n;
		if (eof)
			break;
	}
	buf[have] = '\0';
	*data = buf;
	*length = have;
	return 0;
}

int syncd_client_run(syncd_client_t *c, const char *method, const char *params_json, int timeout_seconds,
	syncd_operation_t *out)
{
	syncd_operation_t op;
	memset(out, 0, sizeof(*out));
	if (syncd_client_operation_start(c, method, params_json, &op) != 0)
		return -1;
	syncd_operation_release(&op);
	if (syncd_client_operation_wait(c, op.id, timeout_seconds, NULL, NULL, out) != 0)
		return -1;
	if (out->succeeded)
		return 0;
	syncd_client_internal_error(c, out->error_code[0] ? out->error_code : "error", out->error_message);
	syncd_operation_release(out);
	return -1;
}

/* Runs a device method and returns its parsed result; id (may be NULL) gets the operation's. */
static sjson_value_t *run(syncd_client_t *c, const char *method, sjson_out_t *params, char *id, size_t id_size)
{
	sjson_object_end(params);
	const char *text = sjson_out_text(params);
	syncd_operation_t op;
	int rc = text ? syncd_client_run(c, method, text, RUN_TIMEOUT_SECONDS, &op) : no_memory(c);
	sjson_out_free(params);
	if (rc != 0)
		return NULL;
	if (id)
		snprintf(id, id_size, "%s", op.id);
	sjson_value_t *v = op.result_json ? sjson_parse(op.result_json, strlen(op.result_json), NULL, 0) : NULL;
	syncd_operation_release(&op);
	if (!v)
		no_memory(c);
	return v;
}

static int run_only(syncd_client_t *c, const char *method, sjson_out_t *params)
{
	sjson_value_t *v = run(c, method, params, NULL, 0);
	sjson_free(v);
	return v ? 0 : -1;
}

/* ---------------- device, sessions ---------------- */

static void convert_method(const sjson_value_t *v, void *item)
{
	syncd_device_method_t *m = item;
	copy(m->method, sizeof(m->method), v, "method");
	copy(m->role, sizeof(m->role), v, "role");
	copy(m->reason, sizeof(m->reason), v, "reason");
	m->available = sjson_get_bool(v, "available", false);
	m->changes_device = sjson_get_bool(v, "changes_device", false);
	m->cancellable = sjson_get_bool(v, "cancellable", false);
}

int syncd_client_device_methods(syncd_client_t *c, const char *device, syncd_device_method_t **out, size_t *count)
{
	*out = NULL;
	*count = 0;
	sjson_out_t o;
	begin(&o, device);
	sjson_value_t *v = call(c, "device.capabilities", &o);
	int rc = v ? to_array(c, v, "methods", sizeof(**out), convert_method, out, count) : -1;
	sjson_free(v);
	return rc;
}

int syncd_client_device_info(syncd_client_t *c, const char *device, syncd_device_info_t *out)
{
	memset(out, 0, sizeof(*out));
	out->battery_percent = -1;
	sjson_out_t o;
	begin(&o, device);
	sjson_value_t *v = run(c, "device.info", &o, NULL, 0);
	if (!v)
		return -1;
	const sjson_value_t *os = sjson_get(v, "os");
	copy(out->device, sizeof(out->device), v, "device");
	out->os_major = (uint32_t)number(os, "major");
	out->os_minor = (uint32_t)number(os, "minor");
	out->os_build = (uint32_t)number(os, "build");
	copy(out->architecture, sizeof(out->architecture), sjson_get(v, "processor"), "architecture");
	sjson_free(v);

	begin(&o, out->device);
	v = run(c, "device.system.info", &o, NULL, 0);
	if (!v)
		return -1;
	const sjson_value_t *storage = sjson_get(v, "storage"), *power = sjson_get(v, "power");
	out->have_storage = storage && storage->type == SJSON_OBJECT;
	out->storage_total = number(storage, "total");
	out->storage_free = number(storage, "free");
	out->have_power = power && power->type == SJSON_OBJECT;
	copy(out->ac_line, sizeof(out->ac_line), power, "ac_line");
	int64_t percent;
	if (sjson_get_int(sjson_get(power, "battery"), "percent", &percent))
		out->battery_percent = (int)percent;
	sjson_free(v);
	return 0;
}

static void convert_session(const sjson_value_t *v, void *item)
{
	syncd_session_t *s = item;
	copy(s->id, sizeof(s->id), v, "id");
	copy(s->device, sizeof(s->device), v, "device");
	copy(s->state, sizeof(s->state), v, "state");
	s->active = sjson_get_bool(v, "active", false);
	s->ready = sjson_get_bool(v, "ready", false);
	s->waiting_for_password = sjson_get_bool(v, "waiting_for_password", false);
	copy(s->transport, sizeof(s->transport), v, "transport");
	copy(s->interface, sizeof(s->interface), v, "interface");
	copy(s->host_address, sizeof(s->host_address), v, "host_address");
	copy(s->device_address, sizeof(s->device_address), v, "device_address");
	copy(s->started, sizeof(s->started), v, "started");
	copy(s->since, sizeof(s->since), v, "since");
	copy(s->ended, sizeof(s->ended), v, "ended");
}

int syncd_client_sessions(syncd_client_t *c, bool include_ended, syncd_session_t **out, size_t *count)
{
	*out = NULL;
	*count = 0;
	sjson_out_t o;
	begin(&o, NULL);
	sjson_kv_bool(&o, "ended", include_ended);
	sjson_value_t *v = call(c, "session.list", &o);
	int rc = v ? to_array(c, v, "sessions", sizeof(**out), convert_session, out, count) : -1;
	sjson_free(v);
	return rc;
}

int syncd_client_network(syncd_client_t *c, const char *device, syncd_network_t *out)
{
	memset(out, 0, sizeof(*out));
	sjson_out_t o;
	begin(&o, device);
	sjson_value_t *v = call(c, "session.network", &o);
	if (!v)
		return -1;
	const sjson_value_t *n = sjson_get(v, "network");
	out->link_up = sjson_get_bool(v, "link_up", false);
	copy(out->interface, sizeof(out->interface), v, "interface");
	out->known = n && n->type == SJSON_OBJECT;
	out->forwarding = sjson_get_bool(n, "forwarding", false);
	out->masquerade = sjson_get_bool(n, "masquerade", false);
	out->dns = sjson_get_bool(n, "dns", false);
	copy(out->upstream_interface, sizeof(out->upstream_interface), n, "upstream_interface");
	copy(out->dns_upstream, sizeof(out->dns_upstream), n, "dns_upstream");
	copy(out->detail, sizeof(out->detail), n, "detail");
	sjson_free(v);
	return 0;
}

/* ---------------- files ---------------- */

static void file_from(const sjson_value_t *v, syncd_file_t *f)
{
	copy(f->name, sizeof(f->name), v, "name");
	f->directory = strcmp(sjson_get_string(v, "type", ""), "directory") == 0;
	f->size = number(v, "size");
	copy(f->modified, sizeof(f->modified), v, "modified");
	copy(f->created, sizeof(f->created), v, "created");
	f->read_only = sjson_get_bool(v, "read_only", false);
	f->hidden = sjson_get_bool(v, "hidden", false);
	f->system = sjson_get_bool(v, "system", false);
}

int syncd_client_files(syncd_client_t *c, const char *device, const char *path, syncd_file_t **out, size_t *count)
{
	syncd_file_t *all = NULL;
	size_t have = 0;
	uint64_t offset = 0;
	*out = NULL;
	*count = 0;
	do {
		sjson_out_t o;
		begin(&o, device);
		sjson_kv_string(&o, "path", path);
		sjson_kv_uint(&o, "offset", offset);
		sjson_value_t *v = run(c, "device.files.list", &o, NULL, 0);
		if (!v) {
			free(all);
			return -1;
		}
		const sjson_value_t *list = sjson_get(v, "entries");
		size_t n = sjson_array_length(list);
		syncd_file_t *grown = realloc(all, (have + n + 1) * sizeof(*all));
		if (!grown) {
			free(all);
			sjson_free(v);
			return no_memory(c);
		}
		all = grown;
		for (const sjson_value_t *e = n ? list->first_child : NULL; e; e = e->next)
			file_from(e, &all[have++]);
		offset = number(v, "next");
		sjson_free(v);
	} while (offset);
	*out = all;
	*count = have;
	return 0;
}

int syncd_client_file_info(syncd_client_t *c, const char *device, const char *path, syncd_file_t *out)
{
	memset(out, 0, sizeof(*out));
	sjson_out_t o;
	begin(&o, device);
	sjson_kv_string(&o, "path", path);
	sjson_value_t *v = run(c, "device.files.info", &o, NULL, 0);
	if (!v)
		return -1;
	file_from(sjson_get(v, "entry"), out);
	sjson_free(v);
	return 0;
}

int syncd_client_file_get(syncd_client_t *c, const char *device, const char *path, uint8_t **data, size_t *length)
{
	uint8_t *all = NULL;
	size_t have = 0;
	uint64_t offset = 0;
	*data = NULL;
	*length = 0;
	do {
		sjson_out_t o;
		char id[40];
		begin(&o, device);
		sjson_kv_string(&o, "path", path);
		sjson_kv_uint(&o, "offset", offset);
		sjson_value_t *v = run(c, "device.files.get", &o, id, sizeof(id));
		uint8_t *part = NULL;
		size_t n = 0;
		if (!v || syncd_client_operation_output(c, id, &part, &n) != 0) {
			sjson_free(v);
			free(all);
			return -1;
		}
		offset = number(v, "next");
		sjson_free(v);
		uint8_t *grown = realloc(all, have + n + 1);
		if (!grown) {
			free(all);
			free(part);
			return no_memory(c);
		}
		all = grown;
		memcpy(all + have, part, n + 1);
		have += n;
		free(part);
	} while (offset);
	*data = all;
	*length = have;
	return 0;
}

int syncd_client_file_put(syncd_client_t *c, const char *device, const char *path, const void *data, size_t length,
	bool overwrite)
{
	if (length > SYNCD_FILE_PUT_MAX) {
		syncd_client_internal_error(c, "too_large", "the file is too large to send in one request");
		return -1;
	}
	char *b64 = sjson_base64_encode(data ? data : "", length);
	if (!b64)
		return no_memory(c);
	sjson_out_t o;
	begin(&o, device);
	sjson_kv_string(&o, "path", path);
	sjson_kv_bool(&o, "overwrite", overwrite);
	sjson_kv_string(&o, "data", b64);
	free(b64);
	return run_only(c, "device.files.put", &o);
}

int syncd_client_file_delete(syncd_client_t *c, const char *device, const char *path)
{
	sjson_out_t o;
	begin(&o, device);
	sjson_kv_string(&o, "path", path);
	return run_only(c, "device.files.delete", &o);
}

/* ---------------- registry ---------------- */

static void entry_from(const sjson_value_t *v, bool is_key, syncd_registry_entry_t *e)
{
	memset(e, 0, sizeof(*e));
	e->is_key = is_key;
	e->name = strdup(sjson_get_string(v, "name", ""));
	if (is_key)
		return;
	copy(e->type, sizeof(e->type), v, "type");
	e->size = number(v, "size");
	const sjson_value_t *value = sjson_get(v, "value");
	const char *data = sjson_get_string(v, "data", NULL);
	if (value && value->type == SJSON_NUMBER) {
		e->number = (uint32_t)value->integer;
	} else if (value && value->type == SJSON_STRING) {
		e->text = strdup(value->string);
	} else if (value && value->type == SJSON_ARRAY) {
		size_t n = 1;
		for (const sjson_value_t *s = value->first_child; s; s = s->next)
			n += s->string_len + 1;
		e->text = calloc(1, n);
		for (const sjson_value_t *s = value->first_child; s && e->text; s = s->next) {
			strcat(e->text, s->string);
			if (s->next)
				strcat(e->text, "\n");
		}
	} else if (data) {
		e->data = sjson_base64_decode(data, &e->data_length);
	}
}

void syncd_registry_release(syncd_registry_entry_t *entries, size_t count)
{
	for (size_t i = 0; entries && i < count; i++) {
		free(entries[i].name);
		free(entries[i].text);
		free(entries[i].data);
	}
	free(entries);
}

int syncd_client_registry_list(syncd_client_t *c, const char *device, const char *path, syncd_registry_entry_t **out,
	size_t *count)
{
	syncd_registry_entry_t *all = NULL;
	size_t have = 0;
	uint64_t offset = 0;
	*out = NULL;
	*count = 0;
	do {
		sjson_out_t o;
		begin(&o, device);
		sjson_kv_string(&o, "path", path);
		sjson_kv_uint(&o, "offset", offset);
		sjson_value_t *v = run(c, "device.registry.list", &o, NULL, 0);
		if (!v) {
			syncd_registry_release(all, have);
			return -1;
		}
		const sjson_value_t *keys = sjson_get(v, "subkeys"), *values = sjson_get(v, "values");
		size_t n = sjson_array_length(keys) + sjson_array_length(values);
		syncd_registry_entry_t *grown = realloc(all, (have + n + 1) * sizeof(*all));
		if (!grown) {
			syncd_registry_release(all, have);
			sjson_free(v);
			return no_memory(c);
		}
		all = grown;
		for (const sjson_value_t *e = keys ? keys->first_child : NULL; e; e = e->next)
			entry_from(e, true, &all[have++]);
		for (const sjson_value_t *e = values ? values->first_child : NULL; e; e = e->next)
			entry_from(e, false, &all[have++]);
		offset = number(v, "next");
		sjson_free(v);
	} while (offset);
	*out = all;
	*count = have;
	return 0;
}

int syncd_client_registry_get(syncd_client_t *c, const char *device, const char *path, const char *name,
	syncd_registry_entry_t **out)
{
	*out = NULL;
	sjson_out_t o;
	char id[40];
	begin(&o, device);
	sjson_kv_string(&o, "path", path);
	sjson_kv_string(&o, "name", name);
	sjson_value_t *v = run(c, "device.registry.get", &o, id, sizeof(id));
	if (!v)
		return -1;
	syncd_registry_entry_t *e = calloc(1, sizeof(*e));
	if (e)
		entry_from(sjson_get(v, "value"), false, e);
	bool omitted = sjson_get_bool(sjson_get(v, "value"), "omitted", false);
	sjson_free(v);
	if (!e)
		return no_memory(c);
	if (omitted && syncd_client_operation_output(c, id, &e->data, &e->data_length) != 0) {
		syncd_registry_release(e, 1);
		return -1;
	}
	*out = e;
	return 0;
}

static void begin_set(sjson_out_t *o, const char *device, const char *path, const char *name, const char *type)
{
	begin(o, device);
	sjson_kv_string(o, "path", path);
	sjson_kv_string(o, "name", name);
	sjson_kv_string(o, "type", type);
}

int syncd_client_registry_set_text(syncd_client_t *c, const char *device, const char *path, const char *name,
	const char *text)
{
	sjson_out_t o;
	begin_set(&o, device, path, name, "sz");
	sjson_kv_string(&o, "value", text);
	return run_only(c, "device.registry.set", &o);
}

int syncd_client_registry_set_dword(syncd_client_t *c, const char *device, const char *path, const char *name,
	uint32_t value)
{
	sjson_out_t o;
	begin_set(&o, device, path, name, "dword");
	sjson_kv_uint(&o, "value", value);
	return run_only(c, "device.registry.set", &o);
}

/* ---------------- databases, partnerships ---------------- */

static void convert_database(const sjson_value_t *v, void *item)
{
	syncd_database_t *d = item;
	copy(d->oid, sizeof(d->oid), v, "oid");
	copy(d->name, sizeof(d->name), v, "name");
	d->type = (uint32_t)number(v, "type");
	d->records = (uint32_t)number(v, "records");
	d->size = number(v, "size");
	copy(d->modified, sizeof(d->modified), v, "modified");
}

int syncd_client_databases(syncd_client_t *c, const char *device, syncd_database_t **out, size_t *count)
{
	*out = NULL;
	*count = 0;
	sjson_out_t o;
	begin(&o, device);
	sjson_value_t *v = run(c, "device.databases.list", &o, NULL, 0);
	int rc = v ? to_array(c, v, "databases", sizeof(**out), convert_database, out, count) : -1;
	sjson_free(v);
	return rc;
}

int syncd_client_records(syncd_client_t *c, const char *device, const char *database, const char *after, int limit,
	char **result_json, char next[16])
{
	*result_json = NULL;
	next[0] = '\0';
	sjson_out_t o;
	begin(&o, device);
	sjson_kv_string(&o, "database", database);
	if (after && *after)
		sjson_kv_string(&o, "after", after);
	if (limit > 0)
		sjson_kv_int(&o, "limit", limit);
	sjson_value_t *v = run(c, "device.databases.records", &o, NULL, 0);
	if (!v)
		return -1;
	copy(next, 16, v, "next");
	*result_json = text_of(v);
	sjson_free(v);
	return *result_json ? 0 : no_memory(c);
}

static void convert_partnership(const sjson_value_t *v, void *item)
{
	syncd_partnership_t *p = item;
	p->slot = (int)number(v, "slot");
	p->empty = sjson_get_bool(v, "empty", false);
	p->current = sjson_get_bool(v, "current", false);
	p->this_host = strcmp(sjson_get_string(v, "owner", ""), "this_host") == 0;
	copy(p->id, sizeof(p->id), v, "id");
	copy(p->name, sizeof(p->name), v, "name");
	copy(p->created, sizeof(p->created), v, "created");
}

int syncd_client_partnerships(syncd_client_t *c, const char *device, syncd_partnership_t **out, size_t *count)
{
	*out = NULL;
	*count = 0;
	sjson_out_t o;
	begin(&o, device);
	sjson_value_t *v = run(c, "partnership.list", &o, NULL, 0);
	int rc = v ? to_array(c, v, "partnerships", sizeof(**out), convert_partnership, out, count) : -1;
	sjson_free(v);
	return rc;
}

int syncd_client_partnership_create(syncd_client_t *c, const char *device, int slot, const char *name)
{
	sjson_out_t o;
	begin(&o, device);
	if (slot)
		sjson_kv_int(&o, "slot", slot);
	if (name)
		sjson_kv_string(&o, "name", name);
	return run_only(c, "partnership.create", &o);
}

int syncd_client_partnership_delete(syncd_client_t *c, const char *device, int slot, const char *id)
{
	sjson_out_t o;
	begin(&o, device);
	sjson_kv_int(&o, "slot", slot);
	sjson_kv_string(&o, "id", id);
	return run_only(c, "partnership.delete", &o);
}
