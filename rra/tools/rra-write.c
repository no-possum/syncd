/* SPDX-License-Identifier: MIT */
/*
 * rra-write — the device-MUTATING RRA operations, each behind an explicit
 * switch (RRA write milestone; see docs/design/RRA_WRITE_DESIGN.md and
 * docs/hardware-tests/RRA_WRITE_HARDWARE_CHECKLIST.md). Nothing is sent to the device
 * without the matching --allow-* option; the RRA library itself refuses.
 *
 * Usage:  rra-write <device_ip> <command> [options]
 *
 *   ack       Acknowledge objects ("mark unchanged", 0x65), reconnect, and show
 *             whether the device now reports them unchanged. Changes the
 *             device's per-object sync state, not the objects.
 *             Needs --allow-ack.
 *               --stream NAME   datastore (default File)
 *               --id 0xID       object to acknowledge; repeatable. Without any
 *                               --id: every object the device reports changed.
 *               --fetch-first   read each object (and discard it) before
 *                               acknowledging it, as sync-engine does
 *
 *   selftest  Create one scratch file object (syncd-selftest-<random>.txt) in
 *             the File datastore, read it back, acknowledge it, update it, read
 *             it back, delete it, and confirm every pre-existing object is
 *             still listed. Five short sessions. Touches only the object it
 *             created. Needs --allow-write --allow-delete.
 *
 *   pim-selftest
 *             The same procedure with a scratch Contact, Appointment or Task
 *             record ("Syncd selftest <random>") written by the PIM encoders:
 *             create, read back, acknowledge, update (an edit built on what
 *             the device returned), read back, delete. Prints what was sent
 *             and what the device returned, property by property. Touches
 *             only the record it created. See docs/architecture/PIM.md.
 *             Needs --allow-write --allow-delete and --stream Contact,
 *             Appointment or Task.
 *
 *   delete    Delete ONE object on the device by id, then confirm it is gone.
 *             Meant for removing a leftover self-test object.
 *             Needs --allow-delete, --id 0xID (exactly one), and --stream.
 *             --id takes the numeric device object id (0x00001bd1), not a store uid;
 *             `syncd-api get UID` prints it as "device object".
 *
 *   cleanup   Delete the scratch objects that earlier self-tests recorded in the
 *             journal (default $XDG_CACHE_HOME/syncd/selftest-pending, else
 *             ~/.cache/syncd/selftest-pending; --journal FILE overrides) and that
 *             were left on this device, for example by an interrupted run. Only
 *             ids the journal holds are touched. Needs --allow-delete.
 *
 * The self-tests print the scratch object's name and id the moment the device
 * has created it and record it in the journal; the entry is removed once the
 * object is confirmed gone. Ctrl-C (or SIGTERM) during a self-test finishes the
 * current step, deletes the scratch object and exits; a second Ctrl-C quits at
 * once and leaves the journal entry for `cleanup`. A self-test refuses to start
 * while the journal holds an object for the same device and stream.
 *
 * Write switches (all off by default):
 *   --allow-ack      permit 0x65 mark-unchanged
 *   --allow-write    permit object writes (and acknowledgements)
 *   --allow-delete   permit 0x66 delete
 *
 * Common options:
 *   --local-ip IP        host address to listen on (default: the host end of the RAPI link)
 *   --port N             listen port (default 5678)
 *   --idle SECONDS       notification silence that ends inventory collection (default 3)
 *   --settle MS          how long to listen for a device reaction after a write (default 1000)
 *   --pause MS           wait between sessions (default 2000)
 *   --accept-timeout S   wait for the device to connect back (default 30)
 *   --launch-repllog     start repllog.exe on the device if it is not running
 *   --trace FILE         append a hex log of every protocol unit to FILE (recommended:
 *                        the device's answers to writes have never been captured)
 *   --list               print every object id with its state
 *   --rapi-port N        RAPI port (default 990; only the test suite uses another)
 *
 * Credentials: --password-fd N / -W / $SYNCD_PASSWORD, -k KEY (tool_creds.h).
 *
 * Exit status: 0 done and every check passed; 1 failed; 2 usage;
 * 3 completed, but a scratch object may be left on the device.
 */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "../../rapi/tools/tool_creds.h"
#include "../../sync/pim_selftest.h"
#include "../../sync/rra_push.h"
#include "../replication/rra_write_runs.h"
#include "../wire/rra_io.h"
#include "../../support/version_flag.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define MAX_IDS 256

static void usage(const char *argv0)
{
	fprintf(stderr,
		"usage: %s <device_ip> ack      --allow-ack [--stream NAME] [--id 0xID]... [--fetch-first]\n"
		"       %s <device_ip> selftest --allow-write --allow-delete\n"
		"       %s <device_ip> pim-selftest --allow-write --allow-delete --stream Contact|Appointment|Task\n"
		"       %s <device_ip> delete   --allow-delete --stream NAME --id 0xID   (the numeric device object id)\n"
		"       %s <device_ip> cleanup  --allow-delete     (remove scratch objects left by earlier self-tests)\n"
		"  common: [--local-ip IP] [--port N] [--idle S] [--settle MS] [--pause MS] [--accept-timeout S]\n"
		"          [--launch-repllog] [--trace FILE] [--list] [--journal FILE]\n"
		"          %s\n"
		"These commands CHANGE the device. Nothing is sent without the --allow-* switch shown.\n",
		argv0, argv0, argv0, argv0, argv0, tool_creds_usage());
}

