/* SPDX-License-Identifier: MIT */
/* The canonical store: identity, the two forms, change tracking, device sync
 * state, conflicts, re-pairing, crash behaviour of blob writes. */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include <sqlite3.h>
#include "../syncd_store.h"

#include <assert.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

static char g_root[256];
static int g_roots;

static syncd_store_t *fresh(void)
{
	char tmpl[] = "/tmp/syncd-store-test-XXXXXX";
	assert(mkdtemp(tmpl));
	snprintf(g_root, sizeof(g_root), "%s/store", tmpl);
	g_roots++;
	syncd_store_t *s = NULL;
	assert(syncd_store_open(g_root, &s) == STORE_OK);
	return s;
}

static store_raw_t raw_of(uint32_t oid, const char *text)
{
	store_raw_t r = {.type_id = 0x2715, .object_id = oid, .flags = 0, .payload = (const uint8_t *)text, .length = strlen(text)};
	return r;
}

static store_decoded_t vcard(const char *text, const char *summary)
{
	store_decoded_t d = {.media_type = "text/vcard", .body = (const uint8_t *)text, .length = strlen(text),
		.summary = summary, .decoder_version = 1, .status = STORE_DECODE_OK};
	return d;
}

static void expect_decoded(syncd_store_t *s, const char *uid, const char *want)
{
	uint8_t *b = NULL;
	size_t n = 0;
	assert(syncd_store_read_decoded(s, uid, 0, SIZE_MAX, &b, &n) == STORE_OK);
	assert(n == strlen(want) && memcmp(b, want, n) == 0);
	free(b);
}

static void expect_raw(syncd_store_t *s, const char *uid, const char *want)
{
	uint8_t *b = NULL;
	size_t n = 0;
	assert(syncd_store_read_raw(s, uid, 0, SIZE_MAX, &b, &n) == STORE_OK);
	assert(n == strlen(want) && memcmp(b, want, n) == 0);
	free(b);
}

/* One device read: create, unchanged, update; uid stays, rev and seq move. */
static void test_device_read_cycle(void)
{
	syncd_store_t *s = fresh();
	syncd_store_sync_t *t = NULL;
	assert(syncd_store_sync_begin(s, "nada", "nada (Jornada 720)", 0x7a04054c, STORE_CONFLICT_DEVICE_WINS, &t) == STORE_OK);
	int64_t c = 0;
	assert(syncd_store_sync_collection(t, STORE_KIND_CONTACTS, NULL, "Contact", 0x2715, &c) == STORE_OK);

	store_raw_t r1 = raw_of(0x02001230, "RAW-ADA-1");
	store_decoded_t d1 = vcard("BEGIN:VCARD\r\nFN:Ada\r\nEND:VCARD\r\n", "Ada");
	store_item_info_t a;
	store_put_result_t res;
	assert(syncd_store_sync_put(t, c, &r1, &d1, NULL, &a, &res) == STORE_OK);
	assert(res == STORE_PUT_CREATED && a.rev == 1 && !a.pending && a.have_object_id && a.object_id == 0x02001230);
	assert(strlen(a.uid) == 36 && a.have_raw && a.have_decoded && strcmp(a.summary, "Ada") == 0);

	/* not visible to host readers until a checkpoint */
	store_item_info_t probe;
	assert(syncd_store_get(s, a.uid, &probe) == STORE_ERR_NOT_FOUND);
	assert(syncd_store_sync_checkpoint(t) == STORE_OK);
	assert(syncd_store_get(s, a.uid, &probe) == STORE_OK && probe.rev == 1);
	expect_decoded(s, a.uid, "BEGIN:VCARD\r\nFN:Ada\r\nEND:VCARD\r\n");
	expect_raw(s, a.uid, "RAW-ADA-1");

	/* same payload again: unchanged, no new revision */
	store_item_info_t again;
	assert(syncd_store_sync_put(t, c, &r1, &d1, NULL, &again, &res) == STORE_OK);
	assert(res == STORE_PUT_UNCHANGED && again.rev == 1 && strcmp(again.uid, a.uid) == 0);

	/* changed on the device: same uid, new rev */
	store_raw_t r2 = raw_of(0x02001230, "RAW-ADA-2");
	store_decoded_t d2 = vcard("BEGIN:VCARD\r\nFN:Ada L\r\nEND:VCARD\r\n", "Ada L");
	assert(syncd_store_sync_put(t, c, &r2, &d2, NULL, &again, &res) == STORE_OK);
	assert(res == STORE_PUT_UPDATED && again.rev == 2 && strcmp(again.uid, a.uid) == 0 && !again.pending);

	/* a second sync for the same device is refused while this one is open */
	syncd_store_sync_t *t2 = NULL;
	assert(syncd_store_sync_begin(s, "nada", NULL, 0x7a04054c, STORE_CONFLICT_DEVICE_WINS, &t2) == STORE_ERR_BUSY);

	store_sync_summary_t sum;
	assert(syncd_store_sync_commit(t, "ok", &sum) == STORE_OK);
	assert(sum.created == 1 && sum.updated == 1 && sum.unchanged == 1 && sum.run_id == 1);

	store_collection_info_t ci;
	assert(syncd_store_collection_info(s, c, &ci) == STORE_OK);
	assert(ci.seq == 2 && ci.item_count == 1 && ci.pending_count == 0 && strcmp(ci.rra_datastore, "Contact") == 0);
	assert(strcmp(ci.name, "default") == 0 && strcmp(ci.device_key, "nada") == 0);

	/* survives a reopen */
	syncd_store_close(s);
	assert(syncd_store_open(g_root, &s) == STORE_OK);
	expect_decoded(s, a.uid, "BEGIN:VCARD\r\nFN:Ada L\r\nEND:VCARD\r\n");
	int64_t found = 0;
	assert(syncd_store_collection_find(s, "nada", STORE_KIND_CONTACTS, NULL, &found) == STORE_OK && found == c);
	assert(syncd_store_collection_find(s, "nada", STORE_KIND_TASKS, NULL, &found) == STORE_ERR_NOT_FOUND);
	syncd_store_close(s);
}

