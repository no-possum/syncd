/* SPDX-License-Identifier: MIT */
/* sync_service.c -- see sync_service.h. */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "sync_service.h"
#include "operations.h"

#include "../api/api_runtime.h"
#include "../api/sjson.h"
#include "../identity/device_registry.h"
#include "../identity/session_directory.h"
#include "../rapi/ops/registry_ops.h"
#include "../rapi/session/rapi_session.h"
#include "../support/log.h"
#include "../support/secure.h"
#include "../sync/rra_push.h"
#include "../sync/sync_engine.h"
#include "../sync/sync_prefs.h"
#include "sync_service_test.h"

#include <ctype.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

#define MAX_JOBS SESSION_DIRECTORY_MAX
#define RAPI_OPEN_WAIT_SECONDS 30

typedef struct {
	bool used;
	char device[128];
	char session_id[128];
	char operation_id[OPERATION_ID_SIZE]; /* this run in the job manager; "" without one */
	bool cancelled_by_client;
	/* the current or last run */
	bool running;
	bool thread_valid;      /* `thread` must be joined before the slot starts another run */
	pthread_t thread;
	volatile sig_atomic_t cancel;
	bool full;
	int delay_seconds;
	char reason[16];
	char phase[16];
	char phase_datastore[32];
	time_t started, finished;
	unsigned runs;
	bool have_report;
	sync_engine_report_t report;
	char activation_note[160];
} job_t;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_done = PTHREAD_COND_INITIALIZER;
static bool g_running;
static volatile sig_atomic_t g_stopping;
static char g_profile_dir[512];
static char g_config_path[512];
static sync_service_config_t g_cfg;
static job_t g_jobs[MAX_JOBS];
static const struct sync_service_test_hooks *g_hooks;

/* ---------------- configuration ---------------- */

void sync_service_config_defaults(sync_service_config_t *cfg)
{
	cfg->acknowledge = true;
	cfg->push = false;
	cfg->push_deletes = false;
	cfg->push_pim = false;
	cfg->settle_seconds = 3;
}

static char *trim(char *s)
{
	while (isspace((unsigned char)*s))
		s++;
	char *end = s + strlen(s);
	while (end > s && isspace((unsigned char)end[-1]))
		*--end = '\0';
	return s;
}

static bool parse_bool(const char *v, bool *out)
{
	if (!strcasecmp(v, "true") || !strcasecmp(v, "yes") || !strcasecmp(v, "on") || !strcmp(v, "1")) {
		*out = true;
		return true;
	}
	if (!strcasecmp(v, "false") || !strcasecmp(v, "no") || !strcasecmp(v, "off") || !strcmp(v, "0")) {
		*out = false;
		return true;
	}
	return false;
}

int sync_service_config_load_file(sync_service_config_t *cfg, const char *path, char *err, size_t err_size)
{
	FILE *f = fopen(path, "r");
	if (!f) {
		if (errno == ENOENT)
			return 1;
		snprintf(err, err_size, "%s: %s", path, strerror(errno));
		return -1;
	}
	sync_service_config_t work = *cfg;
	bool in_sync = false;
	char line[512];
	int lineno = 0, rc = 0;
	while (rc == 0 && fgets(line, sizeof(line), f)) {
		lineno++;
		bool quoted = false;
		for (char *p = line; *p; p++) { /* strip a comment that is not inside quotes */
			if (*p == '"')
				quoted = !quoted;
			else if ((*p == '#' || *p == ';') && !quoted) {
				*p = '\0';
				break;
			}
		}
		char *s = trim(line);
		if (!*s)
			continue;
		if (*s == '[') {
			char *close = strchr(s, ']');
			if (!close) {
				snprintf(err, err_size, "%s:%d: unterminated section header", path, lineno);
				rc = -1;
				break;
			}
			*close = '\0';
			in_sync = strcmp(trim(s + 1), "sync") == 0;
			continue;
		}
		if (!in_sync)
			continue;
		char *eq = strchr(s, '=');
		if (!eq) {
			snprintf(err, err_size, "%s:%d: expected key = value", path, lineno);
			rc = -1;
			break;
		}
		*eq = '\0';
		const char *key = trim(s);
		char *value = trim(eq + 1);
		size_t vl = strlen(value);
		if (vl >= 2 && value[0] == '"' && value[vl - 1] == '"') {
			value[vl - 1] = '\0';
			value++;
		}
		bool ok = true;
		if (!strcmp(key, "acknowledge"))
			ok = parse_bool(value, &work.acknowledge);
		else if (!strcmp(key, "push"))
			ok = parse_bool(value, &work.push);
		else if (!strcmp(key, "push_deletes"))
			ok = parse_bool(value, &work.push_deletes);
		else if (!strcmp(key, "push_pim"))
			ok = parse_bool(value, &work.push_pim);
		else if (!strcmp(key, "settle_seconds")) {
			char *end = NULL;
			long n = strtol(value, &end, 10);
			ok = *value && end && !*end && n >= 0 && n <= 600;
			if (ok)
				work.settle_seconds = (int)n;
		} else {
			snprintf(err, err_size, "%s:%d: unknown key '%s' in [sync] (known: acknowledge, push, push_deletes, push_pim, "
				"settle_seconds)", path, lineno, key);
			rc = -1;
			break;
		}
		if (!ok) {
			snprintf(err, err_size, "%s:%d: bad value for '%s'", path, lineno, key);
			rc = -1;
		}
	}
	fclose(f);
	if (rc == 0)
		*cfg = work;
	return rc;
}