static bool parse_uint(const char *s, unsigned long max, unsigned long *out)
{
	char *end = NULL;
	errno = 0;
	unsigned long v = strtoul(s, &end, 0);
	if (errno || !end || end == s || *end || v > max)
		return false;
	*out = v;
	return true;
}

struct trace_ctx {
	FILE *f;
	int64_t start_ms;
};

static void trace_cb(void *ctx, rra_direction_t dir, rra_channel_t ch, const char *what, const uint8_t *bytes, size_t len)
{
	struct trace_ctx *t = ctx;
	fprintf(t->f, "+%07lldms %s %s %s len=%zu\n", (long long)(rra_now_ms() - t->start_ms),
		dir == RRA_DIR_SENT ? "host->dev" : "dev->host", ch == RRA_CH_COMMAND ? "CMD " : "DATA", what, len);
	for (size_t i = 0; i < len; i += 16) {
		fprintf(t->f, "  %04zx:", i);
		for (size_t j = i; j < i + 16 && j < len; j++)
			fprintf(t->f, " %02x", bytes[j]);
		fputc('\n', t->f);
	}
	fflush(t->f);
}

/* ---- the RAPI-backed runner: one fresh RAPI session + one RRA transaction ---- */

struct runner {
	const char *device_ip;
	const char *local_ip_opt;
	tool_creds_t *creds;
	rra_endpoint_t endpoint; /* template; local_ip filled per session */
	bool launch;
	bool list;
	uint16_t rapi_port; /* 0 = the standard RAPI port */
	struct trace_ctx *trace;
	int session_no;
};

static rra_status_t run_session(void *ctx, const rra_read_plan_t *plan, rra_session_body_fn body, void *body_ctx,
	rra_transaction_report_t *report)
{
	struct runner *r = ctx;
	memset(report, 0, sizeof(*report));
	r->session_no++;
	if (r->trace && r->trace->f)
		fprintf(r->trace->f, "# ---- session %d ----\n", r->session_no);

	rapi_session_t *rapi = NULL;
	rapi_session_open_result_t orr = r->rapi_port
		? rapi_session_open_at(r->device_ip, r->rapi_port, tool_creds_password(r->creds), r->creds->key, &rapi)
		: rapi_session_open(r->device_ip, tool_creds_password(r->creds), r->creds->key, &rapi);
	if (orr != RAPI_SESSION_OK) {
		printf("session %d: cannot open a RAPI session to %s (result %d)\n", r->session_no, r->device_ip, (int)orr);
		snprintf(report->read.error, sizeof(report->read.error), "cannot open a RAPI session (result %d)", (int)orr);
		return report->status = RRA_ERR_IO;
	}
	char local_ip[46] = "", peer_ip[46] = "";
	if (r->local_ip_opt)
		snprintf(local_ip, sizeof(local_ip), "%s", r->local_ip_opt);
	else if (!rra_pull_addresses_from_rapi(rapi, local_ip, sizeof(local_ip), peer_ip, sizeof(peer_ip))) {
		printf("session %d: cannot determine the host's address on the device link; pass --local-ip\n", r->session_no);
		rapi_session_close(rapi);
		snprintf(report->read.error, sizeof(report->read.error), "host address on the device link unknown");
		return report->status = RRA_ERR_ARG;
	}

	rra_pull_options_t opt;
	memset(&opt, 0, sizeof(opt));
	opt.endpoint = r->endpoint;
	opt.endpoint.local_ip = local_ip;
	opt.endpoint.device_ip = r->device_ip;
	opt.launch_repllog = r->launch;
	opt.plan = plan;

	rra_pull_report_t pr;
	rra_status_t st = rra_push_run(rapi, &opt, body, body_ctx, &pr);
	rapi_session_close(rapi);

	const rra_read_report_t *rd = &pr.tx.read;
	printf("session %d: CeStartReplication 0x%08x; channels %s", r->session_no, pr.start_replication_result,
		pr.tx.accept.data_accepted ? "connected" : "NOT connected");
	if (rd->stream_count && rd->streams[0].type_found) {
		const rra_stream_report_t *sr = &rd->streams[0];
		printf("; \"%s\" type 0x%08x: %zu unchanged, %zu changed, %zu deleted%s", sr->datastore, sr->type.id, sr->unchanged,
			sr->changed, sr->deleted, sr->inventory_received ? "" : " (no id list received)");
	}
	printf("\n           sent: %" PRIu64 " ack, %" PRIu64 " object(s) / %" PRIu64 " data byte(s), %" PRIu64 " delete; refused by gate: %" PRIu64 "; %s\n",
		rd->counters.acks_sent, rd->counters.objects_sent, rd->counters.data_bytes_sent, rd->counters.deletes_sent,
		rd->counters.refused_by_gate, st == RRA_OK ? "ok" : rra_status_str(st));
	if (st != RRA_OK)
		printf("           stopped while: %s%s%s\n", rra_tx_stage_str(pr.tx.stage), rd->error[0] ? ": " : "", rd->error);
	if (pr.activation_attempted && pr.start_replication_result == SYS_E_FAIL)
		printf("           0x80004005 = repllog.exe is not running on the device (try --launch-repllog)\n");
	if (rd->inventory.negotiation_messages || rd->inventory.error_messages || rd->inventory.unknown_commands ||
		rd->inventory.unknown_notify_codes)
		printf("           device also sent: %u x 0x65 (last %08x %08x %08x %08x), %u x 0x6E (last hresult 0x%08x), %u unknown command(s) (last 0x%04x), %u unknown notify code(s)\n",
			rd->inventory.negotiation_messages, rd->inventory.last_negotiation.type_id, rd->inventory.last_negotiation.old_id,
			rd->inventory.last_negotiation.new_id, rd->inventory.last_negotiation.flags, rd->inventory.error_messages,
			rd->inventory.last_error.hresult, rd->inventory.unknown_commands, rd->inventory.last_unknown_command,
			rd->inventory.unknown_notify_codes);
	if (r->list && rd->stream_count)
		for (size_t i = 0; i < rd->streams[0].object_count; i++)
			printf("             0x%08x %s\n", rd->streams[0].objects[i].object_id,
				rra_id_state_str(rd->streams[0].objects[i].state));
	fflush(stdout);

	*report = pr.tx; /* ownership of the read report moves to the caller */
	return st;
}

