/* SPDX-License-Identifier: MIT */
/*
 * test_pim_selftest.c — the PIM scratch-record self-test against the stateful
 * fake device of the RRA write tests (socketpairs, no ports).
 *
 * The fake stores whatever it is sent and hands it back, so this shows the
 * procedure and its checks work; it says nothing about what a real device
 * does with a PIM record. Knobs model the two behaviours that would matter:
 * a device that re-shapes the record, and one that damages it.
 */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "../pim_selftest.h"
#include "../../rra/tests/fake_write_device.h"
#include "../../rra/replication/rra_read.h"
#include "../../pim/pim_record.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>

static const rra_write_policy_t ALL = { true, true, true };

typedef struct {
	fwd_t *dev;
	const rra_write_policy_t *policy;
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

static void show(const pim_selftest_report_t *rep)
{
	for (size_t i = 0; i < rep->rra.check_count; i++)
		fprintf(stderr, "  [%d] %s: %s\n", (int)rep->rra.checks[i].result, rep->rra.checks[i].name, rep->rra.checks[i].detail);
}

static bool has_check(const pim_selftest_report_t *rep, const char *needle, rra_check_result_t result)
{
	for (size_t i = 0; i < rep->rra.check_count; i++)
		if (rep->rra.checks[i].result == result && strstr(rep->rra.checks[i].detail, needle))
			return true;
	return false;
}

static void run_kind(pim_kind_t kind)
{
	static fwd_t dev;
	memset(&dev, 0, sizeof(dev));
	dev.next_id = 0x0f002000;
	dev.store_type_name = pim_selftest_datastore(kind);
	/* two records that are there before the test and must survive it */
	fwd_add(&dev, 0x02001230, "pre-existing one", 16, false);
	fwd_add(&dev, 0x0200122f, "pre-existing two", 16, false);
	pair_runner_t run = { .dev = &dev, .policy = &ALL };
	pim_selftest_options_t opt = { .kind = kind, .nonce = 0x1234abcd, .notify_idle_ms = 200, .settle_ms = 30, .pause_ms = 10 };
	pim_selftest_report_t rep;
	rra_status_t st = pim_write_selftest(pair_run, &run, &opt, &rep);
	if (st != RRA_OK)
		show(&rep);
	assert(st == RRA_OK && rep.rra.failed == 0 && rep.rra.sessions_run == 5 && run.runs == 5);
	assert(rep.rra.created && rep.rra.removal_confirmed && !rep.rra.cleanup_needed);
	assert(dev.puts_new == 1 && dev.puts_update == 1 && dev.deletes == 1 && dev.count == 2);
	assert(fwd_find(&dev, 0x02001230) && fwd_find(&dev, 0x0200122f));
	/* what came back is what was sent, both times, and the update was built on the read-back */
	assert(rep.back_v1 && rep.back_v1_len == rep.sent_v1_len && memcmp(rep.back_v1, rep.sent_v1, rep.sent_v1_len) == 0);
	assert(rep.sent_v2 && rep.back_v2 && rep.back_v2_len == rep.sent_v2_len && memcmp(rep.back_v2, rep.sent_v2, rep.sent_v2_len) == 0);
	assert(strstr(rep.rra.scratch_name, "Syncd selftest 1234abcd"));
	/* the update decodes to the edited text's content */
	pim_decode_options_t o = { .uid = "u" };
	pim_decoded_t d;
	assert(pim_decode(kind, rep.back_v2, rep.back_v2_len, &o, &d) == PIM_OK);
	assert(strstr(d.text, "edited"));
	if (kind == PIM_KIND_CONTACT)
		assert(strstr(d.text, "TEL;TYPE=WORK,VOICE:555-0102") && strstr(d.text, "TEL;TYPE=CELL:555-0103") && !strstr(d.text, "EMAIL"));
	else if (kind == PIM_KIND_APPOINTMENT)
		assert(strstr(d.text, "DTSTART:20270106T173000Z") && strstr(d.text, "DTEND:20270106T190000Z") &&
			!strstr(d.text, "LOCATION") && !strstr(d.text, "VALARM") && strstr(d.text, "CLASS:PRIVATE"));
	else
		assert(strstr(d.text, "STATUS:COMPLETED") && strstr(d.text, "COMPLETED:20270111T000000Z") &&
			strstr(d.text, "DUE;VALUE=DATE:20270112") && !strstr(d.text, "DTSTART") && strstr(d.text, "PRIORITY:5"));
	pim_decoded_free(&d);
	pim_selftest_report_free(&rep);
	fwd_free(&dev);
	printf("ok: %s scratch record created, read back, acknowledged, updated, read back, deleted\n", pim_kind_name(kind));
}

int main(void)
{
	run_kind(PIM_KIND_CONTACT);
	run_kind(PIM_KIND_APPOINTMENT);
	run_kind(PIM_KIND_TASK);

	/* a device that re-shapes the record (adds a property of its own): still a
	 * pass, reported as such, and the update keeps the device's property */
	{
		static fwd_t dev;
		memset(&dev, 0, sizeof(dev));
		dev.next_id = 0x0f002000;
		dev.store_type_name = "Task";
		dev.appends_property = true;
		pair_runner_t run = { .dev = &dev, .policy = &ALL };
		pim_selftest_options_t opt = { .kind = PIM_KIND_TASK, .nonce = 7, .notify_idle_ms = 200, .settle_ms = 30, .pause_ms = 10 };
		pim_selftest_report_t rep;
		rra_status_t st = pim_write_selftest(pair_run, &run, &opt, &rep);
		if (st != RRA_OK)
			show(&rep);
		assert(st == RRA_OK && has_check(&rep, "the device re-shaped the record", RRA_CHECK_PASS));
		assert(rep.back_v1_len == rep.sent_v1_len + 6);
		pim_record_t r;
		assert(pim_record_parse(rep.sent_v2, rep.sent_v2_len, &r) == PIM_OK && pim_record_find(&r, 0x7777));
		pim_record_free(&r);
		assert(dev.count == 0);
		pim_selftest_report_free(&rep);
		fwd_free(&dev);
		printf("ok: a device that adds its own property passes, and the update carries that property\n");
	}
	/* a device that damages the record: fails, and the scratch object is still removed */
	{
		static fwd_t dev;
		memset(&dev, 0, sizeof(dev));
		dev.next_id = 0x0f002000;
		dev.store_type_name = "Contact";
		dev.corrupt_stored_data = true;
		pair_runner_t run = { .dev = &dev, .policy = &ALL };
		pim_selftest_options_t opt = { .kind = PIM_KIND_CONTACT, .nonce = 8, .notify_idle_ms = 200, .settle_ms = 30, .pause_ms = 10 };
		pim_selftest_report_t rep;
		rra_status_t st = pim_write_selftest(pair_run, &run, &opt, &rep);
		assert(st == RRA_ERR_VERIFY && rep.rra.failed >= 1 && dev.puts_update == 0 && dev.count == 0 && !rep.rra.cleanup_needed);
		pim_selftest_report_free(&rep);
		fwd_free(&dev);
		printf("ok: a damaged read-back fails the run; nothing is updated and the scratch object is removed\n");
	}
	/* read-only policy: the gate refuses, nothing reaches the device */
	{
		static fwd_t dev;
		memset(&dev, 0, sizeof(dev));
		dev.next_id = 0x0f002000;
		dev.store_type_name = "Appointment";
		pair_runner_t run = { .dev = &dev, .policy = NULL };
		pim_selftest_options_t opt = { .kind = PIM_KIND_APPOINTMENT, .nonce = 9, .notify_idle_ms = 200, .settle_ms = 30, .pause_ms = 10 };
		pim_selftest_report_t rep;
		rra_status_t st = pim_write_selftest(pair_run, &run, &opt, &rep);
		assert(st != RRA_OK && dev.puts_new == 0 && dev.count == 0);
		pim_selftest_report_free(&rep);
		fwd_free(&dev);
		printf("ok: without a write policy nothing is written\n");
	}
	printf("test_pim_selftest: ok\n");
	return 0;
}
