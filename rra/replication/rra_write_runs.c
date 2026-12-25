/* SPDX-License-Identifier: MIT */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "rra_write_runs.h"
#include "rra_file_object.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static void pause_ms(int ms)
{
	if (ms <= 0)
		return;
	struct timespec ts = { .tv_sec = ms / 1000, .tv_nsec = (long)(ms % 1000) * 1000000L };
	nanosleep(&ts, NULL);
}

/* The id's row in a stream report; "present" means listed and not reported deleted. */
static bool find_id(const rra_stream_report_t *sr, uint32_t id, rra_id_state_t *state)
{
	for (size_t i = 0; i < sr->object_count; i++) {
		if (sr->objects[i].object_id != id || sr->objects[i].state == RRA_ID_DELETED)
			continue;
		if (state)
			*state = sr->objects[i].state;
		return true;
	}
	return false;
}

static void copy_tx_error(char *out, size_t out_size, const char *what, rra_status_t st,
	const rra_transaction_report_t *tx)
{
	if (out[0])
		return; /* a body already explained the failure */
	snprintf(out, out_size, "%s: %s (%s)", what, tx->read.error[0] ? tx->read.error : rra_status_str(st),
		rra_tx_stage_str(tx->stage));
}

static void plan_for(rra_read_plan_t *plan, rra_stream_request_t *stream, const char *datastore, int idle_ms)
{
	rra_read_plan_default(plan);
	stream->datastore = datastore;
	stream->fetch_objects = false;
	stream->max_objects = 0;
	plan->streams = stream;
	plan->stream_count = 1;
	if (idle_ms > 0)
		plan->notify_idle_ms = idle_ms;
}

/* ---------------- acknowledgement experiment ---------------- */

const char *rra_ack_verdict_str(rra_ack_verdict_t v)
{
	switch (v) {
	case RRA_ACK_NOTHING_TO_SHOW: return "nothing to show (no acknowledged object was \"changed\" beforehand)";
	case RRA_ACK_CLEARED: return "CLEARED: every acknowledged object is \"unchanged\" in the next session";
	case RRA_ACK_NOT_CLEARED: return "NOT CLEARED: the acknowledged objects are still \"changed\" in the next session";
	case RRA_ACK_PARTLY_CLEARED: return "PARTLY CLEARED: some acknowledged objects are \"unchanged\" now, some are not";
	}
	return "?";
}

void rra_ack_report_free(rra_ack_report_t *report)
{
	if (!report)
		return;
	free(report->rows);
	memset(report, 0, sizeof(*report));
}

struct ack_ctx {
	const rra_ack_options_t *opt;
	rra_ack_report_t *rep;
	int session;
};

static rra_status_t ack_fail(rra_ack_report_t *rep, rra_status_t st, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(rep->error, sizeof(rep->error), fmt, ap);
	va_end(ap);
	return st;
}

