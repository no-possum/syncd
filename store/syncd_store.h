/* SPDX-License-Identifier: MIT */
/*
 * syncd_store.h -- the canonical store (docs/design/SYNCD_API_AND_STORE_DESIGN.md, section 4).
 *
 * One place on the host that holds every replicated object, per device and per
 * collection, in two forms:
 *     RAW      exactly the bytes the device sent (or the bytes it last accepted)
 *     DECODED  a standard representation made by a codec: vCard 3.0, iCalendar
 *              (one VEVENT or VTODO), or a file's path and content
 *
 * Layout under the store root (root-only, 0700):
 *     store.db                 SQLite index, WAL mode
 *     blobs/ab/<sha256>        payloads, immutable, content-addressed, 0600
 *     tmp/                     temp files for atomic blob writes
 *
 * Rules the rest of Syncd relies on:
 *   1. This library links `support`, the in-tree SHA-256 and SQLite. It includes
 *      no RRA, RAPI or codec header, and nothing outside store/ includes sqlite3.h.
 *   2. An item's identity is its UID, assigned here and never changed. The device
 *      object id is a mapping that belongs to one REPLICA (a device under one
 *      partnership id). It changes when the device is re-paired and whenever the
 *      device answers a write with a new id.
 *   3. Every create, update and delete bumps the collection's sequence number
 *      and stamps the item's `rev` with it. That number is the API change
 *      cursor, the CalDAV sync-token and the ETag.
 *   4. A device object is "safely kept" only once syncd_store_sync_checkpoint()
 *      or syncd_store_sync_commit() has returned STORE_OK after the put. The
 *      RRA write path must not acknowledge it to the device before that.
 *   5. Codecs are pure functions outside the store. The orchestrator calls the
 *      codec, then the store. The store never calls a codec.
 *
 * Collections are keyed by (device, kind, name). `name` is "default" for the
 * device's standard datastore and the only name Syncd creates today (File sync
 * is the single RRA folder). The name is part of the key only so that a later
 * decision to add collections needs no schema change.
 *
 * Threading: one syncd_store_t may be used from any number of threads. Each
 * sync transaction uses its own database connection, so readers never see a
 * half-applied batch. One sync transaction per device at a time.
 */
#ifndef SYNCD_SYNCD_STORE_H
#define SYNCD_SYNCD_STORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

typedef struct syncd_store syncd_store_t;
typedef struct syncd_store_sync syncd_store_sync_t;

typedef enum {
	STORE_OK = 0,
	STORE_ERR_NOT_FOUND,
	STORE_ERR_CONFLICT, /* expected_rev did not match, or the uid already exists */
	STORE_ERR_INVALID,  /* bad argument */
	STORE_ERR_IO,       /* disk or database error; nothing from this call was kept */
	STORE_ERR_BUSY,     /* another sync transaction is open for that device, or the database stayed locked */
	STORE_ERR_CORRUPT,  /* a blob is missing or does not match its digest */
} store_status_t;
const char *store_status_str(store_status_t s);

typedef enum {
	STORE_KIND_FILES = 0,
	STORE_KIND_CONTACTS,
	STORE_KIND_CALENDAR,
	STORE_KIND_TASKS,
	STORE_KIND_OTHER, /* raw-only capture of a datastore Syncd has no codec for */
	STORE_KIND_COUNT
} store_kind_t;
const char *store_kind_str(store_kind_t k); /* "files", "contacts", "calendar", "tasks", "other" */
bool store_kind_parse(const char *text, store_kind_t *out);

#define STORE_UID_SIZE 129   /* [A-Za-z0-9._@-]{1,128}; the store generates UUIDs */
#define STORE_SHA256_HEX 65
#define STORE_DEFAULT_COLLECTION "default"
#define STORE_REV_ANY UINT64_MAX /* expected_rev: do not check */
#define STORE_REV_NEW 0          /* expected_rev: the item must not exist */

typedef enum { STORE_DECODE_NONE = 0, STORE_DECODE_OK, STORE_DECODE_PARTIAL, STORE_DECODE_FAILED } store_decode_status_t;
const char *store_decode_status_str(store_decode_status_t s);

typedef enum { STORE_ORIGIN_DEVICE = 0, STORE_ORIGIN_API, STORE_ORIGIN_DAV } store_origin_t;
const char *store_origin_str(store_origin_t o);

/* What to do when an object changed on the device while a host-side edit of
 * the same item was still waiting to be sent. The losing version is always
 * kept in the item's history, whatever the policy. */