/* ---------------- JSON ---------------- */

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

static void write_report(sjson_out_t *o, const sync_engine_report_t *r)
{
	sjson_object_begin(o);
	sjson_kv_string(o, "result", r->result);
	if (r->error[0])
		sjson_kv_string(o, "error", r->error);
	if (r->run_id)
		sjson_kv_uint(o, "run", r->run_id);
	if (r->have_partner) {
		sjson_key(o, "partner_id");
		sjson_hex32(o, r->partner_id);
	}
	if (r->device_objections)
		sjson_kv_uint(o, "device_objections", r->device_objections);
	sjson_key(o, "streams");
	sjson_array_begin(o);
	for (int i = 0; i < SYNC_STREAM_COUNT; i++) {
		const sync_engine_stream_report_t *s = &r->streams[i];
		if (!s->requested)
			continue;
		sjson_object_begin(o);
		sjson_kv_string(o, "stream", sync_stream_name(s->stream));
		sjson_kv_string(o, "kind", store_kind_str(s->kind));
		sjson_kv_bool(o, "on_device", s->type_found);
		sjson_kv_bool(o, "inventory_complete", s->inventory_complete);
		sjson_kv_uint(o, "listed", s->listed);
		sjson_kv_uint(o, "changed", s->changed);
		sjson_kv_uint(o, "fetched", s->fetched);
		sjson_kv_uint(o, "created", s->created);
		sjson_kv_uint(o, "updated", s->updated);
		sjson_kv_uint(o, "unchanged", s->unchanged);
		sjson_kv_uint(o, "relinked", s->relinked);
		sjson_kv_uint(o, "removed", s->removed);
		sjson_kv_uint(o, "conflicts", s->conflicts);
		sjson_kv_uint(o, "decode_partial", s->decode_partial);
		sjson_kv_uint(o, "decode_failed", s->decode_failed);
		sjson_kv_uint(o, "errors", s->store_errors + s->device_errors);
		sjson_kv_uint(o, "acknowledged", s->acked);
		sjson_kv_uint(o, "not_acknowledged", s->ack_withheld);
		sjson_kv_uint(o, "pending", s->pending);
		sjson_kv_uint(o, "pushed_created", s->pushed_created);
		sjson_kv_uint(o, "pushed_updated", s->pushed_updated);
		sjson_kv_uint(o, "pushed_deleted", s->pushed_deleted);
		sjson_kv_uint(o, "push_off", s->push_off);
		sjson_kv_uint(o, "push_no_encoder", s->push_no_encoder);
		sjson_kv_uint(o, "push_held", s->push_held);
		sjson_kv_uint(o, "push_failed", s->push_failed);
		if (s->note[0])
			sjson_kv_string(o, "note", s->note);
		sjson_object_end(o);
	}
	sjson_array_end(o);
	sjson_object_end(o);
}

/* Call with g_lock held. */
static void write_job(sjson_out_t *o, const job_t *j)
{
	sjson_object_begin(o);
	sjson_kv_string(o, "device", j->device);
	sjson_kv_bool(o, "running", j->running);
	if (j->running) {
		sjson_kv_string(o, "phase", j->phase[0] ? j->phase : "starting");
		if (j->phase_datastore[0])
			sjson_kv_string(o, "datastore", j->phase_datastore);
	}
	sjson_kv_string(o, "reason", j->reason);
	if (j->operation_id[0])
		sjson_kv_string(o, "operation_id", j->operation_id);
	sjson_kv_bool(o, "full", j->full);
	kv_time(o, "started", j->started);
	kv_time(o, "finished", j->running ? 0 : j->finished);
	sjson_kv_uint(o, "runs", j->runs);
	if (j->have_report && !j->running) {
		sjson_key(o, "last");
		write_report(o, &j->report);
	}
	sjson_object_end(o);
}

