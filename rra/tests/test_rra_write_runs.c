/* SPDX-License-Identifier: MIT */
/* The two multi-session procedures (acknowledgement experiment, scratch-object
 * self-test) against the stateful fake device, including the ways a real
 * device might differ from what librra expects. Port 19924 for the one test
 * that goes through the real listener. */
#include <signal.h>
#include "fake_write_device.h"

#include "../replication/rra_file_object.h"
#include "../replication/rra_write_runs.h"

#include <arpa/inet.h>
#include <netinet/in.h>

#define TEST_PORT 19924

static const rra_write_policy_t ALL = { true, true, true };

/* ---- runner over socketpairs: one session per call, the device keeps its state ---- */

typedef struct {
	fwd_t *dev;
	const rra_write_policy_t *policy; /* NULL = read-only sessions */
	int runs;
} pair_runner_t;

static rra_status_t pair_run(void *ctx, const rra_read_plan_t *plan, rra_session_body_fn body, void *body_ctx,
	rra_transaction_report_t *report)
{
	pair_runner_t *r = ctx;
	memset(report, 0, sizeof(*report));
	r->runs++;
	int c[2], d[2];
	assert(socketpair(AF_UNIX, SOCK_STREAM, 0, c) == 0 && socketpair(AF_UNIX, SOCK_STREAM, 0, d) == 0);
	fwd_start(r->dev, c[1], d[1]);
	rra_session_t *s = NULL;
	assert(rra_session_create(c[0], d[0], NULL, &s) == RRA_OK);
	s->io_timeout_ms = 1500;
	rra_session_set_write_policy(s, r->policy);
	report->stage = RRA_TX_READ;
	rra_status_t st = rra_read_run(s, plan, &report->read);
	if (st == RRA_OK && body) {
		report->stage = RRA_TX_BODY;
		st = body(body_ctx, s, &report->read);
		report->read.counters = s->counters;
	}
	if (st == RRA_OK)
		report->stage = RRA_TX_DONE;
	rra_session_close(s);
	fwd_join(r->dev);
	return report->status = st;
}

/* The three File objects as the Jornada reported them: all "changed". */
static void device_like_hardware(fwd_t *d)
{
	memset(d, 0, sizeof(*d));
	d->next_id = 0x0f002000;
	fwd_add(d, 0x01001d3c, "CAPT0001 stand-in", 17, true);
	fwd_add(d, 0x0f001f45, "CAPT0000 stand-in", 17, true);
	fwd_add(d, 0x0f001d76, "BIO stand-in", 12, true);
}

static bool originals_intact(const fwd_t *d)
{
	fwd_t *m = (fwd_t *)d;
	fwd_object_t *a = fwd_find(m, 0x01001d3c), *b = fwd_find(m, 0x0f001f45), *c = fwd_find(m, 0x0f001d76);
	return a && b && c && a->len == 17 && !memcmp(a->data, "CAPT0001 stand-in", 17) && b->len == 17 &&
		!memcmp(b->data, "CAPT0000 stand-in", 17) && c->len == 12 && !memcmp(c->data, "BIO stand-in", 12);
}

static const rra_ack_options_t ACK_DEFAULT = { .datastore = "File", .notify_idle_ms = 100, .settle_ms = 60, .pause_ms = 1 };