/* ---- delete command ---- */

struct delete_ctx {
	uint32_t id;
	int phase; /* 1 = delete, 2 = confirm */
	bool listed, still_listed;
	rra_delete_result_t result;
	rra_status_t status;
};

static rra_status_t delete_body(void *ctx, rra_session_t *s, rra_read_report_t *read)
{
	struct delete_ctx *d = ctx;
	const rra_stream_report_t *sr = &read->streams[0];
	bool listed = false;
	for (size_t i = 0; i < sr->object_count; i++)
		if (sr->objects[i].object_id == d->id && sr->objects[i].state != RRA_ID_DELETED)
			listed = true;
	if (d->phase == 2) {
		d->still_listed = listed;
		return RRA_OK;
	}
	d->listed = listed;
	if (!listed)
		return RRA_OK; /* nothing sent for an id the device does not list */
	d->status = rra_write_delete_object(s, &read->inventory, sr->type.id, d->id, &d->result);
	if (d->status == RRA_OK)
		rra_pump_events(s, &read->inventory, 1000, 10000, NULL);
	return (d->status == RRA_ERR_DEVICE || d->status == RRA_ERR_VERIFY) ? RRA_OK : d->status;
}

static void pause_ms(unsigned long ms)
{
	struct timespec ts = { .tv_sec = (time_t)(ms / 1000), .tv_nsec = (long)(ms % 1000) * 1000000L };
	nanosleep(&ts, NULL);
}

/* ---- scratch-object journal ------------------------------------------------ */

#define JOURNAL_MAX 64

typedef struct {
	char device[64], stream[32], name[96];
	uint32_t id;
} journal_entry_t;

static char g_journal_path[PATH_MAX];

static void journal_set_path(const char *override)
{
	const char *xdg = getenv("XDG_CACHE_HOME"), *home = getenv("HOME");
	if (override)
		snprintf(g_journal_path, sizeof(g_journal_path), "%s", override);
	else if (xdg && *xdg)
		snprintf(g_journal_path, sizeof(g_journal_path), "%s/syncd/selftest-pending", xdg);
	else if (home && *home)
		snprintf(g_journal_path, sizeof(g_journal_path), "%s/.cache/syncd/selftest-pending", home);
	else
		snprintf(g_journal_path, sizeof(g_journal_path), "/var/tmp/syncd-selftest-pending");
}

static void journal_mkdirs(void)
{
	char dir[PATH_MAX];
	snprintf(dir, sizeof(dir), "%s", g_journal_path);
	for (char *p = dir + 1; *p; p++) {
		if (*p != '/')
			continue;
		*p = '\0';
		(void)mkdir(dir, 0700);
		*p = '/';
	}
}

/* Appended and fsynced before anything else happens, so a crash right after the
 * device created the object still leaves the record. */
static bool journal_append(const char *device, const char *stream, uint32_t id, const char *name)
{
	journal_mkdirs();
	int fd = open(g_journal_path, O_WRONLY | O_CREAT | O_APPEND, 0600);
	if (fd < 0)
		return false;
	char line[400];
	int n = snprintf(line, sizeof(line), "%s\t%s\t0x%08" PRIx32 "\t%s\t%lld\n", device, stream, id, name, (long long)time(NULL));
	bool ok = n > 0 && (size_t)n < sizeof(line) && write(fd, line, (size_t)n) == n && fsync(fd) == 0;
	close(fd);
	return ok;
}

/* device TAB stream TAB 0xID TAB name [TAB time] */
static bool journal_parse(const char *line, journal_entry_t *e)
{
	char buf[400];
	snprintf(buf, sizeof(buf), "%s", line);
	buf[strcspn(buf, "\r\n")] = '\0';
	char *f[4];
	char *p = buf;
	for (int i = 0; i < 4; i++) {
		f[i] = p;
		if (i == 3) {
			char *t = strchr(p, '\t');
			if (t)
				*t = '\0';
			break;
		}
		char *t = strchr(p, '\t');
		if (!t)
			return false;
		*t = '\0';
		p = t + 1;
	}
	unsigned long v = strtoul(f[2], NULL, 0);
	if (!f[0][0] || !f[1][0] || v == 0 || v > 0xfffffffeul)
		return false;
	snprintf(e->device, sizeof(e->device), "%s", f[0]);
	snprintf(e->stream, sizeof(e->stream), "%s", f[1]);
	snprintf(e->name, sizeof(e->name), "%s", f[3]);
	e->id = (uint32_t)v;
	return true;
}

