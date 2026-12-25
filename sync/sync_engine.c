/* SPDX-License-Identifier: MIT */
/* sync_engine.c -- see sync_engine.h. */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "sync_engine.h"

#include "../rra/replication/rra_file_object.h"

#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

typedef struct {
	uint32_t *ids;
	size_t count, cap;
} id_list_t;

typedef struct {
	char **items;
	size_t count, cap;
} path_list_t;

typedef struct {
	sync_engine_stream_report_t *rep;
	bool opened;       /* the store collection exists for this run */
	uint32_t type_id;
	id_list_t to_ack;  /* changed objects stored during this run, not yet acknowledged */
	path_list_t held;  /* file paths the duplicate policy kept as separate device items */
} stream_ctx_t;

typedef struct {
	const sync_engine_options_t *opt;
	sync_engine_report_t *report;
	syncd_store_sync_t *sync;
	stream_ctx_t streams[SYNC_STREAM_COUNT];
	unsigned since_checkpoint;
	char dtstamp[20];
	bool store_failed; /* a store call failed in a way that makes further puts pointless */
} engine_t;

void sync_engine_options_default(sync_engine_options_t *options)
{
	memset(options, 0, sizeof(*options));
	options->conflict = STORE_CONFLICT_DEVICE_WINS;
}

bool sync_engine_stream_changed_store(const sync_engine_stream_report_t *s)
{
	return s->created || s->updated || s->relinked || s->conflicts || s->removed || s->pushed_created ||
		s->pushed_updated || s->pushed_deleted;
}

/* ---------------- small helpers ---------------- */

static void set_error(engine_t *e, const char *fmt, ...)
{
	if (e->report->error[0])
		return; /* keep the first reason */
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(e->report->error, sizeof(e->report->error), fmt, ap);
	va_end(ap);
}

static void note(sync_engine_stream_report_t *s, const char *fmt, ...)
{
	if (s->note[0])
		return;
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(s->note, sizeof(s->note), fmt, ap);
	va_end(ap);
}

static bool cancelled(const engine_t *e)
{
	return e->opt->cancel && *e->opt->cancel;
}

static void progress(const engine_t *e, const char *phase, const char *datastore)
{
	if (e->opt->progress)
		e->opt->progress(e->opt->progress_ctx, phase, datastore);
}

static bool id_list_add(id_list_t *l, uint32_t id)
{
	if (l->count == l->cap) {
		size_t cap = l->cap ? l->cap * 2 : 32;
		uint32_t *n = realloc(l->ids, cap * sizeof(*n));
		if (!n)
			return false;
		l->ids = n;
		l->cap = cap;
	}
	l->ids[l->count++] = id;
	return true;
}

static void path_list_add(path_list_t *l, const char *path)
{
	if (l->count == l->cap) {
		size_t cap = l->cap ? l->cap * 2 : 8;
		char **n = realloc(l->items, cap * sizeof(*n));
		if (!n)
			return;
		l->items = n;
		l->cap = cap;
	}
	char *copy = strdup(path);
	if (copy)
		l->items[l->count++] = copy;
}

static bool path_list_has(const path_list_t *l, const char *path)
{
	for (size_t i = 0; i < l->count; i++)
		if (strcasecmp(l->items[i], path) == 0) /* device file names are case-insensitive */
			return true;
	return false;
}

/* A random version-4 UUID for a new PIM item, so the codec can write the UID
 * the store will then adopt. false = no randomness (the store generates one). */