static void test_ack_experiment(void)
{
	static fwd_t dev;
	rra_ack_report_t rep;
	pair_runner_t run = { .dev = &dev, .policy = &ALL };

	/* the open hardware question, answer A: acknowledging clears "changed" */
	device_like_hardware(&dev);
	assert(rra_ack_experiment(pair_run, &run, &ACK_DEFAULT, &rep) == RRA_OK);
	assert(rep.sessions_completed == 2 && rep.type_id == FWD_FILE_TYPE && rep.row_count == 3);
	assert(rep.selected == 3 && rep.acked == 3 && rep.changed_before == 3 && rep.cleared == 3 && rep.still_changed == 0);
	assert(rep.verdict == RRA_ACK_CLEARED && rep.device_errors_after_ack == 0 && rep.new_ids_after == 0);
	for (size_t i = 0; i < 3; i++)
		assert(rep.rows[i].before == RRA_ID_CHANGED && rep.rows[i].acked && rep.rows[i].listed_after &&
			rep.rows[i].after == RRA_ID_UNCHANGED && !rep.rows[i].fetched);
	assert(rep.counters_ack_session.acks_sent == 3 && rep.counters_ack_session.data_bytes_sent == 0 &&
		rep.counters_ack_session.deletes_sent == 0);
	assert(dev.acks == 3 && dev.gets == 0 && dev.puts_new == 0 && dev.deletes == 0 && dev.forbidden == 0 && originals_intact(&dev));
	rra_ack_report_free(&rep);
	fwd_free(&dev);

	/* answer B: the File provider keeps no per-object state, the ack changes nothing */
	device_like_hardware(&dev);
	dev.ack_ignored = true;
	assert(rra_ack_experiment(pair_run, &run, &ACK_DEFAULT, &rep) == RRA_OK);
	assert(rep.acked == 3 && rep.cleared == 0 && rep.still_changed == 3 && rep.verdict == RRA_ACK_NOT_CLEARED);
	rra_ack_report_free(&rep);
	fwd_free(&dev);

	/* explicit ids: only those are acknowledged; --fetch-first reads each one first */
	device_like_hardware(&dev);
	uint32_t one[1] = { 0x0f001d76 };
	rra_ack_options_t opt = ACK_DEFAULT;
	opt.ids = one;
	opt.id_count = 1;
	opt.fetch_first = true;
	assert(rra_ack_experiment(pair_run, &run, &opt, &rep) == RRA_OK);
	assert(rep.selected == 1 && rep.acked == 1 && rep.cleared == 1 && rep.verdict == RRA_ACK_CLEARED);
	assert(dev.acks == 1 && dev.acked_ids[0] == 0x0f001d76 && dev.gets == 1);
	assert(fwd_find(&dev, 0x01001d3c)->changed && fwd_find(&dev, 0x0f001f45)->changed && !fwd_find(&dev, 0x0f001d76)->changed);
	for (size_t i = 0; i < rep.row_count; i++)
		assert(rep.rows[i].acked == (rep.rows[i].id == 0x0f001d76) && rep.rows[i].fetched == rep.rows[i].acked);
	rra_ack_report_free(&rep);

	/* partly cleared (one object re-changed is indistinguishable from "not cleared" for that object) */
	uint32_t two[2] = { 0x01001d3c, 0x0f001f45 };
	opt.ids = two;
	opt.id_count = 2;
	opt.fetch_first = false;
	dev.ack_ignored = true;
	fwd_find(&dev, 0x0f001d76)->changed = true;
	assert(rra_ack_experiment(pair_run, &run, &opt, &rep) == RRA_OK && rep.verdict == RRA_ACK_NOT_CLEARED);
	rra_ack_report_free(&rep);
	dev.ack_ignored = false;

	/* an id the device does not list: refused before anything is sent */
	size_t acks = dev.acks;
	uint32_t unknown[2] = { 0x0f001d76, 0x0bad0bad };
	opt.ids = unknown;
	assert(rra_ack_experiment(pair_run, &run, &opt, &rep) == RRA_ERR_NOT_FOUND);
	assert(rep.acked == 0 && rep.sessions_completed == 0 && strstr(rep.error, "0x0bad0bad") && dev.acks == acks);
	rra_ack_report_free(&rep);
	fwd_free(&dev);

	/* nothing is reported changed: nothing is sent, no second session */
	device_like_hardware(&dev);
	for (size_t i = 0; i < dev.count; i++)
		dev.objects[i].changed = false;
	run.runs = 0;
	assert(rra_ack_experiment(pair_run, &run, &ACK_DEFAULT, &rep) == RRA_OK);
	assert(rep.acked == 0 && rep.sessions_completed == 1 && run.runs == 1 && rep.verdict == RRA_ACK_NOTHING_TO_SHOW && dev.acks == 0);
	rra_ack_report_free(&rep);

	/* the write policy is off: the gate refuses, the device sees no acknowledgement */
	for (size_t i = 0; i < dev.count; i++)
		dev.objects[i].changed = true;
	pair_runner_t ro = { .dev = &dev, .policy = NULL };
	assert(rra_ack_experiment(pair_run, &ro, &ACK_DEFAULT, &rep) == RRA_ERR_READ_ONLY);
	assert(rep.acked == 0 && dev.acks == 0 && dev.forbidden == 0 && rep.error[0]);
	rra_ack_report_free(&rep);
	/* delete-only policy does not permit acknowledgements either */
	rra_write_policy_t del_only = { .allow_delete = true };
	ro.policy = &del_only;
	assert(rra_ack_experiment(pair_run, &ro, &ACK_DEFAULT, &rep) == RRA_ERR_READ_ONLY && dev.acks == 0);
	rra_ack_report_free(&rep);

	/* a device that rejects acknowledgements with 0x6E */
	dev.error_on_ack = true;
	assert(rra_ack_experiment(pair_run, &run, &ACK_DEFAULT, &rep) == RRA_OK);
	assert(rep.device_errors_after_ack == 3 && rep.last_error.hresult == 0x80004005u && rep.verdict == RRA_ACK_NOT_CLEARED);
	rra_ack_report_free(&rep);
	fwd_free(&dev);

	rra_ack_options_t bad = ACK_DEFAULT;
	bad.datastore = NULL;
	assert(rra_ack_experiment(pair_run, &run, &bad, &rep) == RRA_ERR_ARG);
	bad.datastore = "NoSuchStore";
	device_like_hardware(&dev);
	assert(rra_ack_experiment(pair_run, &run, &bad, &rep) == RRA_ERR_NOT_FOUND && dev.acks == 0);
	rra_ack_report_free(&rep);
	fwd_free(&dev);
	printf("ok: acknowledgement experiment: reports CLEARED / NOT CLEARED from a second session; explicit ids, fetch-first, refusals\n");
}

