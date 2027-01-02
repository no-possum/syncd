/* SPDX-License-Identifier: MIT */
/*
 * sync_engine.h -- one replication run for one device: RRA on one side, the
 * canonical store on the other (docs/architecture/SYNC_ENGINE.md).
 *
 *   1. read    RRA discovery, subscription and id lists for the enabled streams
 *              (rra_read.h). Only objects the device reports as changed, and
 *              objects the store does not hold yet, are requested.
 *   2. ingest  each object: codec (sync_codec.h) then syncd_store_sync_put.
 *              The store applies the conflict policy when a host edit was
 *              waiting for the same item.
 *   3. settle  deletions the device reported, then the id list as an inventory
 *              (only when it is provably complete), then a store checkpoint.
 *   4. ack     ONLY NOW, and only for objects whose put came before that
 *              checkpoint, the device is told they are in sync (0x65).
 *              A crash before the checkpoint leaves them "changed" on the
 *              device, so the next run reads them again; nothing is lost.
 *   5. push    the store's pending host changes (creates, updates, deletes)
 *              through the RRA write operations, each recorded in the store
 *              as soon as the device accepted it.
 *   6. commit  the run is recorded with its counts.
 *
 * WRITE POLICY. Steps 4 and 5 change device state and each has its own switch
 * (options->write). With all three off the run is a pure read into the store.
 * The RRA session's own gate (rra_write_policy_t on the endpoint) must allow
 * the same things; the engine never sends what its options do not allow, and
 * the gate refuses anything else regardless.
 *
 * The engine does not know how an RRA session comes to exist: the caller
 * passes a runner (rra_write_runs.h's rra_tx_runner_fn) that performs one
 * complete transaction. syncd supplies a RAPI-backed runner, the tests one
 * that talks to the fake device.
 *
 * One run uses ONE RRA session. Threading: one run per device at a time (the
 * store enforces it: a second run gets STORE_ERR_BUSY).
 */
#ifndef SYNCD_SYNC_ENGINE_H
#define SYNCD_SYNC_ENGINE_H

#include "../rra/replication/rra_write_runs.h"
#include "../store/syncd_store.h"
#include "sync_codec.h"
#include "sync_prefs.h"

#include <signal.h>

/*
 * LIVE MODE. With options->live set, the run does not close the session after
 * the catch-up above. It reports the catch-up (caught_up), then waits and
 * applies changes in small batches, each its own store transaction, with the
 * same order: fetch, store, checkpoint, acknowledge, push. Nothing is held
 * while waiting. An object the device announced again after the batch began is
 * not acknowledged, and a batch never infers a deletion from a missing id.
 */
#define SYNC_LIVE_HOST 1u    /* the host side of the store changed */
#define SYNC_LIVE_NOW 2u     /* process what is waiting without the quiet period (sync.run) */
#define SYNC_LIVE_RESTART 4u /* close the session; the caller starts again from catch-up */

typedef enum {
	SYNC_LIVE_NOT_STARTED = 0,
	SYNC_LIVE_STOPPED,  /* cancel was set */
	SYNC_LIVE_RESTARTED,/* SYNC_LIVE_RESTART, or too many notices to track */
	SYNC_LIVE_LINK,     /* the device closed the connection (undock, suspend) */
	SYNC_LIVE_ERROR,    /* protocol or store error: the session was given up */
} sync_live_end_t;
const char *sync_live_end_str(sync_live_end_t end);

struct sync_engine_report;

typedef struct {
	int wake_fd;                         /* readable when take() has something, or to notice cancel; required */
	unsigned (*take)(void *ctx);         /* drains wake_fd, returns SYNC_LIVE_* bits */
	void (*caught_up)(void *ctx, const struct sync_engine_report *report);
	bool (*batch_begin)(void *ctx);      /* take the device's turn; false = stop */
	/* Always called after a successful batch_begin. Also called with NULL, without
	 * batch_begin, when a SYNC_LIVE_NOW request found nothing to do. */
	void (*batch_end)(void *ctx, const struct sync_engine_report *batch);
	void (*log)(void *ctx, const char *message); /* may be NULL */
	void *ctx;
	int quiet_ms;                        /* silence before a batch with device notices; 0 = 2000 */
	int host_quiet_ms;                   /* ... with only host writes, which arrive complete; 0 = 500 */
	int max_wait_ms;                     /* steady changes cannot postpone a batch beyond this; 0 = 10000 */
} sync_live_hooks_t;

/*
 * THE HOST FOLDER (file_mirror.h), for the files stream. The engine only says
 * when: import() while no store transaction is open and before host changes are
 * looked for, export() after each run or batch has been committed. In live mode
 * changed() is polled so that a change in the folder wakes the held session.
 */