static void write_policy(sjson_out_t *o)
{
	sjson_object_begin(o);
	sjson_kv_bool(o, "acknowledge", g_cfg.acknowledge);
	sjson_kv_bool(o, "push", g_cfg.push);
	sjson_kv_bool(o, "push_deletes", g_cfg.push_deletes);
	sjson_kv_bool(o, "push_pim", g_cfg.push_pim);
	sjson_kv_string(o, "conflict", store_conflict_policy_str(syncd_api_runtime_conflict_policy()));
	sjson_object_end(o);
}

static void emit(const char *topic, const char *device, sjson_out_t *o)
{
	syncd_api_t *api = syncd_api_runtime_api();
	if (api)
		syncd_api_emit(api, topic, device, sjson_out_text(o));
}

/* ---------------- one run ---------------- */

/* HKLM\Time\TimeZoneInformation, for the PIM codecs. A read. */
static bool read_device_tz(rapi_session_t *s, pim_tz_t *tz)
{
	rapi_hkey_t key = 0;
	reg_detail_t d;
	if (rapi_op_reg_open_key(s, RAPI_HKEY_LOCAL_MACHINE, "Time", &key, &d) != REG_OK)
		return false;
	reg_value_t v;
	memset(&v, 0, sizeof(v));
	bool ok = rapi_op_reg_query_value(s, key, "TimeZoneInformation", &v, &d) == REG_OK && v.bytes && v.byte_len &&
		pim_tz_parse(v.bytes, v.byte_len, tz) == PIM_OK;
	reg_value_free(&v);
	rapi_op_reg_close_key(s, key, &d);
	return ok;
}

typedef struct {
	job_t *job;
	rapi_session_t *rapi;
	char local_ip[32], device_ip[32];
	rra_write_policy_t gate;
} rapi_runner_t;

static rra_status_t rapi_runner(void *ctx, const rra_read_plan_t *plan, rra_session_body_fn body, void *body_ctx,
	rra_transaction_report_t *report)
{
	rapi_runner_t *r = ctx;
	rra_pull_options_t po;
	memset(&po, 0, sizeof(po));
	po.endpoint.local_ip = r->local_ip;
	po.endpoint.device_ip = r->device_ip;
	po.endpoint.write_policy = &r->gate;
	if (g_hooks) {
		po.endpoint.port = (uint16_t)g_hooks->rra_port;
		po.endpoint.accept_timeout_ms = g_hooks->accept_timeout_ms;
	}
	po.plan = plan;
	rra_pull_report_t pr;
	rra_status_t st = rra_push_run(r->rapi, &po, body, body_ctx, &pr);
	if (pr.activation_attempted && pr.activation_status != SYS_OK)
		snprintf(r->job->activation_note, sizeof(r->job->activation_note),
			"CeStartReplication failed (status %d, result 0x%08x, last error %u)", (int)pr.activation_status,
			pr.start_replication_result, pr.activation_last_error);
	else if (pr.tx.stage == RRA_TX_LISTEN)
		snprintf(r->job->activation_note, sizeof(r->job->activation_note),
			"cannot listen on %s:5678 (%s); is another replication tool running?", r->local_ip,
			pr.tx.bind_errno ? strerror(pr.tx.bind_errno) : rra_status_str(st));
	else if (pr.tx.stage == RRA_TX_ACCEPT)
		snprintf(r->job->activation_note, sizeof(r->job->activation_note),
			"the device did not connect back to %s:5678; check the firewall on the PPP interface", r->local_ip);
	*report = pr.tx; /* ownership of the transaction report moves to the caller */
	memset(&pr.tx, 0, sizeof(pr.tx));
	return st;
}

static void on_progress(void *ctx, const char *phase, const char *datastore)
{
	job_t *j = ctx;
	pthread_mutex_lock(&g_lock);
	snprintf(j->phase, sizeof(j->phase), "%s", phase);
	snprintf(j->phase_datastore, sizeof(j->phase_datastore), "%s", datastore ? datastore : "");
	pthread_mutex_unlock(&g_lock);
	sjson_out_t o;
	sjson_out_init(&o);
	sjson_object_begin(&o);
	sjson_kv_string(&o, "phase", phase);
	if (datastore)
		sjson_kv_string(&o, "datastore", datastore);
	sjson_object_end(&o);
	emit("sync.progress", j->device, &o);
	operations_report(j->operation_id, phase, 0, 0);
	sjson_out_free(&o);
}

