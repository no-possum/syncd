/* SPDX-License-Identifier: MIT */
#include "rra_read.h"
#include "../wire/rra_io.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void rra_read_plan_default(rra_read_plan_t *plan)
{
	memset(plan, 0, sizeof(*plan));
	plan->notify_idle_ms = 3000;
	plan->notify_max_ms = 30000;
	plan->batch_size = 64;
}

const char *rra_object_result_str(rra_object_result_t r)
{
	switch (r) {
	case RRA_OBJ_NOT_REQUESTED: return "not requested";
	case RRA_OBJ_PERSISTED: return "persisted";
	case RRA_OBJ_RECEIVED: return "received (no sink)";
	case RRA_OBJ_SINK_FAILED: return "received, NOT persisted";
	case RRA_OBJ_DEVICE_ERROR: return "device error";
	case RRA_OBJ_MISSING: return "missing from device reply";
	}
	return "?";
}

const char *rra_stream_result_str(rra_stream_result_t r)
{
	switch (r) {
	case RRA_STREAM_OK: return "ok";
	case RRA_STREAM_TYPE_NOT_FOUND: return "datastore not found on device";
	case RRA_STREAM_NO_INVENTORY: return "device sent no id list for this datastore";
	case RRA_STREAM_INCOMPLETE: return "incomplete";
	case RRA_STREAM_ABORTED: return "aborted";
	}
	return "?";
}

const char *rra_read_stage_str(rra_read_stage_t stage)
{
	switch (stage) {
	case RRA_STAGE_NONE: return "not started";
	case RRA_STAGE_DISCOVER: return "datastore discovery";
	case RRA_STAGE_SUBSCRIBE: return "subscription";
	case RRA_STAGE_NOTIFICATIONS: return "notifications";
	case RRA_STAGE_RETRIEVE: return "object retrieval";
	case RRA_STAGE_DONE: return "done";
	}
	return "?";
}

void rra_read_report_free(rra_read_report_t *report)
{
	if (!report)
		return;
	rra_type_table_free(&report->types);
	rra_inventory_free(&report->inventory);
	for (size_t i = 0; i < report->stream_count; i++)
		free(report->streams[i].objects);
	free(report->streams);
	memset(report, 0, sizeof(*report));
}

static rra_status_t fail(rra_read_report_t *report, rra_status_t st, const char *what)
{
	report->status = st;
	snprintf(report->error, sizeof(report->error), "%s: %s", what, rra_status_str(st));
	return st;
}

static rra_object_report_t *find_object(rra_stream_report_t *sr, uint32_t id)
{
	for (size_t i = 0; i < sr->object_count; i++)
		if (sr->objects[i].object_id == id)
			return &sr->objects[i];
	return NULL;
}

/* Copies the type's inventory into the stream report (one row per reported id). */
static rra_status_t snapshot_inventory(rra_stream_report_t *sr, const rra_inventory_t *inv)
{
	const rra_type_inventory_t *ti = rra_inventory_type(inv, sr->type.id);
	if (!ti)
		return RRA_OK;
	sr->ids4_messages = ti->ids4_messages;
	sr->ids6_messages = ti->ids6_messages;
	sr->update_messages = ti->update_messages;
	sr->inventory_received = (ti->ids4_messages + ti->ids6_messages) > 0;
	sr->unchanged = rra_inventory_count_state(ti, RRA_ID_UNCHANGED);
	sr->changed = rra_inventory_count_state(ti, RRA_ID_CHANGED);
	sr->deleted = rra_inventory_count_state(ti, RRA_ID_DELETED);
	sr->inventory_matches_advertised_count = sr->inventory_received && (sr->unchanged + sr->changed == sr->type.count);
	if (ti->count) {
		sr->objects = calloc(ti->count, sizeof(*sr->objects));
		if (!sr->objects)
			return RRA_ERR_NOMEM;
		for (size_t i = 0; i < ti->count; i++) {
			sr->objects[i].object_id = ti->entries[i].id;
			sr->objects[i].state = ti->entries[i].state;
		}
		sr->object_count = ti->count;
	}
	return RRA_OK;
}

static bool in_batch(const uint32_t *batch, size_t n, uint32_t id)
{
	for (size_t i = 0; i < n; i++)
		if (batch[i] == id)
			return true;
	return false;
}

/* How long to keep listening on the command channel after STOP when some
 * requested objects are still unaccounted for (a late 0x6E explaining why). */