static rra_status_t ack_body(void *ctx, rra_session_t *s, rra_read_report_t *read)
{
	struct ack_ctx *a = ctx;
	rra_ack_report_t *rep = a->rep;
	const rra_ack_options_t *opt = a->opt;
	const rra_stream_report_t *sr = &read->streams[0];

	if (a->session == 2) {
		for (size_t i = 0; i < rep->row_count; i++) {
			rra_ack_row_t *row = &rep->rows[i];
			row->listed_after = find_id(sr, row->id, &row->after);
			if (!row->acked || row->before != RRA_ID_CHANGED)
				continue;
			if (!row->listed_after)
				rep->not_listed_after++;
			else if (row->after == RRA_ID_UNCHANGED)
				rep->cleared++;
			else
				rep->still_changed++;
		}
		for (size_t k = 0; k < sr->object_count; k++) {
			bool known = false;
			for (size_t i = 0; i < rep->row_count; i++)
				if (rep->rows[i].id == sr->objects[k].object_id)
					known = true;
			if (!known)
				rep->new_ids_after++;
		}
		return RRA_OK;
	}

	rep->type_id = sr->type.id;
	if (sr->object_count) {
		rep->rows = calloc(sr->object_count, sizeof(*rep->rows));
		if (!rep->rows)
			return ack_fail(rep, RRA_ERR_NOMEM, "out of memory");
	}
	rep->row_count = sr->object_count;
	for (size_t i = 0; i < sr->object_count; i++) {
		rep->rows[i].id = sr->objects[i].object_id;
		rep->rows[i].before = sr->objects[i].state;
		if (opt->id_count == 0)
			rep->rows[i].selected = sr->objects[i].state == RRA_ID_CHANGED;
	}
	/* Explicit ids: every one must be an object the device listed. Checked in
	 * full before anything is sent. */
	for (size_t k = 0; k < opt->id_count; k++) {
		bool found = false;
		for (size_t i = 0; i < rep->row_count; i++)
			if (rep->rows[i].id == opt->ids[k] && rep->rows[i].before != RRA_ID_DELETED) {
				rep->rows[i].selected = true;
				found = true;
			}
		if (!found)
			return ack_fail(rep, RRA_ERR_NOT_FOUND,
				"object id 0x%08x is not in the device's \"%s\" inventory; nothing was sent", opt->ids[k],
				sr->datastore);
	}
	for (size_t i = 0; i < rep->row_count; i++)
		if (rep->rows[i].selected)
			rep->selected++;

	unsigned errors_before = read->inventory.error_messages, neg_before = read->inventory.negotiation_messages;
	for (size_t i = 0; i < rep->row_count; i++) {
		rra_ack_row_t *row = &rep->rows[i];
		if (!row->selected)
			continue;
		if (opt->fetch_first) {
			uint8_t *payload = NULL;
			size_t len = 0;
			rra_status_t st = rra_write_fetch_object(s, &read->inventory, rep->type_id, row->id, &payload, &len, NULL,
				NULL);
			free(payload);
			if (st != RRA_OK)
				return ack_fail(rep, st, "fetching object 0x%08x before acknowledging it: %s", row->id,
					rra_status_str(st));
			row->fetched = true;
		}
		rra_status_t st = rra_write_mark_unchanged(s, rep->type_id, row->id);
		if (st != RRA_OK)
			return ack_fail(rep, st, "acknowledging object 0x%08x: %s", row->id, rra_status_str(st));
		row->acked = true;
		rep->acked++;
		if (row->before == RRA_ID_CHANGED)
			rep->changed_before++;
	}
	rra_status_t st = rra_pump_events(s, &read->inventory, opt->settle_ms > 0 ? opt->settle_ms : 1000, 10000, NULL);
	rep->device_errors_after_ack = read->inventory.error_messages - errors_before;
	rep->last_error = read->inventory.last_error;
	rep->negotiations_after_ack = read->inventory.negotiation_messages - neg_before;
	rep->last_negotiation = read->inventory.last_negotiation;
	rep->counters_ack_session = s->counters;
	if (st != RRA_OK)
		return ack_fail(rep, st, "listening for the device's reaction to the acknowledgements: %s", rra_status_str(st));
	return RRA_OK;
}

rra_status_t rra_ack_experiment(rra_tx_runner_fn run, void *runner_ctx, const rra_ack_options_t *opt,
	rra_ack_report_t *rep)
{
	if (!rep)
		return RRA_ERR_ARG;
	memset(rep, 0, sizeof(*rep));
	if (!run || !opt || !opt->datastore || (opt->id_count && !opt->ids))
		return rep->status = RRA_ERR_ARG;

	struct ack_ctx a = { .opt = opt, .rep = rep };
	rra_read_plan_t plan;
	rra_stream_request_t stream;
	plan_for(&plan, &stream, opt->datastore, opt->notify_idle_ms);

	for (a.session = 1; a.session <= 2; a.session++) {
		if (a.session == 2) {
			if (rep->acked == 0)
				break; /* nothing was sent; a second session would show nothing */
			pause_ms(opt->pause_ms > 0 ? opt->pause_ms : 2000);
		}
		rra_transaction_report_t tx;
		rra_status_t st = run(runner_ctx, &plan, ack_body, &a, &tx);
		if (st != RRA_OK)
			copy_tx_error(rep->error, sizeof(rep->error), a.session == 1 ? "acknowledgement session" : "check session", st,
				&tx);
		rra_transaction_report_free(&tx);
		if (st != RRA_OK)
			return rep->status = st;
		rep->sessions_completed = a.session;
	}

	if (rep->changed_before == 0 || rep->sessions_completed < 2)
		rep->verdict = RRA_ACK_NOTHING_TO_SHOW;
	else if (rep->cleared == rep->changed_before)
		rep->verdict = RRA_ACK_CLEARED;
	else if (rep->cleared == 0)
		rep->verdict = RRA_ACK_NOT_CLEARED;
	else
		rep->verdict = RRA_ACK_PARTLY_CLEARED;
	return rep->status = RRA_OK;
}

/* ---------------- scratch-object self-test ---------------- */

