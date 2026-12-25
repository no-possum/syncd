/* SPDX-License-Identifier: MIT */
/* The read-only transaction end to end against the scripted device
 * (socketpairs; no ports). See fake_device.h for where the byte shapes come from. */
#include "fake_device.h"

#include "../replication/rra_read.h"
#include "../store/rra_sha256.h"

#define FILE_TYPE 0x2713u

typedef struct {
	size_t calls;
	uint32_t ids[FD_MAX_OBJECTS];
	char sha[FD_MAX_OBJECTS][RRA_SHA256_HEX_SIZE];
	size_t lengths[FD_MAX_OBJECTS];
	uint32_t flags[FD_MAX_OBJECTS];
	uint32_t fail_id;       /* refuse to keep this object */
	bool saw_bad_payload;
} collector_t;

static rra_status_t collect(void *ctx, const rra_object_t *o)
{
	collector_t *c = ctx;
	static uint8_t expect[1 << 20];
	fd_fill_payload(o->object_id, expect, o->length);
	if (memcmp(expect, o->payload, o->length) != 0 || o->type->id != FILE_TYPE || strcmp(o->type->name1, "File") != 0)
		c->saw_bad_payload = true;
	c->ids[c->calls] = o->object_id;
	c->lengths[c->calls] = o->length;
	c->flags[c->calls] = o->flags;
	rra_sha256_hex(o->payload, o->length, c->sha[c->calls]);
	c->calls++;
	return o->object_id == c->fail_id ? RRA_ERR_STORE : RRA_OK;
}

typedef struct {
	fake_device_t dev;
	rra_session_t *session;
	collector_t got;
	rra_read_plan_t plan;
	rra_stream_request_t stream;
	rra_read_report_t report;
	int io_timeout_ms;
} rig_t;

static void rig_init(rig_t *r)
{
	memset(r, 0, sizeof(*r));
	fd_default_types(&r->dev, 0);
	rra_read_plan_default(&r->plan);
	r->stream.datastore = "File";
	r->stream.fetch_objects = true;
	r->plan.streams = &r->stream;
	r->plan.stream_count = 1;
	r->plan.notify_idle_ms = 150;
	r->plan.notify_max_ms = 3000;
	r->plan.sink = collect;
	r->plan.sink_ctx = &r->got;
}

static rra_status_t rig_run(rig_t *r)
{
	int c[2], d[2];
	assert(socketpair(AF_UNIX, SOCK_STREAM, 0, c) == 0);
	assert(socketpair(AF_UNIX, SOCK_STREAM, 0, d) == 0);
	r->dev.cmd_fd = c[1];
	r->dev.data_fd = d[1];
	assert(rra_session_create(c[0], d[0], NULL, &r->session) == RRA_OK);
	r->session->io_timeout_ms = r->io_timeout_ms ? r->io_timeout_ms : 1500;
	fd_start(&r->dev);
	rra_status_t st = rra_read_run(r->session, &r->plan, &r->report);
	if (getenv("RRA_TEST_VERBOSE"))
		fprintf(stderr, "run: %s, stage %s, %s\n", rra_status_str(st), rra_read_stage_str(r->report.stage), r->report.error);
	assert(st == r->report.status);
	rra_session_close(r->session);
	fd_join(&r->dev);
	return st;
}

static void rig_done(rig_t *r)
{
	rra_read_report_free(&r->report);
}

static const rra_object_report_t *obj(const rig_t *r, uint32_t id)
{
	for (size_t i = 0; i < r->report.streams[0].object_count; i++)
		if (r->report.streams[0].objects[i].object_id == id)
			return &r->report.streams[0].objects[i];
	return NULL;
}

