/* SPDX-License-Identifier: MIT */
#include "rra_transaction.h"

#include <string.h>

const char *rra_tx_stage_str(rra_tx_stage_t stage)
{
	switch (stage) {
	case RRA_TX_NONE: return "not started";
	case RRA_TX_LISTEN: return "opening the listener";
	case RRA_TX_ACTIVATE: return "activating replication on the device";
	case RRA_TX_ACCEPT: return "waiting for the device to connect back";
	case RRA_TX_READ: return "read transaction";
	case RRA_TX_BODY: return "operations after the read transaction";
	case RRA_TX_DONE: return "done";
	}
	return "?";
}

void rra_transaction_report_free(rra_transaction_report_t *report)
{
	if (!report)
		return;
	rra_read_report_free(&report->read);
	memset(report, 0, sizeof(*report));
}

rra_status_t rra_transaction_run(const rra_endpoint_t *ep, rra_activate_fn activate, void *activate_ctx,
	const rra_read_plan_t *plan, rra_transaction_report_t *report)
{
	return rra_transaction_run_body(ep, activate, activate_ctx, plan, NULL, NULL, report);
}

rra_status_t rra_transaction_run_body(const rra_endpoint_t *ep, rra_activate_fn activate, void *activate_ctx,
	const rra_read_plan_t *plan, rra_session_body_fn body, void *body_ctx, rra_transaction_report_t *report)
{
	if (!report)
		return RRA_ERR_ARG;
	memset(report, 0, sizeof(*report));
	if (!ep || !ep->local_ip || !ep->device_ip || !activate || !plan)
		return report->status = RRA_ERR_ARG;

	rra_listener_t *listener = NULL;
	rra_session_t *session = NULL;
	int cmd_fd = -1, data_fd = -1;
	rra_status_t st;

	report->stage = RRA_TX_LISTEN;
	st = rra_listener_open(ep->local_ip, ep->port, &listener, &report->bind_errno);
	if (st != RRA_OK)
		goto out;

	/* The listener is queueing connections from here on, so the device may be
	 * told to connect (librra: listen, THEN CeStartReplication). */
	report->stage = RRA_TX_ACTIVATE;
	st = report->activate_status = activate(activate_ctx);
	if (st != RRA_OK)
		goto out;

	report->stage = RRA_TX_ACCEPT;
	st = rra_listener_accept_pair(listener, ep->device_ip, ep->accept_timeout_ms ? ep->accept_timeout_ms : 30000,
		&cmd_fd, &data_fd, &report->accept);
	if (st != RRA_OK)
		goto out;

	/* Two channels are all the protocol uses; stop accepting. */
	rra_listener_close(listener);
	listener = NULL;

	report->stage = RRA_TX_READ;
	st = rra_session_create(cmd_fd, data_fd, ep->limits, &session); /* owns the fds either way */
	if (st != RRA_OK)
		goto out;
	if (ep->io_timeout_ms)
		session->io_timeout_ms = ep->io_timeout_ms;
	rra_session_set_trace(session, ep->trace, ep->trace_ctx);

	rra_session_set_write_policy(session, ep->write_policy);

	st = rra_read_run(session, plan, &report->read);
	if (st == RRA_OK && body) {
		report->stage = RRA_TX_BODY;
		st = body(body_ctx, session, &report->read);
		report->read.counters = session->counters;
	}
	if (st == RRA_OK)
		report->stage = RRA_TX_DONE;

out:
	rra_session_close(session);
	rra_listener_close(listener);
	return report->status = st;
}