enum { ST_CREATE = 1, ST_VERIFY_ACK, ST_ACKCHECK_UPDATE, ST_VERIFY_DELETE, ST_CONFIRM };

struct st_ctx {
	const rra_selftest_options_t *opt;
	rra_selftest_report_t *rep;
	int stage;
	uint32_t *base_ids;
	rra_id_state_t *base_states;
	size_t base_count;
	uint8_t *v1, *v2;
	size_t v1_len, v2_len;
	uint32_t owned[2]; /* ids the device assigned to THIS run's object */
	bool owned_deleted[2];
	size_t owned_count;
	bool abort;        /* skip the remaining positive steps, go straight to cleanup */
	int settle_ms;
};

static void announce(struct st_ctx *c, uint32_t id)
{
	if (c->opt->on_object)
		c->opt->on_object(c->opt->on_object_ctx, id, c->rep->scratch_name);
}

static void check(rra_selftest_report_t *rep, rra_check_result_t result, const char *name, const char *fmt, ...)
{
	if (result == RRA_CHECK_PASS)
		rep->passed++;
	else if (result == RRA_CHECK_FAIL)
		rep->failed++;
	if (rep->check_count == RRA_SELFTEST_MAX_CHECKS)
		return;
	rra_check_t *c = &rep->checks[rep->check_count++];
	c->result = result;
	snprintf(c->name, sizeof(c->name), "%s", name);
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(c->detail, sizeof(c->detail), fmt, ap);
	va_end(ap);
}

static bool is_owned(const struct st_ctx *c, uint32_t id)
{
	for (size_t i = 0; i < c->owned_count; i++)
		if (c->owned[i] == id)
			return true;
	return false;
}

static bool in_baseline(const struct st_ctx *c, uint32_t id)
{
	for (size_t i = 0; i < c->base_count; i++)
		if (c->base_ids[i] == id)
			return true;
	return false;
}

/* Every object that existed before the test must still be listed. */
static void check_baseline(struct st_ctx *c, const rra_stream_report_t *sr, const char *name, bool compare_states)
{
	size_t missing = 0, state_changes = 0, extra = 0;
	uint32_t first_missing = 0;
	for (size_t i = 0; i < c->base_count; i++) {
		rra_id_state_t now;
		if (!find_id(sr, c->base_ids[i], &now)) {
			if (!missing++)
				first_missing = c->base_ids[i];
		} else if (now != c->base_states[i]) {
			state_changes++;
		}
	}
	for (size_t k = 0; k < sr->object_count; k++)
		if (sr->objects[k].state != RRA_ID_DELETED && !in_baseline(c, sr->objects[k].object_id) &&
			!is_owned(c, sr->objects[k].object_id))
			extra++;
	if (missing) {
		check(c->rep, RRA_CHECK_FAIL, name, "%zu of the %zu object(s) that existed before the test are no longer listed (first: 0x%08x)",
			missing, c->base_count, first_missing);
		c->abort = true;
	} else {
		check(c->rep, RRA_CHECK_PASS, name, "all %zu object(s) that existed before the test are still listed", c->base_count);
	}
	if (compare_states && state_changes)
		check(c->rep, RRA_CHECK_INFO, "pre-existing object states", "%zu pre-existing object(s) changed state (changed/unchanged) during the test",
			state_changes);
	if (extra)
		check(c->rep, RRA_CHECK_INFO, "unrelated new objects", "%zu object(s) appeared that this test did not create (left alone)", extra);
}

static void settle(struct st_ctx *c, rra_session_t *s, rra_read_report_t *read, const char *after_what)
{
	unsigned errors_before = read->inventory.error_messages;
	rra_status_t st = rra_pump_events(s, &read->inventory, c->settle_ms, 10000, NULL);
	if (st != RRA_OK)
		check(c->rep, RRA_CHECK_INFO, "device reaction", "listening after the %s ended with: %s", after_what, rra_status_str(st));
	if (read->inventory.error_messages != errors_before)
		check(c->rep, RRA_CHECK_FAIL, "device reaction", "the device sent an error (0x6E) after the %s: object 0x%08x, hresult 0x%08x",
			after_what, read->inventory.last_error.object_id, read->inventory.last_error.hresult);
}