/* The required first transaction: discover, select File, subscribe, collect, fetch, STOP. */
static void test_happy_path(bool dribble)
{
	static rig_t r;
	rig_init(&r);
	/* sizes chosen around the framing edges: 1, 3 (pad 1), 4, 5 (pad 3), exactly one chunk,
	 * one chunk + 1, three chunks + 2 */
	static const size_t sizes[] = { 1, 3, 4, 5, 0x1000, 0x1001, 0x3002 };
	for (size_t i = 0; i < 7; i++)
		fd_add_object(&r.dev, 0x01000010 + (uint32_t)i, dribble && sizes[i] > 5 ? 40 + i : sizes[i], i == 3 ? 0x40 : 0);
	r.dev.changed_count = 2;
	r.dev.send_partners = true;
	r.dev.dribble = dribble;
	if (dribble) {
		r.dev.chunk_max = 16; /* several chunks per object even though they are small */
		r.plan.notify_idle_ms = 1000;
		r.io_timeout_ms = 20000;
	}

	assert(rig_run(&r) == RRA_OK);
	const rra_read_report_t *rep = &r.report;
	const rra_stream_report_t *s = &rep->streams[0];

	assert(rep->stage == RRA_STAGE_DONE && rep->types.count == 4);
	assert(s->result == RRA_STREAM_OK && s->type_found && s->type.id == FILE_TYPE);
	assert(s->inventory_received && s->unchanged == 5 && s->changed == 2 && s->deleted == 0);
	assert(s->inventory_matches_advertised_count);
	assert(s->requested == 7 && s->retrieved == 7 && s->persisted == 7 && s->missing == 0 && s->device_errors == 0);
	assert(s->stop_markers == 1 && s->last_stop.object_id == RRA_OBJECT_ID_STOP);
	assert(s->chunk_totals.pad_flag_mismatches == 0 && s->chunk_totals.nonzero_pad_bytes == 0);
	assert(rep->inventory.have_partners && rep->inventory.partners.current == 1);
	assert(rep->subscribe.ignored_count == 3 && rep->subscribe.reply_size == 16);

	/* every object arrived whole, in request order, with its flags and state */
	assert(r.got.calls == 7 && !r.got.saw_bad_payload);
	for (size_t i = 0; i < 7; i++) {
		assert(r.got.ids[i] == 0x01000010 + i && r.got.lengths[i] == r.dev.objects[i].size);
		const rra_object_report_t *o = obj(&r, r.got.ids[i]);
		assert(o && o->result == RRA_OBJ_PERSISTED && o->length == r.dev.objects[i].size);
		assert(o->state == (i >= 5 ? RRA_ID_CHANGED : RRA_ID_UNCHANGED));
	}
	assert(r.got.flags[3] == 0x40 && obj(&r, 0x01000013)->flags == 0x40);

	/* what the device saw: exactly discovery, subscription, one object request. Nothing else. */
	assert(r.dev.seen_count == 3);
	assert(r.dev.seen_cmd[0] == 0x6f && r.dev.seen_sub[0] == 0x7c1);
	assert(r.dev.seen_cmd[1] == 0x70 && r.dev.seen_sub[1] == 3);
	assert(r.dev.seen_cmd[2] == 0x67);
	assert(r.dev.ignored_count == 3 && r.dev.ignored[0] == 0x2711 && r.dev.ignored[1] == 0x2712 && r.dev.ignored[2] == 0x2714);
	assert(fd_saw_only_read_commands(&r.dev) && r.dev.data_bytes_from_host == 0);
	assert(rep->counters.cmd_messages_sent == 3 && rep->counters.data_bytes_sent == 0 && rep->counters.refused_by_gate == 0);
	rig_done(&r);
	printf("ok: full read-only File transaction%s: 7 objects, sizes across chunk and padding edges, STOP handled\n",
		dribble ? " with every device byte delivered one at a time" : "");
}