static void fail_report(sync_engine_report_t *rep, const char *fmt, const char *a)
{
	memset(rep, 0, sizeof(*rep));
	rep->status = RRA_ERR_DEVICE;
	snprintf(rep->result, sizeof(rep->result), "failed");
	snprintf(rep->error, sizeof(rep->error), fmt, a);
}

static void run_once(job_t *j, sync_engine_report_t *rep)
{
	syncd_store_t *store = syncd_api_runtime_store();
	if (!store) {
		fail_report(rep, "the canonical store is not available%s", "");
		return;
	}
	session_entry_t session;
	if (session_directory_find(j->device, SESSION_STATE_READY, &session) != 1) {
		fail_report(rep, "device '%s' is no longer connected", j->device);
		return;
	}

	sync_engine_options_t opt;
	sync_engine_options_default(&opt);
	sync_global_config_t global;
	sync_device_prefs_t prefs;
	char err[256] = "";
	sync_global_defaults(&global);
	if (sync_global_load_file(&global, g_config_path, err, sizeof(err)) < 0) {
		fail_report(rep, "configuration error: %s", err);
		return;
	}
	if (!sync_device_prefs_load(g_profile_dir, j->device, &prefs)) {
		fail_report(rep, "cannot read the sync preferences of '%s'", j->device);
		return;
	}
	bool any = false;
	for (int i = 0; i < SYNC_STREAM_COUNT; i++) {
		opt.stream[i] = sync_prefs_effective_stream(&global, &prefs, (sync_stream_t)i).enabled;
		any |= opt.stream[i];
	}
	if (!any) {
		fail_report(rep, "every replication stream is switched off for '%s'", j->device);
		return;
	}
	opt.store = store;
	opt.device_key = j->device;
	opt.device_name = j->device;
	opt.have_partner_hint = session.current_partner_id != 0;
	opt.partner_id_hint = session.current_partner_id;
	opt.conflict = syncd_api_runtime_conflict_policy();
	opt.write.allow_ack = g_cfg.acknowledge;
	opt.write.allow_put = g_cfg.push;
	opt.write.allow_delete = g_cfg.push_deletes;
	opt.push_pim = g_cfg.push_pim;
	opt.full = j->full;
	opt.cancel = &j->cancel;
	opt.progress = on_progress;
	opt.progress_ctx = j;

	if (g_hooks && g_hooks->run) { /* tests: no RAPI, the hook supplies the sessions */
		g_hooks->run(g_hooks->ctx, &opt, rep);
		return;
	}

	/* our own RAPI session, like the tools; the password is the one the
	 * session was authenticated with (registry cache), the key is the session's */
	device_profile_t profile;
	memset(&profile, 0, sizeof(profile));
	device_registry_load(g_profile_dir, j->device, &profile);
	rapi_session_t *rapi = NULL;
	rapi_session_open_result_t orc = RAPI_SESSION_CONNECT_FAILED;
	time_t deadline = time(NULL) + RAPI_OPEN_WAIT_SECONDS;
	for (;;) {
		orc = rapi_session_open_at(session.remote_ip, g_hooks && g_hooks->rapi_port ? (uint16_t)g_hooks->rapi_port : RAPI_PORT,
			profile.cached_password[0] ? profile.cached_password : NULL, session.pw_key, &rapi);
		if (orc != RAPI_SESSION_CONNECT_FAILED || time(NULL) >= deadline || j->cancel || g_stopping)
			break;
		sleep(1);
	}
	sr_secure_zero(profile.cached_password, sizeof(profile.cached_password));
	if (orc != RAPI_SESSION_OK) {
		fail_report(rep, "cannot open a RAPI session to the device: %s",
			orc == RAPI_SESSION_ACCESS_DENIED ? "password rejected" :
			orc == RAPI_SESSION_CONNECT_FAILED ? "port 990 is not accepting connections" : "I/O error");
		return;
	}

	pim_tz_t tz;
	bool have_tz = read_device_tz(rapi, &tz);
	if (!have_tz)
		sr_info("sync[%s]: the device time zone could not be read; PIM times are decoded without it", j->device);
	opt.tz = have_tz ? &tz : NULL;

	rapi_runner_t runner;
	memset(&runner, 0, sizeof(runner));
	runner.job = j;
	runner.rapi = rapi;
	snprintf(runner.local_ip, sizeof(runner.local_ip), "%s", session.local_ip);
	snprintf(runner.device_ip, sizeof(runner.device_ip), "%s", session.remote_ip);
	runner.gate = opt.write;
	if (g_hooks)
		opt.notify_idle_ms = g_hooks->notify_idle_ms;
	sync_engine_run(rapi_runner, &runner, &opt, rep);
	rapi_session_close(rapi);
}

static bool job_give_up(void *arg)
{
	return ((job_t *)arg)->cancel || g_stopping;
}