/* Abort drops everything since the last checkpoint and nothing before it. */
static void test_abort(void)
{
	syncd_store_t *s = fresh();
	syncd_store_sync_t *t = NULL;
	assert(syncd_store_sync_begin(s, "dev", NULL, 1, STORE_CONFLICT_DEVICE_WINS, &t) == STORE_OK);
	int64_t c = 0;
	assert(syncd_store_sync_collection(t, STORE_KIND_TASKS, NULL, "Task", 0x2714, &c) == STORE_OK);
	store_raw_t r1 = raw_of(1, "one"), r2 = raw_of(2, "two");
	store_item_info_t a, b;
	assert(syncd_store_sync_put(t, c, &r1, NULL, NULL, &a, NULL) == STORE_OK);
	assert(syncd_store_sync_checkpoint(t) == STORE_OK);
	assert(syncd_store_sync_put(t, c, &r2, NULL, NULL, &b, NULL) == STORE_OK);
	syncd_store_sync_abort(t);
	store_item_info_t probe;
	assert(syncd_store_get(s, a.uid, &probe) == STORE_OK && !probe.have_decoded && probe.have_raw);
	assert(syncd_store_get(s, b.uid, &probe) == STORE_ERR_NOT_FOUND);
	/* and the device is free for the next sync */
	assert(syncd_store_sync_begin(s, "dev", NULL, 1, STORE_CONFLICT_DEVICE_WINS, &t) == STORE_OK);
	syncd_store_sync_abort(t);
	syncd_store_close(s);
}

/* Host edit -> pending -> push list -> pushed with a NEW object id. */
static void test_host_edit_and_push(void)
{
	syncd_store_t *s = fresh();
	syncd_store_sync_t *t = NULL;
	int64_t c = 0;
	assert(syncd_store_sync_begin(s, "dev", NULL, 7, STORE_CONFLICT_DEVICE_WINS, &t) == STORE_OK);
	assert(syncd_store_sync_collection(t, STORE_KIND_CONTACTS, NULL, "Contact", 0x2715, &c) == STORE_OK);
	store_raw_t r1 = raw_of(0x100, "RAW-1");
	store_decoded_t d1 = vcard("V1", "one");
	store_item_info_t a;
	assert(syncd_store_sync_put(t, c, &r1, &d1, NULL, &a, NULL) == STORE_OK);
	assert(syncd_store_sync_commit(t, "ok", NULL) == STORE_OK);

	/* optimistic concurrency */
	store_decoded_t d2 = vcard("V2-host", "one edited");
	store_item_info_t e;
	assert(syncd_store_put(s, c, a.uid, &d2, STORE_ORIGIN_DAV, "nana", 99, &e) == STORE_ERR_CONFLICT && e.rev == 1);
	assert(syncd_store_put(s, c, a.uid, &d2, STORE_ORIGIN_DAV, "nana", STORE_REV_NEW, &e) == STORE_ERR_CONFLICT);
	assert(syncd_store_put(s, c, a.uid, &d2, STORE_ORIGIN_DAV, "nana", 1, &e) == STORE_OK);
	assert(e.rev == 2 && e.pending && e.device_synced_rev == 1 && e.origin == STORE_ORIGIN_DAV);
	assert(strcmp(e.origin_detail, "nana") == 0 && e.have_object_id);
	expect_raw(s, a.uid, "RAW-1"); /* the base the codec encodes over is still there */

	/* a new item made on the host, with a client-chosen uid, and one that is deleted again */
	store_decoded_t d3 = vcard("V-new", "new");
	store_item_info_t n, gone;
	assert(syncd_store_put(s, c, "client-chosen@host", &d3, STORE_ORIGIN_API, "app", STORE_REV_NEW, &n) == STORE_OK);
	assert(n.rev == 3 && n.pending && !n.have_object_id && !n.have_raw);
	assert(syncd_store_put(s, c, NULL, &d3, STORE_ORIGIN_API, "app", STORE_REV_ANY, &gone) == STORE_OK);
	assert(syncd_store_delete(s, gone.uid, STORE_ORIGIN_API, "app", gone.rev, &gone) == STORE_OK && gone.deleted);
	assert(syncd_store_put(s, c, "bad uid/../x", &d3, STORE_ORIGIN_API, "app", STORE_REV_ANY, &e) == STORE_ERR_INVALID);
	assert(syncd_store_put(s, c, "nope", &d3, STORE_ORIGIN_API, "app", 5, &e) == STORE_ERR_NOT_FOUND);

	store_collection_info_t ci;
	assert(syncd_store_collection_info(s, c, &ci) == STORE_OK && ci.pending_count == 3 && ci.item_count == 2);

	assert(syncd_store_sync_begin(s, "dev", NULL, 7, STORE_CONFLICT_DEVICE_WINS, &t) == STORE_OK);
	store_push_t *push = NULL;
	size_t np = 0;
	assert(syncd_store_sync_pending(t, c, false, &push, &np) == STORE_OK);
	assert(np == 2); /* the never-sent tombstone needs no device work */
	assert(push[0].op == STORE_PUSH_UPDATE && strcmp(push[0].item.uid, a.uid) == 0 && push[0].item.rev == 2);
	assert(push[1].op == STORE_PUSH_CREATE && strcmp(push[1].item.uid, "client-chosen@host") == 0);

	/* the device answers the update with a different id (librra: new_object_id) */
	store_raw_t sent = raw_of(0, "RAW-2-encoded");
	assert(syncd_store_sync_pushed(t, a.uid, 2, 0x555, &sent) == STORE_OK);
	store_raw_t sent2 = raw_of(0, "RAW-new-encoded");
	assert(syncd_store_sync_pushed(t, "client-chosen@host", 3, 0x556, &sent2) == STORE_OK);
	assert(syncd_store_sync_pushed(t, a.uid, 9, 0x555, &sent) == STORE_ERR_INVALID);
	free(push);
	store_sync_summary_t sum;
	assert(syncd_store_sync_commit(t, "ok", &sum) == STORE_OK && sum.pushed == 2);

	assert(syncd_store_get(s, a.uid, &e) == STORE_OK);
	assert(!e.pending && e.object_id == 0x555 && e.rev == 2); /* content unchanged for host readers: same rev */
	expect_raw(s, a.uid, "RAW-2-encoded");
	expect_decoded(s, a.uid, "V2-host");
	assert(syncd_store_collection_info(s, c, &ci) == STORE_OK && ci.pending_count == 0);

	/* the device now reports the object under its new id with the bytes we sent: unchanged */
	assert(syncd_store_sync_begin(s, "dev", NULL, 7, STORE_CONFLICT_DEVICE_WINS, &t) == STORE_OK);
	store_raw_t echo = raw_of(0x555, "RAW-2-encoded");
	store_put_result_t res;
	assert(syncd_store_sync_put(t, c, &echo, NULL, NULL, &e, &res) == STORE_OK && res == STORE_PUT_UNCHANGED);
	assert(strcmp(e.uid, a.uid) == 0);

	/* host delete of a device item -> DELETE push -> tombstone settled */
	assert(syncd_store_sync_commit(t, "ok", NULL) == STORE_OK);
	assert(syncd_store_delete(s, a.uid, STORE_ORIGIN_API, "app", STORE_REV_ANY, &e) == STORE_OK && e.pending && e.deleted);
	assert(syncd_store_sync_begin(s, "dev", NULL, 7, STORE_CONFLICT_DEVICE_WINS, &t) == STORE_OK);
	assert(syncd_store_sync_pending(t, c, false, &push, &np) == STORE_OK && np == 1 && push[0].op == STORE_PUSH_DELETE);
	assert(push[0].item.object_id == 0x555);
	assert(syncd_store_sync_pushed(t, a.uid, push[0].item.rev, 0, NULL) == STORE_OK);
	free(push);
	assert(syncd_store_sync_commit(t, "ok", NULL) == STORE_OK);
	assert(syncd_store_get(s, a.uid, &e) == STORE_OK && e.deleted && !e.pending && !e.have_object_id);

	/* tombstones the device knows about can be pruned */
	size_t removed = 0;
	assert(syncd_store_prune_tombstones(s, time(NULL) + 10, &removed) == STORE_OK && removed == 2);
	assert(syncd_store_get(s, a.uid, &e) == STORE_ERR_NOT_FOUND);
	syncd_store_close(s);
}