typedef struct {
	void *ctx;
	bool (*import)(void *ctx); /* true = the store changed */
	/* report: the run or batch just committed, NULL when there was none */
	void (*export)(void *ctx, struct sync_engine_report *report);
	bool (*changed)(void *ctx); /* true once per change seen */
	int poll_ms;                /* 0 = 1000 */
} sync_folder_hooks_t;

typedef struct {
	syncd_store_t *store;            /* required */
	const char *device_key;          /* the store's device key: the device registry's profile name */
	const char *device_name;         /* display text, may be NULL */
	bool have_partner_hint;          /* partner id from the DCCM info packet, used when the RRA */
	uint32_t partner_id_hint;        /*   session sends no partners notification */
	bool stream[SYNC_STREAM_COUNT];  /* which streams run (already filtered through sync_prefs) */
	store_conflict_policy_t conflict;
	rra_write_policy_t write;        /* allow_ack / allow_put / allow_delete */
	bool push_pim;                   /* with allow_put: also create / update contacts, appointments and
	                                    tasks (PIM encoders, unverified on hardware). Off = they stay pending. */
	bool full;                       /* request every listed object, not only changed and unknown ones */
	const pim_tz_t *tz;              /* device time zone for the PIM codecs, NULL = unknown */
	int notify_idle_ms;              /* 0 = 3000 */
	int ack_settle_ms;               /* how long to listen for a device objection after the acks; 0 = 300 */
	unsigned checkpoint_every;       /* objects between store checkpoints; 0 = 32 */
	const volatile sig_atomic_t *cancel; /* optional: non-zero stops the run at the next safe point */
	/* optional progress callback: phase is "read", "ack", "push" or "done"; datastore may be NULL */
	void (*progress)(void *ctx, const char *phase, const char *datastore);
	void *progress_ctx;
	const sync_live_hooks_t *live;   /* NULL = close the session after the catch-up */
	const sync_folder_hooks_t *folder; /* NULL = no host folder */
} sync_engine_options_t;

void sync_engine_options_default(sync_engine_options_t *options);

typedef struct {
	sync_stream_t stream;
	char datastore[32];           /* RRA type name */
	store_kind_t kind;
	bool requested;               /* enabled for this run */
	bool type_found;              /* the device has that datastore */
	bool inventory_received;
	bool inventory_complete;      /* ids reported == the count the device advertised: deletions may be inferred */
	int64_t collection;           /* store collection id, 0 = none was opened */
	/* device -> store */
	size_t listed, changed, reported_deleted;
	size_t fetched, created, updated, unchanged, relinked, conflicts, removed;
	size_t decode_partial, decode_failed, store_errors, device_errors;
	/* acknowledgements */
	size_t acked, ack_withheld;   /* withheld: changed objects not acknowledged (policy off, not stored, or host won) */
	/* store -> device */
	size_t pending;               /* host changes waiting when the push phase began */
	size_t pushed_created, pushed_updated, pushed_deleted;
	size_t push_off;              /* not sent because the write policy does not allow it */
	size_t push_no_encoder;       /* not sent: no encoder for that kind (PIM today) */
	size_t push_held;             /* not sent: would overwrite a device file of the same path (duplicate policy) */
	size_t push_failed;           /* the device refused it, or it could not be encoded */
	char note[200];               /* first thing worth telling a person, or "" */
} sync_engine_stream_report_t;

typedef struct sync_engine_report {
	sync_live_end_t live_end;     /* why the live phase ended; NOT_STARTED without one */
	char live_error[200];         /* for SYNC_LIVE_ERROR */
	int live_latency_ms;          /* batch: from the first notice or write syncd saw to done */
	rra_status_t status;          /* RRA_OK when the session completed (individual objects may still have failed) */
	char result[12];              /* "ok", "partial" or "failed": what was recorded in the store's run log */
	char error[600];              /* why, when not "ok" */
	rra_tx_stage_t tx_stage;      /* where the RRA transaction stopped */
	bool have_partner;
	uint32_t partner_id;          /* the replica the store used */
	bool store_run;               /* a store transaction was opened (and has been committed) */
	uint64_t run_id;
	store_sync_summary_t store;   /* the store's own totals for the run */
	sync_engine_stream_report_t streams[SYNC_STREAM_COUNT];
	rra_counters_t counters;      /* what went over the wire */
	unsigned device_objections;   /* 0x6E messages seen after acknowledgements */
} sync_engine_report_t;

/*
 * Runs one synchronization. Always fills `report`. Returns report->status.
 * RRA_ERR_ARG        bad options, or no stream enabled (nothing was started)
 * RRA_ERR_STORE      the store refused the run (busy, I/O); see report->error
 * anything else      as the RRA transaction ended
 */
rra_status_t sync_engine_run(rra_tx_runner_fn run, void *runner_ctx, const sync_engine_options_t *options,
	sync_engine_report_t *report);

/* True when the run changed anything in the store's collection of `stream`. */
bool sync_engine_stream_changed_store(const sync_engine_stream_report_t *s);

#endif /* SYNCD_SYNC_ENGINE_H */