static const rra_selftest_options_t ST_DEFAULT = { .nonce = 0x1234abcd, .notify_idle_ms = 100, .settle_ms = 40, .pause_ms = 1 };

static bool has_check(const rra_selftest_report_t *rep, rra_check_result_t result, const char *name_part)
{
	for (size_t i = 0; i < rep->check_count; i++)
		if (rep->checks[i].result == result && strstr(rep->checks[i].name, name_part))
			return true;
	return false;
}

static void test_selftest_happy(void)
{
	static fwd_t dev;
	rra_selftest_report_t rep;
	pair_runner_t run = { .dev = &dev, .policy = &ALL };

	device_like_hardware(&dev);
	assert(rra_write_selftest(pair_run, &run, &ST_DEFAULT, &rep) == RRA_OK);
	assert(rep.status == RRA_OK && rep.failed == 0 && rep.sessions_run == 5 && run.runs == 5);
	assert(strcmp(rep.scratch_name, "syncd-selftest-1234abcd.txt") == 0);
	assert(rep.created && rep.created_id == 0x0f002000 && rep.current_id == 0x0f002000 && rep.removal_confirmed &&
		!rep.cleanup_needed);
	assert(rep.have_state_after_put && rep.state_after_put == RRA_ID_CHANGED && rep.state_after_ack == RRA_ID_UNCHANGED &&
		rep.state_after_update == RRA_ID_CHANGED && rep.ack_verdict == RRA_ACK_CLEARED);
	/* exactly one of each write, all on the scratch object */
	assert(dev.puts_new == 1 && dev.puts_update == 1 && dev.acks == 1 && dev.acked_ids[0] == 0x0f002000 && dev.deletes == 1 &&
		dev.forbidden == 0);
	assert(dev.count == 3 && originals_intact(&dev));
	for (size_t i = 0; i < dev.count; i++)
		assert(dev.objects[i].changed); /* the pre-existing objects' sync state was not touched */
	/* the update was the multi-chunk one, with librra's non-final marker */
	assert(dev.last_put_chunks == 2 && dev.last_put_stuff[0] == 0x0010 && (dev.last_put_stuff[1] & 0xfff3) == 0xffa0);
	assert(has_check(&rep, RRA_CHECK_PASS, "create scratch object") && has_check(&rep, RRA_CHECK_PASS, "read back after create") &&
		has_check(&rep, RRA_CHECK_PASS, "does the acknowledgement clear") && has_check(&rep, RRA_CHECK_PASS, "read back after update") &&
		has_check(&rep, RRA_CHECK_PASS, "delete scratch object") && has_check(&rep, RRA_CHECK_PASS, "scratch object removed") &&
		has_check(&rep, RRA_CHECK_PASS, "pre-existing objects at the end"));
	fwd_free(&dev);

	/* what the device stored for the scratch object is a well-formed File payload with the scratch name */
	device_like_hardware(&dev);
	dev.delete_keeps_object = true;
	assert(rra_write_selftest(pair_run, &run, &ST_DEFAULT, &rep) == RRA_ERR_VERIFY);
	rra_file_object_t f;
	fwd_object_t *o = fwd_find(&dev, 0x0f002000);
	assert(o && rra_file_object_decode(o->data, o->len, &f) == RRA_OK && f.attributes == RRA_FILE_ATTR_FILE &&
		strcmp(f.path, "syncd-selftest-1234abcd.txt") == 0 && f.content_length > 0x1000);
	assert(rep.cleanup_needed && !rep.removal_confirmed && has_check(&rep, RRA_CHECK_FAIL, "scratch object removed") &&
		originals_intact(&dev));
	fwd_free(&dev);
	printf("ok: self-test happy path: 5 sessions, one create/ack/update/delete on its own object, originals untouched\n");
}