static void conflict_setup(syncd_store_t *s, store_conflict_policy_t policy, int64_t *c, store_item_info_t *a,
	syncd_store_sync_t **t)
{
	assert(syncd_store_sync_begin(s, "dev", NULL, 7, policy, t) == STORE_OK);
	assert(syncd_store_sync_collection(*t, STORE_KIND_CONTACTS, NULL, "Contact", 0x2715, c) == STORE_OK);
	store_raw_t r1 = raw_of(0x100, "RAW-1");
	store_decoded_t d1 = vcard("V1", "one");
	assert(syncd_store_sync_put(*t, *c, &r1, &d1, NULL, a, NULL) == STORE_OK);
	assert(syncd_store_sync_commit(*t, "ok", NULL) == STORE_OK);
	store_decoded_t d2 = vcard("V2-host", "host edit");
	store_item_info_t e;
	assert(syncd_store_put(s, *c, a->uid, &d2, STORE_ORIGIN_API, "app", 1, &e) == STORE_OK);
	assert(syncd_store_sync_begin(s, "dev", NULL, 7, policy, t) == STORE_OK);
}

static void test_conflicts(void)
{
	store_raw_t r2 = raw_of(0x100, "RAW-2-device");
	store_decoded_t d2 = vcard("V2-device", "device edit");
	store_item_info_t a, e;
	store_put_result_t res;
	syncd_store_sync_t *t;
	int64_t c;
	store_sync_summary_t sum;
	store_check_report_t rep;

	/* device wins: the device version becomes current, the host edit is kept in history */
	syncd_store_t *s = fresh();
	conflict_setup(s, STORE_CONFLICT_DEVICE_WINS, &c, &a, &t);
	assert(syncd_store_sync_put(t, c, &r2, &d2, NULL, &e, &res) == STORE_OK);
	assert(res == STORE_PUT_CONFLICT_DEVICE_WON && strcmp(e.uid, a.uid) == 0 && !e.pending && e.rev == 3);
	assert(syncd_store_sync_commit(t, "ok", &sum) == STORE_OK && sum.conflicts == 1);
	expect_decoded(s, a.uid, "V2-device");
	/* blobs: RAW-1, V1 (previous), V2-host (conflict loser), RAW-2-device, V2-device: all still referenced */
	assert(syncd_store_check(s, false, &rep) == STORE_OK);
	assert(rep.blobs_referenced == 5 && rep.blobs_ok == 5 && rep.orphans_found == 0);
	syncd_store_close(s);

	/* host wins: the host edit stays current and pending, encoded over the device's newest raw */
	s = fresh();
	conflict_setup(s, STORE_CONFLICT_HOST_WINS, &c, &a, &t);
	assert(syncd_store_sync_put(t, c, &r2, &d2, NULL, &e, &res) == STORE_OK);
	assert(res == STORE_PUT_CONFLICT_HOST_WON && e.pending && e.rev == 2);
	assert(syncd_store_sync_commit(t, "ok", NULL) == STORE_OK);
	expect_decoded(s, a.uid, "V2-host");
	expect_raw(s, a.uid, "RAW-2-device");
	assert(syncd_store_check(s, false, &rep) == STORE_OK && rep.blobs_missing == 0 && rep.orphans_found == 0);
	syncd_store_close(s);

	/* duplicate: two items; the host one will be sent as a new object */
	s = fresh();
	conflict_setup(s, STORE_CONFLICT_DUPLICATE, &c, &a, &t);
	assert(syncd_store_sync_put(t, c, &r2, &d2, NULL, &e, &res) == STORE_OK);
	assert(res == STORE_PUT_CONFLICT_DUPLICATED && strcmp(e.uid, a.uid) != 0 && e.object_id == 0x100);
	store_push_t *push = NULL;
	size_t np = 0;
	assert(syncd_store_sync_pending(t, c, false, &push, &np) == STORE_OK);
	assert(np == 1 && push[0].op == STORE_PUSH_CREATE && strcmp(push[0].item.uid, a.uid) == 0);
	free(push);
	assert(syncd_store_sync_commit(t, "ok", NULL) == STORE_OK);
	store_collection_info_t ci;
	assert(syncd_store_collection_info(s, c, &ci) == STORE_OK && ci.item_count == 2);
	syncd_store_close(s);

	/* device deleted what the host edited. device wins: tombstone. host wins: resent as new. */
	s = fresh();
	conflict_setup(s, STORE_CONFLICT_DEVICE_WINS, &c, &a, &t);
	assert(syncd_store_sync_deleted(t, c, 0x100) == STORE_OK);
	assert(syncd_store_sync_deleted(t, c, 0x100) == STORE_ERR_NOT_FOUND);
	assert(syncd_store_sync_commit(t, "ok", NULL) == STORE_OK);
	assert(syncd_store_get(s, a.uid, &e) == STORE_OK && e.deleted && !e.pending);
	syncd_store_close(s);

	s = fresh();
	conflict_setup(s, STORE_CONFLICT_HOST_WINS, &c, &a, &t);
	assert(syncd_store_sync_deleted(t, c, 0x100) == STORE_OK);
	assert(syncd_store_sync_pending(t, c, false, &push, &np) == STORE_OK && np == 1 && push[0].op == STORE_PUSH_CREATE);
	free(push);
	assert(syncd_store_sync_commit(t, "ok", NULL) == STORE_OK);
	assert(syncd_store_get(s, a.uid, &e) == STORE_OK && !e.deleted && e.pending);
	syncd_store_close(s);
}

