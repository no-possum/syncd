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
#include "../sync/file_mirror.h"
#include "../sync/rra_push.h"
#include "../sync/sync_engine.h"
#include "../sync/sync_prefs.h"
#include "sync_service_test.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <pwd.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

#define MAX_JOBS SESSION_DIRECTORY_MAX
#define RAPI_OPEN_WAIT_SECONDS 30
#define LIVE_RETRIES 3
#define LIVE_STABLE_SECONDS 60 /* a session held this long resets the retry count */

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
	/* live mode */
	bool in_live;         /* the catch-up is done and the session is held */
	bool watching;        /* ... and no batch is running */
	bool batch_open;      /* a batch holds an operation that is not finished yet */
	bool restart_full;    /* the next catch-up reads everything */
	bool streams[SYNC_STREAM_COUNT]; /* what the held session subscribed to */
	unsigned wake_bits;   /* SYNC_LIVE_*, for the engine */
	unsigned catchups, batches;      /* what a waiting sync.run counts */
	time_t caught_up, last_batch;
	char next_session[128];          /* the device came back while the old run was still ending */
} job_t;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_done = PTHREAD_COND_INITIALIZER;
static bool g_running;
static volatile sig_atomic_t g_stopping;
static char g_profile_dir[512];
static char g_config_path[512];
static sync_service_config_t g_cfg;
static job_t g_jobs[MAX_JOBS];
static int g_wake[MAX_JOBS][2]; /* one pipe per slot; outlives the memset that recycles a slot */
static const struct sync_service_test_hooks *g_hooks;

/* ---------------- configuration ---------------- */

