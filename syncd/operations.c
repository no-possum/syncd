/* SPDX-License-Identifier: MIT */
/* operations.c -- see operations.h. */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "operations.h"

#include "../api/api_runtime.h"
#include "../support/log.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define PROGRESS_EVENT_INTERVAL_MS 500
#define READ_CHUNK_MAX (256 * 1024)

struct operation {
	char id[OPERATION_ID_SIZE];
	uint64_t seq;
	char type[64];
	char device[128];
	char session_id[128];
	char target[300];
	char client[64];
	uid_t uid;
	operation_state_t state;
	bool external;
	bool ready;       /* wants its turn (an external one only does once it calls operations_enter) */
	bool holds;       /* it is this operation's turn on the device */
	bool cancellable; /* while running; a queued operation can always be cancelled */
	bool cancel;
	bool aborted;
	int abort_fd;
	time_t created, started, finished;
	char phase[32];
	uint64_t completed, total;
	int64_t last_event_ms;
	char *result;
	syncd_api_error_t error;
	uint8_t *output;
	size_t output_length;
	bool output_dropped;
	operation_fn run;
	void *ctx;
	void (*free_ctx)(void *ctx);
	operation_cancel_fn cancel_fn;
	void *cancel_ctx;
};

/* Lock order: a caller's own lock, then g_lock, then the API's locks. Nothing
 * here calls back into a caller with g_lock held. */
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_changed; /* any state change; CLOCK_MONOTONIC */
static pthread_once_t g_once = PTHREAD_ONCE_INIT;
static bool g_running;
static int g_workers;
static uint64_t g_seq;
static char g_boot[16];
static operation_t *g_ops[OPERATIONS_KEEP]; /* oldest first */
static int g_count;

static void init_once(void)
{
	pthread_condattr_t attr;
	pthread_condattr_init(&attr);
	pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
	pthread_cond_init(&g_changed, &attr);
	pthread_condattr_destroy(&attr);
}

static int64_t now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* Waits for a change for at most `ms`. g_lock held. */
static void wait_change(int64_t ms)
{
	struct timespec until;
	clock_gettime(CLOCK_MONOTONIC, &until);
	until.tv_sec += ms / 1000;
	until.tv_nsec += (ms % 1000) * 1000000;
	if (until.tv_nsec >= 1000000000) {
		until.tv_sec++;
		until.tv_nsec -= 1000000000;
	}
	pthread_cond_timedwait(&g_changed, &g_lock, &until);
}

const char *operation_state_str(operation_state_t state)
{
	switch (state) {
	case OPERATION_QUEUED: return "queued";
	case OPERATION_RUNNING: return "running";
	case OPERATION_CANCEL_REQUESTED: return "cancel_requested";
	case OPERATION_SUCCEEDED: return "succeeded";
	case OPERATION_FAILED: return "failed";
	case OPERATION_CANCELLED: return "cancelled";
	}
	return "?";
}

static bool is_finished(const operation_t *op)
{
	return op->state >= OPERATION_SUCCEEDED;
}

static bool fail(syncd_api_error_t *err, int code, const char *name, const char *fmt, const char *a)
{
	err->code = code;
	snprintf(err->name, sizeof(err->name), "%s", name);
	snprintf(err->message, sizeof(err->message), fmt, a ? a : "");
	return false;
}

/* ---- everything from here to "work" needs g_lock held ---- */

static operation_t *find(const char *id)
{
	for (int i = g_count - 1; id && *id && i >= 0; i--)
		if (strcmp(g_ops[i]->id, id) == 0)
			return g_ops[i];
	return NULL;
}

static void destroy(operation_t *op)
{
	free(op->result);
	free(op->output);
	free(op);
}

static void remove_at(int i)
{
	destroy(g_ops[i]);
	memmove(&g_ops[i], &g_ops[i + 1], (size_t)(g_count - i - 1) * sizeof(g_ops[0]));
	g_count--;
}

/* Keeps retained output within its budget, dropping the oldest first; the
 * newest finished output always stays. */