/* operation.cancel for a run: the engine stops at its next safe point, and
 * everything it had already stored stays stored. */
static void cancel_job(void *ctx, const char *operation_id)
{
	(void)ctx;
	pthread_mutex_lock(&g_lock);
	for (int i = 0; i < MAX_JOBS; i++)
		if (g_jobs[i].used && g_jobs[i].running && strcmp(g_jobs[i].operation_id, operation_id) == 0) {
			g_jobs[i].cancelled_by_client = true;
			g_jobs[i].cancel = 1;
		}
	pthread_mutex_unlock(&g_lock);
}

static void finish_operation(const char *id, const sync_engine_report_t *rep, bool by_client)
{
	if (!id[0])
		return;
	syncd_api_error_t err;
	memset(&err, 0, sizeof(err));
	operation_state_t state = OPERATION_SUCCEEDED;
	if (!rep || (strcmp(rep->result, "ok") != 0 && (by_client || strcmp(rep->result, "partial") != 0))) {
		state = by_client ? OPERATION_CANCELLED : OPERATION_FAILED;
		snprintf(err.name, sizeof(err.name), "%s", by_client ? "cancelled" : "sync_failed");
		snprintf(err.message, sizeof(err.message), "%.290s", rep && rep->error[0] ? rep->error : "the run did not complete");
	}
	sjson_out_t o;
	sjson_out_init(&o);
	if (rep)
		write_report(&o, rep);
	operations_finish(id, state, rep ? sjson_out_text(&o) : NULL, &err);
	sjson_out_free(&o);
}

static void *job_main(void *arg)
{
	job_t *j = arg;

	/* an automatic run waits a moment after "ready": the device is still settling */
	for (int waited = 0; waited < j->delay_seconds * 10 && !j->cancel && !g_stopping; waited++)
		usleep(100 * 1000);

	sync_engine_report_t *rep = calloc(1, sizeof(*rep));
	/* one operation per device at a time: wait for API operations started earlier */
	if (!rep || j->cancel || g_stopping || !operations_enter(j->operation_id, job_give_up, j)) {
		if (rep)
			fail_report(rep, "cancelled before it started%s", "");
	} else {
		sjson_out_t o;
		sjson_out_init(&o);
		sjson_object_begin(&o);
		sjson_kv_string(&o, "reason", j->reason);
		sjson_kv_bool(&o, "full", j->full);
		sjson_key(&o, "policy");
		write_policy(&o);
		sjson_object_end(&o);
		emit("sync.started", j->device, &o);
		sjson_out_free(&o);
		sr_info("sync[%s]: run started (%s%s)", j->device, j->reason, j->full ? ", full" : "");

		j->activation_note[0] = '\0';
		run_once(j, rep);
		if (j->activation_note[0] && strcmp(rep->result, "ok") != 0) {
			/* the transport-level reason is more useful than the generic one */
			snprintf(rep->error, sizeof(rep->error), "%s", j->activation_note);
		}
	}

	if (rep) {
		/* tell API clients which collections moved */
		syncd_api_t *api = syncd_api_runtime_api();
		size_t fetched = 0, pushed = 0, acked = 0;
		for (int i = 0; i < SYNC_STREAM_COUNT; i++) {
			const sync_engine_stream_report_t *s = &rep->streams[i];
			fetched += s->fetched;
			pushed += s->pushed_created + s->pushed_updated + s->pushed_deleted;
			acked += s->acked;
			if (api && s->collection && sync_engine_stream_changed_store(s))
				syncd_api_notify_store_changed(api, s->collection);
		}
		if (strcmp(rep->result, "ok") == 0)
			sr_info("sync[%s]: finished ok: %zu object(s) read, %zu acknowledged, %zu sent to the device", j->device,
				fetched, acked, pushed);
		else {
			sr_warning("sync[%s]: finished %s: %s", j->device, rep->result, rep->error);
			/* Operation results expire, so the reason has to be in the journal as well. */
			for (int i = 0; i < SYNC_STREAM_COUNT; i++) {
				const sync_engine_stream_report_t *s = &rep->streams[i];
				if (s->store_errors || s->device_errors || s->push_failed || s->note[0])
					sr_warning("sync[%s]: %s: store errors %zu, device errors %zu, not sent %zu: %s", j->device,
						sync_stream_name(s->stream), (size_t)s->store_errors, (size_t)s->device_errors,
						(size_t)s->push_failed, s->note[0] ? s->note : "no note");
			}
			if (rep->device_objections)
				sr_warning("sync[%s]: the device objected to %u message(s)", j->device, rep->device_objections);
		}
	}

	pthread_mutex_lock(&g_lock);
	if (rep) {
		j->report = *rep;
		j->have_report = true;
	}
	j->finished = time(NULL);
	j->running = false;
	j->phase[0] = '\0';
	j->phase_datastore[0] = '\0';
	sjson_out_t o;
	sjson_out_init(&o);
	if (rep) {
		sjson_object_begin(&o);
		sjson_kv_string(&o, "reason", j->reason);
		sjson_kv_int(&o, "seconds", (int64_t)(j->finished - j->started));
		sjson_key(&o, "report");
		write_report(&o, rep);
		sjson_object_end(&o);
	}
	finish_operation(j->operation_id, rep, j->cancelled_by_client);
	pthread_cond_broadcast(&g_done);
	pthread_mutex_unlock(&g_lock);
	if (rep)
		emit("sync.finished", j->device, &o);
	sjson_out_free(&o);
	free(rep);
	return NULL;
}