/* Reads the scratch object back and compares it byte for byte. */
static void verify_content(struct st_ctx *c, rra_session_t *s, rra_read_report_t *read, uint32_t type_id, uint32_t id,
	const uint8_t *expect, size_t expect_len, const char *name, int version)
{
	const rra_selftest_object_t *obj = c->opt->object;
	uint8_t *payload = NULL;
	size_t len = 0;
	rra_error_packet_t err;
	memset(&err, 0, sizeof(err));
	rra_status_t st = rra_write_fetch_object(s, &read->inventory, type_id, id, &payload, &len, NULL, &err);
	if (st != RRA_OK) {
		check(c->rep, RRA_CHECK_FAIL, name, "reading object 0x%08x back failed: %s%s", id, rra_status_str(st),
			st == RRA_ERR_DEVICE ? " (device 0x6E)" : "");
		c->abort = true;
	} else if (obj && (len != expect_len || memcmp(payload, expect, len) != 0)) {
		char detail[200] = "";
		bool same = obj->equivalent && obj->equivalent(obj->ctx, version, payload, len, expect, expect_len, detail, sizeof(detail));
		if (same) {
			check(c->rep, RRA_CHECK_PASS, name, "object 0x%08x: %zu byte(s) read back, %zu written; %s", id, len, expect_len,
				detail[0] ? detail : "equivalent");
		} else {
			check(c->rep, RRA_CHECK_FAIL, name, "object 0x%08x: %zu byte(s) read back, %zu written; %s", id, len, expect_len,
				detail[0] ? detail : "content differs");
			c->abort = true;
		}
	} else if (len != expect_len || memcmp(payload, expect, len) != 0) {
		/* Not byte-identical. If only the leading attributes word differs (the
		 * device owning that word would be unsurprising), the file itself made
		 * the round trip: report the difference, do not fail. */
		rra_file_object_t got, want;
		if (rra_file_object_decode(payload, len, &got) == RRA_OK && rra_file_object_decode(expect, expect_len, &want) == RRA_OK &&
			strcmp(got.path, want.path) == 0 && got.content_length == want.content_length &&
			memcmp(got.content, want.content, got.content_length) == 0) {
			check(c->rep, RRA_CHECK_PASS, name,
				"object 0x%08x: name and %zu content byte(s) identical; attributes word came back 0x%08x (0x%08x was written)", id,
				got.content_length, got.attributes, want.attributes);
		} else {
			check(c->rep, RRA_CHECK_FAIL, name, "object 0x%08x read back as %zu byte(s), %zu were written, content %s", id, len,
				expect_len, len == expect_len ? "differs" : "length differs");
			c->abort = true;
		}
	} else {
		check(c->rep, RRA_CHECK_PASS, name, "object 0x%08x read back identical to what was written (%zu bytes)", id, len);
	}
	if (st == RRA_OK && obj && obj->on_readback)
		obj->on_readback(obj->ctx, version, payload, len);
	if (st == RRA_OK && obj && obj->make_update && version == 1 && !c->abort) {
		uint8_t *v2 = NULL;
		size_t v2_len = 0;
		rra_status_t ms = obj->make_update(obj->ctx, payload, len, &v2, &v2_len);
		if (ms != RRA_OK || !v2 || !v2_len) {
			check(c->rep, RRA_CHECK_FAIL, "build the update", "no update payload could be built on the object the device returned: %s",
				rra_status_str(ms != RRA_OK ? ms : RRA_ERR_ARG));
			free(v2);
			c->abort = true;
		} else {
			free(c->v2);
			c->v2 = v2;
			c->v2_len = v2_len;
		}
	}
	free(payload);
}