static size_t journal_load(const char *device, journal_entry_t *out, size_t max)
{
	FILE *f = fopen(g_journal_path, "r");
	if (!f)
		return 0;
	size_t n = 0;
	char line[400];
	while (n < max && fgets(line, sizeof(line), f)) {
		journal_entry_t e;
		if (journal_parse(line, &e) && (!device || !strcmp(e.device, device)))
			out[n++] = e;
	}
	fclose(f);
	return n;
}

/* Drops the lines for (device, id); removes the file when nothing is left. */
static void journal_remove(const char *device, uint32_t id)
{
	FILE *f = fopen(g_journal_path, "r");
	if (!f)
		return;
	char tmp[PATH_MAX + 8];
	snprintf(tmp, sizeof(tmp), "%s.tmp", g_journal_path);
	FILE *o = fopen(tmp, "w");
	if (!o) {
		fclose(f);
		return;
	}
	size_t kept = 0;
	char line[400];
	while (fgets(line, sizeof(line), f)) {
		journal_entry_t e;
		if (journal_parse(line, &e) && !strcmp(e.device, device) && e.id == id)
			continue;
		fputs(line, o);
		kept++;
	}
	fclose(f);
	bool ok = fflush(o) == 0 && fsync(fileno(o)) == 0;
	fclose(o);
	if (!ok)
		unlink(tmp);
	else if (kept == 0) {
		unlink(tmp);
		unlink(g_journal_path);
	} else if (rename(tmp, g_journal_path) != 0)
		unlink(tmp);
}

struct announce_ctx {
	const char *device, *stream;
	uint32_t ids[4];
	size_t count;
};

static void announce_object(void *vctx, uint32_t id, const char *name)
{
	struct announce_ctx *a = vctx;
	bool journaled = journal_append(a->device, a->stream, id, name);
	int saved_errno = errno;
	printf("scratch object created on the device: \"%s\" (%s), object id 0x%08" PRIx32 "\n", name, a->stream, id);
	if (journaled)
		printf("  recorded in %s; if this run is interrupted, remove it with:\n"
			   "  rra-write %s cleanup --allow-delete\n", g_journal_path, a->device);
	else
		printf("  WARNING: could not write the journal %s (%s). If this run is interrupted, remove it with:\n"
			   "  rra-write %s delete --allow-delete --stream %s --id 0x%08" PRIx32 "\n",
			g_journal_path, strerror(saved_errno), a->device, a->stream, id);
	fflush(stdout);
	if (a->count < sizeof(a->ids) / sizeof(a->ids[0]))
		a->ids[a->count++] = id;
}

/* Refuses to start a self-test while an earlier one left an object on this device and stream. */
static bool journal_blocks_start(const char *device, const char *stream)
{
	journal_entry_t e[JOURNAL_MAX];
	size_t n = journal_load(device, e, JOURNAL_MAX), blocking = 0;
	for (size_t i = 0; i < n; i++) {
		if (strcmp(e[i].stream, stream))
			continue;
		if (!blocking++)
			fprintf(stderr, "An earlier self-test left a scratch object on %s (journal %s):\n", device, g_journal_path);
		fprintf(stderr, "  \"%s\" in %s, object id 0x%08" PRIx32 "\n", e[i].name, e[i].stream, e[i].id);
	}
	if (blocking)
		fprintf(stderr, "Remove it first:  rra-write %s cleanup --allow-delete\n", device);
	return blocking != 0;
}

/* ---- Ctrl-C during a self-test ---------------------------------------------- */

static volatile sig_atomic_t g_cancel;

static void on_signal(int sig)
{
	static const char first[] = "\ninterrupted: finishing the current step, then deleting the scratch object.\n"
		"Press Ctrl-C again to quit at once (a scratch object that was already created stays on the device;\n"
		"its journal entry stays too, and `rra-write <device_ip> cleanup --allow-delete` removes it).\n";
	static const char second[] = "\nquitting at once. If a scratch object was created, remove it with:\n"
		"  rra-write <device_ip> cleanup --allow-delete\n";
	(void)sig;
	ssize_t w;
	if (g_cancel) {
		w = write(STDERR_FILENO, second, sizeof(second) - 1);
		(void)w;
		_exit(130);
	}
	g_cancel = 1;
	w = write(STDERR_FILENO, first, sizeof(first) - 1);
	(void)w;
}

static void install_cancel_handlers(void)
{
	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_signal; /* no SA_RESTART: a blocked read returns, the run notices the flag */
	sigemptyset(&sa.sa_mask);
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);
}

/* ---- delete one object, with confirmation -------------------------------------- */

typedef enum { DEL_GONE, DEL_NOT_LISTED, DEL_FAILED } del_result_t;