static void test_selftest_device_variants(void)
{
	static fwd_t dev;
	rra_selftest_report_t rep;
	pair_runner_t run = { .dev = &dev, .policy = &ALL };

	/* acknowledgement does not clear "changed": a FINDING, not a failed test */
	device_like_hardware(&dev);
	dev.ack_ignored = true;
	assert(rra_write_selftest(pair_run, &run, &ST_DEFAULT, &rep) == RRA_OK);
	assert(rep.ack_verdict == RRA_ACK_NOT_CLEARED && has_check(&rep, RRA_CHECK_INFO, "does the acknowledgement clear") &&
		rep.removal_confirmed && dev.count == 3 && originals_intact(&dev));
	fwd_free(&dev);

	/* host-written objects are reported "unchanged": the ack question is inconclusive */
	device_like_hardware(&dev);
	dev.put_reports_unchanged = true;
	assert(rra_write_selftest(pair_run, &run, &ST_DEFAULT, &rep) == RRA_OK);
	assert(rep.ack_verdict == RRA_ACK_NOTHING_TO_SHOW && rep.state_after_put == RRA_ID_UNCHANGED && rep.removal_confirmed);
	fwd_free(&dev);

	/* the device re-numbers on update: the new id is followed, read back and deleted */
	device_like_hardware(&dev);
	dev.renumber_on_update = true;
	assert(rra_write_selftest(pair_run, &run, &ST_DEFAULT, &rep) == RRA_OK);
	assert(rep.created_id == 0x0f002000 && rep.current_id == 0x0f002001 && rep.removal_confirmed && dev.deletes == 1 &&
		dev.confirms == 2 && dev.count == 3 && originals_intact(&dev));
	fwd_free(&dev);

	/* odd answer flags are reported, not fatal */
	device_like_hardware(&dev);
	dev.odd_flags = true;
	assert(rra_write_selftest(pair_run, &run, &ST_DEFAULT, &rep) == RRA_OK);
	assert(!rep.put_new.flags_as_expected && !rep.deletion.flags_as_expected && rep.removal_confirmed);
	fwd_free(&dev);

	/* the device stores a different attributes word: name and content still round-trip */
	device_like_hardware(&dev);
	dev.rewrites_attributes = true;
	assert(rra_write_selftest(pair_run, &run, &ST_DEFAULT, &rep) == RRA_OK && rep.failed == 0 && rep.removal_confirmed);
	fwd_free(&dev);

	/* a notification about the object arrives in the middle of the put */
	device_like_hardware(&dev);
	dev.notify_during_put = true;
	assert(rra_write_selftest(pair_run, &run, &ST_DEFAULT, &rep) == RRA_OK && rep.removal_confirmed);
	fwd_free(&dev);

	/* empty datastore, with and without an (empty) id list */
	memset(&dev, 0, sizeof(dev));
	dev.next_id = 0x0f002000;
	assert(rra_write_selftest(pair_run, &run, &ST_DEFAULT, &rep) == RRA_OK && rep.removal_confirmed && dev.count == 0);
	dev.no_id_list_when_empty = true;
	assert(rra_write_selftest(pair_run, &run, &ST_DEFAULT, &rep) == RRA_OK && rep.removal_confirmed && dev.count == 0 &&
		dev.forbidden == 0);
	printf("ok: self-test copes with a device that ignores acks, reports writes unchanged, re-numbers, or answers with odd flags\n");
}

