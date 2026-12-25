/* SPDX-License-Identifier: MIT */
/* syncd_client.c -- see syncd_client.h. */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "syncd_client.h"
#include "syncd_client_internal.h"

#include "../api/sjson.h"

#include <errno.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define CLIENT_MAX_LINE (4 * 1024 * 1024)
#define CLIENT_CALL_TIMEOUT_MS 60000
#define CLIENT_MAX_PENDING_EVENTS 1024

struct syncd_client {
	int fd;
	uint64_t next_id;
	char *buf; /* bytes received and not yet consumed */
	size_t have, cap;
	char **events; /* event lines that arrived while a call was waiting for its reply */
	size_t event_count;
	char api[16], daemon[32], role[16];
	char capabilities[48][32];
	int capability_count;
	syncd_error_t error;
};

static void set_error(syncd_client_t *c, const char *code, const char *fmt, ...)
{
	memset(&c->error, 0, sizeof(c->error));
	snprintf(c->error.code, sizeof(c->error.code), "%s", code);
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(c->error.message, sizeof(c->error.message), fmt, ap);
	va_end(ap);
}

void syncd_client_internal_error(syncd_client_t *c, const char *code, const char *message)
{
	set_error(c, code, "%s", message);
}

static void copy(char *dst, size_t size, const char *src)
{
	snprintf(dst, size, "%s", src ? src : "");
}

const syncd_error_t *syncd_client_last_error(const syncd_client_t *c)
{
	return &c->error;
}

const char *syncd_client_api_version(const syncd_client_t *c) { return c->api; }
const char *syncd_client_daemon_version(const syncd_client_t *c) { return c->daemon; }
const char *syncd_client_role(const syncd_client_t *c) { return c->role; }
int syncd_client_fd(const syncd_client_t *c) { return c->fd; }

bool syncd_client_has(const syncd_client_t *c, const char *capability)
{
	for (int i = 0; i < c->capability_count; i++)
		if (strcmp(c->capabilities[i], capability) == 0)
			return true;
	return false;
}

static int send_all(syncd_client_t *c, const char *data, size_t len)
{
	while (len > 0) {
		ssize_t n = send(c->fd, data, len, MSG_NOSIGNAL);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			set_error(c, "io", "send failed: %s", strerror(errno));
			return -1;
		}
		data += n;
		len -= (size_t)n;
	}
	return 0;
}

static int now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int)((ts.tv_sec % 1000000) * 1000 + ts.tv_nsec / 1000000);
}

/* One complete line, malloc'd without its newline. 1 = got one, 0 = timeout, -1 = error. */
static int read_line(syncd_client_t *c, int timeout_ms, char **line)
{
	int deadline = timeout_ms >= 0 ? now_ms() + timeout_ms : 0;
	for (;;) {
		char *nl = c->have ? memchr(c->buf, '\n', c->have) : NULL;
		if (nl) {
			size_t len = (size_t)(nl - c->buf);
			char *out = malloc(len + 1);
			if (!out) {
				set_error(c, "io", "out of memory");
				return -1;
			}
			memcpy(out, c->buf, len);
			out[len] = '\0';
			memmove(c->buf, nl + 1, c->have - len - 1);
			c->have -= len + 1;
			*line = out;
			return 1;
		}
		if (c->have >= CLIENT_MAX_LINE) {
			set_error(c, "io", "the daemon sent a line longer than %d bytes", CLIENT_MAX_LINE);
			return -1;
		}
		int wait = -1;
		if (timeout_ms >= 0) {
			wait = deadline - now_ms();
			if (wait < 0)
				wait = 0;
		}
		struct pollfd pfd = {.fd = c->fd, .events = POLLIN};
		int rc = poll(&pfd, 1, wait);
		if (rc < 0) {
			if (errno == EINTR)
				continue;
			set_error(c, "io", "poll failed: %s", strerror(errno));
			return -1;
		}
		if (rc == 0)
			return 0;
		if (c->have + 65536 > c->cap) {
			size_t cap = c->cap ? c->cap * 2 : 65536 * 2;
			char *grown = realloc(c->buf, cap);
			if (!grown) {
				set_error(c, "io", "out of memory");
				return -1;
			}
			c->buf = grown;
			c->cap = cap;
		}
		ssize_t n = recv(c->fd, c->buf + c->have, c->cap - c->have, 0);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0) {
			set_error(c, "io", n == 0 ? "the daemon closed the connection" : "receive failed: %s", strerror(errno));
			return -1;
		}
		c->have += (size_t)n;
	}
}