#define MISSING_GRACE_MS 250

/* One command-channel message that arrived during a fetch: a 0x6E naming an
 * object of this batch marks that object; anything else goes to the inventory. */
static rra_status_t handle_command_during_fetch(rra_session_t *s, rra_read_report_t *report, rra_stream_report_t *sr,
	const uint32_t *batch, size_t n, int64_t deadline)
{
	rra_cmd_t cmd;
	rra_status_t st = rra_cmd_recv(s, deadline, &cmd);
	if (st != RRA_OK)
		return fail(report, st, "reading the command channel during retrieval");
	rra_error_packet_t err;
	if (cmd.command == RRA_CMD_ERROR && rra_cmd_parse_error(&cmd, &err) == RRA_OK && err.type_id == sr->type.id &&
		in_batch(batch, n, err.object_id)) {
		rra_object_report_t *o = find_object(sr, err.object_id);
		if (o && o->result == RRA_OBJ_NOT_REQUESTED) {
			o->result = RRA_OBJ_DEVICE_ERROR;
			o->device_hresult = err.hresult;
			sr->device_errors++;
		}
	} else {
		st = rra_inventory_apply(&report->inventory, &cmd);
	}
	rra_cmd_free(&cmd);
	if (st != RRA_OK)
		return fail(report, st, "malformed notification during retrieval");
	return RRA_OK;
}

static size_t unaccounted(const rra_stream_report_t *sr, const uint32_t *batch, size_t n)
{
	size_t count = 0;
	for (size_t i = 0; i < n; i++)
		for (size_t k = 0; k < sr->object_count; k++)
			if (sr->objects[k].object_id == batch[i] && sr->objects[k].result == RRA_OBJ_NOT_REQUESTED)
				count++;
	return count;
}

/*
 * One 0x67 round: request `n` ids, then read objects from the data channel
 * until the STOP header. The command channel is watched at the same time,
 * because that is where a per-object 0x6E (and any unrelated notification)
 * would arrive; what the device really does for an object it cannot produce is
 * unknown, so the loop is driven by STOP, not by counting objects as librra does.
 */