static volatile sig_atomic_t g_cancel_flag;
static struct {
	int calls;
	uint32_t id;
	char name[64];
} g_seen;

static void on_object_cancel(void *ctx, uint32_t id, const char *name)
{
	(void)ctx;
	g_seen.calls++;
	g_seen.id = id;
	snprintf(g_seen.name, sizeof(g_seen.name), "%s", name);
	g_cancel_flag = 1; /* as a Ctrl-C right after the object was created would */
}

static void test_selftest_cancel(void)
{
	static fwd_t dev;
	rra_selftest_report_t rep;
	pair_runner_t run = { .dev = &dev, .policy = &ALL };
	rra_selftest_options_t opt = ST_DEFAULT;

	/* the object is announced as soon as it exists; a cancel then skips ack and update and goes to the delete */
	device_like_hardware(&dev);
	memset(&g_seen, 0, sizeof(g_seen));
	g_cancel_flag = 0;
	opt.on_object = on_object_cancel;
	opt.cancel = &g_cancel_flag;
	assert(rra_write_selftest(pair_run, &run, &opt, &rep) == RRA_ERR_VERIFY);
	assert(rep.interrupted && rep.created && g_seen.calls == 1 && g_seen.id == 0x0f002000 && strcmp(g_seen.name, rep.scratch_name) == 0);
	assert(dev.puts_new == 1 && dev.puts_update == 0 && dev.acks == 0 && dev.deletes == 1 && dev.forbidden == 0);
	assert(rep.removal_confirmed && !rep.cleanup_needed && dev.count == 3 && originals_intact(&dev));
	assert(has_check(&rep, RRA_CHECK_INFO, "interrupted") && rep.failed == 0);
	fwd_free(&dev);

	/* cancelled before the first session: nothing is created */
	device_like_hardware(&dev);
	run.runs = 0;
	g_cancel_flag = 1;
	opt.on_object = NULL;
	assert(rra_write_selftest(pair_run, &run, &opt, &rep) == RRA_ERR_VERIFY);
	assert(rep.interrupted && !rep.created && !rep.cleanup_needed && run.runs == 0 && dev.puts_new == 0 && dev.count == 3);
	fwd_free(&dev);

	/* the callback also fires on the happy path, once, and no cancel means no interruption */
	device_like_hardware(&dev);
	memset(&g_seen, 0, sizeof(g_seen));
	g_cancel_flag = 0;
	opt.on_object = on_object_cancel;
	opt.cancel = NULL;
	assert(rra_write_selftest(pair_run, &run, &opt, &rep) == RRA_OK && !rep.interrupted && g_seen.calls == 1);
	fwd_free(&dev);
	printf("ok: self-test: the scratch object is announced when created; a cancel skips to the delete\n");
}