static void test_batches_and_limits(void)
{
	static rig_t r;
	rig_init(&r);
	for (uint32_t i = 0; i < 10; i++)
		fd_add_object(&r.dev, 0x500 + i, 17 + i, 0);
	r.dev.split_inventory = true; /* unchanged in a 0x04 message, changed in a 0x06 message */
	r.dev.changed_count = 4;
	r.plan.batch_size = 4;
	assert(rig_run(&r) == RRA_OK);
	const rra_stream_report_t *s = &r.report.streams[0];
	assert(s->ids4_messages == 1 && s->ids6_messages == 1 && s->unchanged == 6 && s->changed == 4);
	assert(r.dev.get_requests == 3 && r.dev.ids_requested == 10); /* 4 + 4 + 2 */
	assert(s->stop_markers == 3 && s->retrieved == 10 && r.got.calls == 10 && !r.got.saw_bad_payload);
	assert(fd_saw_only_read_commands(&r.dev));
	rig_done(&r);

	/* max_objects: only the first N reported ids are requested, the rest stay "not requested" */
	rig_init(&r);
	for (uint32_t i = 0; i < 10; i++)
		fd_add_object(&r.dev, 0x500 + i, 9, 0);
	r.stream.max_objects = 3;
	assert(rig_run(&r) == RRA_OK);
	s = &r.report.streams[0];
	assert(s->requested == 3 && s->retrieved == 3 && r.dev.ids_requested == 3 && s->object_count == 10);
	assert(obj(&r, 0x502)->result == RRA_OBJ_PERSISTED && obj(&r, 0x503)->result == RRA_OBJ_NOT_REQUESTED);
	assert(s->result == RRA_STREAM_OK);
	rig_done(&r);

	/* inventory only: ids are collected, no 0x67 is ever sent */
	rig_init(&r);
	for (uint32_t i = 0; i < 5; i++)
		fd_add_object(&r.dev, 0x600 + i, 9, 0);
	r.stream.fetch_objects = false;
	assert(rig_run(&r) == RRA_OK);
	s = &r.report.streams[0];
	assert(s->result == RRA_STREAM_OK && s->object_count == 5 && s->requested == 0 && r.got.calls == 0);
	assert(r.dev.get_requests == 0 && r.dev.seen_count == 2);
	rig_done(&r);

	/* deleted ids (0x00000000 update) are reported but never requested */
	rig_init(&r);
	for (uint32_t i = 0; i < 3; i++)
		fd_add_object(&r.dev, 0x700 + i, 9, 0);
	r.dev.deleted_ids[0] = 0x799;
	r.dev.deleted_count = 1;
	assert(rig_run(&r) == RRA_OK);
	s = &r.report.streams[0];
	assert(s->deleted == 1 && s->requested == 3 && r.dev.ids_requested == 3);
	assert(obj(&r, 0x799)->state == RRA_ID_DELETED && obj(&r, 0x799)->result == RRA_OBJ_NOT_REQUESTED);
	rig_done(&r);

	/* an empty datastore that the device DID list: zero objects, still OK */
	rig_init(&r);
	assert(rig_run(&r) == RRA_OK);
	s = &r.report.streams[0];
	assert(s->result == RRA_STREAM_OK && s->inventory_received && s->object_count == 0 && r.dev.get_requests == 0);
	assert(s->inventory_matches_advertised_count);
	rig_done(&r);

	/* the device advertises more objects than it lists: flagged, not papered over */
	rig_init(&r);
	fd_add_object(&r.dev, 0x800, 9, 0);
	r.dev.types[2].count = 5;
	assert(rig_run(&r) == RRA_OK);
	assert(!r.report.streams[0].inventory_matches_advertised_count && r.report.streams[0].retrieved == 1);
	rig_done(&r);
	printf("ok: batching (one STOP per request), max-objects, inventory-only, deleted ids, empty store, count mismatch flagged\n");
}