/* Sends one request and waits for its reply; events seen meanwhile are kept
 * for syncd_client_next_event. On success returns the parsed reply (caller
 * frees) with *result pointing into it. */
static sjson_value_t *call(syncd_client_t *c, const char *method, const char *params_json, const sjson_value_t **result)
{
	uint64_t id = ++c->next_id;
	sjson_out_t o;
	sjson_out_init(&o);
	sjson_object_begin(&o);
	sjson_kv_string(&o, "jsonrpc", "2.0");
	sjson_kv_uint(&o, "id", id);
	sjson_kv_string(&o, "method", method);
	sjson_key(&o, "params");
	sjson_raw(&o, params_json && *params_json ? params_json : "{}");
	sjson_object_end(&o);
	const char *text = sjson_out_text(&o);
	int rc = text ? send_all(c, text, strlen(text)) : -1;
	if (!text)
		set_error(c, "io", "out of memory");
	if (rc == 0)
		rc = send_all(c, "\n", 1);
	sjson_out_free(&o);
	if (rc != 0)
		return NULL;

	for (;;) {
		char *line = NULL;
		rc = read_line(c, CLIENT_CALL_TIMEOUT_MS, &line);
		if (rc == 0)
			set_error(c, "timeout", "no reply to %s within %d s", method, CLIENT_CALL_TIMEOUT_MS / 1000);
		if (rc != 1)
			return NULL;
		char perr[96];
		sjson_value_t *msg = sjson_parse(line, strlen(line), perr, sizeof(perr));
		if (!msg) {
			free(line);
			set_error(c, "io", "the daemon sent invalid JSON: %s", perr);
			return NULL;
		}
		int64_t got_id = 0;
		if (!sjson_get(msg, "id") && sjson_get(msg, "method")) {
			/* an event: keep it for later */
			sjson_free(msg);
			if (c->event_count < CLIENT_MAX_PENDING_EVENTS) {
				char **grown = realloc(c->events, (c->event_count + 1) * sizeof(*grown));
				if (grown) {
					c->events = grown;
					c->events[c->event_count++] = line;
					line = NULL;
				}
			}
			free(line);
			continue;
		}
		free(line);
		if (!sjson_get_int(msg, "id", &got_id) || (uint64_t)got_id != id) {
			const sjson_value_t *e = sjson_get(msg, "error");
			if (e && sjson_get(msg, "id") && sjson_get(msg, "id")->type == SJSON_NULL) {
				/* the daemon rejected the message itself */
				set_error(c, sjson_get_string(sjson_get(e, "data"), "code", "invalid_request"), "%s",
					sjson_get_string(e, "message", "request rejected"));
				sjson_free(msg);
				return NULL;
			}
			sjson_free(msg);
			continue; /* a stale reply: ignore */
		}
		const sjson_value_t *e = sjson_get(msg, "error");
		if (e) {
			const sjson_value_t *data = sjson_get(e, "data");
			int64_t code = 0, rev = 0;
			sjson_get_int(e, "code", &code);
			set_error(c, sjson_get_string(data, "code", "error"), "%s", sjson_get_string(e, "message", "error"));
			c->error.jsonrpc_code = (int)code;
			if (sjson_get_int(data, "current_rev", &rev)) {
				c->error.have_current_rev = true;
				c->error.current_rev = (uint64_t)rev;
			}
			sjson_free(msg);
			return NULL;
		}
		*result = sjson_get(msg, "result");
		if (!*result) {
			sjson_free(msg);
			set_error(c, "io", "the reply had neither a result nor an error");
			return NULL;
		}
		return msg;
	}
}