static void test_selftest_failures(void)
{
	static fwd_t dev;
	rra_selftest_report_t rep;
	pair_runner_t run = { .dev = &dev, .policy = &ALL };

	/* THE SAFETY RULE: the device answers the "new object" with an id that already existed.
	 * The run must not update, acknowledge or delete that object. */
	device_like_hardware(&dev);
	dev.answer_existing_id_on_new = true;
	assert(rra_write_selftest(pair_run, &run, &ST_DEFAULT, &rep) == RRA_ERR_VERIFY);
	assert(!rep.created && rep.sessions_run == 1 && has_check(&rep, RRA_CHECK_FAIL, "create scratch object"));
	assert(dev.puts_new == 1 && dev.puts_update == 0 && dev.acks == 0 && dev.deletes == 0 && dev.count == 3 && originals_intact(&dev));
	fwd_free(&dev);

	/* the device refuses the write: one session, nothing else attempted */
	device_like_hardware(&dev);
	dev.error_on_put = true;
	assert(rra_write_selftest(pair_run, &run, &ST_DEFAULT, &rep) == RRA_ERR_VERIFY);
	assert(rep.sessions_run == 1 && !rep.created && rep.put_new.device_error && dev.deletes == 0 && dev.acks == 0 &&
		originals_intact(&dev));
	fwd_free(&dev);

	/* read-back differs: the test fails, but still deletes its object and confirms that */
	device_like_hardware(&dev);
	dev.corrupt_stored_data = true;
	assert(rra_write_selftest(pair_run, &run, &ST_DEFAULT, &rep) == RRA_ERR_VERIFY);
	assert(has_check(&rep, RRA_CHECK_FAIL, "read back after create") && rep.removal_confirmed && !rep.cleanup_needed);
	assert(dev.puts_update == 0 && dev.acks == 0 && dev.deletes == 1 && dev.count == 3 && originals_intact(&dev));
	fwd_free(&dev);

	/* the created object is not listed in the next session: nothing more is sent */
	device_like_hardware(&dev);
	dev.lose_object_before_session = true;
	dev.lose_in_session = 2;
	assert(rra_write_selftest(pair_run, &run, &ST_DEFAULT, &rep) == RRA_ERR_VERIFY);
	assert(has_check(&rep, RRA_CHECK_FAIL, "scratch object listed") && dev.deletes == 0 && dev.acks == 0 && originals_intact(&dev));
	fwd_free(&dev);

	/* the device refuses the delete: reported, and the leftover is flagged */
	device_like_hardware(&dev);
	dev.error_on_delete = true;
	assert(rra_write_selftest(pair_run, &run, &ST_DEFAULT, &rep) == RRA_ERR_VERIFY);
	assert(has_check(&rep, RRA_CHECK_FAIL, "delete scratch object") && rep.cleanup_needed && rep.current_id == 0x0f002000 &&
		dev.count == 4 && originals_intact(&dev));
	fwd_free(&dev);

	/* the connection drops in the middle of the first write */
	device_like_hardware(&dev);
	dev.drop_after_put_data = true;
	rra_status_t st = rra_write_selftest(pair_run, &run, &ST_DEFAULT, &rep);
	assert((st == RRA_ERR_CLOSED || st == RRA_ERR_IO) && rep.sessions_run == 1 && rep.cleanup_needed && !rep.created &&
		rep.error[0] && originals_intact(&dev));
	fwd_free(&dev);

	/* policy without delete: create/update happen, the delete is refused by the gate, leftover flagged */
	device_like_hardware(&dev);
	rra_write_policy_t no_delete = { .allow_ack = true, .allow_put = true };
	pair_runner_t nd = { .dev = &dev, .policy = &no_delete };
	st = rra_write_selftest(pair_run, &nd, &ST_DEFAULT, &rep);
	assert(st == RRA_ERR_READ_ONLY && rep.cleanup_needed && dev.deletes == 0 && dev.count == 4 && originals_intact(&dev));
	fwd_free(&dev);

	/* read-only sessions: the very first write is refused; the device is untouched */
	device_like_hardware(&dev);
	pair_runner_t ro = { .dev = &dev, .policy = NULL };
	assert(rra_write_selftest(pair_run, &ro, &ST_DEFAULT, &rep) == RRA_ERR_READ_ONLY);
	assert(rep.sessions_run == 1 && !rep.cleanup_needed && dev.puts_new == 0 && dev.acks == 0 && dev.deletes == 0 &&
		dev.forbidden == 0 && dev.count == 3 && originals_intact(&dev));
	fwd_free(&dev);

	assert(rra_write_selftest(NULL, NULL, &ST_DEFAULT, &rep) == RRA_ERR_ARG);
	printf("ok: self-test failures: never touches an id that pre-existed, always tries to remove its own object, flags leftovers\n");
}

/* ---- through the real listener and rra_transaction_run_body ---- */

static int dial(uint16_t port)
{
	int fd = socket(AF_INET, SOCK_STREAM, 0);
	struct sockaddr_in dst = { .sin_family = AF_INET, .sin_port = htons(port) };
	inet_pton(AF_INET, "127.0.0.1", &dst.sin_addr);
	if (connect(fd, (struct sockaddr *)&dst, sizeof(dst)) != 0) {
		close(fd);
		return -1;
	}
	return fd;
}

