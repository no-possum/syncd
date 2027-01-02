/* SPDX-License-Identifier: MIT */
/* sync_engine.c -- see sync_engine.h. */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "sync_engine.h"

#include "../rra/replication/rra_file_object.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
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

#define LIVE_BATCH_MAX 64    /* objects per stream per batch, so one stream cannot starve the rest */
#define LIVE_QUEUE_MAX 4096  /* more than this waiting: a fresh catch-up is cheaper */
#define LIVE_TRIES 3         /* per object, and failing batches per stream */

/* One id the device announced and no batch has taken yet. */
typedef struct {
	uint32_t type_id, object_id;
	rra_id_state_t state; /* the latest */
	unsigned tries;
} dirty_t;

typedef struct {
	dirty_t *items;
	size_t count, cap;
	uint64_t noticed; /* notices ever queued, to tell whether something new arrived */
	bool overflow;
} dirty_q_t;

/* Consecutive live fetches of an object that turned out identical. */
typedef struct {
	uint32_t type_id, object_id;
	unsigned count;
} same_t;

typedef struct {
	const sync_engine_options_t *opt;
	sync_engine_report_t *report;
	syncd_store_sync_t *sync;
	stream_ctx_t streams[SYNC_STREAM_COUNT];
	unsigned since_checkpoint;
	char dtstamp[20];
	bool store_failed; /* a store call failed in a way that makes further puts pointless */
	bool concluded;    /* the catch-up's report and store transaction are finished */
	/* live mode */
	dirty_q_t dirty;
	same_t *same;
	size_t same_count, same_cap;
	unsigned failing[SYNC_STREAM_COUNT]; /* failed batches in a row; LIVE_TRIES = paused */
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

static const sync_folder_hooks_t *folder_of(const sync_engine_options_t *o)
{
	return o->stream[SYNC_STREAM_FILES] ? o->folder : NULL;
}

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

/* ---------------- notices that arrive while the session is held ---------------- */

static dirty_t *dirty_find(dirty_q_t *q, uint32_t type_id, uint32_t object_id)
{
	for (size_t i = 0; i < q->count; i++)
		if (q->items[i].type_id == type_id && q->items[i].object_id == object_id)
			return &q->items[i];
	return NULL;
}

static bool dirty_add(dirty_q_t *q, uint32_t type_id, uint32_t object_id, rra_id_state_t state, unsigned tries)
{
	dirty_t *d = dirty_find(q, type_id, object_id);
	if (!d) {
		if (q->count >= LIVE_QUEUE_MAX) {
			q->overflow = true;
			return false;
		}
		if (q->count == q->cap) {
			size_t cap = q->cap ? q->cap * 2 : 32;
			dirty_t *n = realloc(q->items, cap * sizeof(*n));
			if (!n) {
				q->overflow = true;
				return false;
			}
			q->items = n;
			q->cap = cap;
		}
		d = &q->items[q->count++];
		d->type_id = type_id;
		d->object_id = object_id;
	}
	d->state = state;
	d->tries = tries;
	return true;
}

static void on_notice(void *ctx, uint32_t type_id, uint32_t object_id, rra_id_state_t state)
{
	dirty_q_t *q = ctx;
	if (state == RRA_ID_UNCHANGED)
		return;
	if (dirty_add(q, type_id, object_id, state, 0))
		q->noticed++;
}

static void observe(engine_t *e, rra_read_report_t *read)
{
	if (!e->opt->live)
		return;
	read->inventory.on_id = on_notice;
	read->inventory.on_id_ctx = &e->dirty;
}

/* An object announced again since it was fetched must not be acknowledged:
 * the store does not have that version yet. */
static void drop_announced(engine_t *e, stream_ctx_t *sc)
{
	size_t kept = 0;
	for (size_t i = 0; i < sc->to_ack.count; i++) {
		if (dirty_find(&e->dirty, sc->type_id, sc->to_ack.ids[i]))
			sc->rep->ack_withheld++;
		else
			sc->to_ack.ids[kept++] = sc->to_ack.ids[i];
	}
	sc->to_ack.count = kept;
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
	/* The initial id lists are in; whatever is announced from here on is a live change. The report is
	 * const for hooks in general; watching it is the one thing a live run adds. */
	observe(e, (rra_read_report_t *)read);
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

/* ---------------- ending a run or a batch ---------------- */

/* Result word, store commit, report. e->report->status is already set. */
static void conclude(engine_t *e)
{
	sync_engine_report_t *report = e->report;
	for (int i = 0; i < SYNC_STREAM_COUNT; i++) /* stored, but it ended before they could be acknowledged */
		if (e->streams[i].to_ack.count) {
			e->streams[i].rep->ack_withheld += e->streams[i].to_ack.count;
			e->streams[i].to_ack.count = 0;
		}
	bool partial = false;
	for (int i = 0; i < SYNC_STREAM_COUNT; i++) {
		const sync_engine_stream_report_t *r = &report->streams[i];
		if (r->store_errors || r->device_errors || r->push_failed)
			partial = true;
	}
	const char *word = report->status != RRA_OK ? "failed" :
		(partial || report->device_objections) ? "partial" : "ok";
	if (e->sync) {
		/* Whatever was stored is kept, also after a failure: objects that
		 * were not acknowledged are simply offered again by the device. */
		store_status_t cs = syncd_store_sync_commit(e->sync, word, &report->store);
		e->sync = NULL;
		if (cs != STORE_OK) {
			set_error(e, "store commit failed: %s: %s", store_status_str(cs), syncd_store_last_error(e->opt->store));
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
	const sync_folder_hooks_t *f = folder_of(e->opt);
	if (f)
		f->export(f->ctx, report);
}

/* ---------------- live mode ---------------- */

const char *sync_live_end_str(sync_live_end_t end)
{
	switch (end) {
	case SYNC_LIVE_NOT_STARTED: return "not started";
	case SYNC_LIVE_STOPPED: return "stopped";
	case SYNC_LIVE_RESTARTED: return "restart";
	case SYNC_LIVE_LINK: return "link closed";
	case SYNC_LIVE_ERROR: return "error";
	}
	return "?";
}

static void live_log(const engine_t *e, const char *fmt, ...)
{
	if (!e->opt->live->log)
		return;
	char line[240];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	e->opt->live->log(e->opt->live->ctx, line);
}

/* Unsolicited messages nobody has seen from hardware yet: say what arrived. */
typedef struct {
	unsigned negotiations, errors, commands, codes;
} odd_t;

static void odd_snapshot(const rra_inventory_t *inv, odd_t *o)
{
	o->negotiations = inv->negotiation_messages;
	o->errors = inv->error_messages;
	o->commands = inv->unknown_commands;
	o->codes = inv->unknown_notify_codes;
}

static void odd_report(const engine_t *e, const rra_inventory_t *inv, const odd_t *before)
{
	if (inv->negotiation_messages != before->negotiations)
		live_log(e, "unsolicited 0x65 while watching: %08x %08x %08x %08x", inv->last_negotiation.type_id,
			inv->last_negotiation.old_id, inv->last_negotiation.new_id, inv->last_negotiation.flags);
	if (inv->error_messages != before->errors)
		live_log(e, "unsolicited 0x6E while watching: type 0x%08x object 0x%08x result 0x%08x",
			inv->last_error.type_id, inv->last_error.object_id, inv->last_error.hresult);
	if (inv->unknown_commands != before->commands)
		live_log(e, "unknown command 0x%04x while watching", inv->last_unknown_command);
	if (inv->unknown_notify_codes != before->codes)
		live_log(e, "unknown notification code 0x%08x while watching", inv->last_unknown_notify_code);
}

static bool stream_live(const engine_t *e, int i)
{
	return e->streams[i].opened && e->failing[i] < LIVE_TRIES;
}

static bool device_work(engine_t *e)
{
	for (size_t i = 0; i < e->dirty.count; i++) {
		stream_ctx_t *sc = stream_for_type(e, e->dirty.items[i].type_id);
		if (sc && stream_live(e, (int)(sc - e->streams)))
			return true;
	}
	return false;
}

/* Host changes waiting in the collections this session replicates. */
static bool host_work(engine_t *e)
{
	if (!e->opt->write.allow_put && !e->opt->write.allow_delete)
		return false;
	store_collection_info_t *list = NULL;
	size_t n = 0;
	if (syncd_store_collections(e->opt->store, e->opt->device_key, &list, &n) != STORE_OK)
		return false;
	bool any = false;
	for (size_t i = 0; i < n; i++)
		for (int k = 0; k < SYNC_STREAM_COUNT; k++)
			if (stream_live(e, k) && e->streams[k].rep->collection == list[i].id && list[i].pending_count)
				any = true;
	free(list);
	return any;
}

/* true = this fetch of an unchanged object is one too many to acknowledge:
 * if an acknowledgement itself raises a notice, this ends the loop. */
static bool keeps_coming_back(engine_t *e, uint32_t type_id, uint32_t object_id, bool same)
{
	same_t *s = NULL;
	for (size_t i = 0; i < e->same_count; i++)
		if (e->same[i].type_id == type_id && e->same[i].object_id == object_id)
			s = &e->same[i];
	if (!same) {
		if (s)
			s->count = 0;
		return false;
	}
	if (!s) {
		if (e->same_count == e->same_cap) {
			size_t cap = e->same_cap ? e->same_cap * 2 : 32;
			same_t *n = realloc(e->same, cap * sizeof(*n));
			if (!n)
				return true; /* cannot track it: do not risk a loop */
			e->same = n;
			e->same_cap = cap;
		}
		s = &e->same[e->same_count++];
		s->type_id = type_id;
		s->object_id = object_id;
		s->count = 0;
	}
	return ++s->count >= LIVE_TRIES;
}

/* A failed object goes back unless a newer notice already replaced it. */
static void try_again(engine_t *e, const dirty_t *d, stream_ctx_t *sc)
{
	if (dirty_find(&e->dirty, d->type_id, d->object_id))
		return;
	if (d->tries + 1 < LIVE_TRIES)
		dirty_add(&e->dirty, d->type_id, d->object_id, d->state, d->tries + 1);
	else
		note(sc->rep, "object 0x%08x could not be read after %d tries; the next catch-up offers it again",
			d->object_id, LIVE_TRIES);
}

/* Fetches and stores one stream's share of the queue. Deletions go last, so a
 * rename that arrives as delete-then-change is seen whole. */
static rra_status_t live_take(engine_t *b, engine_t *e, rra_session_t *session, rra_read_report_t *read,
	stream_ctx_t *sc)
{
	sync_engine_stream_report_t *r = sc->rep;
	dirty_t take[LIVE_BATCH_MAX];
	size_t n = 0, kept = 0;
	for (size_t i = 0; i < e->dirty.count; i++) {
		if (e->dirty.items[i].type_id == sc->type_id && n < LIVE_BATCH_MAX)
			take[n++] = e->dirty.items[i];
		else
			e->dirty.items[kept++] = e->dirty.items[i];
	}
	e->dirty.count = kept;
	if (!n)
		return RRA_OK;
	const rra_type_t *type = rra_type_by_name(&read->types, r->datastore);
	if (!type)
		return RRA_OK;
	progress(e, "read", r->datastore);

	size_t stored = 0, failed = 0;
	for (size_t i = 0; i < n; i++) {
		if (cancelled(e))
			return RRA_ERR_CLOSED;
		if (take[i].state == RRA_ID_DELETED)
			continue;
		r->changed++;
		r->listed++; /* in a batch: the objects announced, not the whole datastore */
		uint8_t *payload = NULL;
		size_t length = 0;
		uint32_t flags = 0;
		rra_status_t st = rra_write_fetch_object(session, &read->inventory, sc->type_id, take[i].object_id, &payload,
			&length, &flags, NULL);
		if (st == RRA_ERR_NOT_FOUND || st == RRA_ERR_DEVICE) {
			r->device_errors++;
			failed++;
			try_again(e, &take[i], sc);
			continue;
		}
		if (st != RRA_OK) {
			set_error(b, "reading object 0x%08x: %s", take[i].object_id, rra_status_str(st));
			return st;
		}
		rra_object_t object = { .type = type, .object_id = take[i].object_id, .flags = flags,
			.state = RRA_ID_CHANGED, .payload = payload, .length = length };
		size_t unchanged = r->unchanged, acks = sc->to_ack.count;
		st = sink(b, &object);
		free(payload);
		if (st != RRA_OK) {
			if (b->store_failed)
				return RRA_ERR_STORE;
			failed++;
			try_again(e, &take[i], sc);
			continue;
		}
		stored++;
		if (keeps_coming_back(e, sc->type_id, take[i].object_id, r->unchanged != unchanged) &&
			sc->to_ack.count > acks) {
			sc->to_ack.count = acks;
			r->ack_withheld++;
		}
	}
	for (size_t i = 0; i < n; i++) {
		if (take[i].state != RRA_ID_DELETED)
			continue;
		r->reported_deleted++;
		store_status_t s = syncd_store_sync_deleted(b->sync, r->collection, take[i].object_id);
		if (s == STORE_OK) {
			r->removed++;
			stored++;
		} else if (s != STORE_ERR_NOT_FOUND) {
			set_error(b, "recording a deletion: %s: %s", store_status_str(s), syncd_store_last_error(b->opt->store));
			return RRA_ERR_STORE;
		}
	}
	int k = (int)(sc - b->streams);
	if (failed && !stored) {
		if (++e->failing[k] >= LIVE_TRIES)
			note(r, "live sync of this stream is paused after %d failed batches; sync again or redock", LIVE_TRIES);
	} else if (stored) {
		e->failing[k] = 0;
	}
	return RRA_OK;
}

static rra_status_t batch_work(engine_t *b, engine_t *e, rra_session_t *session, rra_read_report_t *read, bool host)
{
	store_status_t s = syncd_store_sync_begin(b->opt->store, b->opt->device_key, b->opt->device_name,
		b->report->partner_id, b->opt->conflict, &b->sync);
	if (s != STORE_OK) {
		b->sync = NULL;
		set_error(b, "the store refused the batch: %s: %s", store_status_str(s),
			syncd_store_last_error(b->opt->store));
		return RRA_ERR_STORE;
	}
	b->report->store_run = true;

	rra_status_t st = RRA_OK;
	for (int i = 0; i < SYNC_STREAM_COUNT && st == RRA_OK; i++) {
		stream_ctx_t *sc = &b->streams[i];
		if (!sc->opened)
			continue;
		s = syncd_store_sync_collection(b->sync, sc->rep->kind, NULL, sc->rep->datastore, sc->type_id,
			&sc->rep->collection);
		if (s != STORE_OK) {
			set_error(b, "opening the %s collection: %s: %s", store_kind_str(sc->rep->kind), store_status_str(s),
				syncd_store_last_error(b->opt->store));
			return RRA_ERR_STORE;
		}
		st = live_take(b, e, session, read, sc);
	}
	if (st == RRA_OK)
		st = checkpoint(b); /* durable BEFORE the device hears a word about it */
	/* anything announced meanwhile waits for the next batch, unacknowledged */
	if (st == RRA_OK)
		st = rra_pump_events(session, &read->inventory, 0, 0, NULL);
	uint64_t acks = session->counters.acks_sent;
	bool conflicts = false;
	for (int i = 0; i < SYNC_STREAM_COUNT && st == RRA_OK; i++) {
		stream_ctx_t *sc = &b->streams[i];
		if (!sc->opened)
			continue;
		conflicts |= sc->rep->conflicts != 0;
		drop_announced(e, sc);
		st = ack_stream(b, session, sc);
		if (st == RRA_OK)
			sc->to_ack.count = 0;
	}
	if (st == RRA_OK && session->counters.acks_sent != acks) {
		unsigned before = read->inventory.error_messages;
		int settle = b->opt->ack_settle_ms ? b->opt->ack_settle_ms : 300;
		st = rra_pump_events(session, &read->inventory, settle, settle, NULL);
		b->report->device_objections = read->inventory.error_messages - before;
	}
	if ((host || conflicts) && (b->opt->write.allow_put || b->opt->write.allow_delete))
		for (int i = 0; i < SYNC_STREAM_COUNT && st == RRA_OK; i++)
			if (b->streams[i].opened)
				st = push_stream(b, session, read, &b->streams[i]);
	if (st == RRA_OK)
		st = checkpoint(b);
	return st;
}

/* One batch: its own report and store transaction. */
static int64_t now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static rra_status_t live_batch(engine_t *e, rra_session_t *session, rra_read_report_t *read, bool host,
	int64_t since)
{
	const sync_live_hooks_t *h = e->opt->live;
	if (!h->batch_begin(h->ctx))
		return RRA_OK; /* stopping: the watch loop sees cancel */
	sync_engine_report_t *report = calloc(1, sizeof(*report));
	engine_t *b = calloc(1, sizeof(*b));
	if (!report || !b) {
		free(report);
		free(b);
		h->batch_end(h->ctx, NULL);
		return RRA_ERR_NOMEM;
	}
	b->opt = e->opt;
	b->report = report;
	time_t now = time(NULL);
	struct tm tm;
	gmtime_r(&now, &tm);
	strftime(b->dtstamp, sizeof(b->dtstamp), "%Y%m%dT%H%M%SZ", &tm);
	report->have_partner = e->report->have_partner;
	report->partner_id = e->report->partner_id;
	for (int i = 0; i < SYNC_STREAM_COUNT; i++) {
		sync_engine_stream_report_t *r = &report->streams[i];
		const sync_engine_stream_report_t *from = e->streams[i].rep;
		r->stream = from->stream;
		r->kind = from->kind;
		memcpy(r->datastore, from->datastore, sizeof(r->datastore));
		r->requested = stream_live(e, i);
		r->type_found = from->type_found;
		r->collection = from->collection;
		b->streams[i].rep = r;
		b->streams[i].opened = stream_live(e, i);
		b->streams[i].type_id = e->streams[i].type_id;
		b->streams[i].held = e->streams[i].held; /* kept for the whole session */
	}

	rra_status_t st = batch_work(b, e, session, read, host);
	report->status = st;
	report->counters = session->counters;
	report->tx_stage = RRA_TX_BODY;
	report->live_latency_ms = since ? (int)(now_ms() - since) : 0;
	if (st != RRA_OK && !report->error[0])
		set_error(b, "live batch: %s", rra_status_str(st));
	conclude(b);
	if (st == RRA_OK && report->status != RRA_OK)
		st = report->status;
	h->batch_end(h->ctx, report);
	for (int i = 0; i < SYNC_STREAM_COUNT; i++) {
		e->streams[i].held = b->streams[i].held;
		free(b->streams[i].to_ack.ids);
	}
	free(b);
	free(report);
	return st;
}

static sync_live_end_t session_end(engine_t *e, rra_status_t st, const char *what)
{
	if (cancelled(e))
		return SYNC_LIVE_STOPPED;
	if (st == RRA_ERR_CLOSED)
		return SYNC_LIVE_LINK;
	snprintf(e->report->live_error, sizeof(e->report->live_error), "%s: %s", what, rra_status_str(st));
	return SYNC_LIVE_ERROR;
}

/* Waits on the held session until there is something to do, applies it, and
 * goes back to waiting. */
static sync_live_end_t watch(engine_t *e, rra_session_t *session, rra_read_report_t *read)
{
	const sync_live_hooks_t *h = e->opt->live;
	int quiet = h->quiet_ms ? h->quiet_ms : 2000;
	int host_quiet = h->host_quiet_ms ? h->host_quiet_ms : 500;
	int cap = h->max_wait_ms ? h->max_wait_ms : 10000;
	unsigned wake = 0;
	const sync_folder_hooks_t *folder = folder_of(e->opt);
	int scan_ms = folder && folder->poll_ms ? folder->poll_ms : 1000;

	for (;;) {
		int64_t first = 0, last = 0;
		if (wake || device_work(e))
			first = last = now_ms();
		for (;;) {
			if (cancelled(e))
				return SYNC_LIVE_STOPPED;
			if (e->dirty.overflow)
				return SYNC_LIVE_RESTARTED;
			if (wake & SYNC_LIVE_NOW)
				break;
			int timeout = -1;
			if (first) {
				/* device notices come in bursts and need the longer silence */
				int wait = device_work(e) ? quiet : host_quiet;
				int64_t due = last + wait < first + cap ? last + wait : first + cap;
				int64_t left = due - now_ms();
				if (left <= 0)
					break;
				timeout = (int)left;
			}
			if (folder) {
				if (folder->changed(folder->ctx)) {
					wake |= SYNC_LIVE_HOST;
					last = now_ms();
					if (!first)
						first = last;
					timeout = device_work(e) ? quiet : host_quiet;
				}
				if (timeout < 0 || timeout > scan_ms)
					timeout = scan_ms;
			}
			struct pollfd p[3] = { { .fd = session->cmd_fd, .events = POLLIN },
				{ .fd = session->data_fd, .events = POLLIN }, { .fd = h->wake_fd, .events = POLLIN } };
			int rc = poll(p, 3, timeout);
			if (rc < 0 && errno != EINTR)
				return session_end(e, RRA_ERR_IO, "waiting on the session");
			if (rc <= 0)
				continue;
			bool fresh = false;
			if (p[2].revents) {
				unsigned w = h->take(h->ctx);
				if (w & SYNC_LIVE_RESTART)
					return SYNC_LIVE_RESTARTED;
				wake |= w;
				fresh = w != 0;
			}
			if (p[0].revents) {
				uint64_t noticed = e->dirty.noticed;
				odd_t odd;
				odd_snapshot(&read->inventory, &odd);
				rra_status_t st = rra_pump_events(session, &read->inventory, 0, 0, NULL);
				odd_report(e, &read->inventory, &odd);
				if (st != RRA_OK)
					return session_end(e, st, "reading a notification");
				fresh |= e->dirty.noticed != noticed;
			} else if (p[1].revents) {
				/* nothing was asked for: either the link closed or the protocol went wrong */
				uint8_t byte;
				ssize_t n = recv(session->data_fd, &byte, 1, MSG_PEEK | MSG_DONTWAIT);
				if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR))
					return session_end(e, RRA_ERR_CLOSED, "data channel");
				if (n > 0)
					return session_end(e, RRA_ERR_PROTOCOL, "unrequested data on the data channel");
			}
			if (fresh) {
				last = now_ms();
				if (!first)
					first = last;
			}
		}

		/* before any batch, so that a change on both sides meets in the store */
		if (folder && ((wake & (SYNC_LIVE_HOST | SYNC_LIVE_NOW)) || device_work(e)) && folder->import(folder->ctx))
			wake |= SYNC_LIVE_HOST;
		bool host = (wake & (SYNC_LIVE_HOST | SYNC_LIVE_NOW)) && host_work(e);
		bool now = (wake & SYNC_LIVE_NOW) != 0;
		wake = 0;
		if (now) /* asked to sync while a stream is paused: only a catch-up gets back what it dropped */
			for (int i = 0; i < SYNC_STREAM_COUNT; i++)
				if (e->failing[i] >= LIVE_TRIES)
					return SYNC_LIVE_RESTARTED;
		if (host || device_work(e)) {
			rra_status_t st = live_batch(e, session, read, host, first);
			if (st != RRA_OK)
				return session_end(e, st, "applying a batch");
		} else {
			e->dirty.count = 0; /* only streams this session does not replicate */
			if (folder && now)
				folder->export(folder->ctx, NULL);
			if (now)
				h->batch_end(h->ctx, NULL);
		}
	}
}

static rra_status_t body(void *ctx, rra_session_t *session, rra_read_report_t *read)
{
	engine_t *e = ctx;
	rra_status_t st = RRA_OK;
	observe(e, read);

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
		if (e->opt->live)
			drop_announced(e, &e->streams[i]);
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
	st = checkpoint(e);
	if (st != RRA_OK || !e->opt->live || !e->sync || e->store_failed || cancelled(e))
		return st;

	/* The catch-up is complete and durable: report it, then hold the session. */
	e->report->status = RRA_OK;
	e->report->tx_stage = RRA_TX_DONE;
	e->report->counters = session->counters;
	conclude(e);
	e->concluded = true;
	if (e->report->status != RRA_OK)
		return e->report->status;
	if (e->opt->live->caught_up)
		e->opt->live->caught_up(e->opt->live->ctx, e->report);
	e->report->live_end = watch(e, session, read);
	return RRA_OK; /* how the live phase ended is not the catch-up's status */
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

	if (folder_of(options))
		options->folder->import(options->folder->ctx);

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
	if (!e.concluded) {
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
		}
		conclude(&e);
	}

	for (int i = 0; i < SYNC_STREAM_COUNT; i++) {
		free(e.streams[i].to_ack.ids);
		for (size_t k = 0; k < e.streams[i].held.count; k++)
			free(e.streams[i].held.items[k]);
		free(e.streams[i].held.items);
	}
	free(e.dirty.items);
	free(e.same);
	rra_transaction_report_free(&tx);
	progress(&e, "done", NULL);
	return report->status;
}