void sync_service_config_defaults(sync_service_config_t *cfg)
{
	cfg->acknowledge = true;
	cfg->push = false;
	cfg->push_deletes = false;
	cfg->push_pim = false;
	cfg->live = false;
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
		else if (!strcmp(key, "live"))
			ok = parse_bool(value, &work.live);
		else if (!strcmp(key, "settle_seconds")) {
			char *end = NULL;
			long n = strtol(value, &end, 10);
			ok = *value && end && !*end && n >= 0 && n <= 600;
			if (ok)
				work.settle_seconds = (int)n;
		} else {
			snprintf(err, err_size, "%s:%d: unknown key '%s' in [sync] (known: acknowledge, push, push_deletes, push_pim, "
				"live, settle_seconds)", path, lineno, key);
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
	bool busy = j->running && !(j->in_live && j->watching);
	sjson_kv_bool(o, "running", busy);
	sjson_kv_string(o, "live", !j->running || !j->in_live ? "off" : j->watching ? "watching" : "applying");
	if (j->last_batch)
		kv_time(o, "last_batch", j->last_batch);
	if (busy) {
		sjson_kv_string(o, "phase", j->phase[0] ? j->phase : "starting");
		if (j->phase_datastore[0])
			sjson_kv_string(o, "datastore", j->phase_datastore);
	}
	sjson_kv_string(o, "reason", j->reason);
	if (j->operation_id[0])
		sjson_kv_string(o, "operation_id", j->operation_id);
	sjson_kv_bool(o, "full", j->full);
	kv_time(o, "started", j->started);
	kv_time(o, "finished", busy ? 0 : j->finished);
	sjson_kv_uint(o, "runs", j->runs);
	if (j->have_report && !busy) {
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
	sjson_kv_bool(o, "live", g_cfg.live);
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

/* ---------------- live mode ---------------- */

static bool job_give_up(void *arg);
static void finish_operation(const char *id, const sync_engine_report_t *rep, bool by_client);
static void cancel_job(void *ctx, const char *operation_id);
static void publish(job_t *j, const sync_engine_report_t *rep, const char *reason, int64_t seconds);
static void emit_started(job_t *j, const char *reason, bool full);

/* Call with g_lock held. Makes the job's engine look at its flags. */
static void job_wake(job_t *j, unsigned bits)
{
	j->wake_bits |= bits;
	uint8_t one = 1;
	if (write(g_wake[j - g_jobs][1], &one, 1) < 0) {
		/* a full pipe is already readable */
	}
}

/* Call with g_lock held. */
static void job_cancel(job_t *j)
{
	j->cancel = 1;
	job_wake(j, 0);
}

static unsigned live_take_bits(void *ctx)
{
	job_t *j = ctx;
	uint8_t junk[64];
	pthread_mutex_lock(&g_lock);
	while (read(g_wake[j - g_jobs][0], junk, sizeof(junk)) > 0)
		;
	unsigned bits = j->wake_bits;
	j->wake_bits = 0;
	pthread_mutex_unlock(&g_lock);
	return bits;
}

static void live_caught_up(void *ctx, const sync_engine_report_t *rep)
{
	job_t *j = ctx;
	pthread_mutex_lock(&g_lock);
	j->report = *rep;
	j->have_report = true;
	j->finished = j->caught_up = time(NULL);
	j->in_live = j->watching = true;
	j->phase[0] = j->phase_datastore[0] = '\0';
	j->catchups++;
	finish_operation(j->operation_id, rep, j->cancelled_by_client);
	int64_t seconds = (int64_t)(j->finished - j->started);
	pthread_cond_broadcast(&g_done);
	pthread_mutex_unlock(&g_lock);
	publish(j, rep, j->reason, seconds);
	sr_info("sync[%s]: watching for changes", j->device);
}

/* The streams the preferences switch on now. */
static bool wanted_streams(const char *device, bool out[SYNC_STREAM_COUNT])
{
	sync_global_config_t global;
	sync_device_prefs_t prefs;
	char err[256];
	sync_global_defaults(&global);
	if (sync_global_load_file(&global, g_config_path, err, sizeof(err)) < 0 ||
		!sync_device_prefs_load(g_profile_dir, device, &prefs))
		return false;
	for (int i = 0; i < SYNC_STREAM_COUNT; i++)
		out[i] = sync_prefs_effective_stream(&global, &prefs, (sync_stream_t)i).enabled;
	return true;
}

static bool live_batch_begin(void *ctx)
{
	job_t *j = ctx;
	bool now[SYNC_STREAM_COUNT];
	bool have = wanted_streams(j->device, now);
	pthread_mutex_lock(&g_lock);
	if (have && memcmp(now, j->streams, sizeof(now)) != 0) {
		job_wake(j, SYNC_LIVE_RESTART); /* the subscription is fixed when the session starts */
		pthread_mutex_unlock(&g_lock);
		return false;
	}
	j->started = time(NULL);
	operations_begin_external("sync.run", j->device, j->session_id, cancel_job, NULL, j->operation_id);
	pthread_mutex_unlock(&g_lock);
	if (!operations_enter(j->operation_id, job_give_up, j)) {
		finish_operation(j->operation_id, NULL, true);
		return false;
	}
	pthread_mutex_lock(&g_lock);
	j->watching = false;
	j->batch_open = true;
	j->runs++;
	snprintf(j->phase, sizeof(j->phase), "live");
	pthread_mutex_unlock(&g_lock);
	emit_started(j, "live", false);
	return true;
}

static void live_batch_end(void *ctx, const sync_engine_report_t *rep)
{
	job_t *j = ctx;
	pthread_mutex_lock(&g_lock);
	int64_t seconds = 0;
	if (j->batch_open) {
		finish_operation(j->operation_id, rep, j->cancelled_by_client);
		j->finished = j->last_batch = time(NULL);
		seconds = (int64_t)(j->finished - j->started);
		if (rep) {
			j->report = *rep;
			j->have_report = true;
		}
	}
	j->batch_open = false;
	j->watching = true;
	j->phase[0] = j->phase_datastore[0] = '\0';
	j->batches++;
	pthread_cond_broadcast(&g_done);
	pthread_mutex_unlock(&g_lock);
	if (rep)
		publish(j, rep, "live", seconds);
}

static void live_log_line(void *ctx, const char *message)
{
	sr_info("sync[%s]: %s", ((job_t *)ctx)->device, message);
}

/* A store change made by someone else (CalDAV, CardDAV, the API). */
static void on_store_changed(void *ctx, const char *device_key)
{
	(void)ctx;
	if (!g_cfg.push && !g_cfg.push_deletes)
		return;
	pthread_mutex_lock(&g_lock);
	for (int i = 0; i < MAX_JOBS; i++) {
		job_t *j = &g_jobs[i];
		if (j->used && j->running && strcasecmp(j->device, device_key) == 0 &&
			!pthread_equal(pthread_self(), j->thread))
			job_wake(j, SYNC_LIVE_HOST);
	}
	pthread_mutex_unlock(&g_lock);
}

/* ---------------- the host folder ---------------- */

typedef struct {
	job_t *job;
	file_mirror_config_t cfg;
	char folder[700], user[64], state[700];
	uint64_t seen;     /* signature at the last poll */
	char said[1024];   /* problems already in the journal */
	char first[200];   /* the first of them, for the run's report */
} folder_run_t;

/* Fills `f` from the configuration and the partnership record. false = no folder. */
static bool folder_setup(folder_run_t *f, job_t *j, const sync_global_config_t *global,
	const sync_device_prefs_t *prefs, uint32_t partner_id)
{
	const sync_partner_record_t *r = partner_id ? sync_device_prefs_find_partner(prefs, partner_id) : NULL;
	const char *override = r ? r->files_dir : "";
	if (!global->files_dir[0] && !override[0])
		return false;
	const char *user = global->files_user[0] ? global->files_user : r ? r->user : "";
	if (!user[0]) {
		sr_warning("sync[%s]: files folder is off: no Linux user is recorded for this partnership. Run "
			"`sudo syncd partnership create` again, or set files_user in [services.sync]", j->device);
		return false;
	}
	struct passwd pw, *found = NULL;
	char buf[4096], why[200];
	if (getpwnam_r(user, &pw, buf, sizeof(buf), &found) != 0 || !found) {
		sr_warning("sync[%s]: files folder is off: there is no user '%s'", j->device, user);
		return false;
	}
	if (!file_mirror_resolve(global->files_dir, override, j->device, pw.pw_dir, f->folder, sizeof(f->folder), why,
			sizeof(why))) {
		if (why[0])
			sr_warning("sync[%s]: files folder is off: %s", j->device, why);
		return false;
	}
	f->job = j;
	snprintf(f->user, sizeof(f->user), "%s", user);
	device_registry_sidecar_path(g_profile_dir, j->device, ".mirror", f->state, sizeof(f->state));
	f->cfg = (file_mirror_config_t){ .store = syncd_api_runtime_store(), .device_key = j->device,
		.device_name = j->device, .folder = f->folder, .uid = pw.pw_uid, .gid = pw.pw_gid, .user = f->user,
		.state_path = f->state, .conflict = syncd_api_runtime_conflict_policy() };
	return true;
}

static void folder_say(folder_run_t *f, const file_mirror_report_t *m, const char *step)
{
	if (m->host_new || m->host_changed || m->host_deleted || m->written || m->removed)
		sr_info("sync[%s]: files folder %s (%s): from folder %zu new, %zu changed, %zu deleted; to folder %zu "
			"written, %zu removed", f->job->device, f->folder, step, m->host_new, m->host_changed, m->host_deleted,
			m->written, m->removed);
	if (m->problems[0] && strcmp(m->problems, f->said) != 0) {
		char copy[sizeof(m->problems)], *save = NULL;
		snprintf(copy, sizeof(copy), "%s", m->problems);
		for (char *line = strtok_r(copy, "\n", &save); line; line = strtok_r(NULL, "\n", &save))
			sr_warning("sync[%s]: files folder: %s", f->job->device, line);
	}
	snprintf(f->said, sizeof(f->said), "%s", m->problems);
	snprintf(f->first, sizeof(f->first), "%.*s", (int)strcspn(m->problems, "\n"), m->problems);
}

static bool folder_import(void *ctx)
{
	folder_run_t *f = ctx;
	f->seen = file_mirror_signature(&f->cfg); /* before reading: a later change is seen again */
	file_mirror_report_t m;
	file_mirror_import(&f->cfg, &m);
	folder_say(f, &m, "read");
	bool changed = m.host_new || m.host_changed || m.host_deleted;
	if (changed && syncd_api_runtime_api())
		syncd_api_notify_store_changed(syncd_api_runtime_api(), m.collection);
	return changed;
}

static void folder_export(void *ctx, sync_engine_report_t *rep)
{
	folder_run_t *f = ctx;
	bool quiet_since_import = file_mirror_signature(&f->cfg) == f->seen;
	file_mirror_report_t m;
	file_mirror_export(&f->cfg, &m);
	folder_say(f, &m, "written");
	if (quiet_since_import) /* our own writes are not news; anyone else's still are */
		f->seen = file_mirror_signature(&f->cfg);
	sync_engine_stream_report_t *s = rep ? &rep->streams[SYNC_STREAM_FILES] : NULL;
	if (s && !s->note[0] && f->first[0])
		snprintf(s->note, sizeof(s->note), "files folder: %.180s", f->first);
}

static bool folder_changed(void *ctx)
{
	folder_run_t *f = ctx;
	uint64_t now = file_mirror_signature(&f->cfg);
	if (now == f->seen)
		return false;
	f->seen = now;
	return true;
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

	sync_live_hooks_t live = { .wake_fd = g_wake[j - g_jobs][0], .take = live_take_bits,
		.caught_up = live_caught_up, .batch_begin = live_batch_begin, .batch_end = live_batch_end,
		.log = live_log_line, .ctx = j, .quiet_ms = g_hooks ? g_hooks->live_quiet_ms : 0,
		.max_wait_ms = g_hooks ? g_hooks->live_max_wait_ms : 0,
		.host_quiet_ms = g_hooks ? g_hooks->live_host_quiet_ms : 0 };
	if (g_cfg.live) {
		opt.live = &live;
		pthread_mutex_lock(&g_lock);
		memcpy(j->streams, opt.stream, sizeof(j->streams));
		pthread_mutex_unlock(&g_lock);
	}

	folder_run_t folder;
	memset(&folder, 0, sizeof(folder));
	sync_folder_hooks_t folder_hooks = { .ctx = &folder, .import = folder_import, .export = folder_export,
		.changed = folder_changed };
	if (opt.stream[SYNC_STREAM_FILES] && folder_setup(&folder, j, &global, &prefs, session.current_partner_id))
		opt.folder = &folder_hooks;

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
			job_cancel(&g_jobs[i]);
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

static void emit_started(job_t *j, const char *reason, bool full)
{
	sjson_out_t o;
	sjson_out_init(&o);
	sjson_object_begin(&o);
	sjson_kv_string(&o, "reason", reason);
	sjson_kv_bool(&o, "full", full);
	sjson_key(&o, "policy");
	write_policy(&o);
	sjson_object_end(&o);
	emit("sync.started", j->device, &o);
	sjson_out_free(&o);
}

static void append(char *out, size_t size, const char *fmt, ...)
{
	size_t used = strlen(out);
	if (used + 1 >= size)
		return;
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(out + used, size - used, fmt, ap);
	va_end(ap);
}

/* "calendar from device: 1 new; tasks to device: 1 deleted" for one live batch. */
static void describe_batch(const sync_engine_report_t *rep, char *out, size_t size)
{
	out[0] = '\0';
	for (int i = 0; i < SYNC_STREAM_COUNT; i++) {
		const sync_engine_stream_report_t *s = &rep->streams[i];
		const struct {
			size_t n;
			bool to_device;
			const char *what;
		} parts[] = {
			{ s->created, false, "new" }, { s->updated, false, "changed" }, { s->removed, false, "deleted" },
			{ s->relinked, false, "relinked" }, { s->unchanged, false, "unchanged" },
			{ s->pushed_created, true, "new" }, { s->pushed_updated, true, "changed" },
			{ s->pushed_deleted, true, "deleted" },
			{ s->push_off + s->push_no_encoder + s->push_held + s->push_failed, true, "not sent" },
		};
		int direction = -1;
		for (size_t k = 0; k < sizeof(parts) / sizeof(parts[0]); k++) {
			if (!parts[k].n)
				continue;
			if (direction != (int)parts[k].to_device) {
				direction = parts[k].to_device;
				append(out, size, "%s%s %s device: ", out[0] ? "; " : "", sync_stream_name(s->stream),
					direction ? "to" : "from");
			} else {
				append(out, size, ", ");
			}
			append(out, size, "%zu %s", parts[k].n, parts[k].what);
		}
		if (s->conflicts)
			append(out, size, "%s%s: %zu conflict(s)", out[0] ? "; " : "", sync_stream_name(s->stream), s->conflicts);
	}
	if (!out[0])
		snprintf(out, size, "nothing to change");
}

/* Tells API clients and the journal what a run or batch did. Call without g_lock. */
static void publish(job_t *j, const sync_engine_report_t *rep, const char *reason, int64_t seconds)
{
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
	if (strcmp(reason, "live") == 0 && rep->live_latency_ms) {
		/* a batch: say what moved, which way, and how long it took */
		char what[400];
		describe_batch(rep, what, sizeof(what));
		sr_info("sync[%s]: live finished %s in %d.%d s: %s", j->device, rep->result, rep->live_latency_ms / 1000,
			rep->live_latency_ms % 1000 / 100, what);
	}
	if (strcmp(rep->result, "ok") == 0 && strcmp(reason, "live") == 0 && rep->live_latency_ms) {
		/* already said */
	} else if (strcmp(rep->result, "ok") == 0)
		sr_info("sync[%s]: %s finished ok: %zu object(s) read, %zu acknowledged, %zu sent to the device", j->device,
			reason, fetched, acked, pushed);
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
	sjson_out_t o;
	sjson_out_init(&o);
	sjson_object_begin(&o);
	sjson_kv_string(&o, "reason", reason);
	sjson_kv_int(&o, "seconds", seconds);
	sjson_key(&o, "report");
	write_report(&o, rep);
	sjson_object_end(&o);
	emit("sync.finished", j->device, &o);
	sjson_out_free(&o);
}

/* false = the run was told to stop while it waited */
static bool job_pause(job_t *j, int ms)
{
	for (int waited = 0; waited < ms && !j->cancel && !g_stopping; waited += 20)
		usleep(20 * 1000);
	return !j->cancel && !g_stopping;
}

/* One catch-up, and with live mode the whole time the session is then held. */
static void one_pass(job_t *j, sync_engine_report_t *rep)
{
	/* one operation per device at a time: wait for API operations started earlier */
	if (j->cancel || g_stopping || !operations_enter(j->operation_id, job_give_up, j)) {
		fail_report(rep, "cancelled before it started%s", "");
		return;
	}
	emit_started(j, j->reason, j->full);
	sr_info("sync[%s]: run started (%s%s)", j->device, j->reason, j->full ? ", full" : "");
	j->activation_note[0] = '\0';
	run_once(j, rep);
	if (j->activation_note[0] && strcmp(rep->result, "ok") != 0 && rep->live_end == SYNC_LIVE_NOT_STARTED) {
		/* the transport-level reason is more useful than the generic one */
		snprintf(rep->error, sizeof(rep->error), "%s", j->activation_note);
	}
}

static void *job_main(void *arg)
{
	job_t *j = arg;
	int retries = 0;

	/* an automatic run waits a moment after "ready": the device is still settling */
	job_pause(j, j->delay_seconds * 1000);

	sync_engine_report_t *rep = calloc(1, sizeof(*rep));
	for (;;) {
		if (rep) {
			memset(rep, 0, sizeof(*rep));
			one_pass(j, rep);
		}
		bool held = rep && rep->live_end != SYNC_LIVE_NOT_STARTED;
		char reason[sizeof(j->reason)];
		snprintf(reason, sizeof(reason), "%s", j->reason);
		int64_t seconds = (int64_t)(time(NULL) - j->started);
		if (held) {
			if (rep->live_end == SYNC_LIVE_ERROR)
				sr_warning("sync[%s]: live sync gave up the session: %s", j->device, rep->live_error);
			else
				sr_info("sync[%s]: stopped watching (%s)", j->device, sync_live_end_str(rep->live_end));
		}

		pthread_mutex_lock(&g_lock);
		if (rep && !held) {
			j->report = *rep;
			j->have_report = true;
			j->finished = time(NULL);
			finish_operation(j->operation_id, rep, j->cancelled_by_client);
		}
		if (held && time(NULL) - j->caught_up >= LIVE_STABLE_SECONDS)
			retries = 0;
		j->in_live = j->watching = false;

		bool again = false;
		int delay_ms = 0;
		if (rep && !g_stopping && j->next_session[0]) { /* redocked meanwhile */
			snprintf(j->session_id, sizeof(j->session_id), "%s", j->next_session);
			j->next_session[0] = '\0';
			j->cancel = 0;
			j->cancelled_by_client = false;
			j->full = false;
			snprintf(j->reason, sizeof(j->reason), "automatic");
			delay_ms = g_cfg.settle_seconds * 1000;
			retries = 0;
			again = true;
		} else if (rep && !g_stopping && !j->cancel) {
			session_entry_t session;
			bool failed = rep->live_end == SYNC_LIVE_LINK || rep->live_end == SYNC_LIVE_ERROR ||
				(!held && retries > 0 && strcmp(rep->result, "failed") == 0);
			if (rep->live_end == SYNC_LIVE_RESTARTED) {
				j->full = j->restart_full;
				j->restart_full = false;
				snprintf(j->reason, sizeof(j->reason), j->full ? "api" : "live");
				again = true;
			} else if (failed && retries < LIVE_RETRIES &&
				session_directory_find(j->device, SESSION_STATE_READY, &session) == 1 &&
				strcmp(session.id, j->session_id) == 0) {
				delay_ms = (g_hooks && g_hooks->live_retry_ms ? g_hooks->live_retry_ms : 2000) << retries;
				retries++;
				j->full = false;
				snprintf(j->reason, sizeof(j->reason), "retry");
				again = true;
			}
		}
		if (!again) {
			j->running = false;
			j->phase[0] = j->phase_datastore[0] = '\0';
			pthread_cond_broadcast(&g_done);
			pthread_mutex_unlock(&g_lock);
			if (rep && !held) /* after the state it reports can be queried */
				publish(j, rep, reason, seconds);
			break;
		}
		pthread_mutex_unlock(&g_lock);
		if (rep && !held)
			publish(j, rep, reason, seconds);
		job_pause(j, delay_ms);
		pthread_mutex_lock(&g_lock);
		if (j->next_session[0]) { /* redocked during the pause */
			snprintf(j->session_id, sizeof(j->session_id), "%s", j->next_session);
			j->next_session[0] = '\0';
			j->cancel = 0;
			snprintf(j->reason, sizeof(j->reason), "automatic");
			retries = 0;
		} else if (j->cancel || g_stopping) { /* undocked during the pause: a normal ending, no report */
			j->running = false;
			j->phase[0] = '\0';
			pthread_cond_broadcast(&g_done);
			pthread_mutex_unlock(&g_lock);
			break;
		}
		j->wake_bits = 0;
		j->started = time(NULL);
		j->runs++;
		snprintf(j->phase, sizeof(j->phase), "starting");
		operations_begin_external("sync.run", j->device, j->session_id, cancel_job, NULL, j->operation_id);
		pthread_mutex_unlock(&g_lock);
	}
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

/* What a waiting sync.run watches: it is done once this passes `mark`. */
static unsigned passes(const job_t *j, bool full)
{
	return full ? j->catchups : j->catchups + j->batches;
}

static sync_request_result_t request(const char *device, bool full, const char *reason, int delay_seconds,
	char *resolved_name, size_t resolved_size, unsigned *mark)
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
	if (mark)
		*mark = passes(j, full);
	if (j->running) {
		sync_request_result_t r = SYNC_REQUEST_ALREADY_RUNNING;
		if (g_cfg.live && (j->cancel || strcmp(j->session_id, session.id) != 0)) {
			snprintf(j->next_session, sizeof(j->next_session), "%s", session.id);
			job_cancel(j);
			r = SYNC_REQUEST_STARTED;
		} else if (j->in_live) {
			bool streams[SYNC_STREAM_COUNT];
			for (int i = 0; i < SYNC_STREAM_COUNT; i++)
				streams[i] = sync_prefs_effective_stream(&global, &prefs, (sync_stream_t)i).enabled;
			if (full || memcmp(streams, j->streams, sizeof(streams)) != 0) {
				j->restart_full = full;
				job_wake(j, SYNC_LIVE_RESTART);
			} else {
				job_wake(j, SYNC_LIVE_NOW);
			}
			r = SYNC_REQUEST_STARTED;
		}
		pthread_mutex_unlock(&g_lock);
		return r;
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
	j->next_session[0] = '\0';
	j->restart_full = false;
	j->wake_bits = 0;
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
	return request(device, full, reason, 0, resolved_name, resolved_size, NULL);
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
		sync_request_result_t r = request(device_name, false, "automatic", g_cfg.settle_seconds, NULL, 0, NULL);
		if (r != SYNC_REQUEST_STARTED && r != SYNC_REQUEST_ALREADY_RUNNING)
			sr_info("sync[%s]: automatic sync not started: %s", device_name, sync_request_result_str(r));
	} else if (strcmp(state, "closing") == 0 || strcmp(state, "closed") == 0) {
		pthread_mutex_lock(&g_lock);
		for (int i = 0; i < MAX_JOBS; i++)
			if (g_jobs[i].used && g_jobs[i].running) {
				if (strcmp(g_jobs[i].next_session, session_id) == 0)
					g_jobs[i].next_session[0] = '\0';
				if (strcmp(g_jobs[i].session_id, session_id) == 0)
					job_cancel(&g_jobs[i]);
			}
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
	unsigned mark = 0;
	sync_request_result_t r = request(device, full, "api", 0, name, sizeof(name), &mark);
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
		while (j->running && passes(j, full) <= mark && !g_stopping)
			if (pthread_cond_timedwait(&g_done, &g_lock, &until) == ETIMEDOUT) {
				timed_out = j->running && passes(j, full) <= mark;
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
	for (int i = 0; i < MAX_JOBS; i++) {
		if (pipe(g_wake[i]) != 0) {
			sr_error("sync: cannot create a pipe (%s); synchronization is not started", strerror(errno));
			while (i-- > 0) {
				close(g_wake[i][0]);
				close(g_wake[i][1]);
			}
			return false;
		}
		for (int k = 0; k < 2; k++) {
			fcntl(g_wake[i][k], F_SETFL, O_NONBLOCK);
			fcntl(g_wake[i][k], F_SETFD, FD_CLOEXEC);
		}
	}
	g_running = true;
	if (g_cfg.live)
		syncd_api_set_store_observer(api, on_store_changed, NULL);
	syncd_api_register_method(api, "sync.run", API_ROLE_USER,
		"Start a synchronization of a connected device (optionally wait for it)", m_sync_run, NULL);
	syncd_api_register_method(api, "sync.status", API_ROLE_READER,
		"Running and last synchronization per device, and the write policy", m_sync_status, NULL);
	syncd_api_add_capability(api, "sync.run");
	sr_info("sync: engine ready (acknowledge=%s push=%s push_deletes=%s push_pim=%s live=%s conflict=%s)", g_cfg.acknowledge ? "on" : "off",
		g_cfg.push ? "on" : "off", g_cfg.push_deletes ? "on" : "off", g_cfg.push_pim ? "on" : "off",
		g_cfg.live ? "on" : "off", store_conflict_policy_str(syncd_api_runtime_conflict_policy()));
	return true;
}

void sync_service_stop(void)
{
	if (!g_running)
		return;
	g_stopping = 1;
	syncd_api_set_store_observer(syncd_api_runtime_api(), NULL, NULL);
	pthread_mutex_lock(&g_lock);
	for (int i = 0; i < MAX_JOBS; i++)
		job_cancel(&g_jobs[i]);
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
	for (int i = 0; i < MAX_JOBS; i++) {
		close(g_wake[i][0]);
		close(g_wake[i][1]);
	}
	g_running = false;
}