static rra_status_t fetch_batch(rra_session_t *s, const rra_read_plan_t *plan, rra_read_report_t *report,
	rra_stream_report_t *sr, const uint32_t *batch, size_t n)
{
	uint8_t *msg = NULL;
	size_t len = 0;
	rra_status_t st = rra_cmd_encode_get_objects(sr->type.id, batch, n, &msg, &len);
	if (st != RRA_OK)
		return fail(report, st, "encoding the object request");
	st = rra_cmd_send(s, msg, len);
	free(msg);
	if (st != RRA_OK)
		return fail(report, st, "sending the object request (0x67)");

	for (;;) {
		int64_t deadline = rra_deadline_in(s->io_timeout_ms);
		int which = 0;
		st = rra_io_wait_readable2(s->data_fd, s->cmd_fd, deadline, &which);
		if (st != RRA_OK)
			return fail(report, st, "waiting for object data or the STOP marker");

		if (which == 1) { /* command channel */
			st = handle_command_during_fetch(s, report, sr, batch, n, deadline);
			if (st != RRA_OK)
				return st;
			continue;
		}

		rra_data_header_t hdr;
		st = rra_data_recv_header(s, deadline, &hdr);
		if (st != RRA_OK)
			return fail(report, st, "reading an object header");
		if (hdr.object_id == RRA_OBJECT_ID_STOP) {
			sr->stop_markers++;
			sr->last_stop = hdr;
			break;
		}
		if (hdr.type_id != sr->type.id) {
			snprintf(report->error, sizeof(report->error),
				"object 0x%08x arrived with type 0x%08x, expected 0x%08x", hdr.object_id, hdr.type_id, sr->type.id);
			return report->status = RRA_ERR_PROTOCOL;
		}
		rra_object_report_t *o = find_object(sr, hdr.object_id);
		if (!o || !in_batch(batch, n, hdr.object_id) || o->result != RRA_OBJ_NOT_REQUESTED) {
			snprintf(report->error, sizeof(report->error), "unexpected object id 0x%08x on the data channel (%s)",
				hdr.object_id, !o || !in_batch(batch, n, hdr.object_id) ? "not requested" : "sent twice");
			return report->status = RRA_ERR_PROTOCOL;
		}

		uint8_t *payload = NULL;
		size_t plen = 0;
		rra_data_stats_t stats;
		st = rra_data_recv_body(s, rra_deadline_in(s->io_timeout_ms), &payload, &plen, &stats);
		if (st != RRA_OK) {
			snprintf(report->error, sizeof(report->error), "reading object 0x%08x: %s", hdr.object_id,
				rra_status_str(st));
			return report->status = st;
		}
		sr->chunk_totals.chunks += stats.chunks;
		sr->chunk_totals.pad_flag_mismatches += stats.pad_flag_mismatches;
		sr->chunk_totals.oversize_chunks += stats.oversize_chunks;
		sr->chunk_totals.nonzero_pad_bytes += stats.nonzero_pad_bytes;
		sr->chunk_totals.first_stuff = stats.first_stuff;
		sr->chunk_totals.last_stuff = stats.last_stuff;

		o->flags = hdr.flags;
		o->length = (uint32_t)plen;
		sr->retrieved++;
		sr->payload_bytes += plen;
		if (plan->sink) {
			rra_object_t obj = { .type = &sr->type, .object_id = hdr.object_id, .flags = hdr.flags,
				.state = o->state, .payload = payload, .length = plen };
			o->sink_status = plan->sink(plan->sink_ctx, &obj);
			if (o->sink_status == RRA_OK) {
				o->result = RRA_OBJ_PERSISTED;
				sr->persisted++;
			} else {
				o->result = RRA_OBJ_SINK_FAILED;
				sr->sink_failed++;
			}
		} else {
			o->result = RRA_OBJ_RECEIVED;
		}
		free(payload);
	}

	/* STOP has arrived. The data channel is read in preference to the command
	 * channel, so a 0x6E for an object of this batch may still be queued (or a
	 * moment behind): take what is pending, and wait briefly only while some
	 * object is unexplained. */
	int64_t grace = rra_deadline_in(MISSING_GRACE_MS);
	for (;;) {
		st = rra_io_wait_readable(s->cmd_fd, unaccounted(sr, batch, n) ? grace : rra_deadline_in(0));
		if (st == RRA_ERR_TIMEOUT)
			break;
		if (st != RRA_OK)
			return fail(report, st, "command channel after the STOP marker");
		st = handle_command_during_fetch(s, report, sr, batch, n, rra_deadline_in(s->io_timeout_ms));
		if (st != RRA_OK)
			return st;
	}

	for (size_t i = 0; i < n; i++) {
		rra_object_report_t *o = find_object(sr, batch[i]);
		if (o && o->result == RRA_OBJ_NOT_REQUESTED) {
			o->result = RRA_OBJ_MISSING;
			sr->missing++;
		}
	}
	return RRA_OK;
}

static rra_status_t fetch_stream(rra_session_t *s, const rra_read_plan_t *plan, const rra_stream_request_t *req,
	rra_read_report_t *report, rra_stream_report_t *sr)
{
	uint32_t batch_size = plan->batch_size ? plan->batch_size : 64;
	if (batch_size > RRA_GET_OBJECTS_MAX_IDS)
		batch_size = RRA_GET_OBJECTS_MAX_IDS;

	/* What to ask for: everything the device lists as present (unchanged or
	 * changed). Deleted ids have nothing to fetch. */
	uint32_t *want = calloc(sr->object_count ? sr->object_count : 1, sizeof(*want));
	if (!want)
		return fail(report, RRA_ERR_NOMEM, "building the request list");
	size_t n = 0;
	for (size_t i = 0; i < sr->object_count; i++) {
		if (sr->objects[i].state == RRA_ID_DELETED)
			continue;
		if (req->max_objects && n >= req->max_objects)
			break;
		if (plan->want && !plan->want(plan->hook_ctx, &sr->type, sr->objects[i].object_id, sr->objects[i].state))
			continue;
		want[n++] = sr->objects[i].object_id;
	}
	sr->requested = n;

	rra_status_t st = RRA_OK;
	for (size_t off = 0; off < n && st == RRA_OK; off += batch_size)
		st = fetch_batch(s, plan, report, sr, want + off, (n - off < batch_size) ? n - off : batch_size);
	free(want);
	return st;
}