typedef enum {
	STORE_CONFLICT_DEVICE_WINS = 0, /* default */
	STORE_CONFLICT_HOST_WINS,
	STORE_CONFLICT_DUPLICATE,       /* keep both as separate items */
} store_conflict_policy_t;
const char *store_conflict_policy_str(store_conflict_policy_t p);
bool store_conflict_policy_parse(const char *text, store_conflict_policy_t *out); /* "device" | "host" | "duplicate" */

/* The raw form. */
typedef struct {
	uint32_t type_id;   /* runtime RRA type id, informational */
	uint32_t object_id; /* device object id within the current partnership */
	uint32_t flags;     /* RRA data-header flags */
	const uint8_t *payload;
	size_t length;
} store_raw_t;

/* The decoded form, as a codec hands it over. */
typedef struct {
	const char *media_type; /* "text/vcard", "text/calendar", "application/octet-stream" for file content */
	const uint8_t *body;    /* PIM: the text. Files: the content. May be NULL when in_raw is set. */
	size_t length;
	bool in_raw;            /* files: the content is raw.payload[raw_offset .. raw_offset+length); it is not stored twice */
	size_t raw_offset;
	const char *path;       /* files: collection-relative path, UTF-8, '/' separated; NULL otherwise */
	bool is_directory;      /* files */
	const char *summary;    /* short text for listings (FN, SUMMARY, file name); may be NULL */
	int64_t dt_start;       /* calendar/tasks: unix time of start and end, 0 = unknown. Index only. */
	int64_t dt_end;
	uint32_t decoder_version;
	store_decode_status_t status;
	const char *warnings;   /* free text, may be NULL */
} store_decoded_t;

typedef struct {
	int64_t collection;
	char uid[STORE_UID_SIZE];
	store_kind_t kind;
	uint64_t rev;
	bool deleted; /* tombstone */
	store_origin_t origin;
	char origin_detail[64]; /* API client name or DAV user of the last change */
	time_t modified;        /* host clock */
	bool have_object_id;    /* mapped in the device's current replica */
	uint32_t object_id;
	uint64_t device_synced_rev; /* the rev the device is known to hold; rev > this = pending for the device */
	bool pending;
	bool have_raw;
	char raw_sha256[STORE_SHA256_HEX];
	uint64_t raw_length;
	uint32_t raw_flags;
	bool have_decoded;
	uint64_t decoded_length;
	char media_type[64];
	store_decode_status_t decode_status;
	uint32_t decoder_version;
	char summary[160];
	char path[512];
	bool is_directory;
	int64_t dt_start, dt_end;
} store_item_info_t;

typedef struct {
	int64_t id;
	char device_key[128];
	char device_name[128];
	store_kind_t kind;
	char name[64];
	char rra_datastore[64];
	uint32_t rra_type_id;
	uint64_t seq;         /* current sequence number: the change cursor */
	uint64_t item_count;  /* live items (tombstones excluded) */
	uint64_t pending_count;
} store_collection_info_t;

/* ---- lifecycle ---- */

/* Opens (creating if needed) the store under `root`. */
store_status_t syncd_store_open(const char *root, syncd_store_t **out);
void syncd_store_close(syncd_store_t *store);
/* Human-readable detail for the last failure on this thread's most recent call. */
const char *syncd_store_last_error(const syncd_store_t *store);

/* ---- collections ---- */

/* Finds or creates. `device_name` is display text (may be NULL to keep). `name` NULL = "default". */
store_status_t syncd_store_collection_ensure(syncd_store_t *store, const char *device_key, const char *device_name,
	store_kind_t kind, const char *name, int64_t *collection);
store_status_t syncd_store_collection_find(syncd_store_t *store, const char *device_key, store_kind_t kind,
	const char *name, int64_t *collection);
store_status_t syncd_store_collection_info(syncd_store_t *store, int64_t collection, store_collection_info_t *out);
/* All collections, or only those of device_key (NULL = all). malloc'd array, caller frees. */
store_status_t syncd_store_collections(syncd_store_t *store, const char *device_key, store_collection_info_t **out,
	size_t *count);

/* ---- device side: one replication transaction ---- */

/* device_key: the device registry's profile key. partner_id: the device's
 * current partnership id; one the store has not seen for this device starts a
 * new, empty id mapping (design section 4.6). */
store_status_t syncd_store_sync_begin(syncd_store_t *store, const char *device_key, const char *device_name,
	uint32_t partner_id, store_conflict_policy_t policy, syncd_store_sync_t **out);

/* Declares (finds or creates) the collection for a datastore the device announced. */
store_status_t syncd_store_sync_collection(syncd_store_sync_t *sync, store_kind_t kind, const char *name,
	const char *rra_datastore, uint32_t type_id, int64_t *collection);