static void test_no_inventory_and_missing_type(void)
{
	static rig_t r;

	/* subscribed, but the device never lists ids: reported as such, NOT as an empty store */
	rig_init(&r);
	fd_add_object(&r.dev, 0x900, 9, 0);
	r.dev.no_inventory = true;
	r.dev.send_partners = true;
	assert(rig_run(&r) == RRA_OK);
	assert(r.report.streams[0].result == RRA_STREAM_NO_INVENTORY && !r.report.streams[0].inventory_received);
	assert(r.dev.get_requests == 0 && r.got.calls == 0 && r.report.inventory.have_partners);
	rig_done(&r);

	/* the device has no datastore called File: nothing but discovery is sent */
	rig_init(&r);
	r.dev.types[2].name1 = "Ink";
	r.dev.types[2].name2 = "Inks";
	assert(rig_run(&r) == RRA_ERR_NOT_FOUND);
	assert(r.report.streams[0].result == RRA_STREAM_TYPE_NOT_FOUND && r.report.stage == RRA_STAGE_DISCOVER);
	assert(r.dev.seen_count == 1 && r.dev.seen_cmd[0] == 0x6f);
	rig_done(&r);

	/* two streams, one unknown: the known one still runs; both names are on the wanted list */
	rig_init(&r);
	fd_add_object(&r.dev, 0x901, 9, 0);
	rra_stream_request_t two[2] = { { "Bogus", true, 0 }, { "Files", true, 0 } }; /* File by its name2 */
	r.plan.streams = two;
	r.plan.stream_count = 2;
	assert(rig_run(&r) == RRA_OK);
	assert(r.report.stream_count == 2 && r.report.streams[0].result == RRA_STREAM_TYPE_NOT_FOUND);
	assert(r.report.streams[1].result == RRA_STREAM_OK && r.report.streams[1].retrieved == 1);
	assert(r.dev.ignored_count == 3);
	rig_done(&r);

	/* selecting two real datastores leaves both off the ignore list */
	rig_init(&r);
	fd_add_object(&r.dev, 0x902, 9, 0);
	rra_stream_request_t both[2] = { { "File", true, 0 }, { "Contact", false, 0 } };
	r.plan.streams = both;
	r.plan.stream_count = 2;
	assert(rig_run(&r) == RRA_OK);
	assert(r.dev.ignored_count == 2 && r.dev.ignored[0] == 0x2711 && r.dev.ignored[1] == 0x2714);
	assert(r.report.streams[0].result == RRA_STREAM_OK && r.report.streams[1].result == RRA_STREAM_NO_INVENTORY);
	rig_done(&r);

	/* bad plans are refused before anything is sent */
	rra_read_report_t rep;
	rra_read_plan_t empty;
	rra_read_plan_default(&empty);
	assert(rra_read_run(NULL, &empty, &rep) == RRA_ERR_ARG);
	rra_read_report_free(&rep);
	printf("ok: missing inventory and missing datastore are distinct, explicit outcomes; streams are selected per datastore by name\n");
}

