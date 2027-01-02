/* SPDX-License-Identifier: MIT */
/*
 * The sync engine against the stateful fake device (rra/tests/
 * fake_write_device.h) and a real canonical store in /tmp. No sockets beyond
 * socketpairs, no RAPI: the runner hands the engine one fake session per run.
 *
 * What the fake device answers is what librra expects plus the knobs that
 * match the 2026-12-18 hardware runs (ack clears "changed"; host-written
 * objects show as "unchanged").
 */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "../../rra/tests/fake_write_device.h"

#include "../../pim/tests/record_builder.h"
#include "../../rra/replication/rra_file_object.h"
#include "../file_mirror.h"
#include "../sync_engine.h"

#include <sys/fsuid.h>
#include <sys/stat.h>
#include <unistd.h>

static const rra_write_policy_t GATE_ALL = { true, true, true };

typedef struct {
	fwd_t *dev;
	const rra_write_policy_t *gate;
	int runs;
	bool drop_before_body; /* simulate the link dying after the read */
} runner_t;

static rra_status_t pair_run(void *ctx, const rra_read_plan_t *plan, rra_session_body_fn body, void *body_ctx,
	rra_transaction_report_t *report)
{
	runner_t *r = ctx;
	memset(report, 0, sizeof(*report));
	r->runs++;
	int c[2], d[2];
	assert(socketpair(AF_UNIX, SOCK_STREAM, 0, c) == 0 && socketpair(AF_UNIX, SOCK_STREAM, 0, d) == 0);
	fwd_start(r->dev, c[1], d[1]);
	rra_session_t *s = NULL;
	assert(rra_session_create(c[0], d[0], NULL, &s) == RRA_OK);
	s->io_timeout_ms = 1500;
	rra_session_set_write_policy(s, r->gate);
	report->stage = RRA_TX_READ;
	rra_status_t st = rra_read_run(s, plan, &report->read);
	if (st == RRA_OK && r->drop_before_body)
		st = RRA_ERR_CLOSED;
	else if (st == RRA_OK && body) {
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

static void add_file(fwd_t *d, uint32_t id, const char *path, const char *content, bool changed)
{
	uint8_t *p = NULL;
	size_t n = 0;
	assert(rra_file_object_encode(RRA_FILE_ATTR_FILE, path, (const uint8_t *)content, strlen(content), &p, &n) == RRA_OK);
	fwd_add(d, id, p, n, changed);
	free(p);
}

static void set_file(fwd_t *d, uint32_t id, const char *path, const char *content)
{
	fwd_object_t *o = fwd_find(d, id);
	assert(o);
	uint8_t *p = NULL;
	size_t n = 0;
	assert(rra_file_object_encode(RRA_FILE_ATTR_FILE, path, (const uint8_t *)content, strlen(content), &p, &n) == RRA_OK);
	free(o->data);
	o->data = p;
	o->len = n;
	o->changed = true;
}

/* the content of the device object, "" when it is not a file */
static const char *dev_content(fwd_t *d, uint32_t id, char *buf, size_t size, char *path, size_t path_size)
{
	static _Thread_local rra_file_object_t f;
	fwd_object_t *o = fwd_find(d, id);
	buf[0] = '\0';
	if (!o || rra_file_object_decode(o->data, o->len, &f) != RRA_OK)
		return buf;
	snprintf(buf, size, "%.*s", (int)f.content_length, (const char *)f.content);
	if (path)
		snprintf(path, path_size, "%s", f.path);
	return buf;
}

static void device_like_hardware(fwd_t *d)
{
	memset(d, 0, sizeof(*d));
	d->next_id = 0x0f002000;
	d->put_reports_unchanged = true; /* hardware 2026-12-18 */
	add_file(d, 0x01001d3c, "CAPT0001.BMP", "bitmap one", true);
	add_file(d, 0x0f001f45, "CAPT0000.BMP", "bitmap zero", true);
	add_file(d, 0x0f001d76, "BIO.TXT", "hello from the device", true);
}

static char g_root[128];
static int g_store_seq;

static syncd_store_t *fresh_store(void)
{
	snprintf(g_root, sizeof(g_root), "/tmp/test_sync_engine.%d.%d", (int)getpid(), ++g_store_seq);
	syncd_store_t *st = NULL;
	assert(syncd_store_open(g_root, &st) == STORE_OK);
	return st;
}

static void options(sync_engine_options_t *o, syncd_store_t *store)
{
	sync_engine_options_default(o);
	o->store = store;
	o->device_key = "nada";
	o->device_name = "nada";
	o->stream[SYNC_STREAM_FILES] = true;
	o->notify_idle_ms = 80;
	o->ack_settle_ms = 30;
	o->write.allow_ack = true;
}

static int64_t files_collection(syncd_store_t *store)
{
	int64_t c = 0;
	assert(syncd_store_collection_find(store, "nada", STORE_KIND_FILES, NULL, &c) == STORE_OK);
	return c;
}

static bool find_path(syncd_store_t *store, const char *path, store_item_info_t *out)
{
	store_item_info_t *items = NULL;
	size_t n = 0;
	assert(syncd_store_list(store, files_collection(store), NULL, 0, 0, 0, &items, &n) == STORE_OK);
	bool found = false;
	for (size_t i = 0; i < n; i++)
		if (strcmp(items[i].path, path) == 0) {
			*out = items[i];
			found = true;
		}
	free(items);
	return found;
}

static void expect_content(syncd_store_t *store, const char *uid, const char *want)
{
	uint8_t *body = NULL;
	size_t len = 0;
	assert(syncd_store_read_decoded(store, uid, 0, SIZE_MAX, &body, &len) == STORE_OK);
	assert(len == strlen(want) && memcmp(body, want, len) == 0);
	free(body);
}

static void host_put_file(syncd_store_t *store, const char *uid, const char *path, const char *content,
	store_item_info_t *out)
{
	store_decoded_t d = { .media_type = "application/octet-stream", .body = (const uint8_t *)content,
		.length = strlen(content), .path = path, .summary = path, .status = STORE_DECODE_OK };
	assert(syncd_store_put(store, files_collection(store), uid, &d, STORE_ORIGIN_API, "test", STORE_REV_ANY, out) ==
		STORE_OK);
}

/* ---- 1. first sync, then nothing to do ---- */
static void test_first_sync_and_ack(void)
{
	static fwd_t dev;
	device_like_hardware(&dev);
	syncd_store_t *store = fresh_store();
	runner_t run = { .dev = &dev, .gate = &GATE_ALL };
	sync_engine_options_t o;
	options(&o, store);
	sync_engine_report_t rep;

	assert(sync_engine_run(pair_run, &run, &o, &rep) == RRA_OK);
	const sync_engine_stream_report_t *f = &rep.streams[SYNC_STREAM_FILES];
	assert(!strcmp(rep.result, "ok") && rep.store_run && rep.run_id > 0);
	assert(rep.have_partner && rep.partner_id == 0x7a04054c); /* from the session's partners notification */
	assert(f->type_found && f->inventory_complete && f->listed == 3 && f->changed == 3);
	assert(f->fetched == 3 && f->created == 3 && f->acked == 3 && f->ack_withheld == 0 && f->store_errors == 0);
	assert(dev.acks == 3 && dev.puts_new == 0 && dev.deletes == 0 && dev.forbidden == 0);
	assert(rep.counters.acks_sent == 3 && rep.counters.data_bytes_sent == 0);
	assert(sync_engine_stream_changed_store(f));
	/* other streams did not run */
	assert(!rep.streams[SYNC_STREAM_CONTACTS].requested && rep.streams[SYNC_STREAM_CONTACTS].collection == 0);

	store_item_info_t it;
	assert(find_path(store, "BIO.TXT", &it) && it.have_object_id && it.object_id == 0x0f001d76 && !it.pending);
	expect_content(store, it.uid, "hello from the device");
	assert(it.decode_status == STORE_DECODE_OK && !it.is_directory);

	/* second run: the device lists everything as unchanged, the store has it: nothing is fetched */
	size_t gets = dev.gets;
	assert(sync_engine_run(pair_run, &run, &o, &rep) == RRA_OK);
	f = &rep.streams[SYNC_STREAM_FILES];
	assert(!strcmp(rep.result, "ok") && f->listed == 3 && f->changed == 0 && f->fetched == 0 && f->acked == 0);
	assert(dev.gets == gets && dev.acks == 3 && !sync_engine_stream_changed_store(f));

	/* full: everything is read again and found identical */
	o.full = true;
	assert(sync_engine_run(pair_run, &run, &o, &rep) == RRA_OK);
	f = &rep.streams[SYNC_STREAM_FILES];
	assert(f->fetched == 3 && f->unchanged == 3 && f->created == 0 && f->acked == 0);
	fwd_free(&dev);
	syncd_store_close(store);
}

/* ---- 2. acknowledge off: a pure read; and the gate alone also stops acks ---- */
static void test_read_only(void)
{
	static fwd_t dev;
	device_like_hardware(&dev);
	syncd_store_t *store = fresh_store();
	runner_t run = { .dev = &dev, .gate = NULL };
	sync_engine_options_t o;
	options(&o, store);
	o.write.allow_ack = false;
	sync_engine_report_t rep;
	assert(sync_engine_run(pair_run, &run, &o, &rep) == RRA_OK);
	const sync_engine_stream_report_t *f = &rep.streams[SYNC_STREAM_FILES];
	assert(f->created == 3 && f->acked == 0 && f->ack_withheld == 3 && f->note[0]);
	assert(dev.acks == 0 && dev.forbidden == 0 && rep.counters.acks_sent == 0 && rep.counters.refused_by_gate == 0);

	/* still "changed" on the device: read again, identical, nothing new */
	assert(sync_engine_run(pair_run, &run, &o, &rep) == RRA_OK);
	f = &rep.streams[SYNC_STREAM_FILES];
	assert(f->fetched == 3 && f->unchanged == 3 && f->created == 0 && dev.acks == 0);

	/* engine willing, session gate closed: refused locally, nothing reaches the device */
	o.write.allow_ack = true;
	assert(sync_engine_run(pair_run, &run, &o, &rep) == RRA_OK);
	f = &rep.streams[SYNC_STREAM_FILES];
	assert(f->acked == 0 && f->ack_withheld == 3 && dev.acks == 0 && rep.counters.refused_by_gate >= 1);
	fwd_free(&dev);
	syncd_store_close(store);
}

/* ---- 3. device-side changes: modify, add, delete ---- */
static void test_device_changes(void)
{
	static fwd_t dev;
	device_like_hardware(&dev);
	syncd_store_t *store = fresh_store();
	runner_t run = { .dev = &dev, .gate = &GATE_ALL };
	sync_engine_options_t o;
	options(&o, store);
	sync_engine_report_t rep;
	assert(sync_engine_run(pair_run, &run, &o, &rep) == RRA_OK);

	set_file(&dev, 0x0f001d76, "BIO.TXT", "edited on the device");
	add_file(&dev, 0x0f003000, "Notes\\todo.txt", "buy film", true);
	fwd_remove(&dev, 0x01001d3c);
	assert(sync_engine_run(pair_run, &run, &o, &rep) == RRA_OK);
	const sync_engine_stream_report_t *f = &rep.streams[SYNC_STREAM_FILES];
	assert(f->listed == 3 && f->changed == 2 && f->fetched == 2 && f->updated == 1 && f->created == 1 && f->removed == 1);
	assert(f->acked == 2 && !strcmp(rep.result, "ok"));
	store_item_info_t it;
	assert(find_path(store, "BIO.TXT", &it));
	expect_content(store, it.uid, "edited on the device");
	assert(find_path(store, "Notes/todo.txt", &it)); /* separators normalised for the host */
	assert(!find_path(store, "CAPT0001.BMP", &it));  /* tombstoned: gone from the live list */
	fwd_free(&dev);
	syncd_store_close(store);
}

/* ---- the UID inside the text survives an edit made on the device ---- */

static void test_text_uid_helper(void)
{
	char u[128];
	const char *ev = "BEGIN:VCALENDAR\r\nVERSION:2.0\r\nBEGIN:VTIMEZONE\r\nUID:not-this-one\r\nEND:VTIMEZONE\r\n"
					 "BEGIN:VEVENT\r\nDTSTAMP:20260101T000000Z\r\nUID;X-FOO=1:abc-123@example.test\r\nSUMMARY:x\r\nEND:VEVENT\r\nEND:VCALENDAR\r\n";
	assert(sync_codec_text_uid((const uint8_t *)ev, strlen(ev), u, sizeof(u)) && !strcmp(u, "abc-123@example.test"));
	const char *td = "BEGIN:VCALENDAR\nBEGIN:VTODO\nUID:long-\n uid-folded\nEND:VTODO\nEND:VCALENDAR\n";
	assert(sync_codec_text_uid((const uint8_t *)td, strlen(td), u, sizeof(u)) && !strcmp(u, "long-uid-folded"));
	const char *vc = "BEGIN:VCARD\r\nVERSION:3.0\r\nUID:card\\;1\r\nFN:Ada\r\nEND:VCARD\r\n";
	assert(sync_codec_text_uid((const uint8_t *)vc, strlen(vc), u, sizeof(u)) && !strcmp(u, "card;1"));
	const char *none = "BEGIN:VCALENDAR\r\nBEGIN:VEVENT\r\nSUMMARY:no uid here\r\nEND:VEVENT\r\nEND:VCALENDAR\r\n";
	assert(!sync_codec_text_uid((const uint8_t *)none, strlen(none), u, sizeof(u)) && u[0] == '\0');
	assert(!sync_codec_text_uid((const uint8_t *)"", 0, u, sizeof(u)));
}

static void test_text_uid_survives_device_edit(void)
{
	static const struct {
		const char *datastore, *media;
		sync_stream_t stream;
		store_kind_t kind;
	} cases[] = {
		{ "Contact", "text/vcard", SYNC_STREAM_CONTACTS, STORE_KIND_CONTACTS },
		{ "Task", "text/calendar", SYNC_STREAM_TASKS, STORE_KIND_TASKS },
	};
	for (size_t k = 0; k < sizeof(cases) / sizeof(cases[0]); k++) {
		static fwd_t dev;
		memset(&dev, 0, sizeof(dev));
		dev.next_id = 0x0f002000;
		dev.store_type_name = cases[k].datastore;
		rb_t r1, r2;
		rb_init(&r1);
		rb_init(&r2);
		if (cases[k].kind == STORE_KIND_CONTACTS) {
			rb_str(&r1, 0x4013, "Ada Example");
			rb_str(&r1, 0x3a11, "Example");
			rb_str(&r2, 0x4013, "Ada Changed");
			rb_str(&r2, 0x3a11, "Example");
		} else {
			rb_str(&r1, 0x0037, "Water the plants");
			rb_str(&r2, 0x0037, "Water the garden");
		}
		rb_finish(&r1);
		rb_finish(&r2);
		fwd_add(&dev, 0x0200abcd, r1.data, r1.len, true);

		syncd_store_t *store = fresh_store();
		runner_t run = { .dev = &dev, .gate = &GATE_ALL };
		sync_engine_options_t o;
		options(&o, store);
		o.stream[SYNC_STREAM_FILES] = false;
		o.stream[cases[k].stream] = true;
		sync_engine_report_t rep;
		assert(sync_engine_run(pair_run, &run, &o, &rep) == RRA_OK && rep.streams[cases[k].stream].created == 1);

		int64_t coll = 0;
		assert(syncd_store_collection_find(store, "nada", cases[k].kind, NULL, &coll) == STORE_OK);
		store_item_info_t *items = NULL;
		size_t n = 0;
		assert(syncd_store_list(store, coll, NULL, 0, 0, 0, &items, &n) == STORE_OK && n == 1);
		char uid[STORE_UID_SIZE];
		snprintf(uid, sizeof(uid), "%s", items[0].uid);
		free(items);

		/* a device-born item carries the store's uid as its UID */
		uint8_t *body = NULL;
		size_t len = 0;
		char want[200];
		snprintf(want, sizeof(want), "UID:%s", uid);
		assert(syncd_store_read_decoded(store, uid, 0, SIZE_MAX, &body, &len) == STORE_OK && strstr((char *)body, want));

		/* a CalDAV/CardDAV client knows it by another UID (its resource name was not its UID) */
		char text[4096];
		const char *client_uid = "client-uid-1@example.test";
		char *at = strstr((char *)body, want);
		snprintf(text, sizeof(text), "%.*sUID:%s%s", (int)(at - (char *)body), (char *)body, client_uid, at + strlen(want));
		free(body);
		store_decoded_t d = { .media_type = cases[k].media, .body = (const uint8_t *)text, .length = strlen(text),
			.summary = "client", .status = STORE_DECODE_OK, .decoder_version = 1 };
		assert(syncd_store_redecode(store, uid, &d) == STORE_OK);

		/* the device edits the object; the re-decoded text keeps the client's UID */
		fwd_object_t *obj = fwd_find(&dev, 0x0200abcd);
		assert(obj);
		free(obj->data);
		obj->data = malloc(r2.len);
		memcpy(obj->data, r2.data, r2.len);
		obj->len = r2.len;
		obj->changed = true;
		assert(sync_engine_run(pair_run, &run, &o, &rep) == RRA_OK && rep.streams[cases[k].stream].updated == 1);
		assert(syncd_store_read_decoded(store, uid, 0, SIZE_MAX, &body, &len) == STORE_OK);
		char client_line[200];
		snprintf(client_line, sizeof(client_line), "UID:%s", client_uid);
		assert(strstr((char *)body, client_line) && !strstr((char *)body, want));
		assert(strstr((char *)body, cases[k].kind == STORE_KIND_CONTACTS ? "Ada Changed" : "Water the garden"));
		free(body);
		fwd_free(&dev);
		syncd_store_close(store);
	}
}

/* ---- 4. host changes: create, update, delete; each behind its switch ---- */
static void test_push(void)
{
	static fwd_t dev;
	device_like_hardware(&dev);
	syncd_store_t *store = fresh_store();
	runner_t run = { .dev = &dev, .gate = &GATE_ALL };
	sync_engine_options_t o;
	options(&o, store);
	sync_engine_report_t rep;
	assert(sync_engine_run(pair_run, &run, &o, &rep) == RRA_OK);

	store_item_info_t bio, created, gone;
	assert(find_path(store, "BIO.TXT", &bio));
	host_put_file(store, bio.uid, "BIO.TXT", "edited on the host", &bio);
	host_put_file(store, NULL, "From Host/letter.txt", "dear device", &created);
	assert(find_path(store, "CAPT0000.BMP", &gone));
	assert(syncd_store_delete(store, gone.uid, STORE_ORIGIN_API, "test", STORE_REV_ANY, NULL) == STORE_OK);

	/* push off (the default): nothing is sent, the work is reported as waiting */
	assert(sync_engine_run(pair_run, &run, &o, &rep) == RRA_OK);
	const sync_engine_stream_report_t *f = &rep.streams[SYNC_STREAM_FILES];
	assert(f->pending == 3 && f->push_off == 3 && f->pushed_created + f->pushed_updated + f->pushed_deleted == 0);
	assert(dev.puts_new == 0 && dev.puts_update == 0 && dev.deletes == 0 && rep.counters.data_bytes_sent == 0);
	assert(!strcmp(rep.result, "ok") && f->note[0]);

	/* puts on, deletes still off */
	o.write.allow_put = true;
	assert(sync_engine_run(pair_run, &run, &o, &rep) == RRA_OK);
	f = &rep.streams[SYNC_STREAM_FILES];
	assert(f->pushed_created == 1 && f->pushed_updated == 1 && f->pushed_deleted == 0 && f->push_off == 1);
	assert(dev.puts_new == 1 && dev.puts_update == 1 && dev.deletes == 0 && dev.put_dones == 2);
	char buf[64], path[64];
	assert(!strcmp(dev_content(&dev, 0x0f001d76, buf, sizeof(buf), path, sizeof(path)), "edited on the host"));
	assert(!strcmp(dev_content(&dev, 0x0f002000, buf, sizeof(buf), path, sizeof(path)), "dear device"));
	assert(!strcmp(path, "From Host\\letter.txt")); /* device separators */
	assert(find_path(store, "From Host/letter.txt", &created) && created.have_object_id &&
		created.object_id == 0x0f002000 && !created.pending);
	assert(syncd_store_get(store, bio.uid, &bio) == STORE_OK && !bio.pending);
	expect_content(store, bio.uid, "edited on the host");
	assert(fwd_find(&dev, 0x0f001f45)); /* the delete was not sent */

	/* deletes on */
	o.write.allow_delete = true;
	assert(sync_engine_run(pair_run, &run, &o, &rep) == RRA_OK);
	f = &rep.streams[SYNC_STREAM_FILES];
	assert(f->pushed_deleted == 1 && f->push_off == 0 && dev.deletes == 1 && !fwd_find(&dev, 0x0f001f45));

	/* and now both sides agree: a further run moves nothing */
	size_t gets = dev.gets;
	assert(sync_engine_run(pair_run, &run, &o, &rep) == RRA_OK);
	f = &rep.streams[SYNC_STREAM_FILES];
	assert(f->pending == 0 && f->fetched == 0 && f->listed == 3 && dev.gets == gets && dev.puts_new == 1);
	fwd_free(&dev);
	syncd_store_close(store);
}

/* ---- 5. the same item changed on both sides, under each policy ---- */
static void conflict_setup(fwd_t *dev, syncd_store_t **store, runner_t *run, sync_engine_options_t *o)
{
	device_like_hardware(dev);
	*store = fresh_store();
	run->dev = dev;
	run->gate = &GATE_ALL;
	run->runs = 0;
	run->drop_before_body = false;
	options(o, *store);
	o->write.allow_put = true;
	sync_engine_report_t rep;
	assert(sync_engine_run(pair_run, run, o, &rep) == RRA_OK);
	store_item_info_t bio;
	assert(find_path(*store, "BIO.TXT", &bio));
	host_put_file(*store, bio.uid, "BIO.TXT", "host version", &bio);
	set_file(dev, 0x0f001d76, "BIO.TXT", "device version");
}

static void test_conflicts(void)
{
	static fwd_t dev;
	syncd_store_t *store;
	runner_t run;
	sync_engine_options_t o;
	sync_engine_report_t rep;
	store_item_info_t it;
	char buf[64];

	/* device wins (default): the store takes the device's version, nothing is sent back */
	conflict_setup(&dev, &store, &run, &o);
	o.conflict = STORE_CONFLICT_DEVICE_WINS;
	assert(sync_engine_run(pair_run, &run, &o, &rep) == RRA_OK);
	const sync_engine_stream_report_t *f = &rep.streams[SYNC_STREAM_FILES];
	assert(f->conflicts == 1 && f->acked == 1 && f->pushed_updated == 0 && dev.puts_update == 0 && f->note[0]);
	assert(find_path(store, "BIO.TXT", &it) && !it.pending);
	expect_content(store, it.uid, "device version");
	fwd_free(&dev);
	syncd_store_close(store);

	/* host wins: the device's change is NOT acknowledged, the host version replaces it */
	conflict_setup(&dev, &store, &run, &o);
	o.conflict = STORE_CONFLICT_HOST_WINS;
	assert(sync_engine_run(pair_run, &run, &o, &rep) == RRA_OK);
	f = &rep.streams[SYNC_STREAM_FILES];
	assert(f->conflicts == 1 && f->acked == 0 && f->ack_withheld == 1 && f->pushed_updated == 1 && dev.puts_update == 1);
	assert(!strcmp(dev_content(&dev, 0x0f001d76, buf, sizeof(buf), NULL, 0), "host version"));
	assert(find_path(store, "BIO.TXT", &it) && !it.pending);
	expect_content(store, it.uid, "host version");
	fwd_free(&dev);
	syncd_store_close(store);

	/* duplicate: both kept in the store; the host copy is NOT sent over the device's file of the same name */
	conflict_setup(&dev, &store, &run, &o);
	o.conflict = STORE_CONFLICT_DUPLICATE;
	assert(sync_engine_run(pair_run, &run, &o, &rep) == RRA_OK);
	f = &rep.streams[SYNC_STREAM_FILES];
	assert(f->conflicts == 1 && f->acked == 1 && f->push_held == 1 && f->pushed_created == 0 && dev.puts_new == 0);
	assert(!strcmp(dev_content(&dev, 0x0f001d76, buf, sizeof(buf), NULL, 0), "device version"));
	store_item_info_t *items = NULL;
	size_t n = 0, bios = 0;
	assert(syncd_store_list(store, files_collection(store), NULL, 0, 0, 0, &items, &n) == STORE_OK);
	for (size_t i = 0; i < n; i++)
		bios += strcmp(items[i].path, "BIO.TXT") == 0;
	free(items);
	assert(n == 4 && bios == 2);
	fwd_free(&dev);
	syncd_store_close(store);
}

/* ---- 6. the rule: nothing is acknowledged that the store did not keep ---- */
static void test_no_ack_without_store(void)
{
	static fwd_t dev;
	device_like_hardware(&dev);
	syncd_store_t *store = fresh_store();
	runner_t run = { .dev = &dev, .gate = &GATE_ALL };
	sync_engine_options_t o;
	options(&o, store);
	sync_engine_report_t rep;

	/* the store cannot write blobs: every object fails, none is acknowledged */
	syncd_store_fault_stage = 1;
	sync_engine_run(pair_run, &run, &o, &rep);
	syncd_store_fault_stage = 0;
	const sync_engine_stream_report_t *f = &rep.streams[SYNC_STREAM_FILES];
	assert(f->store_errors >= 1 && f->acked == 0 && dev.acks == 0 && strcmp(rep.result, "ok") != 0);

	/* the link dies after the read, before the checkpoint and the acks: objects are kept, none acknowledged */
	run.drop_before_body = true;
	assert(sync_engine_run(pair_run, &run, &o, &rep) != RRA_OK);
	f = &rep.streams[SYNC_STREAM_FILES];
	assert(!strcmp(rep.result, "failed") && rep.error[0] && f->acked == 0 && f->ack_withheld == 3 && dev.acks == 0);
	store_item_info_t it;
	assert(find_path(store, "BIO.TXT", &it)); /* what was read is not thrown away */

	/* the next run finds them still "changed", sees they are identical, and acknowledges */
	run.drop_before_body = false;
	assert(sync_engine_run(pair_run, &run, &o, &rep) == RRA_OK);
	f = &rep.streams[SYNC_STREAM_FILES];
	assert(f->fetched == 3 && f->unchanged == 3 && f->acked == 3 && dev.acks == 3 && !strcmp(rep.result, "ok"));

	/* a device that objects to acknowledgements is reported, not ignored */
	set_file(&dev, 0x0f001d76, "BIO.TXT", "again");
	dev.error_on_ack = true;
	assert(sync_engine_run(pair_run, &run, &o, &rep) == RRA_OK);
	assert(rep.device_objections == 1 && !strcmp(rep.result, "partial"));
	fwd_free(&dev);
	syncd_store_close(store);
}

/* ---- 7. a short id list must never delete host data; a refused write is survivable ---- */
static void test_safety(void)
{
	static fwd_t dev;
	device_like_hardware(&dev);
	syncd_store_t *store = fresh_store();
	runner_t run = { .dev = &dev, .gate = &GATE_ALL };
	sync_engine_options_t o;
	options(&o, store);
	o.write.allow_put = o.write.allow_delete = true;
	sync_engine_report_t rep;
	assert(sync_engine_run(pair_run, &run, &o, &rep) == RRA_OK);

	/* the device refuses a write: counted, the item stays pending, the run goes on */
	store_item_info_t it;
	host_put_file(store, NULL, "refused.txt", "x", &it);
	dev.error_on_put = true;
	assert(sync_engine_run(pair_run, &run, &o, &rep) == RRA_OK);
	const sync_engine_stream_report_t *f = &rep.streams[SYNC_STREAM_FILES];
	assert(f->push_failed == 1 && f->pushed_created == 0 && !strcmp(rep.result, "partial"));
	assert(syncd_store_get(store, it.uid, &it) == STORE_OK && it.pending && !it.have_object_id);
	dev.error_on_put = false;

	/* a path the device folder cannot hold is never sent */
	store_item_info_t bad;
	store_decoded_t d = { .media_type = "application/octet-stream", .body = (const uint8_t *)"x", .length = 1,
		.path = "bad:name?.txt", .summary = "bad", .status = STORE_DECODE_OK };
	assert(syncd_store_put(store, files_collection(store), NULL, &d, STORE_ORIGIN_API, "test", STORE_REV_NEW, &bad) ==
		STORE_OK);
	size_t puts = dev.puts_new;
	assert(sync_engine_run(pair_run, &run, &o, &rep) == RRA_OK);
	f = &rep.streams[SYNC_STREAM_FILES];
	assert(f->pushed_created == 1 && f->push_failed == 1 && dev.puts_new == puts + 1);

	/* empty datastore with no id list: no inventory, so nothing is inferred deleted */
	fwd_free(&dev);
	memset(&dev, 0, sizeof(dev));
	dev.next_id = 0x0f002000;
	dev.no_id_list_when_empty = true;
	dev.put_reports_unchanged = true;
	o.write.allow_put = false;
	assert(sync_engine_run(pair_run, &run, &o, &rep) == RRA_OK);
	f = &rep.streams[SYNC_STREAM_FILES];
	assert(!f->inventory_received && f->removed == 0 && f->note[0]);
	assert(find_path(store, "BIO.TXT", &it) && !it.deleted);
	syncd_store_close(store);

	/* bad options */
	assert(sync_engine_run(pair_run, &run, NULL, &rep) == RRA_ERR_ARG);
	syncd_store_t *s2 = fresh_store();
	options(&o, s2);
	o.stream[SYNC_STREAM_FILES] = false;
	assert(sync_engine_run(pair_run, &run, &o, &rep) == RRA_ERR_ARG && rep.error[0]);
	syncd_store_close(s2);
}

/* ---- 8. the codec seam ---- */
static void test_codec(void)
{
	assert(sync_codec_kind_for_datastore("File") == STORE_KIND_FILES);
	assert(sync_codec_kind_for_datastore("Task") == STORE_KIND_TASKS);
	assert(sync_codec_kind_for_datastore("Appointment") == STORE_KIND_CALENDAR);
	assert(sync_codec_kind_for_datastore("Inbox") == STORE_KIND_OTHER);

	/* a synthetic Contact record decodes to a vCard carrying the UID we pass */
	rb_t b;
	rb_init(&b);
	rb_str(&b, 0x4013, "Ada Example");
	rb_str(&b, 0x3a11, "Example");
	rb_finish(&b);
	sync_codec_options_t co = { .uid = "11111111-2222-4333-8444-555555555555" };
	sync_decoded_t d;
	sync_codec_decode(STORE_KIND_CONTACTS, b.data, b.len, &co, &d);
	assert(d.have && d.decoded.status != STORE_DECODE_FAILED && d.decoded.body && d.decoded.length);
	assert(!strcmp(d.decoded.media_type, "text/vcard"));
	assert(strstr((const char *)d.decoded.body, "UID:11111111-2222-4333-8444-555555555555"));
	assert(strstr(d.summary, "Ada"));
	sync_decoded_free(&d);

	/* a Task record decodes to a VTODO */
	rb_init(&b);
	rb_str(&b, 0x0037, "Water the plants");
	rb_finish(&b);
	sync_codec_decode(STORE_KIND_TASKS, b.data, b.len, &co, &d);
	assert(d.have && !strcmp(d.decoded.media_type, "text/calendar"));
	if (d.decoded.status != STORE_DECODE_FAILED)
		assert(strstr((const char *)d.decoded.body, "VTODO"));
	sync_decoded_free(&d);

	/* garbage: recorded as failed, never a crash, raw is still storable */
	sync_codec_decode(STORE_KIND_CALENDAR, (const uint8_t *)"garbage!", 8, &co, &d);
	assert(d.have && d.decoded.status == STORE_DECODE_FAILED);
	sync_decoded_free(&d);
	sync_codec_decode(STORE_KIND_FILES, (const uint8_t *)"\x20\x00", 2, NULL, &d);
	assert(d.have && d.decoded.status == STORE_DECODE_FAILED);
	sync_decoded_free(&d);
	sync_codec_decode(STORE_KIND_OTHER, (const uint8_t *)"abc", 3, NULL, &d);
	assert(!d.have);

	/* encode: files work, PIM kinds say "no encoder" until the PIM thread's encoders land */
	store_item_info_t it;
	memset(&it, 0, sizeof(it));
	snprintf(it.path, sizeof(it.path), "dir/a.txt");
	uint8_t *p = NULL;
	size_t n = 0;
	char why[100];
	assert(sync_codec_encode(STORE_KIND_FILES, &it, (const uint8_t *)"hi", 2, NULL, 0, NULL, &p, &n, why, sizeof(why)) ==
		SYNC_CODEC_OK);
	static rra_file_object_t f;
	assert(rra_file_object_decode(p, n, &f) == RRA_OK && !strcmp(f.path, "dir\\a.txt") && f.content_length == 2);
	free(p);
	snprintf(it.path, sizeof(it.path), "../escape");
	assert(sync_codec_encode(STORE_KIND_FILES, &it, (const uint8_t *)"hi", 2, NULL, 0, NULL, &p, &n, why, sizeof(why)) ==
		SYNC_CODEC_INVALID && why[0]);
	/* PIM kinds: off unless the caller allows it (the [sync] push_pim switch) */
	static const char todo[] = "BEGIN:VCALENDAR\r\nBEGIN:VTODO\r\nSUMMARY:Buy milk\r\nEND:VTODO\r\nEND:VCALENDAR\r\n";
	sync_codec_options_t pim_off = { .uid = "u" }, pim_co = { .uid = "u", .allow_pim_encode = true };
	assert(sync_codec_encode(STORE_KIND_TASKS, &it, (const uint8_t *)todo, sizeof(todo) - 1, NULL, 0, NULL, &p, &n, why,
		sizeof(why)) == SYNC_CODEC_UNSUPPORTED && strstr(why, "push_pim") && !p);
	assert(sync_codec_encode(STORE_KIND_TASKS, &it, (const uint8_t *)todo, sizeof(todo) - 1, NULL, 0, &pim_off, &p, &n, why,
		sizeof(why)) == SYNC_CODEC_UNSUPPORTED && !p);
	/* allowed, they go through pim_encode: a task encodes; half a calendar is invalid;
	 * a recurring event is "unsupported" (stays pending) until recurrence can be written */
	assert(sync_codec_encode(STORE_KIND_TASKS, &it, (const uint8_t *)"BEGIN:VCALENDAR", 15, NULL, 0, &pim_co, &p, &n, why,
		sizeof(why)) == SYNC_CODEC_INVALID && why[0] && !p);
	assert(sync_codec_encode(STORE_KIND_TASKS, &it, (const uint8_t *)todo, sizeof(todo) - 1, NULL, 0, &pim_co, &p, &n, why,
		sizeof(why)) == SYNC_CODEC_OK && p && n > 8);
	sync_decoded_t back;
	sync_codec_decode(STORE_KIND_TASKS, p, n, &pim_co, &back);
	assert(back.have && back.body && strstr(back.body, "SUMMARY:Buy milk"));
	/* an unedited text gives back the identical payload */
	uint8_t *p2 = NULL;
	size_t n2 = 0;
	assert(sync_codec_encode(STORE_KIND_TASKS, &it, (const uint8_t *)back.body, strlen(back.body), p, n, &pim_co, &p2, &n2, why,
		sizeof(why)) == SYNC_CODEC_OK && n2 == n && memcmp(p, p2, n) == 0);
	free(p2);
	sync_decoded_free(&back);
	free(p);
	static const char rec[] = "BEGIN:VCALENDAR\r\nBEGIN:VEVENT\r\nSUMMARY:Weekly\r\nDTSTART:20270105T150000Z\r\n"
		"DTEND:20270105T160000Z\r\nRRULE:FREQ=WEEKLY\r\nEND:VEVENT\r\nEND:VCALENDAR\r\n";
	assert(sync_codec_encode(STORE_KIND_CALENDAR, &it, (const uint8_t *)rec, sizeof(rec) - 1, NULL, 0, &pim_co, &p, &n, why,
		sizeof(why)) == SYNC_CODEC_UNSUPPORTED && strstr(why, "recurrence") && !p);
	static const char ev[] = "BEGIN:VCALENDAR\r\nBEGIN:VEVENT\r\nSUMMARY:Once\r\nDTSTART:20270105T150000Z\r\n"
		"DTEND:20270105T160000Z\r\nEND:VEVENT\r\nEND:VCALENDAR\r\n";
	assert(sync_codec_encode(STORE_KIND_CALENDAR, &it, (const uint8_t *)ev, sizeof(ev) - 1, NULL, 0, &pim_co, &p, &n, why,
		sizeof(why)) == SYNC_CODEC_OK);
	sync_codec_decode(STORE_KIND_CALENDAR, p, n, &pim_co, &back);
	assert(back.have && back.decoded.dt_start == 1799161200 && back.decoded.dt_end == 1799164800); /* index times */
	sync_decoded_free(&back);
	free(p);
}

/* ---- the partnership was emptied; the store also holds versions older than the device's ---- */

static void add_contact(fwd_t *d, uint32_t id, const char *name)
{
	rb_t r;
	rb_init(&r);
	rb_str(&r, 0x4013, name);
	rb_finish(&r);
	fwd_add(d, id, r.data, r.len, true);
}

/* Puts an old raw payload over whatever the store has, as importing an old capture once did. */
static void store_old_raw(syncd_store_t *store, store_kind_t kind, const char *datastore, uint32_t id,
	const uint8_t *data, size_t len, char uid[STORE_UID_SIZE])
{
	syncd_store_sync_t *s = NULL;
	int64_t coll = 0;
	assert(syncd_store_sync_begin(store, "nada", "nada", 0x7a04054c, STORE_CONFLICT_DEVICE_WINS, &s) == STORE_OK);
	assert(syncd_store_sync_collection(s, kind, NULL, datastore, FWD_FILE_TYPE, &coll) == STORE_OK);
	store_raw_t raw = { .type_id = FWD_FILE_TYPE, .object_id = id, .payload = data, .length = len };
	store_item_info_t it;
	store_put_result_t res;
	assert(syncd_store_sync_put(s, coll, &raw, NULL, NULL, &it, &res) == STORE_OK && res != STORE_PUT_UNCHANGED);
	assert(syncd_store_sync_commit(s, "ok", NULL) == STORE_OK);
	snprintf(uid, STORE_UID_SIZE, "%s", it.uid);
}

static void store_old_contact(syncd_store_t *store, uint32_t id, const char *name, char uid[STORE_UID_SIZE])
{
	rb_t r;
	rb_init(&r);
	rb_str(&r, 0x4013, name);
	rb_finish(&r);
	store_old_raw(store, STORE_KIND_CONTACTS, "Contact", id, r.data, r.len, uid);
}

static size_t live_contacts(syncd_store_t *store)
{
	int64_t coll = 0;
	store_item_info_t *items = NULL;
	size_t n = 0;
	assert(syncd_store_collection_find(store, "nada", STORE_KIND_CONTACTS, NULL, &coll) == STORE_OK);
	assert(syncd_store_list(store, coll, NULL, 0, 0, 0, &items, &n) == STORE_OK);
	free(items);
	return n;
}

static void contacts_setup(fwd_t *dev, syncd_store_t **store, sync_engine_options_t *o, runner_t *run)
{
	memset(dev, 0, sizeof(*dev));
	dev->next_id = 0x0f002000;
	dev->store_type_name = "Contact";
	dev->put_reports_unchanged = true;
	add_contact(dev, 0x02001230, "Ada");
	add_contact(dev, 0x060024d7, "Bob now");
	*store = fresh_store();
	*run = (runner_t){ .dev = dev, .gate = &GATE_ALL };
	options(o, *store);
	o->stream[SYNC_STREAM_FILES] = false;
	o->stream[SYNC_STREAM_CONTACTS] = true;
	o->write = GATE_ALL;
	o->push_pim = true;
	sync_engine_report_t rep;
	assert(sync_engine_run(pair_run, run, o, &rep) == RRA_OK && rep.streams[SYNC_STREAM_CONTACTS].created == 2);
}

static void test_partnership_emptied(void)
{
	static fwd_t dev;
	syncd_store_t *store;
	sync_engine_options_t o;
	runner_t run;
	sync_engine_report_t rep;
	const sync_engine_stream_report_t *c = &rep.streams[SYNC_STREAM_CONTACTS];

	/* same data on both sides: every object is read once and recognised, nothing is written to the device */
	contacts_setup(&dev, &store, &o, &run);
	dev.no_partner = true;
	assert(sync_engine_run(pair_run, &run, &o, &rep) == RRA_OK && !strcmp(rep.result, "ok") && !rep.have_partner);
	assert(c->fetched == 2 && c->relinked == 2 && c->created == 0 && c->removed == 0 && live_contacts(store) == 2);
	assert(sync_engine_run(pair_run, &run, &o, &rep) == RRA_OK && c->fetched == 0);
	assert(dev.puts_new == 0 && dev.puts_update == 0 && dev.deletes == 0 && dev.count == 2);
	fwd_free(&dev);
	syncd_store_close(store);

	/* the store holds an older version of one contact and one the device no longer has, both without text: the
	 * device's version comes in as an item of its own; the old ones cannot be sent and stay behind */
	char old[STORE_UID_SIZE], gone[STORE_UID_SIZE];
	contacts_setup(&dev, &store, &o, &run);
	store_old_contact(store, 0x060024d7, "Bob before", old);
	store_old_contact(store, 0x0200122f, "Gone", gone);
	dev.no_partner = true;
	assert(sync_engine_run(pair_run, &run, &o, &rep) == RRA_OK && !strcmp(rep.result, "partial"));
	assert(c->fetched == 2 && c->relinked == 1 && c->created == 1 && c->push_failed == 2 && live_contacts(store) == 4);
	assert(dev.puts_new == 0 && dev.puts_update == 0 && dev.deletes == 0 && dev.count == 2);
	/* deleting the leftovers on the host does not touch the device */
	store_item_info_t it;
	assert(syncd_store_get(store, old, &it) == STORE_OK && !it.have_object_id && !it.have_decoded);
	assert(syncd_store_get(store, gone, &it) == STORE_OK && !it.have_object_id);
	assert(syncd_store_delete(store, old, STORE_ORIGIN_API, "test", STORE_REV_ANY, NULL) == STORE_OK);
	assert(syncd_store_delete(store, gone, STORE_ORIGIN_API, "test", STORE_REV_ANY, NULL) == STORE_OK);
	assert(sync_engine_run(pair_run, &run, &o, &rep) == RRA_OK && !strcmp(rep.result, "ok"));
	assert(dev.puts_new == 0 && dev.deletes == 0 && dev.count == 2 && live_contacts(store) == 2);
	fwd_free(&dev);
	syncd_store_close(store);

	/* with the partnership still there, a normal run does not notice the old version; a full one repairs it in place */
	contacts_setup(&dev, &store, &o, &run);
	store_old_contact(store, 0x060024d7, "Bob before", old);
	assert(sync_engine_run(pair_run, &run, &o, &rep) == RRA_OK && c->fetched == 0);
	assert(syncd_store_get(store, old, &it) == STORE_OK && !it.have_decoded);
	o.full = true;
	assert(sync_engine_run(pair_run, &run, &o, &rep) == RRA_OK && c->updated == 1);
	assert(syncd_store_get(store, old, &it) == STORE_OK && it.have_decoded && !strcmp(it.summary, "Bob now"));
	assert(dev.puts_new == 0 && dev.puts_update == 0 && dev.deletes == 0);
	fwd_free(&dev);
	syncd_store_close(store);

	/* files are recognised by their path, so an older version is replaced by the device's */
	device_like_hardware(&dev);
	store = fresh_store();
	run = (runner_t){ .dev = &dev, .gate = &GATE_ALL };
	options(&o, store);
	o.write = GATE_ALL;
	assert(sync_engine_run(pair_run, &run, &o, &rep) == RRA_OK);
	assert(find_path(store, "BIO.TXT", &it));
	uint8_t *p = NULL;
	size_t n = 0;
	assert(rra_file_object_encode(RRA_FILE_ATTR_FILE, "BIO.TXT", (const uint8_t *)"old", 3, &p, &n) == RRA_OK);
	syncd_store_sync_t *s = NULL;
	assert(syncd_store_sync_begin(store, "nada", "nada", 0x7a04054c, STORE_CONFLICT_DEVICE_WINS, &s) == STORE_OK);
	store_raw_t raw = { .type_id = FWD_FILE_TYPE, .object_id = 0x0f001d76, .payload = p, .length = n };
	store_decoded_t d = { .media_type = "application/octet-stream", .in_raw = true, .raw_offset = n - 3, .length = 3,
		.path = "BIO.TXT", .summary = "BIO.TXT", .decoder_version = 1, .status = STORE_DECODE_OK };
	assert(syncd_store_sync_put(s, files_collection(store), &raw, &d, NULL, NULL, NULL) == STORE_OK);
	assert(syncd_store_sync_commit(s, "ok", NULL) == STORE_OK);
	free(p);
	expect_content(store, it.uid, "old");
	dev.no_partner = true;
	assert(sync_engine_run(pair_run, &run, &o, &rep) == RRA_OK && !strcmp(rep.result, "ok"));
	assert(rep.streams[SYNC_STREAM_FILES].relinked == 3 && rep.streams[SYNC_STREAM_FILES].created == 0);
	expect_content(store, it.uid, "hello from the device");
	assert(dev.puts_new == 0 && dev.puts_update == 0 && dev.deletes == 0 && dev.count == 3);
	fwd_free(&dev);
	syncd_store_close(store);
}

/* ---------------- live mode ---------------- */

#define LIVE_NEW_ID 0x0f003000u

/* runs on the fake device's thread, mid-session */
static void device_acts(void *fwd, char what)
{
	fwd_t *d = fwd;
	uint32_t id = LIVE_NEW_ID, bio = 0x0f001d76;
	switch (what) {
	case 'c': /* create */
		add_file(d, id, "NEW.TXT", "made while docked", true);
		fd_send_notify_ids(d->cmd_fd, RRA_NOTIFY_UPDATE, FWD_FILE_TYPE, 1, &id, 1, false);
		break;
	case 'e': /* one edit, two notices, as seen on the hardware */
		set_file(d, bio, "BIO.TXT", "edited once");
		fd_send_notify_ids(d->cmd_fd, RRA_NOTIFY_UPDATE, FWD_FILE_TYPE, 1, &bio, 1, false);
		fd_send_notify_ids(d->cmd_fd, RRA_NOTIFY_UPDATE, FWD_FILE_TYPE, 1, &bio, 1, false);
		break;
	case 'r': /* an edit that is announced again while it is fetched */
		set_file(d, bio, "BIO.TXT", "edited twice");
		d->renotify_on_get = true;
		fd_send_notify_ids(d->cmd_fd, RRA_NOTIFY_UPDATE, FWD_FILE_TYPE, 1, &bio, 1, false);
		break;
	case 'd':
		fwd_remove(d, id);
		fd_send_notify_ids(d->cmd_fd, RRA_NOTIFY_UPDATE, FWD_FILE_TYPE, 0, &id, 1, false);
		break;
	}
}

typedef struct {
	fwd_t *dev;
	syncd_store_t *store;
	int wake[2];
	unsigned bits;
	int caught_up, batches, step;
	int64_t asked; /* when the last change was made */
} live_t;

static int64_t test_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void act(live_t *l, char what)
{
	l->asked = test_ms();
	assert(write(l->dev->ctl[1], &what, 1) == 1);
}

static unsigned live_take(void *ctx)
{
	live_t *l = ctx;
	char b;
	assert(read(l->wake[0], &b, 1) == 1);
	unsigned bits = l->bits;
	l->bits = 0;
	return bits;
}

static void live_caught_up(void *ctx, const sync_engine_report_t *r)
{
	live_t *l = ctx;
	l->caught_up++;
	assert(strcmp(r->result, "ok") == 0 && r->streams[SYNC_STREAM_FILES].acked == 3);
	act(l, 'c');
}

static bool live_begin(void *ctx)
{
	(void)ctx;
	return true;
}

static void live_end(void *ctx, const sync_engine_report_t *r)
{
	live_t *l = ctx;
	assert(r && strcmp(r->result, "ok") == 0);
	const sync_engine_stream_report_t *s = &r->streams[SYNC_STREAM_FILES];
	store_item_info_t info;
	l->batches++;
	switch (l->step++) {
	case 0:
		assert(s->fetched == 1 && s->created == 1 && s->acked == 1 && s->removed == 0);
		assert(test_ms() - l->asked >= 400 && r->live_latency_ms >= 400); /* device notices wait */
		act(l, 'e');
		break;
	case 1: /* the duplicate notice costs nothing */
		assert(s->fetched == 1 && s->updated == 1 && s->acked == 1);
		assert(find_path(l->store, "BIO.TXT", &info));
		expect_content(l->store, info.uid, "edited once");
		act(l, 'r');
		break;
	case 2: /* announced again during the fetch: stored, but not acknowledged */
		assert(s->fetched == 1 && s->updated == 1 && s->acked == 0 && s->ack_withheld == 1);
		assert(fwd_find(l->dev, 0x0f001d76)->changed);
		break; /* ... and the next batch comes by itself */
	case 3:
		assert(s->fetched == 1 && s->unchanged == 1 && s->acked == 1);
		assert(!fwd_find(l->dev, 0x0f001d76)->changed);
		act(l, 'd');
		break;
	case 4: /* an explicit deletion; then the host writes */
		assert(s->removed == 1 && s->fetched == 0 && !find_path(l->store, "NEW.TXT", &info));
		host_put_file(l->store, NULL, "HOST.TXT", "from the host", &info);
		l->bits = SYNC_LIVE_HOST;
		l->asked = test_ms();
		assert(write(l->wake[1], "w", 1) == 1);
		break;
	case 5:
		assert(s->pushed_created == 1 && s->removed == 0 && l->dev->puts_new == 1);
		assert(test_ms() - l->asked < 350); /* a host write does not wait for the device's quiet period */
		act(l, 'X'); /* undocked */
		break;
	default:
		assert(!"a batch nobody caused: an echo loop");
	}
}

static void test_live(void)
{
	fwd_t dev;
	device_like_hardware(&dev);
	dev.have_ctl = true;
	dev.on_ctl = device_acts;
	assert(pipe(dev.ctl) == 0);
	syncd_store_t *store = fresh_store();
	live_t l = { .dev = &dev, .store = store };
	assert(pipe(l.wake) == 0);
	runner_t run = { .dev = &dev, .gate = &GATE_ALL };
	sync_live_hooks_t h = { .wake_fd = l.wake[0], .take = live_take, .caught_up = live_caught_up,
		.batch_begin = live_begin, .batch_end = live_end, .ctx = &l, .quiet_ms = 400, .host_quiet_ms = 40,
		.max_wait_ms = 2000 };
	sync_engine_options_t o;
	options(&o, store);
	o.write.allow_put = o.write.allow_delete = true;
	o.live = &h;
	sync_engine_report_t rep;
	assert(sync_engine_run(pair_run, &run, &o, &rep) == RRA_OK);
	assert(l.caught_up == 1 && l.batches == 6 && rep.live_end == SYNC_LIVE_LINK && run.runs == 1);
	assert(dev.forbidden == 0);
	syncd_store_close(store);
	fwd_free(&dev);
	close(dev.ctl[0]);
	close(dev.ctl[1]);
	close(l.wake[0]);
	close(l.wake[1]);
}

/* Unknown on hardware: does an acknowledgement raise a notice? If it does, the
 * fetch-and-acknowledge cycle must end by itself. */
static void loop_end(void *ctx, const sync_engine_report_t *r)
{
	live_t *l = ctx;
	assert(r && strcmp(r->result, "ok") == 0);
	l->batches++;
}

static void loop_caught_up(void *ctx, const sync_engine_report_t *r)
{
	(void)r;
	((live_t *)ctx)->caught_up++;
}

static volatile sig_atomic_t g_stop;

static void *stop_later(void *arg)
{
	live_t *l = arg;
	usleep(900 * 1000);
	g_stop = 1;
	assert(write(l->wake[1], "s", 1) == 1);
	return NULL;
}

static void test_live_ack_notice(void)
{
	fwd_t dev;
	device_like_hardware(&dev);
	dev.notify_on_ack = true;
	syncd_store_t *store = fresh_store();
	live_t l = { .dev = &dev, .store = store };
	assert(pipe(l.wake) == 0);
	runner_t run = { .dev = &dev, .gate = &GATE_ALL };
	sync_live_hooks_t h = { .wake_fd = l.wake[0], .take = live_take, .caught_up = loop_caught_up,
		.batch_begin = live_begin, .batch_end = loop_end, .ctx = &l, .quiet_ms = 50, .max_wait_ms = 200 };
	sync_engine_options_t o;
	options(&o, store);
	o.live = &h;
	o.cancel = &g_stop;
	pthread_t t;
	assert(pthread_create(&t, NULL, stop_later, &l) == 0);
	sync_engine_report_t rep;
	assert(sync_engine_run(pair_run, &run, &o, &rep) == RRA_OK);
	pthread_join(t, NULL);
	assert(rep.live_end == SYNC_LIVE_STOPPED && l.batches == 3 && dev.acks == 9);
	syncd_store_close(store);
	fwd_free(&dev);
	close(l.wake[0]);
	close(l.wake[1]);
}

/* ---- the host folder ---- */

typedef struct {
	file_mirror_config_t cfg;
	file_mirror_report_t in, out;
	char dir[200], state[200];
	uint64_t seen;
} folder_t;

static bool folder_import(void *ctx)
{
	folder_t *f = ctx;
	f->seen = file_mirror_signature(&f->cfg);
	file_mirror_import(&f->cfg, &f->in);
	return f->in.host_new || f->in.host_changed || f->in.host_deleted;
}

static void folder_export(void *ctx, sync_engine_report_t *r)
{
	folder_t *f = ctx;
	(void)r;
	file_mirror_export(&f->cfg, &f->out);
	f->seen = file_mirror_signature(&f->cfg);
}

static bool folder_changed(void *ctx)
{
	folder_t *f = ctx;
	uint64_t now = file_mirror_signature(&f->cfg);
	bool changed = now != f->seen;
	f->seen = now;
	return changed;
}

static void folder_init(folder_t *f, syncd_store_t *store, sync_folder_hooks_t *h)
{
	memset(f, 0, sizeof(*f));
	snprintf(f->dir, sizeof(f->dir), "%s.home/nada", g_root);
	snprintf(f->state, sizeof(f->state), "%s.mirror", g_root);
	f->cfg = (file_mirror_config_t){ .store = store, .device_key = "nada", .device_name = "nada", .folder = f->dir,
		.uid = geteuid(), .gid = getegid(), .user = "me", .state_path = f->state };
	*h = (sync_folder_hooks_t){ .ctx = f, .import = folder_import, .export = folder_export,
		.changed = folder_changed, .poll_ms = 30 };
}

static const char *at(const folder_t *f, const char *rel)
{
	static char path[4][400];
	static int i;
	i = (i + 1) % 4;
	snprintf(path[i], sizeof(path[i]), "%s/%s", f->dir, rel);
	return path[i];
}

static void spit(const char *path, const char *text)
{
	FILE *fp = fopen(path, "w");
	assert(fp && fputs(text, fp) >= 0 && fclose(fp) == 0);
}

static bool holds(const char *path, const char *text)
{
	char buf[256] = "";
	FILE *fp = fopen(path, "r");
	if (!fp)
		return false;
	size_t n = fread(buf, 1, sizeof(buf) - 1, fp);
	fclose(fp);
	return n == strlen(text) && !memcmp(buf, text, n);
}

static void folder_run(runner_t *run, sync_engine_options_t *o, sync_engine_report_t *rep)
{
	assert(sync_engine_run(pair_run, run, o, rep) == RRA_OK);
	assert(!strcmp(rep->result, "ok"));
}

static void test_folder(void)
{
	static fwd_t dev;
	device_like_hardware(&dev);
	syncd_store_t *store = fresh_store();
	runner_t run = { .dev = &dev, .gate = &GATE_ALL };
	sync_engine_options_t o;
	options(&o, store);
	folder_t f;
	sync_folder_hooks_t h;
	folder_init(&f, store, &h);
	o.folder = &h;
	sync_engine_report_t rep;
	char buf[128];
	store_item_info_t it;

	/* device files appear */
	folder_run(&run, &o, &rep);
	assert(!f.out.paused && f.out.written == 3 && holds(at(&f, "BIO.TXT"), "hello from the device"));

	/* a second run moves nothing */
	size_t gets = dev.gets;
	folder_run(&run, &o, &rep);
	assert(dev.gets == gets && !dev.puts_new && f.in.host_new == 0 && f.in.host_changed == 0 && f.out.written == 0);

	/* push off: host changes are recorded and stay put */
	spit(at(&f, "NOTE.TXT"), "written on the host");
	spit(at(&f, "BIO.TXT"), "edited on the host");
	assert(unlink(at(&f, "CAPT0000.BMP")) == 0);
	folder_run(&run, &o, &rep);
	assert(f.in.host_new == 1 && f.in.host_changed == 1 && f.in.host_deleted == 1);
	assert(!dev.puts_new && !dev.deletes && fwd_find(&dev, 0x0f001f45));
	assert(!strcmp(dev_content(&dev, 0x0f001d76, buf, sizeof(buf), NULL, 0), "hello from the device"));
	assert(holds(at(&f, "BIO.TXT"), "edited on the host") && access(at(&f, "CAPT0000.BMP"), F_OK) != 0);

	/* push on, deletes off */
	o.write.allow_put = true;
	folder_run(&run, &o, &rep);
	assert(dev.puts_new == 1 && !dev.deletes);
	assert(!strcmp(dev_content(&dev, 0x0f001d76, buf, sizeof(buf), NULL, 0), "edited on the host"));
	o.write.allow_delete = true;
	folder_run(&run, &o, &rep);
	assert(dev.deletes == 1 && !fwd_find(&dev, 0x0f001f45));
	size_t puts = dev.puts_new;
	gets = dev.gets;
	folder_run(&run, &o, &rep);
	assert(dev.puts_new == puts && dev.deletes == 1 && f.out.written == 0 && f.out.removed == 0);

	/* device edit, and a new file in a directory */
	set_file(&dev, 0x0f001d76, "BIO.TXT", "edited on the device");
	add_file(&dev, 0x0f003000, "sub\\deep.txt", "deep", true);
	folder_run(&run, &o, &rep);
	assert(holds(at(&f, "BIO.TXT"), "edited on the device") && holds(at(&f, "sub/deep.txt"), "deep"));
	puts = dev.puts_new;
	folder_run(&run, &o, &rep);
	assert(dev.puts_new == puts && f.in.host_new == 0); /* "sub" is not sent back as a new object */

	/* changed on both sides: the device wins, the folder's version is kept */
	spit(at(&f, "BIO.TXT"), "host side");
	set_file(&dev, 0x0f001d76, "BIO.TXT", "device side");
	folder_run(&run, &o, &rep);
	assert(holds(at(&f, "BIO.TXT"), "device side") && holds(at(&f, "BIO.TXT.syncd-conflict"), "host side"));

	/* skipped: links, hidden and temporary files, names the device cannot hold, a case twin */
	assert(symlink("/etc/passwd", at(&f, "link.txt")) == 0);
	spit(at(&f, ".hidden"), "x");
	spit(at(&f, "draft.tmp"), "x");
	spit(at(&f, "what?.txt"), "x");
	spit(at(&f, "bio.txt"), "other case");
	puts = dev.puts_new;
	folder_run(&run, &o, &rep);
	assert(dev.puts_new == puts && f.in.host_new == 0 && f.in.host_deleted == 0 && f.in.skipped == 2);
	assert(strstr(f.in.problems, "upper/lower case"));
	assert(unlink(at(&f, "link.txt")) == 0 && unlink(at(&f, "what?.txt")) == 0 && unlink(at(&f, "bio.txt")) == 0);

	/* a case-only rename must not delete the device's file */
	size_t deletes = dev.deletes;
	assert(rename(at(&f, "NOTE.TXT"), at(&f, "note.txt")) == 0);
	folder_run(&run, &o, &rep);
	assert(dev.deletes == deletes && f.in.host_deleted == 0);
	assert(rename(at(&f, "note.txt"), at(&f, "NOTE.TXT")) == 0);

	/* the folder renamed away, then an empty stand-in: nothing is deleted or written */
	char away[256];
	snprintf(away, sizeof(away), "%s.away", f.dir);
	assert(rename(f.dir, away) == 0);
	folder_run(&run, &o, &rep);
	assert(f.in.paused && f.out.paused && dev.deletes == deletes && access(f.dir, F_OK) != 0);
	assert(mkdir(f.dir, 0755) == 0);
	folder_run(&run, &o, &rep);
	assert(f.in.paused && dev.deletes == deletes && access(at(&f, "BIO.TXT"), F_OK) != 0);
	assert(rmdir(f.dir) == 0 && rename(away, f.dir) == 0);
	folder_run(&run, &o, &rep);
	assert(!f.in.paused && f.in.host_deleted == 0);

	/* everything removed but the folder itself is still ours: unexpectedly empty */
	assert(unlink(at(&f, "BIO.TXT")) == 0 && unlink(at(&f, "NOTE.TXT")) == 0 && unlink(at(&f, "CAPT0001.BMP")) == 0 &&
		unlink(at(&f, "sub/deep.txt")) == 0 && rmdir(at(&f, "sub")) == 0);
	assert(unlink(at(&f, "BIO.TXT.syncd-conflict")) == 0 && unlink(at(&f, ".hidden")) == 0 &&
		unlink(at(&f, "draft.tmp")) == 0);
	folder_run(&run, &o, &rep);
	assert(f.in.paused && dev.deletes == deletes && find_path(store, "BIO.TXT", &it));
	spit(at(&f, "NEW.TXT"), "meant it");
	folder_run(&run, &o, &rep);
	assert(!f.in.paused && f.in.host_deleted >= 3 && dev.deletes >= deletes + 3);

	/* deletion and rename on the device reach the folder */
	add_file(&dev, 0x0f003100, "gone.txt", "soon", true);
	folder_run(&run, &o, &rep);
	assert(holds(at(&f, "gone.txt"), "soon"));
	set_file(&dev, 0x0f003100, "renamed.txt", "soon");
	folder_run(&run, &o, &rep);
	assert(access(at(&f, "gone.txt"), F_OK) != 0 && holds(at(&f, "renamed.txt"), "soon"));
	fwd_remove(&dev, 0x0f003100);
	folder_run(&run, &o, &rep);
	assert(access(at(&f, "renamed.txt"), F_OK) != 0);

	assert(dev.forbidden == 0);
	syncd_store_close(store);
	fwd_free(&dev);
}

/* As root: the folder belongs to, and is accessed as, another user. */
static void test_folder_user(void)
{
	if (geteuid() != 0)
		return;
	static fwd_t dev;
	device_like_hardware(&dev);
	syncd_store_t *store = fresh_store();
	runner_t run = { .dev = &dev, .gate = &GATE_ALL };
	sync_engine_options_t o;
	options(&o, store);
	folder_t f;
	sync_folder_hooks_t h;
	folder_init(&f, store, &h);
	f.cfg.uid = 65534;
	f.cfg.gid = 65534;
	f.cfg.user = "nobody";
	o.folder = &h;
	char home[200];
	snprintf(home, sizeof(home), "%s.home", g_root);
	assert(mkdir(home, 0700) == 0 && chown(home, 65534, 65534) == 0);
	sync_engine_report_t rep;
	folder_run(&run, &o, &rep);
	struct stat st;
	assert(f.out.written == 3 && stat(at(&f, "BIO.TXT"), &st) == 0 && st.st_uid == 65534 && st.st_gid == 65534);
	assert(geteuid() == 0 && setfsuid((uid_t)-1) == 0);
	/* a folder that user may not enter is not touched with root's powers */
	assert(chown(home, 0, 0) == 0);
	folder_run(&run, &o, &rep);
	assert(f.in.paused && f.out.paused);
	syncd_store_close(store);
	fwd_free(&dev);
}

/* The files stream on a held session: folder changes wake it, both directions. */
static folder_t g_live_folder;

static void folder_live_end(void *ctx, const sync_engine_report_t *r)
{
	live_t *l = ctx;
	assert(r && !strcmp(r->result, "ok"));
	const sync_engine_stream_report_t *s = &r->streams[SYNC_STREAM_FILES];
	l->batches++;
	switch (l->step++) {
	case 0: /* the device's new file */
		assert(s->created == 1);
		break;
	case 1: /* the file dropped into the folder */
		assert(s->pushed_created == 1 && l->dev->puts_new == 1);
		act(l, 'X');
		break;
	default:
		assert(!"an echo loop");
	}
}

static void *folder_drop(void *arg)
{
	usleep(1200 * 1000);
	spit(at(&g_live_folder, "LIVE.TXT"), "dropped in while docked");
	(void)arg;
	return NULL;
}

static void test_folder_live(void)
{
	static fwd_t dev;
	device_like_hardware(&dev);
	dev.have_ctl = true;
	dev.on_ctl = device_acts;
	assert(pipe(dev.ctl) == 0);
	syncd_store_t *store = fresh_store();
	live_t l = { .dev = &dev, .store = store };
	assert(pipe(l.wake) == 0);
	runner_t run = { .dev = &dev, .gate = &GATE_ALL };
	sync_live_hooks_t live = { .wake_fd = l.wake[0], .take = live_take, .caught_up = live_caught_up,
		.batch_begin = live_begin, .batch_end = folder_live_end, .ctx = &l, .quiet_ms = 100, .host_quiet_ms = 40,
		.max_wait_ms = 2000 };
	sync_engine_options_t o;
	options(&o, store);
	o.write.allow_put = o.write.allow_delete = true;
	o.live = &live;
	sync_folder_hooks_t h;
	folder_init(&g_live_folder, store, &h);
	o.folder = &h;
	sync_engine_report_t rep;
	pthread_t t;
	assert(pthread_create(&t, NULL, folder_drop, NULL) == 0);
	assert(sync_engine_run(pair_run, &run, &o, &rep) == RRA_OK);
	pthread_join(t, NULL);
	assert(l.batches == 2 && rep.live_end == SYNC_LIVE_LINK && !dev.forbidden);
	assert(access(at(&g_live_folder, "NEW.TXT"), F_OK) == 0); /* the device's live create reached the folder */
	syncd_store_close(store);
	fwd_free(&dev);
}

static void test_folder_resolve(void)
{
	char out[256], why[200];
	assert(file_mirror_resolve("~/J", NULL, "nada", "/home/e", out, sizeof(out), why, sizeof(why)) &&
		!strcmp(out, "/home/e/J/nada"));
	assert(file_mirror_resolve("J", "", "nada", "/home/e", out, sizeof(out), why, sizeof(why)) &&
		!strcmp(out, "/home/e/J/nada"));
	assert(file_mirror_resolve("/srv/x", NULL, "nada", "/home/e", out, sizeof(out), why, sizeof(why)) &&
		!strcmp(out, "/srv/x/nada"));
	assert(file_mirror_resolve("", "/srv/own", "nada", "/home/e", out, sizeof(out), why, sizeof(why)) &&
		!strcmp(out, "/srv/own"));
	assert(!file_mirror_resolve("", "", "nada", "/home/e", out, sizeof(out), why, sizeof(why)) && !why[0]);
	assert(!file_mirror_resolve("~bob/x", NULL, "nada", "/home/e", out, sizeof(out), why, sizeof(why)) && why[0]);
	assert(!file_mirror_resolve("/srv", NULL, "..", "/home/e", out, sizeof(out), why, sizeof(why)) && why[0]);
}

int main(void)
{
	test_folder_resolve();
	test_folder();
	test_folder_user();
	test_folder_live();
	test_codec();
	test_first_sync_and_ack();
	test_read_only();
	test_device_changes();
	test_text_uid_helper();
	test_text_uid_survives_device_edit();
	test_push();
	test_partnership_emptied();
	test_conflicts();
	test_no_ack_without_store();
	test_safety();
	test_live();
	test_live_ack_notice();
	char cmd[200];
	snprintf(cmd, sizeof(cmd), "rm -rf /tmp/test_sync_engine.%d.*", (int)getpid());
	if (system(cmd) != 0)
		return 1;
	printf("sync engine: all tests passed\n");
	return 0;
}