typedef enum {
	STORE_PUT_UNCHANGED = 0, /* same payload as the store already has for that object */
	STORE_PUT_CREATED,
	STORE_PUT_UPDATED,
	STORE_PUT_RELINKED,      /* a new object id matched an existing item (re-pair) */
	STORE_PUT_CONFLICT_DEVICE_WON,
	STORE_PUT_CONFLICT_HOST_WON,
	STORE_PUT_CONFLICT_DUPLICATED,
} store_put_result_t;
const char *store_put_result_str(store_put_result_t r);

/* An object read from the device. `decoded` may be NULL (no codec, or decoding
 * is done later with syncd_store_redecode). `uid_hint` is a UID found inside
 * the payload, or NULL; the store adopts it only for a new item and only if it
 * is free. `out` and `result` may be NULL. */
store_status_t syncd_store_sync_put(syncd_store_sync_t *sync, int64_t collection, const store_raw_t *raw,
	const store_decoded_t *decoded, const char *uid_hint, store_item_info_t *out, store_put_result_t *result);

/* The item mapped to `object_id` in the device's current replica, without
 * changing anything. STORE_ERR_NOT_FOUND if none is. Lets the orchestrator
 * skip objects it already holds and hand an existing item's UID to a codec. */
store_status_t syncd_store_sync_lookup(syncd_store_sync_t *sync, int64_t collection, uint32_t object_id,
	store_item_info_t *out);

/* The device reported the object deleted. STORE_ERR_NOT_FOUND if no item is mapped to it. */
store_status_t syncd_store_sync_deleted(syncd_store_sync_t *sync, int64_t collection, uint32_t object_id);

/* The complete id list the device volunteered for the collection. Items mapped
 * to ids missing from it are treated as deleted on the device. *deleted (may
 * be NULL) receives how many. Call it only when the list is known complete. */
store_status_t syncd_store_sync_inventory(syncd_store_sync_t *sync, int64_t collection, const uint32_t *object_ids,
	size_t count, size_t *deleted);

/* Host -> device work list for the RRA write path. */
typedef enum { STORE_PUSH_CREATE = 0, STORE_PUSH_UPDATE, STORE_PUSH_DELETE } store_push_op_t;
typedef struct {
	store_push_op_t op;
	store_item_info_t item; /* item.rev is the `pushed_rev` to report back */
} store_push_t;
/* malloc'd array, caller frees. include_unmapped: also list live items that
 * have no object id in the current replica (after a re-pair, once the device's
 * whole inventory has been put, these are the items the device lacks). */
store_status_t syncd_store_sync_pending(syncd_store_sync_t *sync, int64_t collection, bool include_unmapped,
	store_push_t **out, size_t *count);

/* The device accepted a write. For CREATE/UPDATE: new_object_id is the id the
 * device answered and `sent` the exact payload sent, which becomes the item's
 * raw form. For DELETE: sent is NULL and new_object_id is ignored. If the item
 * was edited again after pushed_rev it stays pending. */
store_status_t syncd_store_sync_pushed(syncd_store_sync_t *sync, const char *uid, uint64_t pushed_rev,
	uint32_t new_object_id, const store_raw_t *sent);

/* Makes everything since the last checkpoint durable and keeps the
 * transaction open. Use it between streams or every N objects, so a long sync
 * does not hold the write lock throughout and objects can be acknowledged to
 * the device in batches. */
store_status_t syncd_store_sync_checkpoint(syncd_store_sync_t *sync);

typedef struct {
	uint64_t run_id;
	size_t created, updated, unchanged, relinked, deleted, conflicts, pushed;
} store_sync_summary_t;
/* Final checkpoint, records the run, frees `sync`. `result` is a short word
 * for the run log ("ok", "partial", "failed"). summary may be NULL. */
store_status_t syncd_store_sync_commit(syncd_store_sync_t *sync, const char *result, store_sync_summary_t *summary);
/* Drops everything since the last checkpoint, frees `sync`. */
void syncd_store_sync_abort(syncd_store_sync_t *sync);

/* ---- host side: what the API core calls ---- */

store_status_t syncd_store_get(syncd_store_t *store, const char *uid, store_item_info_t *out);

/* Reads up to `max` bytes from `offset` of the decoded body / raw payload.
 * malloc'd (always NUL-terminated past the end for text convenience), caller
 * frees. Use offset 0 and max SIZE_MAX for everything. The whole blob is
 * verified against its digest when it is read from offset 0 to its end. */