/* Deletes reported by the device, explicitly and through a complete inventory. */
static void test_device_deletes_and_feed(void)
{
	syncd_store_t *s = fresh();
	syncd_store_sync_t *t = NULL;
	int64_t c = 0;
	assert(syncd_store_sync_begin(s, "dev", NULL, 7, STORE_CONFLICT_DEVICE_WINS, &t) == STORE_OK);
	assert(syncd_store_sync_collection(t, STORE_KIND_TASKS, NULL, "Task", 0x2714, &c) == STORE_OK);
	store_item_info_t it[4];
	char text[4][16];
	for (int i = 0; i < 4; i++) {
		snprintf(text[i], sizeof(text[i]), "task-%d", i);
		store_raw_t r = raw_of(10 + (uint32_t)i, text[i]);
		assert(syncd_store_sync_put(t, c, &r, NULL, NULL, &it[i], NULL) == STORE_OK);
	}
	assert(syncd_store_sync_commit(t, "ok", NULL) == STORE_OK);

	store_item_info_t *ch = NULL;
	size_t n = 0;
	uint64_t cursor = 0;
	assert(syncd_store_changes(s, c, 0, 0, &ch, &n, &cursor) == STORE_OK && n == 4 && cursor == 4);
	free(ch);
	assert(syncd_store_changes(s, c, cursor, 0, &ch, &n, &cursor) == STORE_OK && n == 0 && cursor == 4);
	free(ch);

	assert(syncd_store_sync_begin(s, "dev", NULL, 7, STORE_CONFLICT_DEVICE_WINS, &t) == STORE_OK);
	assert(syncd_store_sync_deleted(t, c, 10) == STORE_OK);
	uint32_t still[] = {13, 11}; /* 12 is missing from the complete list */
	size_t del = 0;
	assert(syncd_store_sync_inventory(t, c, still, 2, &del) == STORE_OK && del == 1);
	store_sync_summary_t sum;
	assert(syncd_store_sync_commit(t, "ok", &sum) == STORE_OK && sum.deleted == 2);

	/* the feed reports both tombstones, in order, and pages with a limit */
	assert(syncd_store_changes(s, c, 4, 1, &ch, &n, &cursor) == STORE_OK && n == 1 && cursor == 5);
	assert(ch[0].deleted && strcmp(ch[0].uid, it[0].uid) == 0);
	free(ch);
	assert(syncd_store_changes(s, c, cursor, 1, &ch, &n, &cursor) == STORE_OK && n == 1 && cursor == 6);
	assert(ch[0].deleted && strcmp(ch[0].uid, it[2].uid) == 0);
	free(ch);
	assert(syncd_store_list(s, c, NULL, 0, 0, 0, &ch, &n) == STORE_OK && n == 2);
	free(ch);
	assert(syncd_store_changes(s, 9999, 0, 0, &ch, &n, &cursor) == STORE_ERR_NOT_FOUND);
	syncd_store_close(s);
}