rra_status_t rra_read_run(rra_session_t *s, const rra_read_plan_t *plan, rra_read_report_t *report)
{
	if (!report)
		return RRA_ERR_ARG;
	memset(report, 0, sizeof(*report));
	if (!s || !plan || !plan->stream_count || !plan->streams)
		return fail(report, RRA_ERR_ARG, "read plan");
	rra_inventory_init(&report->inventory, s->limits.max_ids_per_type);

	report->streams = calloc(plan->stream_count, sizeof(*report->streams));
	if (!report->streams)
		return fail(report, RRA_ERR_NOMEM, "report");
	report->stream_count = plan->stream_count;
	for (size_t i = 0; i < plan->stream_count; i++) {
		snprintf(report->streams[i].datastore, sizeof(report->streams[i].datastore), "%s",
			plan->streams[i].datastore ? plan->streams[i].datastore : "");
		report->streams[i].result = RRA_STREAM_ABORTED;
	}

	rra_status_t st;

	/* --- Phase C: datastore discovery --- */
	report->stage = RRA_STAGE_DISCOVER;
	st = rra_discover_types(s, &report->inventory, &report->types);
	if (st != RRA_OK) {
		fail(report, st, "datastore discovery (0x6F/0x7C1)");
		goto out;
	}

	uint32_t *wanted = calloc(plan->stream_count, sizeof(*wanted));
	if (!wanted) {
		st = fail(report, RRA_ERR_NOMEM, "stream table");
		goto out;
	}
	size_t wanted_count = 0;
	for (size_t i = 0; i < plan->stream_count; i++) {
		rra_stream_report_t *sr = &report->streams[i];
		const rra_type_t *t = rra_type_by_name(&report->types, plan->streams[i].datastore);
		if (!t) {
			sr->result = RRA_STREAM_TYPE_NOT_FOUND;
			continue;
		}
		sr->type_found = true;
		sr->type = *t;
		wanted[wanted_count++] = t->id;
	}
	if (wanted_count == 0) {
		free(wanted);
		st = fail(report, RRA_ERR_NOT_FOUND, "none of the requested datastores exists on the device");
		goto out;
	}

	/* --- Phase D: subscription and notifications --- */
	report->stage = RRA_STAGE_SUBSCRIBE;
	st = rra_subscribe_only(s, &report->types, wanted, wanted_count, &report->inventory, &report->subscribe);
	free(wanted);
	if (st != RRA_OK) {
		fail(report, st, "subscription (0x70/3)");
		goto out;
	}

	report->stage = RRA_STAGE_NOTIFICATIONS;
	st = rra_pump_events(s, &report->inventory, plan->notify_idle_ms ? plan->notify_idle_ms : 3000,
		plan->notify_max_ms ? plan->notify_max_ms : 30000, &report->notify_window_hit_max);
	if (st != RRA_OK) {
		fail(report, st, "collecting notifications (0x69)");
		goto out;
	}

	/* --- Phase E: retrieval --- */
	report->stage = RRA_STAGE_RETRIEVE;
	for (size_t i = 0; i < plan->stream_count; i++) {
		rra_stream_report_t *sr = &report->streams[i];
		if (!sr->type_found)
			continue;
		st = snapshot_inventory(sr, &report->inventory);
		if (st != RRA_OK) {
			fail(report, st, "inventory snapshot");
			goto out;
		}
		if (!sr->inventory_received) {
			/* Do NOT read this as "the datastore is empty": the device simply
			 * never listed ids for it. */
			sr->result = RRA_STREAM_NO_INVENTORY;
			continue;
		}
		if (plan->on_stream) {
			st = plan->on_stream(plan->hook_ctx, report, sr);
			if (st != RRA_OK) {
				fail(report, st, "the caller's stream hook");
				goto out;
			}
		}
		if (plan->streams[i].fetch_objects) {
			st = fetch_stream(s, plan, &plan->streams[i], report, sr);
			if (st != RRA_OK)
				goto out; /* error text already set; sr stays ABORTED */
		}
		sr->result = (sr->sink_failed || sr->device_errors || sr->missing) ? RRA_STREAM_INCOMPLETE : RRA_STREAM_OK;
	}

	/* Anything the device said while we were busy (non-blocking). */
	st = rra_pump_events(s, &report->inventory, 0, 0, NULL);
	if (st != RRA_OK) {
		fail(report, st, "final event drain");
		goto out;
	}
	report->stage = RRA_STAGE_DONE;
	report->status = RRA_OK;

out:
	report->counters = s->counters;
	return report->status;
}