store_status_t syncd_store_read_decoded(syncd_store_t *store, const char *uid, uint64_t offset, size_t max,
	uint8_t **body, size_t *length);
store_status_t syncd_store_read_raw(syncd_store_t *store, const char *uid, uint64_t offset, size_t max,
	uint8_t **payload, size_t *length);

/* Creates or replaces an item from the host side. uid NULL = generate one.
 * expected_rev: STORE_REV_NEW, STORE_REV_ANY, or the rev the caller last saw
 * (mismatch: STORE_ERR_CONFLICT, with *out filled with the current state). */
store_status_t syncd_store_put(syncd_store_t *store, int64_t collection, const char *uid,
	const store_decoded_t *decoded, store_origin_t origin, const char *origin_detail, uint64_t expected_rev,
	store_item_info_t *out);
store_status_t syncd_store_delete(syncd_store_t *store, const char *uid, store_origin_t origin,
	const char *origin_detail, uint64_t expected_rev, store_item_info_t *out);

/* Change feed: items of the collection with rev > since, tombstones included,
 * in rev order, at most `limit` (0 = no limit). *cursor receives the rev to
 * pass as `since` next time (the collection's seq when everything was
 * returned). malloc'd array, caller frees. */
store_status_t syncd_store_changes(syncd_store_t *store, int64_t collection, uint64_t since, size_t limit,
	store_item_info_t **out, size_t *count, uint64_t *cursor);

/* Live items, ordered by uid, paged with after_uid (NULL = from the start).
 * range_start/range_end (unix time, 0 = open) keep only items whose
 * [dt_start, dt_end] overlaps the range; items without times are kept. */
store_status_t syncd_store_list(syncd_store_t *store, int64_t collection, const char *after_uid, size_t limit,
	int64_t range_start, int64_t range_end, store_item_info_t **out, size_t *count);

/* Replaces the decoded form without a device read (after a codec improvement).
 * Bumps rev only if the decoded body actually changed. */
store_status_t syncd_store_redecode(syncd_store_t *store, const char *uid, const store_decoded_t *decoded);

/* ---- maintenance ---- */

typedef struct {
	uint64_t blobs_referenced, blobs_ok, blobs_missing, blobs_corrupt;
	uint64_t orphans_found, orphans_removed;
	uint64_t bytes_referenced;
	bool db_ok;                 /* SQLite's own integrity_check answered "ok" */
	char db_message[160];       /* what it said instead, first line */
	uint64_t orphan_rows;       /* rows that point at a row that does not exist (the schema declares no foreign keys) */
	char orphan_detail[200];    /* which pointers were dangling, e.g. "item->collection 2" */
	uint64_t length_mismatches; /* a blob's size differs from the length recorded for it */
	uint64_t tmp_files;         /* files under tmp/: a write in flight, or debris of a crash (informational) */
} store_check_report_t;
/* Re-hashes every referenced blob, looks for unreferenced ones, and checks the
 * index: SQLite integrity_check, dangling row references, recorded blob lengths.
 * STORE_OK means the check ran; the report says whether the store is sound
 * (store_check_clean). Safe to run while syncd is running. */
store_status_t syncd_store_check(syncd_store_t *store, bool remove_orphans, store_check_report_t *report);
/* True when nothing in the report is a problem (orphan blobs and tmp files are not). */
bool store_check_clean(const store_check_report_t *report);

typedef struct {
	uint64_t blobs_copied, blobs_missing, blobs_corrupt;
	uint64_t bytes_copied;
} store_backup_report_t;
/* Writes a complete, consistent copy of the store into `dest`, which must not
 * exist or must be an empty directory. The copy is itself a store root: point a
 * daemon at it, or copy it back, to restore. The index is a point-in-time
 * snapshot (SQLite VACUUM INTO, taken in one read transaction, so a running
 * sync is not blocked or half-captured); only the blobs that snapshot
 * references are copied, each verified against its digest on the way.
 * STORE_ERR_CORRUPT: the copy is incomplete because a referenced blob was
 * missing or damaged (the report counts them). */
store_status_t syncd_store_backup(syncd_store_t *store, const char *dest, store_backup_report_t *report);

/* Removes tombstones last modified before `older_than` that the device already knows about. */
store_status_t syncd_store_prune_tombstones(syncd_store_t *store, time_t older_than, size_t *removed);

/* TEST HOOK. Non-zero makes blob writes fail at that point: 1 = before the
 * rename (temp file left behind), 2 = after the rename and before the caller
 * records it (an orphan blob). Never set outside tests. */
extern int syncd_store_fault_stage;

#endif /* SYNCD_SYNCD_STORE_H */