/* A new partnership id: object ids restart, items are matched, not duplicated. */
static void test_repair(void)
{
	syncd_store_t *s = fresh();
	syncd_store_sync_t *t = NULL;
	int64_t c = 0;
	assert(syncd_store_sync_begin(s, "dev", NULL, 0x1111, STORE_CONFLICT_DEVICE_WINS, &t) == STORE_OK);
	assert(syncd_store_sync_collection(t, STORE_KIND_CONTACTS, NULL, "Contact", 0x2715, &c) == STORE_OK);
	store_raw_t ra = raw_of(0x10, "RAW-A"), rb = raw_of(0x11, "RAW-B");
	store_item_info_t a, b, e;
	assert(syncd_store_sync_put(t, c, &ra, NULL, NULL, &a, NULL) == STORE_OK);
	assert(syncd_store_sync_put(t, c, &rb, NULL, NULL, &b, NULL) == STORE_OK);
	assert(syncd_store_sync_commit(t, "ok", NULL) == STORE_OK);

	/* hard reset + new partnership: A is back under another id, B is gone, C is new */
	assert(syncd_store_sync_begin(s, "dev", NULL, 0x2222, STORE_CONFLICT_DEVICE_WINS, &t) == STORE_OK);
	assert(syncd_store_get(s, a.uid, &e) == STORE_OK && !e.have_object_id); /* old ids mean nothing now */
	store_raw_t ra2 = raw_of(0x900, "RAW-A"), rc = raw_of(0x901, "RAW-C");
	store_put_result_t res;
	assert(syncd_store_sync_put(t, c, &ra2, NULL, NULL, &e, &res) == STORE_OK);
	assert(res == STORE_PUT_RELINKED && strcmp(e.uid, a.uid) == 0 && e.rev == a.rev && e.object_id == 0x900);
	assert(syncd_store_sync_put(t, c, &rc, NULL, NULL, &e, &res) == STORE_OK && res == STORE_PUT_CREATED);
	store_push_t *push = NULL;
	size_t np = 0;
	assert(syncd_store_sync_pending(t, c, false, &push, &np) == STORE_OK && np == 0);
	free(push);
	assert(syncd_store_sync_pending(t, c, true, &push, &np) == STORE_OK && np == 1);
	assert(push[0].op == STORE_PUSH_CREATE && strcmp(push[0].item.uid, b.uid) == 0); /* the device lacks B */
	free(push);
	store_sync_summary_t sum;
	assert(syncd_store_sync_commit(t, "ok", &sum) == STORE_OK && sum.relinked == 1 && sum.created == 1);
	store_collection_info_t ci;
	assert(syncd_store_collection_info(s, c, &ci) == STORE_OK && ci.item_count == 3);

	/* going back to the first partnership id finds its old mapping again */
	assert(syncd_store_sync_begin(s, "dev", NULL, 0x1111, STORE_CONFLICT_DEVICE_WINS, &t) == STORE_OK);
	assert(syncd_store_get(s, b.uid, &e) == STORE_OK && e.have_object_id && e.object_id == 0x11);
	syncd_store_sync_abort(t);
	syncd_store_close(s);
}

/* File objects: content is a slice of the raw payload, stored once; paths are checked. */
static void test_files(void)
{
	syncd_store_t *s = fresh();
	syncd_store_sync_t *t = NULL;
	int64_t c = 0;
	assert(syncd_store_sync_begin(s, "dev", NULL, 7, STORE_CONFLICT_DEVICE_WINS, &t) == STORE_OK);
	assert(syncd_store_sync_collection(t, STORE_KIND_FILES, NULL, "File", 0x2712, &c) == STORE_OK);
	const char payload[] = "HDR:BIO.TXT:hello, jornada";
	store_raw_t r = raw_of(0x0f001d76, payload);
	store_decoded_t d = {.media_type = "application/octet-stream", .in_raw = true, .raw_offset = 12, .length = 14,
		.path = "notes/BIO.TXT", .summary = "BIO.TXT", .decoder_version = 1, .status = STORE_DECODE_OK};
	store_item_info_t f, e;
	assert(syncd_store_sync_put(t, c, &r, &d, NULL, &f, NULL) == STORE_OK);
	assert(strcmp(f.path, "notes/BIO.TXT") == 0 && f.decoded_length == 14);

	store_decoded_t bad = d;
	store_raw_t r2 = raw_of(0x0f001d77, payload);
	bad.path = "../etc/passwd";
	assert(syncd_store_sync_put(t, c, &r2, &bad, NULL, NULL, NULL) == STORE_ERR_INVALID);
	bad.path = "/abs";
	assert(syncd_store_sync_put(t, c, &r2, &bad, NULL, NULL, NULL) == STORE_ERR_INVALID);
	bad.path = "a//b";
	assert(syncd_store_sync_put(t, c, &r2, &bad, NULL, NULL, NULL) == STORE_ERR_INVALID);
	bad.path = "ok";
	bad.raw_offset = 20;
	assert(syncd_store_sync_put(t, c, &r2, &bad, NULL, NULL, NULL) == STORE_ERR_INVALID);
	assert(syncd_store_sync_commit(t, "ok", NULL) == STORE_OK);

	expect_decoded(s, f.uid, "hello, jornada");
	uint8_t *part = NULL;
	size_t n = 0;
	assert(syncd_store_read_decoded(s, f.uid, 7, 3, &part, &n) == STORE_OK && n == 3 && memcmp(part, "jor", 3) == 0);
	free(part);
	assert(syncd_store_read_decoded(s, f.uid, 100, 3, &part, &n) == STORE_OK && n == 0);
	free(part);
	store_check_report_t rep;
	assert(syncd_store_check(s, false, &rep) == STORE_OK && rep.blobs_referenced == 1); /* stored once */

	/* a re-paired device reports the same path under a new id with new content: same item, updated */
	assert(syncd_store_sync_begin(s, "dev", NULL, 8, STORE_CONFLICT_DEVICE_WINS, &t) == STORE_OK);
	const char payload2[] = "HDR:BIO.TXT:HELLO again";
	store_raw_t r3 = raw_of(0x42, payload2);
	store_decoded_t d3 = d;
	d3.length = 11;
	store_put_result_t res;
	assert(syncd_store_sync_put(t, c, &r3, &d3, NULL, &e, &res) == STORE_OK);
	assert(res == STORE_PUT_RELINKED && strcmp(e.uid, f.uid) == 0 && e.rev == 2);
	assert(syncd_store_sync_commit(t, "ok", NULL) == STORE_OK);
	expect_decoded(s, f.uid, "HELLO again");

	/* re-pushing the unedited file with different raw bytes must not break its decoded slice */
	assert(syncd_store_sync_begin(s, "dev", NULL, 8, STORE_CONFLICT_DEVICE_WINS, &t) == STORE_OK);
	store_raw_t sent = raw_of(0, "DIFFERENT-HEADER:BIO.TXT:HELLO again");
	assert(syncd_store_sync_pushed(t, f.uid, 2, 0x43, &sent) == STORE_OK);
	assert(syncd_store_sync_commit(t, "ok", NULL) == STORE_OK);
	expect_decoded(s, f.uid, "HELLO again");
	syncd_store_close(s);
}

