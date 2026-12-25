/* SPDX-License-Identifier: MIT */
/*
 * rra_write_runs.h — the two multi-session write procedures built on
 * rra_write.h. Both need several separate RRA sessions, because the effect of
 * a write on the device's sync state only shows in the id lists a LATER
 * session receives.
 *
 *   rra_ack_experiment   acknowledge objects, reconnect, compare their state.
 *                        Answers "does 0x65 clear 'changed'?" for real objects.
 *   rra_write_selftest   create / read back / acknowledge / update / read back
 *                        / delete ONE scratch File object of its own, and check
 *                        that every object that existed before is still there.
 *
 * Neither knows how a session comes to exist: the caller passes a runner that
 * performs one complete transaction (listener, activation, read plan, then the
 * given body on the open session). rra-write supplies a RAPI-backed runner;
 * the tests supply one that talks to a fake device.
 */
#ifndef SYNCD_RRA_WRITE_RUNS_H
#define SYNCD_RRA_WRITE_RUNS_H

#include <signal.h>
#include "rra_transaction.h"
#include "rra_write.h"

/* Runs one transaction with `plan`, calling `body` after the read phase.
 * Fills `report`; the caller frees it with rra_transaction_report_free. The
 * session's write policy is the runner's business. */
typedef rra_status_t (*rra_tx_runner_fn)(void *runner_ctx, const rra_read_plan_t *plan, rra_session_body_fn body,
	void *body_ctx, rra_transaction_report_t *report);

/* ---------------- acknowledgement experiment ---------------- */

typedef struct {
	const char *datastore;   /* runtime type name, e.g. "File" */
	const uint32_t *ids;     /* explicit object ids; NULL/0 = every id the device reports as changed */
	size_t id_count;
	bool fetch_first;        /* request each object (0x67) and discard it before acknowledging it,
	                          * the order sync-engine uses (fetch, then mark unchanged) */
	int notify_idle_ms;      /* 0 = 3000 */
	int settle_ms;           /* how long to listen for a device reaction after the acks; 0 = 1000 */
	int pause_ms;            /* wait between the two sessions; 0 = 2000 */
} rra_ack_options_t;

typedef struct {
	uint32_t id;
	rra_id_state_t before;   /* state in session 1 */
	bool selected;           /* chosen for acknowledgement */
	bool fetched;            /* fetch_first: the object was read (and discarded) */
	bool acked;              /* the 0x65 was sent */
	bool listed_after;       /* the id is in session 2's inventory */
	rra_id_state_t after;
} rra_ack_row_t;

typedef enum {
	RRA_ACK_NOTHING_TO_SHOW = 0, /* no acknowledged object was "changed" beforehand */
	RRA_ACK_CLEARED,             /* every acknowledged changed object is "unchanged" afterwards */
	RRA_ACK_NOT_CLEARED,         /* none is */
	RRA_ACK_PARTLY_CLEARED,
} rra_ack_verdict_t;
const char *rra_ack_verdict_str(rra_ack_verdict_t v);

typedef struct {
	rra_status_t status;
	char error[200];
	int sessions_completed;      /* 0, 1 or 2 */
	uint32_t type_id;
	rra_ack_row_t *rows;         /* owned: every id session 1 reported, in its order */
	size_t row_count;
	size_t selected, acked;
	size_t changed_before;       /* acknowledged ids that were "changed" in session 1 */
	size_t cleared;              /* ... and "unchanged" in session 2 */
	size_t still_changed;        /* ... and still "changed" */
	size_t not_listed_after;     /* ... and absent from session 2's inventory */
	size_t new_ids_after;        /* ids only session 2 reported */
	unsigned device_errors_after_ack; /* 0x6E messages during the settle window */
	rra_error_packet_t last_error;
	unsigned negotiations_after_ack;  /* device 0x65 messages during the settle window */
	rra_negotiation_t last_negotiation;
	rra_counters_t counters_ack_session;
	rra_ack_verdict_t verdict;
} rra_ack_report_t;

void rra_ack_report_free(rra_ack_report_t *report);

/* Needs write policy allow_ack on the runner's sessions. Nothing is sent when
 * an explicit id is not in the device's inventory (RRA_ERR_NOT_FOUND). */
rra_status_t rra_ack_experiment(rra_tx_runner_fn run, void *runner_ctx, const rra_ack_options_t *options,
	rra_ack_report_t *report);