static bool make_uuid(char out[40])
{
	unsigned char b[16];
	int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return false;
	ssize_t n = read(fd, b, sizeof(b));
	close(fd);
	if (n != (ssize_t)sizeof(b))
		return false;
	b[6] = (unsigned char)((b[6] & 0x0f) | 0x40);
	b[8] = (unsigned char)((b[8] & 0x3f) | 0x80);
	snprintf(out, 40, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x", b[0], b[1], b[2], b[3],
		b[4], b[5], b[6], b[7], b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
	return true;
}

static stream_ctx_t *stream_for_type(engine_t *e, uint32_t type_id)
{
	for (int i = 0; i < SYNC_STREAM_COUNT; i++)
		if (e->streams[i].opened && e->streams[i].type_id == type_id)
			return &e->streams[i];
	return NULL;
}

static stream_ctx_t *stream_for_datastore(engine_t *e, const char *datastore)
{
	for (int i = 0; i < SYNC_STREAM_COUNT; i++)
		if (strcasecmp(e->streams[i].rep->datastore, datastore) == 0)
			return &e->streams[i];
	return NULL;
}

static rra_status_t checkpoint(engine_t *e)
{
	if (!e->sync)
		return RRA_OK;
	store_status_t s = syncd_store_sync_checkpoint(e->sync);
	e->since_checkpoint = 0;
	if (s != STORE_OK) {
		e->store_failed = true;
		set_error(e, "store checkpoint failed: %s: %s", store_status_str(s), syncd_store_last_error(e->opt->store));
		return RRA_ERR_STORE;
	}
	return RRA_OK;
}

/* ---------------- read phase hooks ---------------- */

/* Opens the store transaction (first call) and the stream's collection. */
static rra_status_t open_stream(engine_t *e, const rra_read_report_t *read, const rra_stream_report_t *sr)
{
	stream_ctx_t *sc = stream_for_datastore(e, sr->datastore);
	if (!sc || !sc->rep->requested)
		return RRA_OK; /* not one of ours: its objects are counted and dropped by the sink */
	if (sc->opened)
		return RRA_OK;
	if (!e->sync) {
		const rra_partners_t *p = &read->inventory.partners;
		if (read->inventory.have_partners && (p->current == 1 || p->current == 2) && p->ids[p->current - 1] != 0) {
			e->report->have_partner = true;
			e->report->partner_id = p->ids[p->current - 1];
		} else if (e->opt->have_partner_hint) {
			e->report->have_partner = true;
			e->report->partner_id = e->opt->partner_id_hint;
		}
		store_status_t s = syncd_store_sync_begin(e->opt->store, e->opt->device_key, e->opt->device_name,
			e->report->partner_id, e->opt->conflict, &e->sync);
		if (s != STORE_OK) {
			e->sync = NULL;
			e->store_failed = true;
			set_error(e, "the store refused the run: %s: %s", store_status_str(s),
				syncd_store_last_error(e->opt->store));
			return RRA_ERR_STORE;
		}
		e->report->store_run = true;
	}
	store_status_t s = syncd_store_sync_collection(e->sync, sc->rep->kind, NULL, sr->datastore, sr->type.id,
		&sc->rep->collection);
	if (s != STORE_OK) {
		e->store_failed = true;
		set_error(e, "opening the %s collection: %s: %s", store_kind_str(sc->rep->kind), store_status_str(s),
			syncd_store_last_error(e->opt->store));
		return RRA_ERR_STORE;
	}
	sc->opened = true;
	sc->type_id = sr->type.id;
	return RRA_OK;
}

static rra_status_t on_stream(void *ctx, const rra_read_report_t *read, const rra_stream_report_t *sr)
{
	engine_t *e = ctx;
	if (cancelled(e)) {
		set_error(e, "cancelled");
		return RRA_ERR_CLOSED;
	}
	progress(e, "read", sr->datastore);
	return open_stream(e, read, sr);
}

static bool want(void *ctx, const rra_type_t *type, uint32_t object_id, rra_id_state_t state)
{
	engine_t *e = ctx;
	stream_ctx_t *sc = stream_for_type(e, type->id);
	if (!sc || e->store_failed)
		return false;
	if (e->opt->full || state == RRA_ID_CHANGED)
		return true;
	store_item_info_t info;
	store_status_t s = syncd_store_sync_lookup(e->sync, sc->rep->collection, object_id, &info);
	if (s == STORE_ERR_NOT_FOUND)
		return true; /* the store has never seen it */
	if (s != STORE_OK)
		return true; /* when in doubt, read it */
	return !info.have_raw; /* a mapped tombstone is a host delete waiting to be sent, not something to re-read */
}

static rra_status_t sink(void *ctx, const rra_object_t *object)
{
	engine_t *e = ctx;
	stream_ctx_t *sc = stream_for_type(e, object->type->id);
	if (!sc || e->store_failed)
		return RRA_ERR_STORE;
	sync_engine_stream_report_t *r = sc->rep;
	r->fetched++;

	/* An existing item keeps its UID; a new PIM item gets one now, so the
	 * text the codec writes and the store's identity agree from the start. */
	char uid[STORE_UID_SIZE] = "";
	bool is_new = false;
	store_item_info_t known;
	if (syncd_store_sync_lookup(e->sync, r->collection, object->object_id, &known) == STORE_OK) {
		snprintf(uid, sizeof(uid), "%s", known.uid);
	} else {
		is_new = true;
		if (r->kind != STORE_KIND_FILES && !make_uuid(uid))
			uid[0] = '\0';
	}

	/* The store's uid is the item's identity, but the UID inside the text is what a CalDAV/CardDAV client
	 * knows it by (the two differ when the client's resource name is not its UID). An edit made on the
	 * device must not change it, so it is carried over from the text the store holds now. */
	char text_uid[STORE_UID_SIZE] = "";
	if (!is_new && r->kind != STORE_KIND_FILES) {
		uint8_t *prev = NULL;
		size_t prev_len = 0;
		if (syncd_store_read_decoded(e->opt->store, uid, 0, SIZE_MAX, &prev, &prev_len) == STORE_OK) {
			if (!sync_codec_text_uid(prev, prev_len, text_uid, sizeof(text_uid)))
				text_uid[0] = '\0';
			free(prev);
		}
	}
	sync_codec_options_t co = { .uid = text_uid[0] ? text_uid : uid[0] ? uid : NULL, .tz = e->opt->tz,
		.dtstamp = e->dtstamp };
	sync_decoded_t dec;
	sync_codec_decode(r->kind, object->payload, object->length, &co, &dec);

	store_raw_t raw = { .type_id = object->type->id, .object_id = object->object_id, .flags = object->flags,
		.payload = object->payload, .length = object->length };
	store_item_info_t info;
	store_put_result_t result = STORE_PUT_UNCHANGED;
	store_status_t s = syncd_store_sync_put(e->sync, r->collection, &raw, dec.have ? &dec.decoded : NULL,
		is_new && uid[0] ? uid : NULL, &info, &result);
	if (s == STORE_ERR_INVALID && dec.have) {
		/* the decoded form was refused (e.g. a path the store will not hold): keep the raw payload */
		note(r, "object 0x%08x: decoded form refused (%s); stored raw only", object->object_id,
			syncd_store_last_error(e->opt->store));
		r->decode_failed++;
		s = syncd_store_sync_put(e->sync, r->collection, &raw, NULL, NULL, &info, &result);
	} else if (dec.have && dec.decoded.status == STORE_DECODE_FAILED) {
		r->decode_failed++;
	} else if (dec.have && dec.decoded.status == STORE_DECODE_PARTIAL) {
		r->decode_partial++;
	}
	if (s != STORE_OK) {
		r->store_errors++;
		note(r, "object 0x%08x was not stored: %s: %s", object->object_id, store_status_str(s),
			syncd_store_last_error(e->opt->store));
		if (s == STORE_ERR_IO || s == STORE_ERR_BUSY || s == STORE_ERR_CORRUPT)
			e->store_failed = true;
		sync_decoded_free(&dec);
		return RRA_ERR_STORE;
	}

	bool ack = object->state == RRA_ID_CHANGED;
	switch (result) {
	case STORE_PUT_CREATED: r->created++; break;
	case STORE_PUT_UPDATED: r->updated++; break;
	case STORE_PUT_UNCHANGED: r->unchanged++; break;
	case STORE_PUT_RELINKED: r->relinked++; break;
	case STORE_PUT_CONFLICT_DEVICE_WON:
		r->conflicts++;
		note(r, "conflict on '%s': the device's version was kept, the host edit is in the item's history",
			info.summary[0] ? info.summary : info.uid);
		break;
	case STORE_PUT_CONFLICT_HOST_WON:
		r->conflicts++;
		ack = false; /* the host version is about to replace it; do not tell the device it is in sync */
		note(r, "conflict on '%s': the host's version wins and will be sent to the device",
			info.summary[0] ? info.summary : info.uid);
		break;
	case STORE_PUT_CONFLICT_DUPLICATED:
		r->conflicts++;
		if (r->kind == STORE_KIND_FILES && dec.have && dec.decoded.path)
			path_list_add(&sc->held, dec.decoded.path);
		note(r, "conflict on '%s': both versions were kept as separate items",
			info.summary[0] ? info.summary : info.uid);
		break;
	}
	if (ack && !id_list_add(&sc->to_ack, object->object_id))
		r->ack_withheld++;
	else if (!ack && object->state == RRA_ID_CHANGED)
		r->ack_withheld++;
	sync_decoded_free(&dec);

	unsigned every = e->opt->checkpoint_every ? e->opt->checkpoint_every : 32;
	if (++e->since_checkpoint >= every && checkpoint(e) != RRA_OK)
		return RRA_ERR_STORE;
	return RRA_OK;
}

/* ---------------- after the read: settle, ack, push ---------------- */

static const rra_stream_report_t *read_stream(const rra_read_report_t *read, const char *datastore)
{
	for (size_t i = 0; i < read->stream_count; i++)
		if (strcasecmp(read->streams[i].datastore, datastore) == 0)
			return &read->streams[i];
	return NULL;
}

static rra_status_t settle_stream(engine_t *e, stream_ctx_t *sc, const rra_stream_report_t *sr)
{
	sync_engine_stream_report_t *r = sc->rep;
	r->type_found = sr->type_found;
	r->inventory_received = sr->inventory_received;
	r->listed = sr->unchanged + sr->changed;
	r->changed = sr->changed;
	r->reported_deleted = sr->deleted;
	r->device_errors = sr->device_errors + sr->missing;
	if (!sc->opened || !sr->inventory_received)
		return RRA_OK;

	/* 1. deletions the device announced outright */
	for (size_t i = 0; i < sr->object_count; i++) {
		if (sr->objects[i].state != RRA_ID_DELETED)
			continue;
		store_status_t s = syncd_store_sync_deleted(e->sync, r->collection, sr->objects[i].object_id);
		if (s == STORE_OK)
			r->removed++;
		else if (s != STORE_ERR_NOT_FOUND) {
			set_error(e, "recording a deletion: %s: %s", store_status_str(s), syncd_store_last_error(e->opt->store));
			return RRA_ERR_STORE;
		}
	}

	/* 2. deletions inferred from the id list. Only when the list is provably
	 * the whole datastore: the device advertised N objects and listed N ids.
	 * A short list must never delete host data. */
	r->inventory_complete = sr->inventory_matches_advertised_count && sr->result != RRA_STREAM_ABORTED;
	if (!r->inventory_complete) {
		note(r, "the device listed %zu id(s) but advertises %u object(s); deletions were not inferred", r->listed,
			(unsigned)sr->type.count);
		return RRA_OK;
	}
	uint32_t *ids = malloc((sr->object_count ? sr->object_count : 1) * sizeof(*ids));
	if (!ids)
		return RRA_ERR_NOMEM;
	size_t n = 0;
	for (size_t i = 0; i < sr->object_count; i++)
		if (sr->objects[i].state != RRA_ID_DELETED)
			ids[n++] = sr->objects[i].object_id;
	size_t gone = 0;
	store_status_t s = syncd_store_sync_inventory(e->sync, r->collection, ids, n, &gone);
	free(ids);
	if (s != STORE_OK) {
		set_error(e, "applying the inventory: %s: %s", store_status_str(s), syncd_store_last_error(e->opt->store));
		return RRA_ERR_STORE;
	}
	r->removed += gone;
	return RRA_OK;
}

static rra_status_t ack_stream(engine_t *e, rra_session_t *session, stream_ctx_t *sc)
{
	sync_engine_stream_report_t *r = sc->rep;
	if (!sc->to_ack.count)
		return RRA_OK;
	if (!e->opt->write.allow_ack) {
		r->ack_withheld += sc->to_ack.count;
		note(r, "%zu changed object(s) were stored but not acknowledged (acknowledge is off); the device will list "
			"them as changed again", sc->to_ack.count);
		return RRA_OK;
	}
	progress(e, "ack", r->datastore);
	for (size_t i = 0; i < sc->to_ack.count; i++) {
		rra_status_t st = rra_write_mark_unchanged(session, sc->type_id, sc->to_ack.ids[i]);
		if (st == RRA_ERR_READ_ONLY) {
			r->ack_withheld += sc->to_ack.count - i;
			note(r, "the session's write gate refused acknowledgements");
			return RRA_OK;
		}
		if (st != RRA_OK) {
			set_error(e, "acknowledging object 0x%08x: %s", sc->to_ack.ids[i], rra_status_str(st));
			return st;
		}
		r->acked++;
	}
	return RRA_OK;
}

typedef struct {
	store_push_t *list;
	store_kind_t kind;
} push_sort_t;

/* Creates and updates first, parents before children (ascending path);
 * deletes last, children before parents (descending path). */
static int push_cmp(const void *a, const void *b)
{
	const store_push_t *x = a, *y = b;
	bool dx = x->op == STORE_PUSH_DELETE, dy = y->op == STORE_PUSH_DELETE;
	if (dx != dy)
		return dx ? 1 : -1;
	int c = strcmp(x->item.path, y->item.path);
	if (c)
		return dx ? -c : c;
	return x->item.rev < y->item.rev ? -1 : x->item.rev > y->item.rev;
}

/* Sends one create or update. Returns RRA_OK when the session is still
 * usable (whether or not the object went), anything else to stop the run. */
static rra_status_t push_put(engine_t *e, rra_session_t *session, rra_read_report_t *read, stream_ctx_t *sc,
	const store_push_t *p)
{
	sync_engine_stream_report_t *r = sc->rep;
	const store_item_info_t *it = &p->item;
	const char *label = it->path[0] ? it->path : (it->summary[0] ? it->summary : it->uid);
	bool create = p->op == STORE_PUSH_CREATE;

	if (create && r->kind == STORE_KIND_FILES && path_list_has(&sc->held, it->path)) {
		r->push_held++;
		note(r, "'%s' was not sent: the device has its own changed file of that name (duplicate policy). Rename the "
			"host copy to send it", label);
		return RRA_OK;
	}

	uint8_t *body = NULL, *prev = NULL, *payload = NULL;
	size_t body_len = 0, prev_len = 0, payload_len = 0;
	rra_status_t rc = RRA_OK;
	if (!it->is_directory && it->have_decoded) {
		store_status_t s = syncd_store_read_decoded(e->opt->store, it->uid, 0, SIZE_MAX, &body, &body_len);
		if (s != STORE_OK) {
			r->push_failed++;
			note(r, "'%s' was not sent: its content could not be read from the store (%s)", label, store_status_str(s));
			return RRA_OK;
		}
	} else if (!it->is_directory && r->kind != STORE_KIND_FILES) {
		r->push_failed++;
		note(r, "'%s' was not sent: it has no decoded form to encode", label);
		return RRA_OK;
	}
	if (!create && it->have_raw && r->kind != STORE_KIND_FILES)
		syncd_store_read_raw(e->opt->store, it->uid, 0, SIZE_MAX, &prev, &prev_len); /* best effort */

	char why[200];
	sync_codec_options_t co = { .uid = it->uid, .tz = e->opt->tz, .dtstamp = e->dtstamp,
		.allow_pim_encode = e->opt->push_pim };
	sync_codec_status_t cs = sync_codec_encode(r->kind, it, body, body_len, prev, prev_len, &co, &payload,
		&payload_len, why, sizeof(why));
	free(body);
	free(prev);
	if (cs == SYNC_CODEC_UNSUPPORTED) {
		r->push_no_encoder++;
		note(r, "'%s' stays pending: %s", label, why);
		return RRA_OK;
	}
	if (cs != SYNC_CODEC_OK) {
		r->push_failed++;
		note(r, "'%s' was not sent: %s", label, why[0] ? why : sync_codec_status_str(cs));
		return RRA_OK;
	}

	rra_put_result_t pr;
	uint32_t send_id = create ? 0 : it->object_id;
	uint32_t flags = create ? RRA_OBJECT_FLAG_NEW : RRA_OBJECT_FLAG_UPDATE;
	rra_status_t st = rra_write_put_object(session, &read->inventory, sc->type_id, send_id, flags, payload,
		payload_len, &pr);
	if (st == RRA_ERR_DEVICE) {
		r->push_failed++;
		note(r, "the device refused '%s': %s", label, pr.detail[0] ? pr.detail : "0x6E");
		free(payload);
		return RRA_OK;
	}
	if (st == RRA_ERR_READ_ONLY) {
		r->push_off++;
		note(r, "the session's write gate refused '%s'", label);
		free(payload);
		return RRA_OK;
	}
	if (st != RRA_OK) {
		set_error(e, "writing '%s' to the device: %s%s%s", label, rra_status_str(st), pr.detail[0] ? ": " : "",
			pr.detail);
		free(payload);
		return st;
	}

	/* The device has it. What it now holds is the item's raw form. For PIM
	 * kinds the device may normalise a record, so read it back; for files the
	 * bytes sent are what a later read returns (hardware 2026-12-18). */
	uint8_t *stored = payload;
	size_t stored_len = payload_len;
	uint32_t stored_flags = flags;
	uint8_t *back = NULL;
	if (r->kind != STORE_KIND_FILES) {
		size_t back_len = 0;
		uint32_t back_flags = 0;
		if (rra_write_fetch_object(session, &read->inventory, sc->type_id, pr.new_id, &back, &back_len, &back_flags,
				NULL) == RRA_OK) {
			stored = back;
			stored_len = back_len;
			stored_flags = back_flags;
		} else {
			back = NULL;
		}
	}
	store_raw_t sent = { .type_id = sc->type_id, .object_id = pr.new_id, .flags = stored_flags, .payload = stored,
		.length = stored_len };
	store_status_t s = syncd_store_sync_pushed(e->sync, it->uid, it->rev, pr.new_id, &sent);
	free(back);
	free(payload);
	if (s != STORE_OK) {
		/* The device took it but the store could not record that. The item
		 * stays pending and will be sent again: for an update that is
		 * harmless, for a create the device may end up with two copies. */
		set_error(e, "'%s' was written to the device (id 0x%08x) but the store could not record it: %s: %s", label,
			pr.new_id, store_status_str(s), syncd_store_last_error(e->opt->store));
		rc = RRA_ERR_STORE;
	} else if (create) {
		r->pushed_created++;
	} else {
		r->pushed_updated++;
	}
	return rc;
}

static rra_status_t push_stream(engine_t *e, rra_session_t *session, rra_read_report_t *read, stream_ctx_t *sc)
{
	sync_engine_stream_report_t *r = sc->rep;
	store_push_t *list = NULL;
	size_t n = 0;
	/* Items without a device id are only "missing on the device" when the
	 * device's whole inventory is known to be in the store. */
	bool include_unmapped = r->inventory_complete && r->store_errors == 0 && r->device_errors == 0;
	store_status_t s = syncd_store_sync_pending(e->sync, r->collection, include_unmapped, &list, &n);
	if (s != STORE_OK) {
		set_error(e, "listing pending %s changes: %s: %s", store_kind_str(r->kind), store_status_str(s),
			syncd_store_last_error(e->opt->store));
		return RRA_ERR_STORE;
	}
	r->pending = n;
	if (!n) {
		free(list);
		return RRA_OK;
	}
	qsort(list, n, sizeof(*list), push_cmp);
	progress(e, "push", r->datastore);

	rra_status_t st = RRA_OK;
	unsigned every = e->opt->checkpoint_every ? e->opt->checkpoint_every : 32;
	for (size_t i = 0; i < n && st == RRA_OK; i++) {
		const store_push_t *p = &list[i];
		if (cancelled(e)) {
			set_error(e, "cancelled");
			st = RRA_ERR_CLOSED;
			break;
		}
		if (p->op == STORE_PUSH_DELETE) {
			if (!e->opt->write.allow_delete) {
				r->push_off++;
				continue;
			}
			rra_delete_result_t dr;
			rra_status_t ds = rra_write_delete_object(session, &read->inventory, sc->type_id, p->item.object_id, &dr);
			if (ds == RRA_ERR_DEVICE || ds == RRA_ERR_READ_ONLY) {
				r->push_failed++;
				note(r, "the device refused to delete object 0x%08x: %s", p->item.object_id,
					dr.detail[0] ? dr.detail : rra_status_str(ds));
				continue;
			}
			if (ds != RRA_OK) {
				set_error(e, "deleting object 0x%08x on the device: %s%s%s", p->item.object_id, rra_status_str(ds),
					dr.detail[0] ? ": " : "", dr.detail);
				st = ds;
				break;
			}
			s = syncd_store_sync_pushed(e->sync, p->item.uid, p->item.rev, 0, NULL);
			if (s != STORE_OK) {
				set_error(e, "recording a device delete: %s: %s", store_status_str(s),
					syncd_store_last_error(e->opt->store));
				st = RRA_ERR_STORE;
				break;
			}
			r->pushed_deleted++;
		} else {
			if (!e->opt->write.allow_put) {
				r->push_off++;
				continue;
			}
			st = push_put(e, session, read, sc, p);
		}
		if (st == RRA_OK && ++e->since_checkpoint >= every)
			st = checkpoint(e);
	}
	free(list);
	if (r->push_off)
		note(r, "%zu host change(s) are waiting: sending to the device is off ([sync] push / push_deletes)", r->push_off);
	return st;
}

static rra_status_t body(void *ctx, rra_session_t *session, rra_read_report_t *read)
{
	engine_t *e = ctx;
	rra_status_t st = RRA_OK;

	/* streams whose datastore exists but sent no id list still get a
	 * collection, so host items can be pushed to an empty datastore */
	for (int i = 0; i < SYNC_STREAM_COUNT && st == RRA_OK; i++) {
		stream_ctx_t *sc = &e->streams[i];
		if (!sc->rep->requested)
			continue;
		const rra_stream_report_t *sr = read_stream(read, sc->rep->datastore);
		if (!sr)
			continue;
		if (sr->type_found && !sc->opened)
			st = open_stream(e, read, sr);
		if (st == RRA_OK)
			st = settle_stream(e, sc, sr);
		if (sr->result == RRA_STREAM_TYPE_NOT_FOUND)
			note(sc->rep, "the device has no \"%s\" datastore", sc->rep->datastore);
		else if (sr->result == RRA_STREAM_NO_INVENTORY)
			note(sc->rep, "the device sent no id list for \"%s\"", sc->rep->datastore);
	}
	if (st != RRA_OK)
		return st;

	/* Everything read so far becomes durable BEFORE the device hears a word about it. */
	st = checkpoint(e);
	if (st != RRA_OK)
		return st;

	for (int i = 0; i < SYNC_STREAM_COUNT; i++) {
		st = ack_stream(e, session, &e->streams[i]);
		if (st != RRA_OK)
			return st;
		e->streams[i].to_ack.count = 0;
	}
	if (session->counters.acks_sent) {
		/* librra expects no answer to an acknowledgement; listen briefly in case the device objects */
		unsigned before = read->inventory.error_messages;
		int settle = e->opt->ack_settle_ms ? e->opt->ack_settle_ms : 300;
		st = rra_pump_events(session, &read->inventory, settle, settle, NULL);
		if (st != RRA_OK) {
			set_error(e, "after the acknowledgements: %s", rra_status_str(st));
			return st;
		}
		e->report->device_objections = read->inventory.error_messages - before;
	}

	for (int i = 0; i < SYNC_STREAM_COUNT; i++) {
		stream_ctx_t *sc = &e->streams[i];
		if (!sc->opened)
			continue;
		if (cancelled(e)) {
			set_error(e, "cancelled");
			return RRA_ERR_CLOSED;
		}
		st = push_stream(e, session, read, sc);
		if (st != RRA_OK)
			return st;
	}
	return checkpoint(e);
}

/* ---------------- entry point ---------------- */

rra_status_t sync_engine_run(rra_tx_runner_fn run, void *runner_ctx, const sync_engine_options_t *options,
	sync_engine_report_t *report)
{
	if (!report)
		return RRA_ERR_ARG;
	memset(report, 0, sizeof(*report));
	snprintf(report->result, sizeof(report->result), "failed");
	engine_t e;
	memset(&e, 0, sizeof(e));
	e.opt = options;
	e.report = report;
	if (!run || !options || !options->store || !options->device_key || !*options->device_key) {
		snprintf(report->error, sizeof(report->error), "sync engine: store and device key are required");
		return report->status = RRA_ERR_ARG;
	}

	rra_stream_request_t requests[SYNC_STREAM_COUNT];
	size_t request_count = 0;
	for (int i = 0; i < SYNC_STREAM_COUNT; i++) {
		sync_engine_stream_report_t *r = &report->streams[i];
		r->stream = (sync_stream_t)i;
		snprintf(r->datastore, sizeof(r->datastore), "%s", sync_stream_rra_type((sync_stream_t)i));
		r->kind = sync_codec_kind_for_datastore(r->datastore);
		r->requested = options->stream[i];
		e.streams[i].rep = r;
		if (r->requested) {
			requests[request_count].datastore = r->datastore;
			requests[request_count].fetch_objects = true;
			requests[request_count].max_objects = 0;
			request_count++;
		}
	}
	if (!request_count) {
		snprintf(report->error, sizeof(report->error), "no replication stream is enabled for this device");
		return report->status = RRA_ERR_ARG;
	}

	time_t now = time(NULL);
	struct tm tm;
	gmtime_r(&now, &tm);
	strftime(e.dtstamp, sizeof(e.dtstamp), "%Y%m%dT%H%M%SZ", &tm);

	rra_read_plan_t plan;
	rra_read_plan_default(&plan);
	plan.streams = requests;
	plan.stream_count = request_count;
	plan.notify_idle_ms = options->notify_idle_ms;
	plan.sink = sink;
	plan.sink_ctx = &e;
	plan.on_stream = on_stream;
	plan.want = want;
	plan.hook_ctx = &e;

	rra_transaction_report_t tx;
	memset(&tx, 0, sizeof(tx));
	rra_status_t st = run(runner_ctx, &plan, body, &e, &tx);
	report->status = st;
	report->tx_stage = tx.stage;
	report->counters = tx.read.counters;
	if (st != RRA_OK && !report->error[0]) {
		if (st == RRA_ERR_NOT_FOUND)
			snprintf(report->error, sizeof(report->error), "the device has none of the enabled datastores");
		else
			snprintf(report->error, sizeof(report->error), "RRA transaction stopped at %s: %s%s%s",
				rra_tx_stage_str(tx.stage), rra_status_str(st), tx.read.error[0] ? ": " : "", tx.read.error);
	}
	/* numbers for streams the body never reached (the read failed part-way) */
	for (int i = 0; i < SYNC_STREAM_COUNT; i++) {
		sync_engine_stream_report_t *r = &report->streams[i];
		const rra_stream_report_t *sr = r->requested ? read_stream(&tx.read, r->datastore) : NULL;
		if (sr && !r->listed && !r->type_found) {
			r->type_found = sr->type_found;
			r->inventory_received = sr->inventory_received;
			r->listed = sr->unchanged + sr->changed;
			r->changed = sr->changed;
			r->reported_deleted = sr->deleted;
		}
		if (e.streams[i].to_ack.count) /* stored, but the run ended before they could be acknowledged */
			r->ack_withheld += e.streams[i].to_ack.count;
	}

	bool partial = false;
	for (int i = 0; i < SYNC_STREAM_COUNT; i++) {
		const sync_engine_stream_report_t *r = &report->streams[i];
		if (r->store_errors || r->device_errors || r->push_failed)
			partial = true;
	}
	const char *word = st != RRA_OK ? "failed" : (partial || report->device_objections) ? "partial" : "ok";
	if (e.sync) {
		/* Whatever was stored is kept, also after a failure: objects that
		 * were not acknowledged are simply offered again by the device. */
		store_status_t cs = syncd_store_sync_commit(e.sync, word, &report->store);
		e.sync = NULL;
		if (cs != STORE_OK) {
			set_error(&e, "store commit failed: %s: %s", store_status_str(cs), syncd_store_last_error(options->store));
			word = "failed";
			if (report->status == RRA_OK)
				report->status = RRA_ERR_STORE;
		} else {
			report->run_id = report->store.run_id;
		}
	}
	snprintf(report->result, sizeof(report->result), "%s", word);
	if (!strcmp(word, "partial") && !report->error[0])
		snprintf(report->error, sizeof(report->error), "some objects were not transferred; see the stream notes");

	for (int i = 0; i < SYNC_STREAM_COUNT; i++) {
		free(e.streams[i].to_ack.ids);
		for (size_t k = 0; k < e.streams[i].held.count; k++)
			free(e.streams[i].held.items[k]);
		free(e.streams[i].held.items);
	}
	rra_transaction_report_free(&tx);
	progress(&e, "done", NULL);
	return report->status;
}