/* Calendar time-range listing and paging. */
static void test_list_ranges(void)
{
	syncd_store_t *s = fresh();
	int64_t c = 0;
	assert(syncd_store_collection_ensure(s, "dev", "Dev", STORE_KIND_CALENDAR, NULL, &c) == STORE_OK);
	struct {
		const char *uid;
		int64_t a, b;
	} ev[] = {{"e1", 100, 200}, {"e2", 300, 400}, {"e3-recurring", 50, 0}, {"e4-untimed", 0, 0}, {"e5", 900, 950}};
	for (size_t i = 0; i < 5; i++) {
		store_decoded_t d = {.media_type = "text/calendar", .body = (const uint8_t *)"X", .length = 1, .summary = ev[i].uid,
			.dt_start = ev[i].a, .dt_end = ev[i].b, .status = STORE_DECODE_OK};
		assert(syncd_store_put(s, c, ev[i].uid, &d, STORE_ORIGIN_DAV, "u", STORE_REV_NEW, NULL) == STORE_OK);
	}
	store_item_info_t *l = NULL;
	size_t n = 0;
	assert(syncd_store_list(s, c, NULL, 0, 250, 500, &l, &n) == STORE_OK);
	assert(n == 3 && strcmp(l[0].uid, "e2") == 0 && strcmp(l[1].uid, "e3-recurring") == 0 && strcmp(l[2].uid, "e4-untimed") == 0);
	free(l);
	assert(syncd_store_list(s, c, NULL, 0, 0, 60, &l, &n) == STORE_OK && n == 2); /* e3, e4 */
	free(l);
	assert(syncd_store_list(s, c, NULL, 2, 0, 0, &l, &n) == STORE_OK && n == 2 && strcmp(l[1].uid, "e2") == 0);
	free(l);
	assert(syncd_store_list(s, c, "e2", 2, 0, 0, &l, &n) == STORE_OK && n == 2 && strcmp(l[0].uid, "e3-recurring") == 0);
	free(l);
	store_collection_info_t *cols = NULL;
	assert(syncd_store_collections(s, NULL, &cols, &n) == STORE_OK && n == 1 && cols[0].item_count == 5);
	free(cols);
	assert(syncd_store_collections(s, "other", &cols, &n) == STORE_OK && n == 0);
	free(cols);
	syncd_store_close(s);
}

/* Raw first, decoded later; a better codec replaces the decoded form. */
static void test_redecode(void)
{
	syncd_store_t *s = fresh();
	syncd_store_sync_t *t = NULL;
	int64_t c = 0;
	assert(syncd_store_sync_begin(s, "dev", NULL, 7, STORE_CONFLICT_DEVICE_WINS, &t) == STORE_OK);
	assert(syncd_store_sync_collection(t, STORE_KIND_CONTACTS, NULL, "Contact", 0x2715, &c) == STORE_OK);
	store_raw_t r = raw_of(1, "RAW");
	store_item_info_t a, e;
	assert(syncd_store_sync_put(t, c, &r, NULL, NULL, &a, NULL) == STORE_OK);
	assert(syncd_store_sync_commit(t, "ok", NULL) == STORE_OK);
	uint8_t *b = NULL;
	size_t n = 0;
	assert(syncd_store_read_decoded(s, a.uid, 0, SIZE_MAX, &b, &n) == STORE_ERR_NOT_FOUND);

	store_decoded_t d1 = vcard("DECODED v1", "x");
	assert(syncd_store_redecode(s, a.uid, &d1) == STORE_OK);
	assert(syncd_store_get(s, a.uid, &e) == STORE_OK && e.rev == 2 && !e.pending && e.decoder_version == 1);
	assert(syncd_store_redecode(s, a.uid, &d1) == STORE_OK); /* same text: no new revision */
	assert(syncd_store_get(s, a.uid, &e) == STORE_OK && e.rev == 2);

	/* the next device read brings a newer codec's output for the same raw */
	assert(syncd_store_sync_begin(s, "dev", NULL, 7, STORE_CONFLICT_DEVICE_WINS, &t) == STORE_OK);
	store_decoded_t d2 = vcard("DECODED v2", "x");
	d2.decoder_version = 2;
	store_put_result_t res;
	assert(syncd_store_sync_put(t, c, &r, &d2, NULL, &e, &res) == STORE_OK && res == STORE_PUT_UPDATED && e.rev == 3);
	assert(syncd_store_sync_put(t, c, &r, &d1, NULL, &e, &res) == STORE_OK && res == STORE_PUT_UNCHANGED); /* older codec ignored */
	assert(syncd_store_sync_commit(t, "ok", NULL) == STORE_OK);
	expect_decoded(s, a.uid, "DECODED v2");

	/* a waiting host edit is never overwritten by a re-decode */
	store_decoded_t host = vcard("HOST", "x");
	assert(syncd_store_put(s, c, a.uid, &host, STORE_ORIGIN_API, "app", STORE_REV_ANY, NULL) == STORE_OK);
	assert(syncd_store_redecode(s, a.uid, &d1) == STORE_ERR_CONFLICT);
	assert(syncd_store_redecode(s, "missing", &d1) == STORE_ERR_NOT_FOUND);
	syncd_store_close(s);
}