/* ---------------- requests ---------------- */

const char *sync_request_result_str(sync_request_result_t r)
{
	switch (r) {
	case SYNC_REQUEST_STARTED: return "started";
	case SYNC_REQUEST_ALREADY_RUNNING: return "already_running";
	case SYNC_REQUEST_NOT_CONNECTED: return "not_connected";
	case SYNC_REQUEST_AMBIGUOUS: return "ambiguous";
	case SYNC_REQUEST_DISABLED: return "disabled";
	case SYNC_REQUEST_UNAVAILABLE: return "unavailable";
	}
	return "?";
}

/* Call with g_lock held. Finds the device's slot or takes a free one. */
static job_t *slot_for(const char *device)
{
	job_t *free_slot = NULL, *oldest = NULL;
	for (int i = 0; i < MAX_JOBS; i++) {
		job_t *j = &g_jobs[i];
		if (j->used && strcasecmp(j->device, device) == 0)
			return j;
		if (!j->used && !free_slot)
			free_slot = j;
		if (j->used && !j->running && (!oldest || j->finished < oldest->finished))
			oldest = j;
	}
	job_t *j = free_slot ? free_slot : oldest;
	if (!j)
		return NULL;
	if (j->thread_valid) {
		pthread_t t = j->thread;
		j->thread_valid = false;
		pthread_mutex_unlock(&g_lock);
		pthread_join(t, NULL);
		pthread_mutex_lock(&g_lock);
	}
	memset(j, 0, sizeof(*j));
	j->used = true;
	snprintf(j->device, sizeof(j->device), "%s", device);
	return j;
}

static sync_request_result_t request(const char *device, bool full, const char *reason, int delay_seconds,
	char *resolved_name, size_t resolved_size)
{
	if (!g_running || g_stopping)
		return SYNC_REQUEST_UNAVAILABLE;
	session_entry_t session;
	int found = session_directory_find(device && *device ? device : NULL, SESSION_STATE_READY, &session);
	if (found < 0)
		return SYNC_REQUEST_AMBIGUOUS;
	if (found == 0 || !session.device_name[0])
		return SYNC_REQUEST_NOT_CONNECTED;
	if (resolved_name)
		snprintf(resolved_name, resolved_size, "%s", session.device_name);

	sync_global_config_t global;
	sync_device_prefs_t prefs;
	char err[256];
	sync_global_defaults(&global);
	if (sync_global_load_file(&global, g_config_path, err, sizeof(err)) < 0 ||
		!sync_device_prefs_load(g_profile_dir, session.device_name, &prefs))
		return SYNC_REQUEST_DISABLED;
	bool any = false;
	for (int i = 0; i < SYNC_STREAM_COUNT; i++)
		any |= sync_prefs_effective_stream(&global, &prefs, (sync_stream_t)i).enabled;
	if (!any)
		return SYNC_REQUEST_DISABLED;

	pthread_mutex_lock(&g_lock);
	job_t *j = slot_for(session.device_name);
	if (!j) {
		pthread_mutex_unlock(&g_lock);
		return SYNC_REQUEST_UNAVAILABLE;
	}
	if (j->running) {
		pthread_mutex_unlock(&g_lock);
		return SYNC_REQUEST_ALREADY_RUNNING;
	}
	if (j->thread_valid) { /* the previous run's thread has finished; reap it */
		pthread_t t = j->thread;
		j->thread_valid = false;
		pthread_mutex_unlock(&g_lock);
		pthread_join(t, NULL);
		pthread_mutex_lock(&g_lock);
		if (j->running) { /* someone else started one meanwhile */
			pthread_mutex_unlock(&g_lock);
			return SYNC_REQUEST_ALREADY_RUNNING;
		}
	}
	snprintf(j->session_id, sizeof(j->session_id), "%s", session.id);
	j->cancel = 0;
	j->cancelled_by_client = false;
	j->full = full;
	j->delay_seconds = delay_seconds;
	snprintf(j->reason, sizeof(j->reason), "%s", reason ? reason : "api");
	snprintf(j->phase, sizeof(j->phase), "starting");
	j->started = time(NULL);
	j->finished = 0;
	j->runs++;
	j->running = true;
	operations_begin_external("sync.run", j->device, j->session_id, cancel_job, NULL, j->operation_id);
	if (pthread_create(&j->thread, NULL, job_main, j) != 0) {
		j->running = false;
		finish_operation(j->operation_id, NULL, false);
		pthread_mutex_unlock(&g_lock);
		return SYNC_REQUEST_UNAVAILABLE;
	}
	j->thread_valid = true;
	pthread_mutex_unlock(&g_lock);
	return SYNC_REQUEST_STARTED;
}