int syncd_client_connect(syncd_client_t **out, const char *socket_path, const char *client_name, char *err,
	size_t err_size)
{
	*out = NULL;
	if (!socket_path || !*socket_path)
		socket_path = getenv("SYNCD_API_SOCKET");
	if (!socket_path || !*socket_path)
		socket_path = SYNCD_CLIENT_DEFAULT_SOCKET;
	struct sockaddr_un addr = {.sun_family = AF_UNIX};
	if (strlen(socket_path) >= sizeof(addr.sun_path)) {
		if (err)
			snprintf(err, err_size, "socket path too long");
		return -1;
	}
	snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", socket_path);
	syncd_client_t *c = calloc(1, sizeof(*c));
	if (!c) {
		if (err)
			snprintf(err, err_size, "out of memory");
		return -1;
	}
	c->fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (c->fd < 0 || connect(c->fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
		if (err) {
			if (errno == ENOENT || errno == ECONNREFUSED)
				snprintf(err, err_size, "syncd is not running (nothing is listening on %s)", socket_path);
			else if (errno == EACCES)
				snprintf(err, err_size, "no permission to use %s; add your user to the 'syncd' group, then log in again",
					socket_path);
			else
				snprintf(err, err_size, "cannot connect to %s: %s", socket_path, strerror(errno));
		}
		if (c->fd >= 0)
			close(c->fd);
		free(c);
		return -1;
	}
	sjson_out_t o;
	sjson_out_init(&o);
	sjson_object_begin(&o);
	sjson_kv_string(&o, "client", client_name ? client_name : "libsyncd-client");
	sjson_kv_int(&o, "api", SYNCD_CLIENT_API_MAJOR);
	sjson_object_end(&o);
	const sjson_value_t *result = NULL;
	sjson_value_t *msg = call(c, "syncd.hello", sjson_out_text(&o), &result);
	sjson_out_free(&o);
	if (!msg) {
		if (err)
			snprintf(err, err_size, "%s", c->error.message);
		syncd_client_close(c);
		return -1;
	}
	copy(c->api, sizeof(c->api), sjson_get_string(result, "api", ""));
	copy(c->daemon, sizeof(c->daemon), sjson_get_string(result, "daemon", ""));
	copy(c->role, sizeof(c->role), sjson_get_string(result, "role", ""));
	const sjson_value_t *caps = sjson_get(result, "capabilities");
	for (const sjson_value_t *v = caps ? caps->first_child : NULL; v && c->capability_count < (int)(sizeof(c->capabilities) / sizeof(c->capabilities[0])); v = v->next)
		if (v->type == SJSON_STRING)
			copy(c->capabilities[c->capability_count++], sizeof(c->capabilities[0]), v->string);
	sjson_free(msg);
	*out = c;
	return 0;
}

void syncd_client_close(syncd_client_t *c)
{
	if (!c)
		return;
	close(c->fd);
	for (size_t i = 0; i < c->event_count; i++)
		free(c->events[i]);
	free(c->events);
	free(c->buf);
	free(c);
}

/* Serialises a parsed value back to text (for the generic call and event data). */
static void rewrite(sjson_out_t *o, const sjson_value_t *v)
{
	switch (v->type) {
	case SJSON_NULL: sjson_null(o); break;
	case SJSON_BOOL: sjson_bool(o, v->boolean); break;
	case SJSON_NUMBER:
		if (v->is_integer)
			sjson_int(o, v->integer);
		else {
			char buf[40];
			snprintf(buf, sizeof(buf), "%.17g", v->number);
			sjson_raw(o, buf);
		}
		break;
	case SJSON_STRING: sjson_string_n(o, v->string, v->string_len); break;
	case SJSON_ARRAY:
		sjson_array_begin(o);
		for (const sjson_value_t *ch = v->first_child; ch; ch = ch->next)
			rewrite(o, ch);
		sjson_array_end(o);
		break;
	case SJSON_OBJECT:
		sjson_object_begin(o);
		for (const sjson_value_t *ch = v->first_child; ch; ch = ch->next) {
			sjson_key(o, ch->key ? ch->key : "");
			rewrite(o, ch);
		}
		sjson_object_end(o);
		break;
	}
}

static char *to_text(const sjson_value_t *v)
{
	sjson_out_t o;
	sjson_out_init(&o);
	rewrite(&o, v);
	const char *text = sjson_out_text(&o);
	char *out = text ? strdup(text) : NULL;
	sjson_out_free(&o);
	return out;
}

int syncd_client_call(syncd_client_t *c, const char *method, const char *params_json, char **result_json)
{
	if (params_json && *params_json) {
		sjson_value_t *check = sjson_parse(params_json, strlen(params_json), NULL, 0);
		bool ok = check && check->type == SJSON_OBJECT;
		sjson_free(check);
		if (!ok) {
			set_error(c, "invalid_params", "params must be a JSON object");
			return -1;
		}
	}
	const sjson_value_t *result = NULL;
	sjson_value_t *msg = call(c, method, params_json, &result);
	if (!msg)
		return -1;
	if (result_json) {
		*result_json = to_text(result);
		if (!*result_json) {
			sjson_free(msg);
			set_error(c, "io", "out of memory");
			return -1;
		}
	}
	sjson_free(msg);
	return 0;
}

static uint64_t get_u64(const sjson_value_t *obj, const char *key)
{
	int64_t v = 0;
	return sjson_get_int(obj, key, &v) && v > 0 ? (uint64_t)v : 0;
}

int syncd_client_devices(syncd_client_t *c, syncd_device_t **out, size_t *count)
{
	*out = NULL;
	*count = 0;
	const sjson_value_t *result = NULL;
	sjson_value_t *msg = call(c, "device.list", NULL, &result);
	if (!msg)
		return -1;
	const sjson_value_t *list = sjson_get(result, "devices");
	size_t n = sjson_array_length(list);
	syncd_device_t *devices = calloc(n ? n : 1, sizeof(*devices));
	if (!devices) {
		sjson_free(msg);
		set_error(c, "io", "out of memory");
		return -1;
	}
	size_t i = 0;
	for (const sjson_value_t *d = list ? list->first_child : NULL; d; d = d->next, i++) {
		syncd_device_t *dev = &devices[i];
		const sjson_value_t *s = sjson_get(d, "session");
		copy(dev->device, sizeof(dev->device), sjson_get_string(d, "device", ""));
		copy(dev->platform, sizeof(dev->platform), sjson_get_string(d, "platform", ""));
		copy(dev->model, sizeof(dev->model), sjson_get_string(d, "model", ""));
		copy(dev->partner_id, sizeof(dev->partner_id), sjson_get_string(d, "partner_id", ""));
		copy(dev->last_seen, sizeof(dev->last_seen), sjson_get_string(d, "last_seen", ""));
		dev->connected = sjson_get_bool(d, "connected", false);
		copy(dev->state, sizeof(dev->state), sjson_get_string(s, "state", ""));
		copy(dev->host_address, sizeof(dev->host_address), sjson_get_string(s, "host_address", ""));
		copy(dev->device_address, sizeof(dev->device_address), sjson_get_string(s, "device_address", ""));
	}
	sjson_free(msg);
	*out = devices;
	*count = n;
	return 0;
}

static char *params_begin(sjson_out_t *o)
{
	sjson_out_init(o);
	sjson_object_begin(o);
	return NULL;
}

int syncd_client_collections(syncd_client_t *c, const char *device, syncd_collection_t **out, size_t *count)
{
	*out = NULL;
	*count = 0;
	sjson_out_t o;
	params_begin(&o);
	if (device)
		sjson_kv_string(&o, "device", device);
	sjson_object_end(&o);
	const sjson_value_t *result = NULL;
	sjson_value_t *msg = call(c, "store.collections", sjson_out_text(&o), &result);
	sjson_out_free(&o);
	if (!msg)
		return -1;
	const sjson_value_t *list = sjson_get(result, "collections");
	size_t n = sjson_array_length(list);
	syncd_collection_t *cols = calloc(n ? n : 1, sizeof(*cols));
	if (!cols) {
		sjson_free(msg);
		set_error(c, "io", "out of memory");
		return -1;
	}
	size_t i = 0;
	for (const sjson_value_t *v = list ? list->first_child : NULL; v; v = v->next, i++) {
		copy(cols[i].device, sizeof(cols[i].device), sjson_get_string(v, "device", ""));
		copy(cols[i].kind, sizeof(cols[i].kind), sjson_get_string(v, "kind", ""));
		copy(cols[i].collection, sizeof(cols[i].collection), sjson_get_string(v, "collection", ""));
		copy(cols[i].rra_datastore, sizeof(cols[i].rra_datastore), sjson_get_string(v, "rra_datastore", ""));
		cols[i].seq = get_u64(v, "seq");
		cols[i].items = get_u64(v, "items");
		cols[i].pending = get_u64(v, "pending");
	}
	sjson_free(msg);
	*out = cols;
	*count = n;
	return 0;
}

static void item_from_json(const sjson_value_t *v, syncd_item_t *it)
{
	memset(it, 0, sizeof(*it));
	const sjson_value_t *ds = sjson_get(v, "device_state"), *dec = sjson_get(v, "decoded"), *raw = sjson_get(v, "raw");
	copy(it->uid, sizeof(it->uid), sjson_get_string(v, "uid", ""));
	copy(it->device, sizeof(it->device), sjson_get_string(v, "device", ""));
	copy(it->kind, sizeof(it->kind), sjson_get_string(v, "kind", ""));
	it->rev = get_u64(v, "rev");
	it->deleted = sjson_get_bool(v, "deleted", false);
	copy(it->origin, sizeof(it->origin), sjson_get_string(v, "origin", ""));
	copy(it->modified, sizeof(it->modified), sjson_get_string(v, "modified", ""));
	copy(it->summary, sizeof(it->summary), sjson_get_string(v, "summary", ""));
	copy(it->path, sizeof(it->path), sjson_get_string(v, "path", ""));
	it->pending = sjson_get_bool(ds, "pending", false);
	copy(it->object_id, sizeof(it->object_id), sjson_get_string(ds, "object_id", ""));
	copy(it->media_type, sizeof(it->media_type), sjson_get_string(dec, "media_type", ""));
	it->decoded_length = get_u64(dec, "length");
	it->raw_length = get_u64(raw, "length");
}

int syncd_client_changes(syncd_client_t *c, const char *device, const char *kind, uint64_t since,
	syncd_item_t **out, size_t *count, uint64_t *cursor, bool *more)
{
	*out = NULL;
	*count = 0;
	sjson_out_t o;
	params_begin(&o);
	sjson_kv_string(&o, "device", device);
	sjson_kv_string(&o, "kind", kind);
	sjson_kv_uint(&o, "since", since);
	sjson_object_end(&o);
	const sjson_value_t *result = NULL;
	sjson_value_t *msg = call(c, "store.changes", sjson_out_text(&o), &result);
	sjson_out_free(&o);
	if (!msg)
		return -1;
	const sjson_value_t *list = sjson_get(result, "items");
	size_t n = sjson_array_length(list);
	syncd_item_t *items = calloc(n ? n : 1, sizeof(*items));
	if (!items) {
		sjson_free(msg);
		set_error(c, "io", "out of memory");
		return -1;
	}
	size_t i = 0;
	for (const sjson_value_t *v = list ? list->first_child : NULL; v; v = v->next, i++)
		item_from_json(v, &items[i]);
	if (cursor)
		*cursor = get_u64(result, "cursor");
	if (more)
		*more = sjson_get_bool(result, "more", false);
	sjson_free(msg);
	*out = items;
	*count = n;
	return 0;
}

int syncd_client_get(syncd_client_t *c, const char *uid, syncd_item_t *out)
{
	memset(out, 0, sizeof(*out));
	sjson_out_t o;
	params_begin(&o);
	sjson_kv_string(&o, "uid", uid);
	sjson_object_end(&o);
	const sjson_value_t *result = NULL;
	sjson_value_t *msg = call(c, "store.get", sjson_out_text(&o), &result);
	sjson_out_free(&o);
	if (!msg)
		return -1;
	item_from_json(sjson_get(result, "item"), out);
	const sjson_value_t *text = sjson_get(result, "text");
	if (text && text->type == SJSON_STRING) {
		out->text = malloc(text->string_len + 1);
		if (out->text) {
			memcpy(out->text, text->string, text->string_len + 1);
			out->text_length = text->string_len;
		}
	}
	sjson_free(msg);
	return 0;
}

void syncd_item_release(syncd_item_t *item)
{
	if (item) {
		free(item->text);
		item->text = NULL;
	}
}

static void put_expected(sjson_out_t *o, uint64_t expected_rev)
{
	if (expected_rev == SYNCD_REV_NEW)
		sjson_kv_string(o, "expected_rev", "new");
	else if (expected_rev != SYNCD_REV_ANY)
		sjson_kv_uint(o, "expected_rev", expected_rev);
}

int syncd_client_put_text(syncd_client_t *c, const char *device, const char *kind, const char *uid,
	const char *media_type, const char *text, uint64_t expected_rev, syncd_item_t *out)
{
	sjson_out_t o;
	params_begin(&o);
	sjson_kv_string(&o, "device", device);
	sjson_kv_string(&o, "kind", kind);
	if (uid)
		sjson_kv_string(&o, "uid", uid);
	sjson_kv_string(&o, "media_type", media_type);
	sjson_kv_string(&o, "text", text);
	put_expected(&o, expected_rev);
	sjson_object_end(&o);
	const sjson_value_t *result = NULL;
	sjson_value_t *msg = call(c, "store.put", sjson_out_text(&o), &result);
	sjson_out_free(&o);
	if (!msg)
		return -1;
	if (out)
		item_from_json(sjson_get(result, "item"), out);
	sjson_free(msg);
	return 0;
}

int syncd_client_delete(syncd_client_t *c, const char *uid, uint64_t expected_rev)
{
	sjson_out_t o;
	params_begin(&o);
	sjson_kv_string(&o, "uid", uid);
	put_expected(&o, expected_rev);
	sjson_object_end(&o);
	const sjson_value_t *result = NULL;
	sjson_value_t *msg = call(c, "store.delete", sjson_out_text(&o), &result);
	sjson_out_free(&o);
	if (!msg)
		return -1;
	sjson_free(msg);
	return 0;
}

int syncd_client_subscribe(syncd_client_t *c, const char *const *topics, size_t count)
{
	sjson_out_t o;
	params_begin(&o);
	sjson_key(&o, "topics");
	sjson_array_begin(&o);
	for (size_t i = 0; i < count; i++)
		sjson_string(&o, topics[i]);
	sjson_array_end(&o);
	sjson_object_end(&o);
	const sjson_value_t *result = NULL;
	sjson_value_t *msg = call(c, "events.subscribe", sjson_out_text(&o), &result);
	sjson_out_free(&o);
	if (!msg)
		return -1;
	sjson_free(msg);
	return 0;
}

int syncd_client_next_event(syncd_client_t *c, int timeout_ms, syncd_event_t *out)
{
	memset(out, 0, sizeof(*out));
	for (;;) {
		char *line = NULL;
		if (c->event_count > 0) {
			line = c->events[0];
			memmove(c->events, c->events + 1, (c->event_count - 1) * sizeof(*c->events));
			c->event_count--;
		} else {
			int rc = read_line(c, timeout_ms, &line);
			if (rc != 1)
				return rc;
		}
		sjson_value_t *msg = sjson_parse(line, strlen(line), NULL, 0);
		free(line);
		const sjson_value_t *params = sjson_get(msg, "params");
		if (!msg || sjson_get(msg, "id") || !params) {
			sjson_free(msg);
			continue; /* not an event (a stale reply): skip */
		}
		out->seq = get_u64(params, "seq");
		copy(out->topic, sizeof(out->topic), sjson_get_string(params, "topic", ""));
		copy(out->device, sizeof(out->device), sjson_get_string(params, "device", ""));
		const sjson_value_t *data = sjson_get(params, "data");
		out->data_json = data ? to_text(data) : strdup("{}");
		sjson_free(msg);
		return 1;
	}
}