typedef struct {
	fwd_t *dev;
	const rra_write_policy_t *policy;
	bool started;
} tcp_runner_t;

static rra_status_t tcp_activate(void *ctx)
{
	tcp_runner_t *r = ctx;
	int cmd = dial(TEST_PORT);
	int data = dial(TEST_PORT);
	assert(cmd >= 0 && data >= 0);
	fwd_start(r->dev, cmd, data);
	r->started = true;
	return RRA_OK;
}

static rra_status_t tcp_run(void *ctx, const rra_read_plan_t *plan, rra_session_body_fn body, void *body_ctx,
	rra_transaction_report_t *report)
{
	tcp_runner_t *r = ctx;
	rra_endpoint_t ep = { .local_ip = "127.0.0.1", .device_ip = "127.0.0.1", .port = TEST_PORT, .accept_timeout_ms = 1000,
		.io_timeout_ms = 2000, .write_policy = r->policy };
	r->started = false;
	rra_status_t st = rra_transaction_run_body(&ep, tcp_activate, r, plan, body, body_ctx, report);
	if (r->started)
		fwd_join(r->dev);
	return st;
}

static rra_status_t body_counts(void *ctx, rra_session_t *s, rra_read_report_t *read)
{
	(void)read;
	*(int *)ctx += 1;
	/* an attempt to write from a body on a read-only transaction */
	return rra_write_mark_unchanged(s, FWD_FILE_TYPE, 0x01001d3c);
}

static void test_through_transaction(void)
{
	static fwd_t dev;
	rra_selftest_report_t rep;
	device_like_hardware(&dev);
	tcp_runner_t run = { .dev = &dev, .policy = &ALL };
	assert(rra_write_selftest(tcp_run, &run, &ST_DEFAULT, &rep) == RRA_OK);
	assert(rep.failed == 0 && rep.sessions_run == 5 && rep.removal_confirmed && dev.sessions == 5 && dev.count == 3 &&
		originals_intact(&dev) && dev.puts_new == 1 && dev.deletes == 1);

	/* endpoint.write_policy == NULL: the transaction's session is read-only, a body cannot write */
	tcp_runner_t ro = { .dev = &dev, .policy = NULL };
	rra_stream_request_t stream = { .datastore = "File" };
	rra_read_plan_t plan;
	rra_read_plan_default(&plan);
	plan.streams = &stream;
	plan.stream_count = 1;
	plan.notify_idle_ms = 100;
	rra_transaction_report_t tx;
	int calls = 0;
	size_t acks = dev.acks;
	assert(tcp_run(&ro, &plan, body_counts, &calls, &tx) == RRA_ERR_READ_ONLY);
	assert(calls == 1 && tx.stage == RRA_TX_BODY && tx.read.counters.refused_by_gate == 1 && tx.read.counters.acks_sent == 0 &&
		dev.acks == acks);
	rra_transaction_report_free(&tx);

	/* no body: identical to the read-only transaction (and the body is not required) */
	assert(tcp_run(&run, &plan, NULL, NULL, &tx) == RRA_OK && tx.stage == RRA_TX_DONE && tx.read.streams[0].changed == 3);
	rra_transaction_report_free(&tx);

	/* ack-only policy reaches the session through the endpoint */
	rra_write_policy_t ack_only = { .allow_ack = true };
	tcp_runner_t ar = { .dev = &dev, .policy = &ack_only };
	calls = 0;
	assert(tcp_run(&ar, &plan, body_counts, &calls, &tx) == RRA_OK && tx.stage == RRA_TX_DONE && tx.read.counters.acks_sent == 1);
	rra_transaction_report_free(&tx);
	assert(dev.acks == acks + 1 && !fwd_find(&dev, 0x01001d3c)->changed);
	fwd_free(&dev);
	printf("ok: the write policy travels endpoint -> session through the real listener; no policy means a body cannot write\n");
}

int main(void)
{
	test_ack_experiment();
	test_selftest_happy();
	test_selftest_device_variants();
	test_selftest_cancel();
	test_selftest_failures();
	test_through_transaction();
	return 0;
}
