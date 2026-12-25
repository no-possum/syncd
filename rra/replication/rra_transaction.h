/* SPDX-License-Identifier: MIT */
/*
 * rra_transaction.h — one whole read-only RRA transaction, start to finish,
 * with the device activation left to the caller (brief section 6.3):
 *
 *   1. open the listener on the host's PPP-local address
 *   2. call `activate` — the caller's hook that makes the device connect back
 *      (in Syncd: CeStartReplication over RAPI; in tests: a fake device)
 *   3. accept the command and data channels, both from the device's address
 *   4. run the read transaction (rra_read.h)
 *   5. close both channels and the listener, on every path
 *
 * The hook is how this library stays free of RAPI: it never sees a
 * rapi_session_t, only "the listener is ready, go". sync/rra_pull.c supplies
 * the RAPI-backed hook.
 */
#ifndef SYNCD_RRA_TRANSACTION_H
#define SYNCD_RRA_TRANSACTION_H

#include "../transport/rra_listener.h"
#include "rra_read.h"

/* Called exactly once, after the listener is bound and listening. Return
 * RRA_OK if the device was told to start replication; anything else aborts
 * the transaction before any accept. */
typedef rra_status_t (*rra_activate_fn)(void *ctx);

typedef struct {
	const char *local_ip;       /* host PPP-local address to listen on (required) */
	const char *device_ip;      /* the only address connections are accepted from (required) */
	uint16_t port;              /* 0 = RRA_PORT (5678) */
	int accept_timeout_ms;      /* 0 = 30000, for BOTH connections together */
	int io_timeout_ms;          /* 0 = 30000, per protocol exchange */
	const rra_limits_t *limits; /* NULL = defaults */
	rra_trace_fn trace;         /* optional packet observer */
	void *trace_ctx;
	const rra_write_policy_t *write_policy; /* NULL = read-only session (the default) */
} rra_endpoint_t;

typedef enum {
	RRA_TX_NONE = 0,
	RRA_TX_LISTEN,    /* binding the listener */
	RRA_TX_ACTIVATE,  /* the activation hook */
	RRA_TX_ACCEPT,    /* waiting for the two connections */
	RRA_TX_READ,      /* the protocol transaction (see read.stage) */
	RRA_TX_BODY,      /* the caller's post-read body (write operations) */
	RRA_TX_DONE,
} rra_tx_stage_t;
const char *rra_tx_stage_str(rra_tx_stage_t stage);

typedef struct {
	rra_status_t status;
	rra_tx_stage_t stage;      /* where it stopped (RRA_TX_DONE on success) */
	int bind_errno;
	rra_status_t activate_status;
	rra_accept_info_t accept;
	rra_read_report_t read;    /* owned: rra_transaction_report_free */
} rra_transaction_report_t;

void rra_transaction_report_free(rra_transaction_report_t *report);

rra_status_t rra_transaction_run(const rra_endpoint_t *endpoint, rra_activate_fn activate, void *activate_ctx,
	const rra_read_plan_t *plan, rra_transaction_report_t *report);

/*
 * Called after the read transaction succeeded, with the session still open,
 * so the caller can do more on it (the write path: acknowledge, put, delete;
 * see rra_write.h). `read` is the finished read report and stays owned by the
 * transaction report. Whatever it returns becomes the transaction's status.
 */
typedef rra_status_t (*rra_session_body_fn)(void *ctx, rra_session_t *session, rra_read_report_t *read);

/* rra_transaction_run plus `body` (may be NULL). The session's write policy is
 * endpoint->write_policy; with NULL there the session stays read-only and any
 * write the body attempts is refused by the gate. The session's final counters
 * are copied into report->read.counters after the body ran. */
rra_status_t rra_transaction_run_body(const rra_endpoint_t *endpoint, rra_activate_fn activate, void *activate_ctx,
	const rra_read_plan_t *plan, rra_session_body_fn body, void *body_ctx, rra_transaction_report_t *report);

#endif /* SYNCD_RRA_TRANSACTION_H */