static rra_status_t st_create(struct st_ctx *c, rra_session_t *s, rra_read_report_t *read)
{
	rra_selftest_report_t *rep = c->rep;
	const rra_stream_report_t *sr = &read->streams[0];

	size_t n = 0;
	for (size_t i = 0; i < sr->object_count; i++)
		if (sr->objects[i].state != RRA_ID_DELETED)
			n++;
	if (n) {
		c->base_ids = calloc(n, sizeof(*c->base_ids));
		c->base_states = calloc(n, sizeof(*c->base_states));
		if (!c->base_ids || !c->base_states)
			return RRA_ERR_NOMEM;
		for (size_t i = 0; i < sr->object_count; i++)
			if (sr->objects[i].state != RRA_ID_DELETED) {
				c->base_ids[c->base_count] = sr->objects[i].object_id;
				c->base_states[c->base_count++] = sr->objects[i].state;
			}
	}
	check(rep, RRA_CHECK_INFO, "baseline", sr->inventory_received
		? "\"%s\" (type 0x%08x) lists %zu object(s) before the test"
		: "\"%s\" (type 0x%08x): the device sent no id list (%zu objects known; an empty datastore may look like this)",
		sr->datastore, sr->type.id, c->base_count);

	rra_status_t st = rra_write_put_object(s, &read->inventory, sr->type.id, 0, RRA_OBJECT_FLAG_NEW, c->v1, c->v1_len,
		&rep->put_new);
	if (st != RRA_OK) {
		check(rep, RRA_CHECK_FAIL, "create scratch object", "%s", rep->put_new.detail[0] ? rep->put_new.detail : rra_status_str(st));
		c->abort = true;
		if (rep->put_new.negotiation_received && rep->put_new.negotiation.old_id == 0 && rep->put_new.new_id != 0 &&
			rep->put_new.new_id != RRA_OBJECT_ID_STOP && !in_baseline(c, rep->put_new.new_id)) {
			/* the device did create it; only the tail of the exchange failed */
			c->owned[c->owned_count++] = rep->put_new.new_id;
			rep->created = true;
			rep->created_id = rep->current_id = rep->put_new.new_id;
			announce(c, rep->put_new.new_id);
		} else if (rep->put_new.data_sent) {
			rep->cleanup_needed = true; /* sent, but no id to delete it by */
		}
		/* a device error leaves the session usable; anything else does not */
		return st == RRA_ERR_DEVICE ? RRA_OK : st;
	}
	uint32_t id = rep->put_new.new_id;
	if (id == 0 || id == RRA_OBJECT_ID_STOP || in_baseline(c, id)) {
		check(rep, RRA_CHECK_FAIL, "create scratch object",
			"the device answered id 0x%08x, which %s; this run will not update or delete it", id,
			in_baseline(c, id) ? "already existed before the write" : "is not a usable object id");
		c->abort = true;
		rep->cleanup_needed = true;
		return RRA_OK;
	}
	c->owned[c->owned_count++] = id;
	rep->created = true;
	rep->created_id = rep->current_id = id;
	announce(c, id);
	check(rep, RRA_CHECK_PASS, "create scratch object", "\"%s\" written as a new object (%zu bytes); device assigned id 0x%08x",
		rep->scratch_name, c->v1_len, id);
	check(rep, RRA_CHECK_INFO, "create: device answers",
		"0x65 flags 0x%08x (%s); id confirmation %s; reply to 0x6F/6: %u byte(s)", rep->put_new.negotiation.flags,
		rep->put_new.flags_as_expected ? "as librra expects" : "librra expects 2 or 0x40",
		rep->put_new.id_confirm_sent ? "sent" : "not needed", rep->put_new.put_done_reply_size);
	settle(c, s, read, "create");
	return RRA_OK;
}

static rra_status_t st_verify_ack(struct st_ctx *c, rra_session_t *s, rra_read_report_t *read)
{
	rra_selftest_report_t *rep = c->rep;
	const rra_stream_report_t *sr = &read->streams[0];
	uint32_t id = rep->created_id;

	rep->have_state_after_put = find_id(sr, id, &rep->state_after_put);
	if (!rep->have_state_after_put) {
		check(rep, RRA_CHECK_FAIL, "scratch object listed", "id 0x%08x is not in the inventory of a new session", id);
		c->abort = true;
		return RRA_OK;
	}
	check(rep, RRA_CHECK_PASS, "scratch object listed", "id 0x%08x is in the inventory of a new session, reported as %s", id,
		rra_id_state_str(rep->state_after_put));
	verify_content(c, s, read, sr->type.id, id, c->v1, c->v1_len, "read back after create", 1);
	check_baseline(c, sr, "pre-existing objects after create", false);
	if (c->abort)
		return RRA_OK;

	rra_status_t st = rra_write_mark_unchanged(s, sr->type.id, id);
	if (st != RRA_OK) {
		check(rep, RRA_CHECK_FAIL, "acknowledge scratch object", "sending the acknowledgement failed: %s", rra_status_str(st));
		c->abort = true;
		return st;
	}
	check(rep, RRA_CHECK_PASS, "acknowledge scratch object", "0x65 (mark unchanged) sent for id 0x%08x", id);
	settle(c, s, read, "acknowledgement");
	return RRA_OK;
}