static del_result_t delete_one(struct runner *runner, const char *stream, uint32_t id, unsigned long idle_s, unsigned long pause_len)
{
	rra_read_plan_t plan;
	rra_read_plan_default(&plan);
	rra_stream_request_t sreq = { .datastore = stream, .fetch_objects = false, .max_objects = 0 };
	plan.streams = &sreq;
	plan.stream_count = 1;
	plan.notify_idle_ms = (int)idle_s * 1000;
	struct delete_ctx d = { .id = id, .phase = 1, .status = RRA_OK };
	rra_transaction_report_t tx;
	rra_status_t st = run_session(runner, &plan, delete_body, &d, &tx);
	rra_transaction_report_free(&tx);
	if (st != RRA_OK) {
		printf("\nFAILED: %s%s%s\n", rra_status_str(st), d.result.detail[0] ? ": " : "", d.result.detail);
		return DEL_FAILED;
	}
	if (!d.listed) {
		printf("\nobject 0x%08x is not in the device's \"%s\" inventory; nothing was sent\n", d.id, stream);
		return DEL_NOT_LISTED;
	}
	if (d.status != RRA_OK) {
		printf("\ndelete of 0x%08x FAILED: %s\n", d.id, d.result.detail[0] ? d.result.detail : rra_status_str(d.status));
		return DEL_FAILED;
	}
	printf("\ndelete of 0x%08x: device answered 0x65 %08x %08x %08x %08x (%s)\n", d.id, d.result.reply.type_id,
		d.result.reply.old_id, d.result.reply.new_id, d.result.reply.flags,
		d.result.flags_as_expected ? "flags as librra expects" : "librra expects flags 0x80000001");
	pause_ms(pause_len);
	d.phase = 2;
	st = run_session(runner, &plan, delete_body, &d, &tx);
	rra_transaction_report_free(&tx);
	if (st != RRA_OK) {
		printf("could not confirm: the check session failed (%s)\n", rra_status_str(st));
		return DEL_FAILED;
	}
	if (d.still_listed) {
		printf("RESULT: object 0x%08x is STILL listed in a new session\n", d.id);
		return DEL_FAILED;
	}
	printf("RESULT: object 0x%08x is no longer listed\n", d.id);
	return DEL_GONE;
}

int main(int argc, char **argv)