static void test_device_misbehaviour(void)
{
	static rig_t r;

	/* per-object device error (0x6E): recorded, the rest of the batch still arrives */
	rig_init(&r);
	for (uint32_t i = 0; i < 4; i++)
		fd_add_object(&r.dev, 0xA00 + i, 33, 0);
	r.dev.misbehave_id = 0xA01;
	r.dev.misbehave = FD_DEVICE_ERROR;
	assert(rig_run(&r) == RRA_OK);
	const rra_stream_report_t *s = &r.report.streams[0];
	assert(s->result == RRA_STREAM_INCOMPLETE && s->retrieved == 3 && s->device_errors == 1 && s->missing == 0);
	assert(obj(&r, 0xA01)->result == RRA_OBJ_DEVICE_ERROR && obj(&r, 0xA01)->device_hresult == 0x80004005u);
	assert(fd_saw_only_read_commands(&r.dev));
	rig_done(&r);

	/* an object silently left out: "missing", found because the loop runs to STOP */
	rig_init(&r);
	for (uint32_t i = 0; i < 4; i++)
		fd_add_object(&r.dev, 0xA00 + i, 33, 0);
	r.dev.misbehave_id = 0xA02;
	r.dev.misbehave = FD_SKIP;
	assert(rig_run(&r) == RRA_OK);
	s = &r.report.streams[0];
	assert(s->result == RRA_STREAM_INCOMPLETE && s->retrieved == 3 && s->missing == 1);
	assert(obj(&r, 0xA02)->result == RRA_OBJ_MISSING && obj(&r, 0xA03)->result == RRA_OBJ_PERSISTED);
	rig_done(&r);

	/* an object nobody asked for */
	rig_init(&r);
	fd_add_object(&r.dev, 0xA00, 33, 0);
	r.dev.send_extra_object = true;
	assert(rig_run(&r) == RRA_ERR_PROTOCOL);
	assert(r.report.stage == RRA_STAGE_RETRIEVE && strstr(r.report.error, "unexpected object id 0x0badf00d"));
	assert(r.report.streams[0].result == RRA_STREAM_ABORTED && r.report.streams[0].retrieved == 1);
	assert(r.got.calls == 1); /* the stray object never reached the sink */
	rig_done(&r);

	/* the same object twice */
	rig_init(&r);
	fd_add_object(&r.dev, 0xA00, 33, 0);
	r.dev.misbehave_id = 0xA00;
	r.dev.misbehave = FD_SEND_TWICE;
	assert(rig_run(&r) == RRA_ERR_PROTOCOL && strstr(r.report.error, "sent twice") && r.got.calls == 1);
	rig_done(&r);

	/* an object of another type */
	rig_init(&r);
	fd_add_object(&r.dev, 0xA00, 33, 0);
	r.dev.misbehave_id = 0xA00;
	r.dev.misbehave = FD_WRONG_TYPE;
	assert(rig_run(&r) == RRA_ERR_PROTOCOL && strstr(r.report.error, "expected 0x00002713") && r.got.calls == 0);
	rig_done(&r);

	/* data channel closed in the middle of an object: no partial object is delivered */
	rig_init(&r);
	fd_add_object(&r.dev, 0xA00, 33, 0);
	fd_add_object(&r.dev, 0xA01, 5000, 0);
	r.dev.misbehave_id = 0xA01;
	r.dev.misbehave = FD_TRUNCATE;
	assert(rig_run(&r) == RRA_ERR_CLOSED);
	assert(r.got.calls == 1 && r.got.ids[0] == 0xA00 && r.report.streams[0].retrieved == 1);
	assert(obj(&r, 0xA01)->result == RRA_OBJ_NOT_REQUESTED && r.report.streams[0].result == RRA_STREAM_ABORTED);
	rig_done(&r);

	/* no STOP marker: bounded wait, then a timeout; the object that did arrive is kept */
	rig_init(&r);
	fd_add_object(&r.dev, 0xA00, 33, 0);
	r.dev.no_stop = true;
	assert(rig_run(&r) == RRA_ERR_TIMEOUT && strstr(r.report.error, "STOP"));
	assert(r.got.calls == 1 && r.report.streams[0].stop_markers == 0);
	rig_done(&r);

	/* an object over the size limit */
	rig_init(&r);
	fd_add_object(&r.dev, 0xA00, 0x5000, 0);
	{
		int c[2], d[2];
		assert(socketpair(AF_UNIX, SOCK_STREAM, 0, c) == 0 && socketpair(AF_UNIX, SOCK_STREAM, 0, d) == 0);
		r.dev.cmd_fd = c[1];
		r.dev.data_fd = d[1];
		rra_limits_t lim;
		rra_limits_default(&lim);
		lim.max_object_bytes = 0x4000;
		assert(rra_session_create(c[0], d[0], &lim, &r.session) == RRA_OK);
		r.session->io_timeout_ms = 1500;
		fd_start(&r.dev);
		assert(rra_read_run(r.session, &r.plan, &r.report) == RRA_ERR_LIMIT && r.got.calls == 0);
		rra_session_close(r.session);
		fd_join(&r.dev);
	}
	rig_done(&r);

	/* a negotiation request (0x65) during retrieval: counted, NOT answered */
	rig_init(&r);
	fd_add_object(&r.dev, 0xA00, 33, 0);
	r.dev.send_negotiation = true;
	assert(rig_run(&r) == RRA_OK);
	assert(r.report.inventory.negotiation_messages == 1 && r.report.inventory.last_negotiation.new_id == 0x200);
	assert(r.report.streams[0].result == RRA_STREAM_OK && fd_saw_only_read_commands(&r.dev) && r.dev.seen_count == 3);
	rig_done(&r);

	/* inventory arriving before the subscription reply */
	rig_init(&r);
	fd_add_object(&r.dev, 0xA00, 33, 0);
	r.dev.notify_before_reply = true;
	assert(rig_run(&r) == RRA_OK && r.report.streams[0].retrieved == 1);
	rig_done(&r);

	/* discovery answered wrongly, or with an error */
	rig_init(&r);
	r.dev.bad_types_reply = true;
	assert(rig_run(&r) == RRA_ERR_PROTOCOL && r.report.stage == RRA_STAGE_DISCOVER && r.dev.seen_count == 1);
	rig_done(&r);
	rig_init(&r);
	r.dev.error_on_discover = true;
	assert(rig_run(&r) == RRA_ERR_DEVICE && r.report.stage == RRA_STAGE_DISCOVER);
	assert(r.report.inventory.error_messages == 1 && r.report.inventory.last_error.hresult == 0x80070005u);
	rig_done(&r);
	printf("ok: device errors, missing/unexpected/duplicate/wrong-type objects, truncation, missing STOP, size limit, unanswered negotiation\n");
}