static rra_status_t st_ackcheck_update(struct st_ctx *c, rra_session_t *s, rra_read_report_t *read)
{
	rra_selftest_report_t *rep = c->rep;
	const rra_stream_report_t *sr = &read->streams[0];
	uint32_t id = rep->created_id;

	rep->have_state_after_ack = find_id(sr, id, &rep->state_after_ack);
	if (!rep->have_state_after_ack) {
		check(rep, RRA_CHECK_FAIL, "scratch object after acknowledgement", "id 0x%08x is no longer listed", id);
		c->abort = true;
		return RRA_OK;
	}
	if (rep->state_after_put != RRA_ID_CHANGED) {
		rep->ack_verdict = RRA_ACK_NOTHING_TO_SHOW;
		check(rep, RRA_CHECK_INFO, "does the acknowledgement clear \"changed\"",
			"INCONCLUSIVE here: the object was already \"%s\" before it was acknowledged (now \"%s\"). Use `rra-write ack` on a changed object.",
			rra_id_state_str(rep->state_after_put), rra_id_state_str(rep->state_after_ack));
	} else if (rep->state_after_ack == RRA_ID_UNCHANGED) {
		rep->ack_verdict = RRA_ACK_CLEARED;
		check(rep, RRA_CHECK_PASS, "does the acknowledgement clear \"changed\"",
			"YES: the object was \"changed\" before the acknowledgement and is \"unchanged\" in the next session");
	} else {
		rep->ack_verdict = RRA_ACK_NOT_CLEARED;
		check(rep, RRA_CHECK_INFO, "does the acknowledgement clear \"changed\"",
			"FINDING: NO. The object was \"changed\", was acknowledged, and is still \"changed\" in the next session");
	}

	rra_status_t st = rra_write_put_object(s, &read->inventory, sr->type.id, id, RRA_OBJECT_FLAG_UPDATE, c->v2, c->v2_len,
		&rep->put_update);
	if (st != RRA_OK) {
		check(rep, RRA_CHECK_FAIL, "update scratch object", "%s", rep->put_update.detail[0] ? rep->put_update.detail : rra_status_str(st));
		c->abort = true;
		return st == RRA_ERR_DEVICE ? RRA_OK : st;
	}
	uint32_t new_id = rep->put_update.new_id;
	if (new_id != id) {
		if (new_id == 0 || new_id == RRA_OBJECT_ID_STOP || in_baseline(c, new_id)) {
			check(rep, RRA_CHECK_FAIL, "update scratch object",
				"the device re-numbered the object to 0x%08x, which is not an id this run may touch", new_id);
			c->abort = true;
			return RRA_OK;
		}
		c->owned[c->owned_count++] = new_id;
		announce(c, new_id);
		rep->current_id = new_id;
	}
	check(rep, RRA_CHECK_PASS, "update scratch object", "id 0x%08x rewritten with %zu bytes (%zu chunks); device answered id 0x%08x%s",
		id, c->v2_len, (c->v2_len + RRA_CHUNK_NOMINAL_MAX - 1) / RRA_CHUNK_NOMINAL_MAX, new_id,
		new_id != id ? " (RE-NUMBERED)" : "");
	check(rep, RRA_CHECK_INFO, "update: device answers", "0x65 flags 0x%08x (%s); reply to 0x6F/6: %u byte(s)",
		rep->put_update.negotiation.flags, rep->put_update.flags_as_expected ? "as librra expects" : "librra expects 2 or 0x40",
		rep->put_update.put_done_reply_size);
	settle(c, s, read, "update");
	return RRA_OK;
}

static rra_status_t st_verify_delete(struct st_ctx *c, rra_session_t *s, rra_read_report_t *read)
{
	rra_selftest_report_t *rep = c->rep;
	const rra_stream_report_t *sr = &read->streams[0];

	if (!c->abort) {
		uint32_t id = rep->current_id;
		rep->have_state_after_update = find_id(sr, id, &rep->state_after_update);
		if (!rep->have_state_after_update) {
			check(rep, RRA_CHECK_FAIL, "scratch object after update", "id 0x%08x is not in the inventory of a new session", id);
		} else {
			check(rep, RRA_CHECK_INFO, "scratch object after update", "id 0x%08x is reported as %s after a host update", id,
				rra_id_state_str(rep->state_after_update));
			verify_content(c, s, read, sr->type.id, id, c->v2, c->v2_len, "read back after update", 2);
		}
		if (c->owned_count == 2)
			check(rep, RRA_CHECK_INFO, "old id after re-numbering", "the id before the update (0x%08x) is %s", c->owned[0],
				find_id(sr, c->owned[0], NULL) ? "STILL listed (will be deleted too)" : "no longer listed");
		check_baseline(c, sr, "pre-existing objects after update", false);
	}

	/* Cleanup runs whatever happened above. Only ids the device assigned to
	 * this run's own object, and only while the device still lists them. */
	rra_status_t result = RRA_OK;
	for (size_t i = 0; i < c->owned_count; i++) {
		uint32_t id = c->owned[i];
		if (!find_id(sr, id, NULL)) {
			if (i == c->owned_count - 1)
				check(rep, RRA_CHECK_INFO, "delete scratch object", "id 0x%08x is not listed; no delete was sent for it", id);
			continue;
		}
		rra_delete_result_t del;
		rra_status_t st = rra_write_delete_object(s, &read->inventory, sr->type.id, id, &del);
		if (i == c->owned_count - 1 || st != RRA_OK)
			rep->deletion = del;
		if (st != RRA_OK) {
			check(rep, RRA_CHECK_FAIL, "delete scratch object", "id 0x%08x: %s", id, del.detail[0] ? del.detail : rra_status_str(st));
			if (st != RRA_ERR_DEVICE && st != RRA_ERR_VERIFY) {
				result = st;
				break;
			}
			continue;
		}
		c->owned_deleted[i] = true;
		check(rep, RRA_CHECK_PASS, "delete scratch object", "id 0x%08x: device answered 0x65 flags 0x%08x (%s)", id, del.reply.flags,
			del.flags_as_expected ? "as librra expects" : "librra expects 0x80000001");
	}
	if (result == RRA_OK)
		settle(c, s, read, "delete");
	return result;
}