sync_request_result_t sync_service_request(const char *device, bool full, const char *reason, char *resolved_name,
	size_t resolved_size)
{
	return request(device, full, reason, 0, resolved_name, resolved_size);
}

void sync_service_device_state(const char *session_id, const char *state, const char *device_name)
{
	if (!g_running || !state || !session_id)
		return;
	if (strcmp(state, "ready") == 0 && device_name && *device_name) {
		sync_global_config_t global;
		sync_device_prefs_t prefs;
		char err[256];
		sync_global_defaults(&global);
		if (sync_global_load_file(&global, g_config_path, err, sizeof(err)) < 0) {
			sr_warning("sync: %s; automatic sync skipped", err);
			return;
		}
		if (!sync_device_prefs_load(g_profile_dir, device_name, &prefs))
			return;
		if (!sync_prefs_effective_automatic(&global, &prefs).enabled)
			return;
		sync_request_result_t r = request(device_name, false, "automatic", g_cfg.settle_seconds, NULL, 0);
		if (r != SYNC_REQUEST_STARTED && r != SYNC_REQUEST_ALREADY_RUNNING)
			sr_info("sync[%s]: automatic sync not started: %s", device_name, sync_request_result_str(r));
	} else if (strcmp(state, "closing") == 0 || strcmp(state, "closed") == 0) {
		pthread_mutex_lock(&g_lock);
		for (int i = 0; i < MAX_JOBS; i++)
			if (g_jobs[i].used && g_jobs[i].running && strcmp(g_jobs[i].session_id, session_id) == 0)
				g_jobs[i].cancel = 1;
		pthread_mutex_unlock(&g_lock);
	}
}

/* ---------------- API methods ---------------- */

static bool api_fail(syncd_api_error_t *err, int code, const char *name, const char *fmt, const char *a)
{
	err->code = code;
	snprintf(err->name, sizeof(err->name), "%s", name);
	snprintf(err->message, sizeof(err->message), fmt, a ? a : "");
	return false;
}

static bool m_sync_run(void *ctx, const sjson_value_t *params, api_role_t role, sjson_out_t *out,
	syncd_api_error_t *err)
{
	(void)ctx;
	(void)role;
	const char *device = sjson_get_string(params, "device", NULL);
	bool full = sjson_get_bool(params, "full", false);
	bool wait = sjson_get_bool(params, "wait", false);
	int64_t timeout = 600;
	sjson_get_int(params, "timeout_seconds", &timeout);
	if (timeout < 1 || timeout > 3600)
		return api_fail(err, -32602, "invalid_params", "'timeout_seconds' must be between 1 and 3600%s", NULL);

	char name[128] = "";
	sync_request_result_t r = sync_service_request(device, full, "api", name, sizeof(name));
	switch (r) {
	case SYNC_REQUEST_NOT_CONNECTED:
		return api_fail(err, 0, "not_connected", device && *device ? "device '%s' is not connected" :
			"no device is connected%s", device && *device ? device : NULL);
	case SYNC_REQUEST_AMBIGUOUS:
		return api_fail(err, -32602, "invalid_params", "several devices are connected; name one in 'device'%s", NULL);
	case SYNC_REQUEST_DISABLED:
		return api_fail(err, 0, "disabled", "replication is switched off for '%s' (see sync.prefs.get)", name);
	case SYNC_REQUEST_UNAVAILABLE:
		return api_fail(err, 0, "unavailable", "the sync service is not running%s", NULL);
	default:
		break;
	}

	pthread_mutex_lock(&g_lock);
	job_t *j = NULL;
	for (int i = 0; i < MAX_JOBS; i++)
		if (g_jobs[i].used && strcasecmp(g_jobs[i].device, name) == 0)
			j = &g_jobs[i];
	bool timed_out = false;
	if (wait && j) {
		struct timespec until;
		clock_gettime(CLOCK_REALTIME, &until);
		until.tv_sec += (time_t)timeout;
		while (j->running && !g_stopping)
			if (pthread_cond_timedwait(&g_done, &g_lock, &until) == ETIMEDOUT) {
				timed_out = j->running;
				break;
			}
	}
	sjson_object_begin(out);
	sjson_kv_string(out, "device", name);
	sjson_kv_bool(out, "started", r == SYNC_REQUEST_STARTED);
	sjson_kv_bool(out, "already_running", r == SYNC_REQUEST_ALREADY_RUNNING);
	if (wait)
		sjson_kv_bool(out, "timed_out", timed_out);
	if (j) {
		sjson_key(out, "status");
		write_job(out, j);
		if (j->operation_id[0]) {
			sjson_key(out, "operation");
			if (!operations_write(out, j->operation_id, false))
				sjson_null(out);
		}
	}
	sjson_object_end(out);
	pthread_mutex_unlock(&g_lock);
	return true;
}

