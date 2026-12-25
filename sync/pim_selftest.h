/* SPDX-License-Identifier: MIT */
/*
 * pim_selftest.h — the RRA write self-test (rra_write_selftest) with a PIM
 * scratch record: create one Contact, Appointment or Task that this run
 * invents, read it back, acknowledge it, update it, read it back, delete it.
 *
 * It answers, on real hardware, the questions the encoder cannot answer by
 * itself (docs/architecture/PIM.md):
 *   - does the device accept a record written by pim_encode at all;
 *   - does it store the record as sent, or re-shape it (order, extra properties);
 *   - does an update built on the read-back record change just the edited fields;
 *   - is a property flagged "empty" really cleared.
 *
 * Like the File self-test it touches exactly one object: the one the device
 * assigns an id to in answer to this run's own "new object" write, and it
 * needs the write policy to allow put, ack and delete. The scratch records
 * contain nothing but the words "Syncd selftest" and a random number.
 */
#ifndef SYNCD_PIM_SELFTEST_H
#define SYNCD_PIM_SELFTEST_H

#include "../pim/pim.h"
#include "../rra/replication/rra_write_runs.h"

typedef struct {
	pim_kind_t kind;
	uint32_t nonce;                       /* appears in the scratch record's name */
	const pim_tz_t *tz;                   /* device zone or NULL */
	pim_start_clock_t timed_start_clock;  /* 0 = UTC */
	int notify_idle_ms, settle_ms, pause_ms; /* as in rra_selftest_options_t */
	void (*on_object)(void *ctx, uint32_t id, const char *name); /* as in rra_selftest_options_t */
	void *on_object_ctx;
	volatile sig_atomic_t *cancel;
} pim_selftest_options_t;

typedef struct {
	rra_selftest_report_t rra;   /* the checks, ids and device answers */
	char *text_v1, *text_v2;     /* owned: the vCard / iCalendar text written (v2 = the edit) */
	uint8_t *sent_v1, *sent_v2;  /* owned: the payloads sent (sent_v2 NULL when the update was not reached) */
	size_t sent_v1_len, sent_v2_len;
	uint8_t *back_v1, *back_v2;  /* owned: what the device returned (NULL when not reached) */
	size_t back_v1_len, back_v2_len;
	char encode_notes[400];      /* encoder notes for v1 and v2, if any */
} pim_selftest_report_t;

/* The datastore name for a kind ("Contact", "Appointment", "Task"). */
const char *pim_selftest_datastore(pim_kind_t kind);

/* Returns what rra_write_selftest returns; RRA_ERR_ARG when the scratch record
 * could not even be encoded (nothing was sent). Always fills `report`. */
rra_status_t pim_write_selftest(rra_tx_runner_fn run, void *runner_ctx, const pim_selftest_options_t *options,
	pim_selftest_report_t *report);
void pim_selftest_report_free(pim_selftest_report_t *report);

#endif /* SYNCD_PIM_SELFTEST_H */