/* A failed blob write keeps nothing, leaves no row, and check finds the debris. */
static void test_crash_points(void)
{
	syncd_store_t *s = fresh();
	syncd_store_sync_t *t = NULL;
	int64_t c = 0;
	assert(syncd_store_sync_begin(s, "dev", NULL, 7, STORE_CONFLICT_DEVICE_WINS, &t) == STORE_OK);
	assert(syncd_store_sync_collection(t, STORE_KIND_CONTACTS, NULL, "Contact", 0x2715, &c) == STORE_OK);
	store_raw_t good = raw_of(1, "GOOD"), r = raw_of(2, "PAYLOAD-THAT-FAILS");
	store_item_info_t g;
	assert(syncd_store_sync_put(t, c, &good, NULL, NULL, &g, NULL) == STORE_OK);

	syncd_store_fault_stage = 1;
	assert(syncd_store_sync_put(t, c, &r, NULL, NULL, NULL, NULL) == STORE_ERR_IO);
	syncd_store_fault_stage = 2;
	assert(syncd_store_sync_put(t, c, &r, NULL, NULL, NULL, NULL) == STORE_ERR_IO);
	syncd_store_fault_stage = 0;
	assert(strstr(syncd_store_last_error(s), "fault injected"));
	/* the failed object did not disturb the good one, and the transaction is still usable */
	store_sync_summary_t sum;
	assert(syncd_store_sync_commit(t, "partial", &sum) == STORE_OK && sum.created == 1);

	store_item_info_t *l = NULL;
	size_t n = 0;
	assert(syncd_store_list(s, c, NULL, 0, 0, 0, &l, &n) == STORE_OK && n == 1);
	free(l);
	store_check_report_t rep;
	assert(syncd_store_check(s, false, &rep) == STORE_OK);
	assert(rep.blobs_referenced == 1 && rep.blobs_ok == 1 && rep.orphans_found == 1 && rep.orphans_removed == 0);
	assert(syncd_store_check(s, true, &rep) == STORE_OK && rep.orphans_removed == 1);
	assert(syncd_store_check(s, false, &rep) == STORE_OK && rep.orphans_found == 0);

	/* damage a referenced blob on disk: reads refuse it, check reports it */
	char path[600];
	snprintf(path, sizeof(path), "%s/blobs/%.2s/%s", g_root, g.raw_sha256, g.raw_sha256);
	FILE *f = fopen(path, "w");
	assert(f);
	fputs("EVIL", f);
	fclose(f);
	uint8_t *b = NULL;
	assert(syncd_store_read_raw(s, g.uid, 0, SIZE_MAX, &b, &n) == STORE_ERR_CORRUPT);
	assert(syncd_store_check(s, false, &rep) == STORE_OK && rep.blobs_corrupt == 1);
	assert(unlink(path) == 0);
	assert(syncd_store_check(s, false, &rep) == STORE_OK && rep.blobs_missing == 1);
	syncd_store_close(s);
}

/* The index checks and the online backup. */
static void test_hardening_and_backup(void)
{
	syncd_store_t *s = fresh();
	char src_root[512];
	snprintf(src_root, sizeof(src_root), "%s", g_root);
	syncd_store_sync_t *t = NULL;
	int64_t c = 0;
	assert(syncd_store_sync_begin(s, "dev", NULL, 7, STORE_CONFLICT_DEVICE_WINS, &t) == STORE_OK);
	assert(syncd_store_sync_collection(t, STORE_KIND_CONTACTS, NULL, "Contact", 0x2715, &c) == STORE_OK);
	store_raw_t r1 = raw_of(1, "ONE"), r2 = raw_of(2, "TWO");
	store_item_info_t a, b;
	assert(syncd_store_sync_put(t, c, &r1, NULL, NULL, &a, NULL) == STORE_OK);
	assert(syncd_store_sync_put(t, c, &r2, NULL, NULL, &b, NULL) == STORE_OK);
	assert(syncd_store_sync_commit(t, "ok", NULL) == STORE_OK);
	store_decoded_t host = vcard("HOST", "x");
	assert(syncd_store_put(s, c, a.uid, &host, STORE_ORIGIN_API, "app", STORE_REV_ANY, NULL) == STORE_OK); /* makes an item_prev row */

	store_check_report_t rep;
	assert(syncd_store_check(s, false, &rep) == STORE_OK && store_check_clean(&rep));
	assert(rep.db_ok && strcmp(rep.db_message, "ok") == 0 && rep.orphan_rows == 0 && rep.length_mismatches == 0);
	assert(rep.blobs_referenced >= 3 && rep.blobs_ok == rep.blobs_referenced);

	/* backup: a complete store of its own */
	char dest[600];
	snprintf(dest, sizeof(dest), "%s.backup", src_root);
	store_backup_report_t bk;
	assert(syncd_store_backup(s, dest, &bk) == STORE_OK);
	assert(bk.blobs_copied == rep.blobs_referenced && bk.blobs_missing == 0 && bk.blobs_corrupt == 0 && bk.bytes_copied > 0);
	syncd_store_t *copy = NULL;
	assert(syncd_store_open(dest, &copy) == STORE_OK);
	store_check_report_t crep;
	assert(syncd_store_check(copy, false, &crep) == STORE_OK && store_check_clean(&crep));
	assert(crep.blobs_referenced == rep.blobs_referenced && crep.orphans_found == 0);
	uint8_t *buf = NULL;
	size_t n = 0;
	assert(syncd_store_read_raw(copy, b.uid, 0, SIZE_MAX, &buf, &n) == STORE_OK && n == 3 && memcmp(buf, "TWO", 3) == 0);
	free(buf);
	store_item_info_t ca, sa;
	assert(syncd_store_get(s, a.uid, &sa) == STORE_OK && syncd_store_get(copy, a.uid, &ca) == STORE_OK && ca.rev == sa.rev && ca.rev > 1);
	expect_decoded(copy, a.uid, "HOST");
	syncd_store_close(copy);

	/* refusals: not into a used directory, not onto itself */
	assert(syncd_store_backup(s, dest, &bk) == STORE_ERR_CONFLICT);
	assert(syncd_store_backup(s, src_root, &bk) == STORE_ERR_INVALID);
	assert(syncd_store_backup(s, "", &bk) == STORE_ERR_INVALID);

	/* the original keeps working after a backup */
	store_decoded_t after = vcard("AFTER", "y");
	assert(syncd_store_put(s, c, b.uid, &after, STORE_ORIGIN_API, "app", STORE_REV_ANY, NULL) == STORE_OK);

	/* dangling rows and wrong lengths are found (the schema has no foreign keys to stop them) */
	char dbpath[600];
	snprintf(dbpath, sizeof(dbpath), "%s/store.db", src_root);
	sqlite3 *raw_db = NULL;
	assert(sqlite3_open(dbpath, &raw_db) == SQLITE_OK);
	assert(sqlite3_exec(raw_db, "INSERT INTO item_prev(item_id, rev, reason, saved_at, origin) VALUES(99999, 1, 'x', 1, 0)", NULL, NULL, NULL) == SQLITE_OK);
	assert(syncd_store_check(s, false, &rep) == STORE_OK && !store_check_clean(&rep));
	assert(rep.orphan_rows == 1 && strstr(rep.orphan_detail, "item_prev->item 1") && rep.db_ok);
	assert(sqlite3_exec(raw_db, "DELETE FROM item_prev WHERE item_id = 99999", NULL, NULL, NULL) == SQLITE_OK);
	assert(syncd_store_check(s, false, &rep) == STORE_OK && store_check_clean(&rep));
	assert(sqlite3_exec(raw_db, "UPDATE item SET raw_length = raw_length + 5 WHERE uid = (SELECT uid FROM item LIMIT 1)", NULL, NULL, NULL) == SQLITE_OK);
	assert(syncd_store_check(s, false, &rep) == STORE_OK && !store_check_clean(&rep) && rep.length_mismatches >= 1);
	sqlite3_close(raw_db);

	/* a damaged blob makes the backup say it is incomplete instead of copying garbage */
	char blob[700];
	snprintf(blob, sizeof(blob), "%s/blobs/%.2s/%s", src_root, b.raw_sha256, b.raw_sha256);
	FILE *f = fopen(blob, "w");
	assert(f);
	fputs("EVIL", f);
	fclose(f);
	char dest2[600];
	snprintf(dest2, sizeof(dest2), "%s.backup2", src_root);
	assert(syncd_store_backup(s, dest2, &bk) == STORE_ERR_CORRUPT && bk.blobs_corrupt == 1);
	assert(strstr(syncd_store_last_error(s), "incomplete"));
	char leftover[700];
	snprintf(leftover, sizeof(leftover), "%s/blobs/%.2s/%s", dest2, b.raw_sha256, b.raw_sha256);
	assert(access(leftover, F_OK) != 0);
	char idx[700];
	snprintf(idx, sizeof(idx), "%s/store.db", dest2);
	assert(access(idx, F_OK) != 0); /* no valid-looking index is left behind */
	strcat(idx, ".INCOMPLETE");
	assert(access(idx, F_OK) == 0);
	syncd_store_close(s);
}