static bool m_sync_status(void *ctx, const sjson_value_t *params, api_role_t role, sjson_out_t *out,
	syncd_api_error_t *err)
{
	(void)ctx;
	(void)role;
	(void)err;
	const char *device = sjson_get_string(params, "device", NULL);
	sjson_object_begin(out);
	sjson_key(out, "policy");
	write_policy(out);
	sjson_key(out, "devices");
	sjson_array_begin(out);
	pthread_mutex_lock(&g_lock);
	for (int i = 0; i < MAX_JOBS; i++)
		if (g_jobs[i].used && (!device || !*device || strcasecmp(g_jobs[i].device, device) == 0))
			write_job(out, &g_jobs[i]);
	pthread_mutex_unlock(&g_lock);
	sjson_array_end(out);
	sjson_object_end(out);
	return true;
}

/* ---------------- lifecycle ---------------- */

void sync_service_set_test_hooks(const struct sync_service_test_hooks *hooks)
{
	g_hooks = hooks;
}

bool sync_service_start(const char *profile_dir, const char *config_path)
{
	if (g_running)
		return true;
	syncd_api_t *api = syncd_api_runtime_api();
	if (!api || !syncd_api_runtime_store()) {
		sr_info("sync: no canonical store (the public API is not running); synchronization is unavailable");
		return false;
	}
	snprintf(g_profile_dir, sizeof(g_profile_dir), "%s", profile_dir ? profile_dir : "");
	snprintf(g_config_path, sizeof(g_config_path), "%s", config_path ? config_path : SYNC_PREFS_DEFAULT_CONFIG_PATH);
	sync_service_config_defaults(&g_cfg);
	char err[256] = "";
	if (sync_service_config_load_file(&g_cfg, g_config_path, err, sizeof(err)) < 0) {
		sr_error("sync: %s; synchronization is not started", err);
		return false;
	}
	g_stopping = 0;
	memset(g_jobs, 0, sizeof(g_jobs));
	g_running = true;
	syncd_api_register_method(api, "sync.run", API_ROLE_USER,
		"Start a synchronization of a connected device (optionally wait for it)", m_sync_run, NULL);
	syncd_api_register_method(api, "sync.status", API_ROLE_READER,
		"Running and last synchronization per device, and the write policy", m_sync_status, NULL);
	syncd_api_add_capability(api, "sync.run");
	sr_info("sync: engine ready (acknowledge=%s push=%s push_deletes=%s push_pim=%s conflict=%s)", g_cfg.acknowledge ? "on" : "off",
		g_cfg.push ? "on" : "off", g_cfg.push_deletes ? "on" : "off", g_cfg.push_pim ? "on" : "off",
		store_conflict_policy_str(syncd_api_runtime_conflict_policy()));
	return true;
}

void sync_service_stop(void)
{
	if (!g_running)
		return;
	g_stopping = 1;
	pthread_mutex_lock(&g_lock);
	for (int i = 0; i < MAX_JOBS; i++)
		g_jobs[i].cancel = 1;
	pthread_cond_broadcast(&g_done);
	pthread_mutex_unlock(&g_lock);
	for (int i = 0; i < MAX_JOBS; i++) {
		pthread_mutex_lock(&g_lock);
		bool join = g_jobs[i].used && g_jobs[i].thread_valid;
		pthread_t t = g_jobs[i].thread;
		g_jobs[i].thread_valid = false;
		pthread_mutex_unlock(&g_lock);
		if (join)
			pthread_join(t, NULL);
	}
	g_running = false;
}