static void trim_output(void)
{
	size_t total = 0;
	for (int i = g_count - 1; i >= 0; i--) {
		operation_t *op = g_ops[i];
		if (!is_finished(op) || !op->output)
			continue;
		if (total && total + op->output_length > OPERATIONS_OUTPUT_TOTAL) {
			free(op->output);
			op->output = NULL;
			op->output_dropped = true;
			continue;
		}
		total += op->output_length;
	}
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

static void write_operation(sjson_out_t *o, const operation_t *op, bool with_result)
{
	sjson_object_begin(o);
	sjson_kv_string(o, "id", op->id);
	sjson_kv_string(o, "type", op->type);
	sjson_kv_string(o, "device", op->device);
	if (op->target[0])
		sjson_kv_string(o, "target", op->target);
	sjson_kv_string(o, "client", op->client);
	sjson_kv_string(o, "state", operation_state_str(op->state));
	sjson_kv_bool(o, "cancellable", op->state == OPERATION_QUEUED || (op->state == OPERATION_RUNNING && op->cancellable));
	sjson_key(o, "progress");
	if (op->phase[0]) {
		sjson_object_begin(o);
		sjson_kv_string(o, "phase", op->phase);
		sjson_kv_uint(o, "completed", op->completed);
		sjson_key(o, "total");
		if (op->total)
			sjson_uint(o, op->total);
		else
			sjson_null(o);
		sjson_object_end(o);
	} else {
		sjson_null(o);
	}
	kv_time(o, "created", op->created);
	kv_time(o, "started", op->started);
	kv_time(o, "finished", op->finished);
	if (op->output || op->output_dropped) {
		sjson_key(o, "output");
		sjson_object_begin(o);
		sjson_kv_uint(o, "length", op->output_length);
		sjson_kv_bool(o, "available", op->output != NULL && is_finished(op));
		sjson_object_end(o);
	}
	if (op->state == OPERATION_FAILED || op->state == OPERATION_CANCELLED) {
		sjson_key(o, "error");
		sjson_object_begin(o);
		sjson_kv_string(o, "code", op->error.name[0] ? op->error.name : "error");
		sjson_kv_string(o, "message", op->error.message);
		sjson_object_end(o);
	}
	if (with_result && op->result) {
		sjson_key(o, "result");
		sjson_raw(o, op->result);
	}
	sjson_object_end(o);
}

static void emit(const char *topic, const operation_t *op)
{
	syncd_api_t *api = syncd_api_runtime_api();
	if (!api)
		return;
	sjson_out_t o;
	sjson_out_init(&o);
	write_operation(&o, op, false);
	const char *text = sjson_out_text(&o);
	if (text)
		syncd_api_emit(api, topic, op->device, text);
	sjson_out_free(&o);
}

static void set_finished(operation_t *op, operation_state_t state, char *result, const syncd_api_error_t *err)
{
	op->state = state;
	op->finished = time(NULL);
	op->holds = false;
	op->ready = false;
	op->abort_fd = -1;
	op->result = result;
	if (err && state != OPERATION_SUCCEEDED)
		op->error = *err;
	trim_output();
	emit("operation.finished", op);
	pthread_cond_broadcast(&g_changed);
}

static bool my_turn(const operation_t *op)
{
	for (int i = 0; i < g_count; i++) {
		const operation_t *other = g_ops[i];
		if (other == op || strcasecmp(other->device, op->device) != 0)
			continue;
		if (other->holds || (other->ready && other->seq < op->seq))
			return false;
	}
	return true;
}

static void begin_running(operation_t *op)
{
	op->holds = true;
	op->state = OPERATION_RUNNING;
	op->started = time(NULL);
	emit("operation.started", op);
}

static void update_progress(operation_t *op, const char *phase, uint64_t completed, uint64_t total)
{
	bool new_phase = strcmp(op->phase, phase) != 0;
	snprintf(op->phase, sizeof(op->phase), "%s", phase);
	op->completed = completed;
	op->total = total;
	int64_t now = now_ms();
	if (is_finished(op) || (!new_phase && now - op->last_event_ms < PROGRESS_EVENT_INTERVAL_MS))
		return;
	op->last_event_ms = now;
	emit("operation.progress", op);
}

/* Adds a queued operation, making room by dropping the oldest finished one. */
static operation_t *add(const char *type, const char *device, const char *session_id, const char *target,
	syncd_api_error_t *err)
{
	if (!g_running) {
		fail(err, 0, "unavailable", "the job manager is not running%s", NULL);
		return NULL;
	}
	int pending = 0, pending_device = 0, oldest_finished = -1;
	for (int i = 0; i < g_count; i++) {
		if (is_finished(g_ops[i])) {
			if (oldest_finished < 0)
				oldest_finished = i;
			continue;
		}
		pending++;
		pending_device += strcasecmp(g_ops[i]->device, device) == 0;
	}
	if (pending >= OPERATIONS_MAX_PENDING || pending_device >= OPERATIONS_MAX_PENDING_PER_DEVICE) {
		fail(err, 0, "busy", "too many operations are waiting for '%s'; try again when some have finished", device);
		return NULL;
	}
	operation_t *op = calloc(1, sizeof(*op));
	if (!op) {
		fail(err, 0, "internal_error", "out of memory%s", NULL);
		return NULL;
	}
	if (g_count == OPERATIONS_KEEP)
		remove_at(oldest_finished); /* exists: pending is bounded well below OPERATIONS_KEEP */
	op->seq = ++g_seq;
	snprintf(op->id, sizeof(op->id), "op-%s-%llu", g_boot, (unsigned long long)op->seq);
	snprintf(op->type, sizeof(op->type), "%s", type);
	snprintf(op->device, sizeof(op->device), "%s", device);
	snprintf(op->session_id, sizeof(op->session_id), "%s", session_id ? session_id : "");
	snprintf(op->target, sizeof(op->target), "%s", target ? target : "");
	op->abort_fd = -1;
	op->created = time(NULL);
	syncd_api_caller_t caller;
	if (syncd_api_current_caller(&caller)) {
		op->uid = caller.uid;
		snprintf(op->client, sizeof(op->client), "%s", caller.client);
	} else {
		snprintf(op->client, sizeof(op->client), "syncd");
	}
	g_ops[g_count++] = op;
	return op;
}

/* Blocks until `op` holds the device. false = it must not run. */
static bool enter(operation_t *op, bool (*give_up)(void *), void *ctx)
{
	op->ready = true;
	for (;;) {
		if (!g_running || op->cancel || op->aborted)
			break;
		if (my_turn(op)) {
			begin_running(op);
			return true;
		}
		if (give_up) {
			/* the callback may take its owner's lock: never call it with ours held */
			pthread_mutex_unlock(&g_lock);
			bool stop = give_up(ctx);
			pthread_mutex_lock(&g_lock);
			if (stop)
				break;
		}
		wait_change(give_up ? 200 : 5000);
	}
	op->ready = false;
	return false;
}

/* ---------------- work ---------------- */

static void *worker(void *arg)
{
	operation_t *op = arg;
	syncd_api_error_t err;
	memset(&err, 0, sizeof(err));
	sjson_out_t out;
	sjson_out_init(&out);
	bool ok = false;

	pthread_mutex_lock(&g_lock);
	bool run = enter(op, NULL, NULL);
	pthread_mutex_unlock(&g_lock);

	if (run)
		ok = op->run(op, op->ctx, &out, &err);
	if (op->free_ctx)
		op->free_ctx(op->ctx);
	op->ctx = NULL;

	const char *text = ok ? sjson_out_text(&out) : NULL;
	char *result = NULL;
	if (ok && text && strlen(text) <= OPERATION_RESULT_MAX)
		result = strdup(text);
	if (ok && !result)
		ok = fail(&err, 0, "result_too_large", "the result does not fit one message; ask for less at a time%s", NULL);

	pthread_mutex_lock(&g_lock);
	operation_state_t state = ok ? OPERATION_SUCCEEDED : OPERATION_FAILED;
	if (!ok && op->aborted)
		fail(&err, 0, g_running ? "device_disconnected" : "unavailable", g_running ?
			"the device was disconnected%s" : "the daemon is stopping%s", NULL);
	else if (!ok && op->cancel && (!run || strcmp(err.name, "cancelled") == 0)) {
		state = OPERATION_CANCELLED;
		fail(&err, 0, "cancelled", "cancelled on request%s", NULL);
	} else if (!run)
		fail(&err, 0, "unavailable", "the daemon is stopping%s", NULL);
	if (state != OPERATION_SUCCEEDED) {
		free(op->output);
		op->output = NULL;
		op->output_length = 0;
	}
	if (state == OPERATION_FAILED)
		sr_info("operation %s (%s on %s) failed: %s", op->id, op->type, op->device, err.message);
	set_finished(op, state, result, &err);
	g_workers--;
	pthread_cond_broadcast(&g_changed);
	pthread_mutex_unlock(&g_lock);
	sjson_out_free(&out);
	return NULL;
}

bool operations_submit(const operation_request_t *r, char id[OPERATION_ID_SIZE], syncd_api_error_t *err)
{
	id[0] = '\0';
	pthread_mutex_lock(&g_lock);
	operation_t *op = add(r->type, r->device, r->session_id, r->target, err);
	if (!op) {
		pthread_mutex_unlock(&g_lock);
		if (r->free_ctx)
			r->free_ctx(r->ctx);
		return false;
	}
	op->ready = true; /* takes its place in the queue now, not when its thread gets going */
	op->cancellable = r->cancellable;
	op->run = r->run;
	op->ctx = r->ctx;
	op->free_ctx = r->free_ctx;
	snprintf(id, OPERATION_ID_SIZE, "%s", op->id);
	pthread_t thread;
	pthread_attr_t attr;
	pthread_attr_init(&attr);
	pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
	bool ok = pthread_create(&thread, &attr, worker, op) == 0;
	pthread_attr_destroy(&attr);
	if (ok) {
		g_workers++;
	} else {
		remove_at(g_count - 1);
		fail(err, 0, "internal_error", "cannot start a worker thread%s", NULL);
	}
	pthread_mutex_unlock(&g_lock);
	if (!ok && r->free_ctx)
		r->free_ctx(r->ctx);
	return ok;
}

uid_t operation_uid(const operation_t *op)
{
	return op ? op->uid : 0; /* set once, before the worker starts */
}

bool operation_cancelled(operation_t *op)
{
	pthread_mutex_lock(&g_lock);
	bool yes = op->cancel || op->aborted;
	pthread_mutex_unlock(&g_lock);
	return yes;
}

bool operation_aborted(operation_t *op)
{
	pthread_mutex_lock(&g_lock);
	bool yes = op->aborted;
	pthread_mutex_unlock(&g_lock);
	return yes;
}

bool operation_commit(operation_t *op)
{
	pthread_mutex_lock(&g_lock);
	bool ok = !op->cancel && !op->aborted;
	if (ok)
		op->cancellable = false;
	pthread_mutex_unlock(&g_lock);
	return ok;
}

void operation_progress(operation_t *op, const char *phase, uint64_t completed, uint64_t total)
{
	pthread_mutex_lock(&g_lock);
	update_progress(op, phase, completed, total);
	pthread_mutex_unlock(&g_lock);
}

void operation_set_abort_fd(operation_t *op, int fd)
{
	pthread_mutex_lock(&g_lock);
	op->abort_fd = fd;
	if (fd >= 0 && op->aborted)
		shutdown(fd, SHUT_RDWR);
	pthread_mutex_unlock(&g_lock);
}

void operation_set_output(operation_t *op, uint8_t *data, size_t length)
{
	pthread_mutex_lock(&g_lock);
	free(op->output);
	op->output = data;
	op->output_length = length;
	pthread_mutex_unlock(&g_lock);
}

static void abort_operation(operation_t *op)
{
	op->aborted = true;
	if (op->abort_fd >= 0)
		shutdown(op->abort_fd, SHUT_RDWR);
}

void operations_session_gone(const char *session_id)
{
	pthread_mutex_lock(&g_lock);
	for (int i = 0; g_running && session_id && i < g_count; i++)
		if (!is_finished(g_ops[i]) && !g_ops[i]->external && strcmp(g_ops[i]->session_id, session_id) == 0)
			abort_operation(g_ops[i]);
	if (g_running)
		pthread_cond_broadcast(&g_changed);
	pthread_mutex_unlock(&g_lock);
}

/* ---------------- external work ---------------- */

bool operations_begin_external(const char *type, const char *device, const char *session_id, operation_cancel_fn cancel,
	void *ctx, char id[OPERATION_ID_SIZE])
{
	syncd_api_error_t err;
	id[0] = '\0';
	pthread_mutex_lock(&g_lock);
	operation_t *op = add(type, device, session_id, NULL, &err);
	if (op) {
		op->external = true;
		op->cancellable = cancel != NULL;
		op->cancel_fn = cancel;
		op->cancel_ctx = ctx;
		snprintf(id, OPERATION_ID_SIZE, "%s", op->id);
	}
	pthread_mutex_unlock(&g_lock);
	return op != NULL;
}

bool operations_enter(const char *id, bool (*give_up)(void *ctx), void *ctx)
{
	pthread_mutex_lock(&g_lock);
	operation_t *op = find(id);
	bool ok = op ? enter(op, give_up, ctx) : true;
	pthread_mutex_unlock(&g_lock);
	return ok;
}

void operations_report(const char *id, const char *phase, uint64_t completed, uint64_t total)
{
	pthread_mutex_lock(&g_lock);
	operation_t *op = find(id);
	if (op)
		update_progress(op, phase, completed, total);
	pthread_mutex_unlock(&g_lock);
}

void operations_finish(const char *id, operation_state_t state, const char *result_json, const syncd_api_error_t *err)
{
	pthread_mutex_lock(&g_lock);
	operation_t *op = find(id);
	if (op && !is_finished(op))
		set_finished(op, state, result_json ? strdup(result_json) : NULL, err);
	pthread_mutex_unlock(&g_lock);
}

/* ---------------- queries ---------------- */

bool operations_write(sjson_out_t *out, const char *id, bool with_result)
{
	pthread_mutex_lock(&g_lock);
	operation_t *op = find(id);
	if (op)
		write_operation(out, op, with_result);
	pthread_mutex_unlock(&g_lock);
	return op != NULL;
}

bool operations_wait(const char *id, int seconds)
{
	int64_t deadline = now_ms() + (int64_t)seconds * 1000;
	bool done = false;
	pthread_mutex_lock(&g_lock);
	while (g_running) {
		operation_t *op = find(id);
		if (!op || (done = is_finished(op)))
			break;
		int64_t left = deadline - now_ms();
		if (left <= 0)
			break;
		wait_change(left);
	}
	pthread_mutex_unlock(&g_lock);
	return done;
}

int operations_active(const char *device)
{
	int n = 0;
	pthread_mutex_lock(&g_lock);
	for (int i = 0; i < g_count; i++)
		n += !is_finished(g_ops[i]) && strcasecmp(g_ops[i]->device, device) == 0;
	pthread_mutex_unlock(&g_lock);
	return n;
}

static bool need_id(const sjson_value_t *params, const char **id, syncd_api_error_t *err)
{
	*id = sjson_get_string(params, "id", NULL);
	return *id && **id ? true : fail(err, -32602, "invalid_params", "'id' is required%s", NULL);
}

static bool no_such(syncd_api_error_t *err, const char *id)
{
	return fail(err, 0, "not_found", "no operation '%.60s' (finished operations are kept for a while, and not "
		"across a daemon restart)", id);
}

/* Shared by operation.get (with the result) and operation.status (without). */
static bool m_get(void *ctx, const sjson_value_t *params, api_role_t role, sjson_out_t *out, syncd_api_error_t *err)
{
	(void)role;
	const char *id;
	if (!need_id(params, &id, err))
		return false;
	int64_t wait = 0;
	const sjson_value_t *w = sjson_get(params, "wait_seconds");
	if (w && (!sjson_get_int(params, "wait_seconds", &wait) || wait < 0 || wait > OPERATION_WAIT_MAX_SECONDS))
		return fail(err, -32602, "invalid_params", "'wait_seconds' must be a whole number from 0 to 50%s", NULL);
	if (wait)
		operations_wait(id, (int)wait);
	sjson_object_begin(out);
	sjson_key(out, "operation");
	if (!operations_write(out, id, ctx != NULL))
		return no_such(err, id);
	sjson_object_end(out);
	return true;
}

static bool m_list(void *ctx, const sjson_value_t *params, api_role_t role, sjson_out_t *out, syncd_api_error_t *err)
{
	(void)ctx;
	(void)role;
	const char *device = sjson_get_string(params, "device", NULL);
	const char *type = sjson_get_string(params, "type", NULL);
	bool active = sjson_get_bool(params, "active", false);
	int64_t limit = 100;
	if (sjson_get(params, "limit") && (!sjson_get_int(params, "limit", &limit) || limit < 1 || limit > OPERATIONS_KEEP))
		return fail(err, -32602, "invalid_params", "'limit' must be from 1 to 256%s", NULL);
	sjson_object_begin(out);
	sjson_key(out, "operations");
	sjson_array_begin(out);
	pthread_mutex_lock(&g_lock);
	for (int i = g_count - 1; i >= 0 && limit > 0; i--) {
		const operation_t *op = g_ops[i];
		if ((device && strcasecmp(device, op->device) != 0) || (type && strcmp(type, op->type) != 0) ||
			(active && is_finished(op)))
			continue;
		write_operation(out, op, false);
		limit--;
	}
	pthread_mutex_unlock(&g_lock);
	sjson_array_end(out);
	sjson_object_end(out);
	return true;
}

static bool m_read(void *ctx, const sjson_value_t *params, api_role_t role, sjson_out_t *out, syncd_api_error_t *err)
{
	(void)ctx;
	(void)role;
	const char *id;
	if (!need_id(params, &id, err))
		return false;
	int64_t offset = 0, length = READ_CHUNK_MAX;
	if ((sjson_get(params, "offset") && (!sjson_get_int(params, "offset", &offset) || offset < 0)) ||
		(sjson_get(params, "length") && (!sjson_get_int(params, "length", &length) || length < 1)))
		return fail(err, -32602, "invalid_params", "'offset' and 'length' must be non-negative whole numbers%s", NULL);
	if (length > READ_CHUNK_MAX)
		length = READ_CHUNK_MAX;

	char *b64 = NULL;
	size_t take = 0, total = 0;
	const char *problem = NULL, *name = "invalid_state";
	pthread_mutex_lock(&g_lock);
	operation_t *op = find(id);
	if (!op) {
		pthread_mutex_unlock(&g_lock);
		return no_such(err, id);
	}
	if (!is_finished(op))
		problem = "the operation has not finished yet";
	else if (op->output_dropped) {
		problem = "the output is no longer kept; run the operation again";
		name = "output_expired";
	} else if (!op->output)
		problem = "this operation has no output to read (see 'result' in operation.get)";
	else if ((uint64_t)offset > op->output_length) {
		problem = "'offset' is past the end";
		name = "invalid_params";
	} else {
		total = op->output_length;
		take = total - (size_t)offset < (size_t)length ? total - (size_t)offset : (size_t)length;
		b64 = sjson_base64_encode(op->output + offset, take);
	}
	pthread_mutex_unlock(&g_lock);
	if (problem)
		return fail(err, strcmp(name, "invalid_params") == 0 ? -32602 : 0, name, "%s", problem);
	if (!b64)
		return fail(err, 0, "internal_error", "out of memory%s", NULL);
	sjson_object_begin(out);
	sjson_kv_int(out, "offset", offset);
	sjson_kv_uint(out, "length", take);
	sjson_kv_uint(out, "total", total);
	sjson_kv_bool(out, "eof", (size_t)offset + take == total);
	sjson_kv_string(out, "data", b64);
	sjson_object_end(out);
	free(b64);
	return true;
}

static bool m_cancel(void *ctx, const sjson_value_t *params, api_role_t role, sjson_out_t *out, syncd_api_error_t *err)
{
	(void)ctx;
	const char *id;
	if (!need_id(params, &id, err))
		return false;
	syncd_api_caller_t caller;
	bool have_caller = syncd_api_current_caller(&caller);
	operation_cancel_fn cancel_fn = NULL;
	void *cancel_ctx = NULL;
	bool accepted = false;

	pthread_mutex_lock(&g_lock);
	operation_t *op = find(id);
	if (!op) {
		pthread_mutex_unlock(&g_lock);
		return no_such(err, id);
	}
	if (role < API_ROLE_ADMIN && !(have_caller && caller.uid == op->uid)) {
		pthread_mutex_unlock(&g_lock);
		return fail(err, 0, "permission_denied", "only the user who started an operation, or an admin, can cancel it%s",
			NULL);
	}
	if (op->state == OPERATION_RUNNING && !op->cancellable) {
		pthread_mutex_unlock(&g_lock);
		return fail(err, 0, "not_cancellable", "this operation cannot be stopped safely at this point; it will finish%s",
			NULL);
	}
	if (op->state == OPERATION_QUEUED || op->state == OPERATION_RUNNING) {
		accepted = true;
		op->cancel = true;
		op->state = OPERATION_CANCEL_REQUESTED;
		cancel_fn = op->cancel_fn;
		cancel_ctx = op->cancel_ctx;
		emit("operation.progress", op);
		pthread_cond_broadcast(&g_changed);
	}
	pthread_mutex_unlock(&g_lock);
	if (cancel_fn)
		cancel_fn(cancel_ctx, id);

	sjson_object_begin(out);
	sjson_kv_bool(out, "accepted", accepted);
	sjson_key(out, "operation");
	if (!operations_write(out, id, false))
		sjson_null(out);
	sjson_object_end(out);
	return true;
}

/* ---------------- lifecycle ---------------- */

bool operations_start(void)
{
	syncd_api_t *api = syncd_api_runtime_api();
	if (!api)
		return false;
	pthread_once(&g_once, init_once);
	pthread_mutex_lock(&g_lock);
	bool already = g_running;
	if (!already) {
		struct timespec ts;
		clock_gettime(CLOCK_REALTIME, &ts);
		/* the pid is in there too: a Pi has no battery clock and may repeat a start time */
		snprintf(g_boot, sizeof(g_boot), "%x%04x", (unsigned)ts.tv_sec, (unsigned)(getpid() & 0xffff));
		g_running = true;
	}
	pthread_mutex_unlock(&g_lock);
	if (already)
		return true;
	static int with_result;
	syncd_api_register_method(api, "operation.list", API_ROLE_READER, "Operations, newest first, without their results",
		m_list, NULL);
	syncd_api_register_method(api, "operation.get", API_ROLE_READER,
		"One operation with its result, optionally waiting for it to finish", m_get, &with_result);
	syncd_api_register_method(api, "operation.status", API_ROLE_READER, "One operation without its result", m_get, NULL);
	syncd_api_register_method(api, "operation.read", API_ROLE_READER, "A chunk of the data an operation fetched", m_read,
		NULL);
	syncd_api_register_method(api, "operation.cancel", API_ROLE_READER,
		"Ask an operation you started to stop (admins: any operation)", m_cancel, NULL);
	syncd_api_add_capability(api, "operations");
	return true;
}

void operations_stop(void)
{
	pthread_mutex_lock(&g_lock);
	if (!g_running) {
		pthread_mutex_unlock(&g_lock);
		return;
	}
	g_running = false;
	for (int i = 0; i < g_count; i++)
		if (!is_finished(g_ops[i]) && !g_ops[i]->external)
			abort_operation(g_ops[i]);
	pthread_cond_broadcast(&g_changed);
	while (g_workers > 0)
		wait_change(1000);
	/* External operations are still referenced by id only; their owner's later
	 * calls find nothing and are ignored. One that is inside operations_enter
	 * holds a pointer, so wait for it to leave. */
	for (bool busy = true; busy;) {
		busy = false;
		for (int i = 0; i < g_count; i++)
			busy |= g_ops[i]->external && g_ops[i]->ready && !g_ops[i]->holds && !is_finished(g_ops[i]);
		if (busy)
			wait_change(100);
	}
	while (g_count > 0)
		remove_at(g_count - 1);
	pthread_mutex_unlock(&g_lock);
}