static void test_names(void)
{
	store_kind_t k;
	assert(store_kind_parse("calendar", &k) && k == STORE_KIND_CALENDAR && !store_kind_parse("nope", &k));
	store_conflict_policy_t p;
	assert(store_conflict_policy_parse("duplicate", &p) && p == STORE_CONFLICT_DUPLICATE);
	assert(!store_conflict_policy_parse("x", &p) && strcmp(store_conflict_policy_str(STORE_CONFLICT_HOST_WINS), "host") == 0);
	syncd_store_t *s = NULL;
	assert(syncd_store_open("", &s) == STORE_ERR_INVALID);
}

/* A write to the index that the system refuses, here because of a file size limit: the error names the cause, nothing
 * of the store is lost, and the next run works. */
static void test_write_failure(void)
{
	syncd_store_t *s = fresh();
	syncd_store_sync_t *y = NULL;
	for (int i = 0; i < 12; i++) { /* the log must be larger than SQLite's other files, which the limit also covers */
		assert(syncd_store_sync_begin(s, "nada", "nada", 7, STORE_CONFLICT_DEVICE_WINS, &y) == STORE_OK);
		int64_t c = 0;
		assert(syncd_store_sync_collection(y, STORE_KIND_TASKS, NULL, "Task", 1, &c) == STORE_OK);
		store_raw_t raw = { .type_id = 1, .object_id = 100 + (uint32_t)i, .payload = (const uint8_t *)"abcd", .length = 4 };
		assert(syncd_store_sync_put(y, c, &raw, NULL, NULL, NULL, NULL) == STORE_OK);
		assert(syncd_store_sync_commit(y, "ok", NULL) == STORE_OK);
	}
	char wal[300];
	snprintf(wal, sizeof(wal), "%s/store.db-wal", g_root);
	struct stat st;
	assert(stat(wal, &st) == 0 && st.st_size > 65536);
	struct rlimit old, low;
	assert(getrlimit(RLIMIT_FSIZE, &old) == 0);
	low = old;
	low.rlim_cur = (rlim_t)st.st_size;
	void (*before)(int) = signal(SIGXFSZ, SIG_IGN);
	assert(setrlimit(RLIMIT_FSIZE, &low) == 0);
	store_status_t r = syncd_store_sync_begin(s, "nada", "nada", 7, STORE_CONFLICT_DEVICE_WINS, &y);
	assert(setrlimit(RLIMIT_FSIZE, &old) == 0);
	signal(SIGXFSZ, before);
	assert(r == STORE_ERR_IO);
	const char *e = syncd_store_last_error(s);
	assert(strstr(e, "COMMIT: disk I/O error (SQLite error 778"));
	/* SQLite before 3.45 may not pass the system's reason on (3.40.1, Debian 12, does not). */
	assert(sqlite3_libversion_number() < 3045000 || strstr(e, strerror(EFBIG)));

	store_check_report_t k;
	assert(syncd_store_check(s, false, &k) == STORE_OK && store_check_clean(&k));
	assert(syncd_store_sync_begin(s, "nada", "nada", 7, STORE_CONFLICT_DEVICE_WINS, &y) == STORE_OK);
	assert(syncd_store_sync_commit(y, "ok", NULL) == STORE_OK);
	store_collection_info_t *cols = NULL;
	size_t n = 0;
	assert(syncd_store_collections(s, "nada", &cols, &n) == STORE_OK && n == 1 && cols[0].item_count == 12);
	free(cols);
	syncd_store_close(s);
}

int main(void)
{
	test_names();
	test_device_read_cycle();
	test_abort();
	test_host_edit_and_push();
	test_conflicts();
	test_device_deletes_and_feed();
	test_repair();
	test_files();
	test_list_ranges();
	test_redecode();
	test_crash_points();
	test_hardening_and_backup();
	test_write_failure();
	if (system("rm -rf /tmp/syncd-store-test-??????") != 0)
		return 1;
	printf("syncd_store: all tests passed (%d stores)\n", g_roots);
	return 0;
}