{
	if (version_flag(argc, argv, "rra-write"))
		return 0;
	tool_creds_t creds;
	tool_creds_init(&creds);

	const char *device_ip = NULL, *command = NULL, *local_ip_opt = NULL, *stream = NULL, *trace_path = NULL, *journal_opt = NULL;
	bool allow_ack = false, allow_write = false, allow_delete = false, fetch_first = false, launch = false, list = false;
	unsigned long idle_s = 3, settle = 1000, pause = 2000, accept_s = 30, port = 0, rapi_port = 0;
	uint32_t ids[MAX_IDS];
	size_t id_count = 0;

	for (int i = 1; i < argc; i++) {
		int r = tool_creds_parse_option(&creds, argc, argv, &i);
		if (r < 0)
			return 2;
		if (r > 0)
			continue;
		const char *a = argv[i];
		const char *val = (i + 1 < argc) ? argv[i + 1] : NULL;
#define NEED_VALUE() do { if (!val) { fprintf(stderr, "%s needs a value\n", a); return 2; } i++; } while (0)
#define BAD() do { usage(argv[0]); return 2; } while (0)
		if (!strcmp(a, "--allow-ack")) allow_ack = true;
		else if (!strcmp(a, "--allow-write")) allow_write = true;
		else if (!strcmp(a, "--allow-delete")) allow_delete = true;
		else if (!strcmp(a, "--fetch-first")) fetch_first = true;
		else if (!strcmp(a, "--launch-repllog")) launch = true;
		else if (!strcmp(a, "--list")) list = true;
		else if (!strcmp(a, "--local-ip")) { NEED_VALUE(); local_ip_opt = val; }
		else if (!strcmp(a, "--stream")) { NEED_VALUE(); stream = val; }
		else if (!strcmp(a, "--trace")) { NEED_VALUE(); trace_path = val; }
		else if (!strcmp(a, "--journal")) { NEED_VALUE(); journal_opt = val; }
		else if (!strcmp(a, "--id")) {
			NEED_VALUE();
			unsigned long v;
			if (id_count == MAX_IDS || !parse_uint(val, 0xfffffffeul, &v) || v == 0) { fprintf(stderr, "bad --id %s: expected the numeric device object id, such as 0x00001bd1 (not a store uid;\n`syncd-api get UID` prints the device object id)\n", val); return 2; }
			ids[id_count++] = (uint32_t)v;
		}
		else if (!strcmp(a, "--idle")) { NEED_VALUE(); if (!parse_uint(val, 600, &idle_s) || !idle_s) BAD(); }
		else if (!strcmp(a, "--settle")) { NEED_VALUE(); if (!parse_uint(val, 60000, &settle) || !settle) BAD(); }
		else if (!strcmp(a, "--pause")) { NEED_VALUE(); if (!parse_uint(val, 600000, &pause) || !pause) BAD(); }
		else if (!strcmp(a, "--accept-timeout")) { NEED_VALUE(); if (!parse_uint(val, 600, &accept_s) || !accept_s) BAD(); }
		else if (!strcmp(a, "--rapi-port")) { NEED_VALUE(); if (!parse_uint(val, 65535, &rapi_port) || !rapi_port) BAD(); }
		else if (!strcmp(a, "--port")) { NEED_VALUE(); if (!parse_uint(val, 65535, &port) || !port) BAD(); }
		else if (a[0] == '-') { fprintf(stderr, "unknown option %s\n", a); BAD(); }
		else if (!device_ip) device_ip = a;
		else if (!command) command = a;
		else BAD();
#undef NEED_VALUE
#undef BAD
	}
	if (!device_ip || !command) {
		usage(argv[0]);
		return 2;
	}

	enum { CMD_ACK, CMD_SELFTEST, CMD_PIM_SELFTEST, CMD_DELETE, CMD_CLEANUP } cmd;
	journal_set_path(journal_opt);
	pim_kind_t pim_kind = PIM_KIND_CONTACT;
	rra_write_policy_t policy = { 0 };
	if (!strcmp(command, "ack")) {
		cmd = CMD_ACK;
		if (!allow_ack && !allow_write) {
			fprintf(stderr, "ack changes the device's sync state; re-run with --allow-ack to permit it\n");
			return 2;
		}
		policy.allow_ack = true;
	} else if (!strcmp(command, "selftest")) {
		cmd = CMD_SELFTEST;
		if (!allow_write || !allow_delete) {
			fprintf(stderr, "selftest creates, updates and deletes one scratch file on the device;\n"
				"re-run with --allow-write --allow-delete to permit it\n");
			return 2;
		}
		if (stream || id_count) {
			fprintf(stderr, "selftest takes no --stream or --id: it only works on its own object in File\n");
			return 2;
		}
		policy.allow_ack = policy.allow_put = policy.allow_delete = true;
	} else if (!strcmp(command, "pim-selftest")) {
		cmd = CMD_PIM_SELFTEST;
		if (!allow_write || !allow_delete) {
			fprintf(stderr, "pim-selftest creates, updates and deletes one scratch record on the device;\n"
				"re-run with --allow-write --allow-delete to permit it\n");
			return 2;
		}
		if (!stream || !pim_kind_from_datastore(stream, &pim_kind) || id_count) {
			fprintf(stderr, "pim-selftest needs --stream Contact, --stream Appointment or --stream Task, and takes no --id\n");
			return 2;
		}
		policy.allow_ack = policy.allow_put = policy.allow_delete = true;
	} else if (!strcmp(command, "delete")) {
		cmd = CMD_DELETE;
		if (!allow_delete) {
			fprintf(stderr, "delete removes an object from the device; re-run with --allow-delete to permit it\n");
			return 2;
		}
		if (id_count != 1 || !stream) {
			fprintf(stderr, "delete needs --stream NAME and exactly one --id 0xID\n");
			return 2;
		}
		policy.allow_delete = true;
	} else if (!strcmp(command, "cleanup")) {
		cmd = CMD_CLEANUP;
		if (!allow_delete) {
			fprintf(stderr, "cleanup removes scratch objects from the device; re-run with --allow-delete to permit it\n");
			return 2;
		}
		if (stream || id_count) {
			fprintf(stderr, "cleanup takes no --stream or --id: it removes the objects the journal %s lists for this device\n", g_journal_path);
			return 2;
		}
		policy.allow_delete = true;
	} else {
		fprintf(stderr, "unknown command %s\n", command);
		usage(argv[0]);
		return 2;
	}
	if (!stream)
		stream = RRA_TYPE_NAME_FILE;
	if ((cmd == CMD_SELFTEST || cmd == CMD_PIM_SELFTEST) && journal_blocks_start(device_ip, stream))
		return 2;
	if (!tool_creds_resolve(&creds))
		return 1;

	struct trace_ctx tctx = { .f = NULL, .start_ms = rra_now_ms() };
	if (trace_path) {
		tctx.f = fopen(trace_path, "a");
		if (!tctx.f) {
			fprintf(stderr, "cannot open trace file %s: %s\n", trace_path, strerror(errno));
			tool_creds_wipe(&creds);
			return 1;
		}
		time_t now = time(NULL);
		fprintf(tctx.f, "# rra-write %s trace, device %s, started %s", command, device_ip, ctime(&now));
	}

	struct runner runner;
	memset(&runner, 0, sizeof(runner));
	runner.device_ip = device_ip;
	runner.local_ip_opt = local_ip_opt;
	runner.creds = &creds;
	runner.launch = launch;
	runner.list = list;
	runner.rapi_port = (uint16_t)rapi_port;
	runner.trace = &tctx;
	runner.endpoint.port = (uint16_t)port;
	runner.endpoint.accept_timeout_ms = (int)accept_s * 1000;
	runner.endpoint.write_policy = &policy;
	if (tctx.f) {
		runner.endpoint.trace = trace_cb;
		runner.endpoint.trace_ctx = &tctx;
	}

	printf("rra-write %s on %s; write policy: ack=%s put=%s delete=%s\n", command, device_ip, policy.allow_ack ? "on" : "off",
		policy.allow_put ? "on" : "off", policy.allow_delete ? "on" : "off");
	int rc = 1;

	if (cmd == CMD_ACK) {
		rra_ack_options_t opt = { .datastore = stream, .ids = id_count ? ids : NULL, .id_count = id_count,
			.fetch_first = fetch_first, .notify_idle_ms = (int)idle_s * 1000, .settle_ms = (int)settle, .pause_ms = (int)pause };
		rra_ack_report_t rep;
		rra_status_t st = rra_ack_experiment(run_session, &runner, &opt, &rep);
		printf("\nAcknowledgement experiment on \"%s\" (type 0x%08x)%s\n", stream, rep.type_id,
			fetch_first ? ", each object fetched first" : "");
		if (st != RRA_OK)
			printf("  FAILED: %s\n", rep.error[0] ? rep.error : rra_status_str(st));
		printf("  %-10s %-10s %-6s %s\n", "object", "before", "acked", "after (next session)");
		for (size_t i = 0; i < rep.row_count; i++) {
			const rra_ack_row_t *row = &rep.rows[i];
			printf("  0x%08x %-10s %-6s %s\n", row->id, rra_id_state_str(row->before), row->acked ? "yes" : "no",
				rep.sessions_completed < 2 ? "-" : !row->listed_after ? "NOT LISTED" : rra_id_state_str(row->after));
		}
		printf("  acknowledged: %zu (%zu of them were \"changed\"); afterwards: %zu unchanged, %zu still changed, %zu not listed\n",
			rep.acked, rep.changed_before, rep.cleared, rep.still_changed, rep.not_listed_after);
		if (rep.new_ids_after)
			printf("  %zu id(s) appeared only in the second session\n", rep.new_ids_after);
		if (rep.device_errors_after_ack)
			printf("  the device sent %u error message(s) (0x6E) after the acknowledgements; last: object 0x%08x hresult 0x%08x\n",
				rep.device_errors_after_ack, rep.last_error.object_id, rep.last_error.hresult);
		if (rep.negotiations_after_ack)
			printf("  the device sent %u 0x65 message(s) after the acknowledgements; last: %08x %08x %08x %08x\n",
				rep.negotiations_after_ack, rep.last_negotiation.type_id, rep.last_negotiation.old_id,
				rep.last_negotiation.new_id, rep.last_negotiation.flags);
		if (st == RRA_OK)
			printf("\nRESULT: %s\n", rep.acked ? rra_ack_verdict_str(rep.verdict) : "nothing was acknowledged (no object is reported changed)");
		rc = st == RRA_OK ? 0 : 1;
		rra_ack_report_free(&rep);
	} else if (cmd == CMD_SELFTEST) {
		struct announce_ctx ann = { .device = device_ip, .stream = stream };
		rra_selftest_options_t opt = { .datastore = RRA_TYPE_NAME_FILE,
			.nonce = (uint32_t)time(NULL) ^ ((uint32_t)getpid() << 16), .notify_idle_ms = (int)idle_s * 1000,
			.settle_ms = (int)settle, .pause_ms = (int)pause, .on_object = announce_object, .on_object_ctx = &ann,
			.cancel = &g_cancel };
		rra_selftest_report_t rep;
		install_cancel_handlers();
		rra_status_t st = rra_write_selftest(run_session, &runner, &opt, &rep);
		if (rep.removal_confirmed)
			for (size_t i = 0; i < ann.count; i++)
				journal_remove(device_ip, ann.ids[i]);
		printf("\nRRA write self-test, scratch file \"%s\"\n", rep.scratch_name);
		for (size_t i = 0; i < rep.check_count; i++)
			printf("  [%s] %s: %s\n", rep.checks[i].result == RRA_CHECK_PASS ? "PASS" : rep.checks[i].result == RRA_CHECK_FAIL ? "FAIL" : "info",
				rep.checks[i].name, rep.checks[i].detail);
		printf("\n%zu passed, %zu failed, %d session(s)\n", rep.passed, rep.failed, rep.sessions_run);
		if (rep.put_new.put_done_replied) {
			printf("reply to 0x6F/6 after create, words:");
			for (size_t i = 0; i < 11 && rep.put_new.put_done_reply_size >= 8 + 4 * i; i++)
				printf(" %08x", rep.put_new.put_done_reply_words[i]);
			printf("\n");
		}
		if (rep.cleanup_needed) {
			printf("\nATTENTION: the scratch object may still be on the device.\n");
			if (rep.created)
				printf("  It is \"%s\" in the synchronized-files folder, object id 0x%08x.\n"
					"  Remove it with:  rra-write %s delete --allow-delete --stream File --id 0x%08x\n"
					"  or:              rra-write %s cleanup --allow-delete\n"
					"  or delete the file on the device by hand.\n", rep.scratch_name, rep.current_id, device_ip, rep.current_id, device_ip);
			else
				printf("  Look for \"%s\" in the device's synchronized-files folder and delete it by hand.\n", rep.scratch_name);
		}
		printf("\nRESULT: %s\n", st == RRA_OK ? "PASS" : rep.interrupted ? "INTERRUPTED" : "FAIL");
		rc = st != RRA_OK ? (rep.cleanup_needed ? 3 : 1) : 0;
	} else if (cmd == CMD_PIM_SELFTEST) {
		struct announce_ctx ann = { .device = device_ip, .stream = stream };
		pim_selftest_options_t opt = { .kind = pim_kind, .nonce = (uint32_t)time(NULL) ^ ((uint32_t)getpid() << 16),
			.notify_idle_ms = (int)idle_s * 1000, .settle_ms = (int)settle, .pause_ms = (int)pause,
			.on_object = announce_object, .on_object_ctx = &ann, .cancel = &g_cancel };
		pim_selftest_report_t rep;
		install_cancel_handlers();
		rra_status_t st = pim_write_selftest(run_session, &runner, &opt, &rep);
		if (rep.rra.removal_confirmed)
			for (size_t i = 0; i < ann.count; i++)
				journal_remove(device_ip, ann.ids[i]);
		printf("\nPIM write self-test, scratch %s record \"%s\"\n", pim_kind_name(pim_kind), rep.rra.scratch_name);
		printf("Encoders: Contact, Appointment and Task each passed this test on a Jornada 720 (CE 3.0); see docs/architecture/PIM.md.\n");
		if (rep.rra.error[0])
			printf("  %s\n", rep.rra.error);
		for (size_t i = 0; i < rep.rra.check_count; i++)
			printf("  [%s] %s: %s\n", rep.rra.checks[i].result == RRA_CHECK_PASS ? "PASS" : rep.rra.checks[i].result == RRA_CHECK_FAIL ? "FAIL" : "info",
				rep.rra.checks[i].name, rep.rra.checks[i].detail);
		if (rep.encode_notes[0])
			printf("  encoder notes: %s\n", rep.encode_notes);
		printf("\n%zu passed, %zu failed, %d session(s)\n", rep.rra.passed, rep.rra.failed, rep.rra.sessions_run);
		const struct {
			const char *title;
			const uint8_t *data;
			size_t len;
		} dumps[4] = { { "sent, new record", rep.sent_v1, rep.sent_v1_len }, { "device returned after create", rep.back_v1, rep.back_v1_len },
			{ "sent, update", rep.sent_v2, rep.sent_v2_len }, { "device returned after update", rep.back_v2, rep.back_v2_len } };
		for (int i = 0; i < 4; i++) {
			if (!dumps[i].data)
				continue;
			printf("\n--- %s (%zu bytes) ---\n", dumps[i].title, dumps[i].len);
			pim_record_t r;
			pim_status_t ps = pim_record_parse(dumps[i].data, dumps[i].len, &r);
			if (ps != PIM_ERR_NOMEM) {
				printf("record: %u properties declared, %zu parsed, %zu trailing byte(s)%s%s\n", r.declared_count, r.count, r.trailing,
					ps != PIM_OK ? "; parse stopped: " : "", ps != PIM_OK ? r.error : "");
				pim_record_dump(stdout, &r, pim_kind == PIM_KIND_CONTACT ? pim_contact_property_name :
					pim_kind == PIM_KIND_APPOINTMENT ? pim_appointment_property_name : pim_task_property_name);
				pim_record_free(&r);
			}
			if (i % 2 == 1) {
				pim_decode_options_t o = { .uid = "selftest" };
				pim_decoded_t d;
				if (pim_decode(pim_kind, dumps[i].data, dumps[i].len, &o, &d) == PIM_OK && d.text) {
					printf("decoded:\n");
					for (const char *p = d.text; *p;) {
						size_t n = strcspn(p, "\r\n");
						printf("    | %.*s\n", (int)n, p);
						p += n;
						while (*p == '\r' || *p == '\n')
							p++;
					}
				}
				pim_decoded_free(&d);
			}
		}
		if (rep.rra.cleanup_needed) {
			printf("\nATTENTION: the scratch record may still be on the device.\n");
			if (rep.rra.created)
				printf("  It is called \"Syncd selftest %08x\", object id 0x%08x.\n"
					"  Remove it with:  rra-write %s delete --allow-delete --stream %s --id 0x%08x\n"
					"  or:              rra-write %s cleanup --allow-delete\n"
					"  or delete it on the device by hand.\n", opt.nonce, rep.rra.current_id, device_ip, stream, rep.rra.current_id, device_ip);
			else
				printf("  Look for a %s called \"Syncd selftest %08x\" on the device and delete it by hand.\n",
					pim_kind_name(pim_kind), opt.nonce);
		}
		printf("\nRESULT: %s\n", st == RRA_OK ? "PASS" : rep.rra.interrupted ? "INTERRUPTED" : "FAIL");
		rc = st != RRA_OK ? (rep.rra.cleanup_needed ? 3 : 1) : 0;
		pim_selftest_report_free(&rep);
	} else if (cmd == CMD_CLEANUP) {
		journal_entry_t je[JOURNAL_MAX];
		size_t n = journal_load(device_ip, je, JOURNAL_MAX);
		if (n == 0) {
			printf("\nnothing to clean up for %s (journal %s)\n", device_ip, g_journal_path);
			rc = 0;
		}
		size_t removed = 0, failed = 0;
		for (size_t i = 0; i < n; i++) {
			printf("\nscratch object \"%s\" (%s), object id 0x%08" PRIx32 "\n", je[i].name, je[i].stream, je[i].id);
			del_result_t dr = delete_one(&runner, je[i].stream, je[i].id, idle_s, pause);
			if (dr == DEL_FAILED) {
				failed++;
				continue;
			}
			journal_remove(device_ip, je[i].id);
			removed++;
		}
		if (n) {
			printf("\n%zu journal entr%s cleared, %zu failed (still in %s)\n", removed, removed == 1 ? "y" : "ies", failed, g_journal_path);
			rc = failed ? 1 : 0;
		}
	} else {
		del_result_t dr = delete_one(&runner, stream, ids[0], idle_s, pause);
		rc = dr == DEL_GONE ? 0 : 1;
		if (dr != DEL_FAILED)
			journal_remove(device_ip, ids[0]); /* a journaled scratch object that is gone from the device */
	}

	tool_creds_wipe(&creds);
	if (tctx.f)
		fclose(tctx.f);
	return rc;
}