static void test_sink_failure(void)
{
	static rig_t r;
	rig_init(&r);
	for (uint32_t i = 0; i < 3; i++)
		fd_add_object(&r.dev, 0xB00 + i, 21, 0);
	r.got.fail_id = 0xB01;
	assert(rig_run(&r) == RRA_OK);
	const rra_stream_report_t *s = &r.report.streams[0];
	assert(s->retrieved == 3 && s->persisted == 2 && s->sink_failed == 1 && s->result == RRA_STREAM_INCOMPLETE);
	assert(obj(&r, 0xB01)->result == RRA_OBJ_SINK_FAILED && obj(&r, 0xB01)->sink_status == RRA_ERR_STORE);
	assert(obj(&r, 0xB02)->result == RRA_OBJ_PERSISTED);
	rig_done(&r);

	/* no sink at all: objects are received and counted */
	rig_init(&r);
	fd_add_object(&r.dev, 0xB00, 21, 0);
	r.plan.sink = NULL;
	assert(rig_run(&r) == RRA_OK && r.report.streams[0].retrieved == 1 && r.report.streams[0].persisted == 0);
	assert(obj(&r, 0xB00)->result == RRA_OBJ_RECEIVED && r.report.streams[0].result == RRA_STREAM_OK);
	rig_done(&r);
	printf("ok: an object the sink could not keep is reported as not persisted and does not stop the transaction\n");
}

/* Read-only enforcement at the workflow level: across EVERY scenario above the
 * device logged its incoming traffic; this one states the property on its own. */
static void test_read_only_property(void)
{
	static rig_t r;
	rig_init(&r);
	for (uint32_t i = 0; i < 20; i++)
		fd_add_object(&r.dev, 0xC00 + i, 100 + i, 0);
	r.dev.changed_count = 20; /* everything "changed": the classic case for sending acknowledgements */
	r.dev.send_negotiation = true;
	r.plan.batch_size = 7;
	assert(rig_run(&r) == RRA_OK && r.report.streams[0].retrieved == 20);
	assert(r.dev.forbidden == 0 && r.dev.data_bytes_from_host == 0);
	for (size_t i = 0; i < r.dev.seen_count; i++)
		assert(r.dev.seen_cmd[i] != 0x65 && r.dev.seen_cmd[i] != 0x66);
	assert(r.dev.seen_count == 2 + 3 && fd_saw_only_read_commands(&r.dev));
	assert(r.report.counters.refused_by_gate == 0 && r.report.counters.data_bytes_sent == 0);
	rig_done(&r);
	printf("ok: read-only: 20 changed objects fetched with no 0x65/0x66, no data-channel write, no reply to the device's negotiation request\n");
}

int main(void)
{
	test_happy_path(false);
	test_happy_path(true);
	test_batches_and_limits();
	test_no_inventory_and_missing_type();
	test_device_misbehaviour();
	test_sink_failure();
	test_read_only_property();
	return 0;
}
