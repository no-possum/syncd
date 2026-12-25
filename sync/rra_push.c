/* SPDX-License-Identifier: MIT */
#include "rra_push.h"

#include <string.h>

struct activation {
	rapi_session_t *rapi;
	const rra_pull_options_t *options;
	rra_pull_report_t *report;
};

static rra_status_t activate(void *ctx)
{
	struct activation *a = ctx;
	a->report->activation_attempted = true;
	a->report->activation_status = sys_request_replication(a->rapi, a->options->launch_repllog,
		a->options->launch_wait_seconds > 0 ? a->options->launch_wait_seconds : 5,
		&a->report->start_replication_result, &a->report->activation_last_error);
	return a->report->activation_status == SYS_OK ? RRA_OK : RRA_ERR_DEVICE;
}

rra_status_t rra_push_run(rapi_session_t *rapi, const rra_pull_options_t *options, rra_session_body_fn body,
	void *body_ctx, rra_pull_report_t *report)
{
	if (!report)
		return RRA_ERR_ARG;
	memset(report, 0, sizeof(*report));
	if (!rapi || !options || !options->plan)
		return report->tx.status = RRA_ERR_ARG;
	struct activation a = { .rapi = rapi, .options = options, .report = report };
	return rra_transaction_run_body(&options->endpoint, activate, &a, options->plan, body, body_ctx, &report->tx);
}