static rra_status_t st_confirm(struct st_ctx *c, rra_read_report_t *read)
{
	rra_selftest_report_t *rep = c->rep;
	const rra_stream_report_t *sr = &read->streams[0];
	size_t still = 0;
	for (size_t i = 0; i < c->owned_count; i++)
		if (find_id(sr, c->owned[i], NULL))
			still++;
	if (still) {
		check(rep, RRA_CHECK_FAIL, "scratch object removed", "the scratch object (id 0x%08x) is STILL listed after the delete",
			rep->current_id);
	} else {
		rep->removal_confirmed = true;
		check(rep, RRA_CHECK_PASS, "scratch object removed", "a new session no longer lists the scratch object");
	}
	check_baseline(c, sr, "pre-existing objects at the end", true);
	return RRA_OK;
}

static rra_status_t st_body(void *ctx, rra_session_t *s, rra_read_report_t *read)
{
	struct st_ctx *c = ctx;
	switch (c->stage) {
	case ST_CREATE: return st_create(c, s, read);
	case ST_VERIFY_ACK: return st_verify_ack(c, s, read);
	case ST_ACKCHECK_UPDATE: return st_ackcheck_update(c, s, read);
	case ST_VERIFY_DELETE: return st_verify_delete(c, s, read);
	case ST_CONFIRM: return st_confirm(c, read);
	}
	return RRA_ERR_ARG;
}

static const char *stage_name(int stage)
{
	switch (stage) {
	case ST_CREATE: return "session 1 (create)";
	case ST_VERIFY_ACK: return "session 2 (read back, acknowledge)";
	case ST_ACKCHECK_UPDATE: return "session 3 (check acknowledgement, update)";
	case ST_VERIFY_DELETE: return "session 4 (read back, delete)";
	case ST_CONFIRM: return "session 5 (confirm removal)";
	}
	return "?";
}

