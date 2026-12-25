/* SPDX-License-Identifier: MIT */
/*
 * rra_read.h — the read-only replication transaction (brief phases C to F):
 *
 *   discover datastore types (0x6F/0x7C1)
 *   resolve the requested streams by runtime NAME
 *   subscribe to exactly those types (0x70/3 with the rest ignored)
 *   collect the id notifications the device volunteers (0x69)
 *   request the reported objects in batches (0x67) and read them, with the
 *   STOP marker, from the data channel
 *   hand each complete object to a sink (normally the raw capture store)
 *
 * Nothing in this path acknowledges, marks, writes or deletes anything on the
 * device: see the read-only gate in wire/rra_command.h.
 *
 * STREAM SELECTION. A plan lists datastores by name, each with its own
 * options, so a CLI can expose "which replication streams run" per datastore.
 * Objects are opaque here, so any discovered type can be listed (for an
 * inventory or a raw capture); only "File" is the validated target of this
 * milestone.
 */
#ifndef SYNCD_RRA_READ_H
#define SYNCD_RRA_READ_H

#include "../protocol/rra_protocol.h"
#include "../wire/rra_data.h"

typedef struct {
	const char *datastore;   /* runtime type name, matched against name1/name2 */
	bool fetch_objects;      /* false: inventory only, no 0x67 is sent for this stream */
	uint32_t max_objects;    /* 0 = every reported object */
} rra_stream_request_t;

/* One complete object as received. `payload` is only valid during the call. */
typedef struct {
	const rra_type_t *type;
	uint32_t object_id;
	uint32_t flags;          /* data-header flags, meaning unknown */
	rra_id_state_t state;    /* how the inventory classified it */
	const uint8_t *payload;
	size_t length;
} rra_object_t;

/* Return RRA_OK when the object is safely kept. Any other status marks that
 * object "not persisted" and the transaction carries on with the next one. */
typedef rra_status_t (*rra_object_sink_fn)(void *ctx, const rra_object_t *object);

struct rra_read_report;
struct rra_stream_report;

/* Optional. Called once per resolved stream, after its inventory is known and
 * before any of its objects is requested. `report` already holds the type
 * table and the inventory (including the partners notification). Anything
 * but RRA_OK aborts the transaction. */
typedef rra_status_t (*rra_stream_begin_fn)(void *ctx, const struct rra_read_report *report,
	const struct rra_stream_report *stream);

/* Optional. Asked for every object the device lists as present; false = do
 * not request it (it stays RRA_OBJ_NOT_REQUESTED). Lets a caller that already
 * holds an object skip it. NULL = request everything, as before. */
typedef bool (*rra_object_want_fn)(void *ctx, const rra_type_t *type, uint32_t object_id, rra_id_state_t state);

typedef struct {
	const rra_stream_request_t *streams;
	size_t stream_count;
	int notify_idle_ms;      /* 0 = 3000 (librra rra-get-ids waits 3 s of silence) */
	int notify_max_ms;       /* 0 = 30000 */
	uint32_t batch_size;     /* object ids per 0x67; 0 = 64 */
	rra_object_sink_fn sink; /* may be NULL: objects are counted and dropped */
	void *sink_ctx;
	rra_stream_begin_fn on_stream; /* may be NULL */
	rra_object_want_fn want;       /* may be NULL */
	void *hook_ctx;                /* for on_stream and want */
} rra_read_plan_t;

void rra_read_plan_default(rra_read_plan_t *plan);

typedef enum {
	RRA_OBJ_NOT_REQUESTED = 0, /* reported, but not fetched (inventory only, deleted, or over max_objects) */
	RRA_OBJ_PERSISTED,         /* received and accepted by the sink */
	RRA_OBJ_RECEIVED,          /* received; no sink configured */
	RRA_OBJ_SINK_FAILED,       /* received, but the sink could not keep it */
	RRA_OBJ_DEVICE_ERROR,      /* the device sent a 0x6E for it */
	RRA_OBJ_MISSING,           /* requested, but the device ended the batch without sending it */
} rra_object_result_t;
const char *rra_object_result_str(rra_object_result_t r);

typedef struct {
	uint32_t object_id;
	rra_id_state_t state;
	rra_object_result_t result;
	uint32_t flags;
	uint32_t length;
	uint32_t device_hresult; /* for RRA_OBJ_DEVICE_ERROR */
	rra_status_t sink_status;
} rra_object_report_t;

typedef enum {
	RRA_STREAM_OK = 0,
	RRA_STREAM_TYPE_NOT_FOUND,  /* no discovered datastore has that name */
	RRA_STREAM_NO_INVENTORY,    /* subscribed, but the device sent no id list for the type at all */
	RRA_STREAM_INCOMPLETE,      /* some requested objects were not retrieved or not persisted */
	RRA_STREAM_ABORTED,         /* the transaction failed before this stream finished */
} rra_stream_result_t;
const char *rra_stream_result_str(rra_stream_result_t r);

typedef struct rra_stream_report {
	char datastore[128];
	rra_stream_result_t result;
	bool type_found;
	rra_type_t type;                 /* copy of the discovered record */
	bool inventory_received;         /* at least one 0x04/0x06 id list named this type */
	unsigned ids4_messages, ids6_messages, update_messages;
	size_t unchanged, changed, deleted;
	bool inventory_matches_advertised_count; /* unchanged + changed == type.count */
	size_t requested, retrieved, persisted, sink_failed, device_errors, missing;
	uint64_t payload_bytes;
	unsigned stop_markers;           /* one per 0x67 batch */
	rra_data_header_t last_stop;     /* the STOP header as received (type_id/flags meaning unknown) */
	rra_data_stats_t chunk_totals;   /* summed over objects (first/last_stuff from the last object) */
	rra_object_report_t *objects;    /* owned; every id the device reported for the type */
	size_t object_count;
} rra_stream_report_t;

typedef enum {
	RRA_STAGE_NONE = 0,
	RRA_STAGE_DISCOVER,
	RRA_STAGE_SUBSCRIBE,
	RRA_STAGE_NOTIFICATIONS,
	RRA_STAGE_RETRIEVE,
	RRA_STAGE_DONE,
} rra_read_stage_t;
const char *rra_read_stage_str(rra_read_stage_t stage);

typedef struct rra_read_report {
	rra_status_t status;             /* same value rra_read_run returned */
	rra_read_stage_t stage;          /* last stage entered */
	char error[200];                 /* human-readable reason when status != RRA_OK */
	rra_type_table_t types;          /* owned */
	rra_subscribe_info_t subscribe;
	bool notify_window_hit_max;      /* events were still arriving when notify_max_ms ran out */
	rra_inventory_t inventory;       /* owned; includes partners and stray-message counters */
	rra_stream_report_t *streams;    /* owned, one per plan stream, same order */
	size_t stream_count;
	rra_counters_t counters;         /* copied from the session at the end */
} rra_read_report_t;

void rra_read_report_free(rra_read_report_t *report);

/*
 * Runs the transaction on an established session. Always fills `report`
 * (caller frees with rra_read_report_free), whatever is returned.
 *
 * RRA_OK            every resolved stream ran; look at each stream's result.
 * RRA_ERR_NOT_FOUND none of the requested datastores exists (nothing but the
 *                   discovery command was sent).
 * anything else     the session is no longer usable; report->stage and
 *                   report->error say where and why.
 */
rra_status_t rra_read_run(rra_session_t *s, const rra_read_plan_t *plan, rra_read_report_t *report);

#endif /* SYNCD_RRA_READ_H */