/* ---------------- scratch-object self-test ---------------- */

typedef enum { RRA_CHECK_PASS = 0, RRA_CHECK_FAIL, RRA_CHECK_INFO } rra_check_result_t;

typedef struct {
	char name[56];
	rra_check_result_t result;
	char detail[220];
} rra_check_t;

#define RRA_SELFTEST_MAX_CHECKS 48

/*
 * A caller-supplied scratch object, for datastores whose payload this file
 * cannot build (the PIM ones: see sync/pim_selftest.h). All optional members
 * may be NULL. Without one, the built-in File scratch object is used.
 */
typedef struct {
	const char *label;       /* shown instead of the scratch file name */
	const uint8_t *v1;       /* payload of the NEW object */
	size_t v1_len;
	const uint8_t *v2;       /* payload of the update; ignored when make_update is set */
	size_t v2_len;
	/* Called with the object as the device returned it after creation; returns
	 * the update payload (malloc'd, freed by the self-test). For formats where
	 * an update must be built on the device's current record. */
	rra_status_t (*make_update)(void *ctx, const uint8_t *readback, size_t readback_len, uint8_t **v2, size_t *v2_len);
	/* Called when a read-back object is NOT byte-identical to what was written
	 * (version 1 = after create, 2 = after update). Returns true when it is
	 * the same object as far as the format is concerned; writes one line for
	 * the report either way. Without it, any difference fails. */
	bool (*equivalent)(void *ctx, int version, const uint8_t *got, size_t got_len, const uint8_t *want, size_t want_len,
		char *detail, size_t detail_size);
	/* Called with every object read back, identical or not. */
	void (*on_readback)(void *ctx, int version, const uint8_t *got, size_t got_len);
	void *ctx;
} rra_selftest_object_t;

typedef struct {
	const char *datastore;   /* NULL = "File" (the only datastore whose payload this can build itself) */
	const rra_selftest_object_t *object; /* NULL = the built-in File scratch object */
	uint32_t nonce;          /* makes the scratch file name unique: syncd-selftest-<nonce>.txt */
	int notify_idle_ms;      /* 0 = 3000 */
	int settle_ms;           /* 0 = 1000 */
	int pause_ms;            /* 0 = 2000 */
	/* Called as soon as the device has assigned an id to the scratch object (again if the
	 * update re-numbers it), before the run goes on, so the caller can print or journal it:
	 * an interrupted run then leaves a record of what to clean up. */
	void (*on_object)(void *ctx, uint32_t id, const char *name);
	void *on_object_ctx;
	/* When this becomes non-zero (set from a signal handler), the run skips its remaining
	 * positive steps and goes straight to deleting the scratch object. */
	volatile sig_atomic_t *cancel;
} rra_selftest_options_t;

typedef struct {
	rra_status_t status;         /* RRA_OK only when no check failed */
	char error[200];
	int sessions_run;
	rra_check_t checks[RRA_SELFTEST_MAX_CHECKS];
	size_t check_count, passed, failed;
	char scratch_name[64];
	bool created;                /* the device answered an id for the scratch object */
	uint32_t created_id;
	uint32_t current_id;         /* after the update (differs only if the device re-numbered it) */
	bool removal_confirmed;      /* a later session no longer lists the scratch object */
	bool cleanup_needed;         /* the scratch object may still be on the device */
	bool interrupted;            /* options->cancel was set; the run went straight to cleanup */
	bool have_state_after_put, have_state_after_ack, have_state_after_update;
	rra_id_state_t state_after_put, state_after_ack, state_after_update;
	rra_ack_verdict_t ack_verdict;
	rra_put_result_t put_new, put_update;
	rra_delete_result_t deletion;
} rra_selftest_report_t;

/*
 * Needs allow_ack, allow_put and allow_delete. Touches exactly one object: the
 * one the device assigns an id to in answer to this run's own "new object"
 * write. If that id already existed before the write, the run stops without
 * updating or deleting anything. Whatever goes wrong after creation, a delete
 * of the scratch object is still attempted, and `cleanup_needed` says whether
 * its removal could be confirmed.
 */
rra_status_t rra_write_selftest(rra_tx_runner_fn run, void *runner_ctx, const rra_selftest_options_t *options,
	rra_selftest_report_t *report);

#endif /* SYNCD_RRA_WRITE_RUNS_H */