rra_status_t rra_write_selftest(rra_tx_runner_fn run, void *runner_ctx, const rra_selftest_options_t *opt,
	rra_selftest_report_t *rep)
{
	if (!rep)
		return RRA_ERR_ARG;
	memset(rep, 0, sizeof(*rep));
	if (!run || !opt)
		return rep->status = RRA_ERR_ARG;
	const char *datastore = opt->datastore ? opt->datastore : "File";

	struct st_ctx c;
	memset(&c, 0, sizeof(c));
	c.opt = opt;
	c.rep = rep;
	c.settle_ms = opt->settle_ms > 0 ? opt->settle_ms : 1000;
	rra_status_t st = RRA_OK;
	if (opt->object) {
		/* caller-supplied scratch object (copied: the self-test owns v1/v2) */
		const rra_selftest_object_t *obj = opt->object;
		snprintf(rep->scratch_name, sizeof(rep->scratch_name), "%s", obj->label ? obj->label : "scratch object");
		if (!obj->v1 || !obj->v1_len || (!obj->make_update && (!obj->v2 || !obj->v2_len))) {
			snprintf(rep->error, sizeof(rep->error), "the scratch object has no payload");
			return rep->status = RRA_ERR_ARG;
		}
		c.v1 = malloc(obj->v1_len);
		c.v1_len = obj->v1_len;
		if (c.v1)
			memcpy(c.v1, obj->v1, obj->v1_len);
		if (!obj->make_update) {
			c.v2 = malloc(obj->v2_len);
			c.v2_len = obj->v2_len;
			if (c.v2)
				memcpy(c.v2, obj->v2, obj->v2_len);
		}
		if (!c.v1 || (!obj->make_update && !c.v2)) {
			free(c.v1);
			free(c.v2);
			return rep->status = RRA_ERR_NOMEM;
		}
	} else {
		snprintf(rep->scratch_name, sizeof(rep->scratch_name), "syncd-selftest-%08x.txt", opt->nonce);

		/* Version 1 fits one chunk (the framing the device itself was seen to use
		 * for a final chunk). Version 2 is longer than one chunk on purpose: it
		 * exercises librra's non-final chunk markers, which are unverified. */
		char text1[128];
		int n1 = snprintf(text1, sizeof(text1), "syncd RRA write self-test, version 1, nonce %08x\r\n", opt->nonce);
		size_t text2_len = 5000 + (opt->nonce % 3); /* crosses the 4096-byte chunk size; varies the padding */
		char *text2 = malloc(text2_len);
		st = text2 ? RRA_OK : RRA_ERR_NOMEM;
		if (st == RRA_OK) {
			int head = snprintf(text2, text2_len, "syncd RRA write self-test, version 2, nonce %08x\r\n", opt->nonce);
			for (size_t i = (size_t)head; i < text2_len; i++)
				text2[i] = (i % 64 == 63) ? '\n' : (char)('a' + (i * 7 + opt->nonce) % 26);
			st = rra_file_object_encode(RRA_FILE_ATTR_FILE, rep->scratch_name, (const uint8_t *)text1, (size_t)n1, &c.v1,
				&c.v1_len);
		}
		if (st == RRA_OK)
			st = rra_file_object_encode(RRA_FILE_ATTR_FILE, rep->scratch_name, (const uint8_t *)text2, text2_len, &c.v2,
				&c.v2_len);
		free(text2);
		if (st != RRA_OK) {
			snprintf(rep->error, sizeof(rep->error), "building the scratch object: %s", rra_status_str(st));
			free(c.v1);
			free(c.v2);
			return rep->status = st;
		}

	}

	rra_read_plan_t plan;
	rra_stream_request_t stream;
	plan_for(&plan, &stream, datastore, opt->notify_idle_ms);

	rra_status_t transport = RRA_OK;
	for (c.stage = ST_CREATE; c.stage <= ST_CONFIRM; c.stage++) {
		if (opt->cancel && *opt->cancel && !rep->interrupted) {
			rep->interrupted = true;
			c.abort = true;
			check(rep, RRA_CHECK_INFO, "interrupted", "stopped on request before %s; going straight to cleanup",
				stage_name(c.stage));
			if (c.stage == ST_CREATE)
				break; /* nothing created yet */
		}
		if (c.abort && (c.stage == ST_VERIFY_ACK || c.stage == ST_ACKCHECK_UPDATE))
			continue;
		if (c.stage >= ST_VERIFY_DELETE && c.owned_count == 0)
			break; /* nothing of ours exists to delete or confirm */
		if (c.stage > ST_CREATE)
			pause_ms(opt->pause_ms > 0 ? opt->pause_ms : 2000);
		rra_transaction_report_t tx;
		st = run(runner_ctx, &plan, st_body, &c, &tx);
		rep->sessions_run++;
		if (st != RRA_OK) {
			char why[200] = "";
			copy_tx_error(why, sizeof(why), stage_name(c.stage), st, &tx);
			check(rep, RRA_CHECK_FAIL, "session", "%s", why);
			if (!rep->error[0])
				snprintf(rep->error, sizeof(rep->error), "%s", why);
			transport = st;
			c.abort = true;
		}
		rra_transaction_report_free(&tx);
		if (st != RRA_OK && c.stage >= ST_VERIFY_DELETE)
			break;
	}

	if (c.owned_count && !rep->removal_confirmed)
		rep->cleanup_needed = true;
	free(c.base_ids);
	free(c.base_states);
	free(c.v1);
	free(c.v2);
	if (rep->interrupted && rep->failed == 0 && transport == RRA_OK) {
		snprintf(rep->error, sizeof(rep->error), "interrupted before the test finished");
		return rep->status = RRA_ERR_VERIFY;
	}
	if (rep->failed == 0 && transport == RRA_OK)
		return rep->status = RRA_OK;
	return rep->status = (transport != RRA_OK) ? transport : RRA_ERR_VERIFY;
}
