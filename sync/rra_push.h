/* SPDX-License-Identifier: MIT */
/*
 * rra_push.h — rra_pull_run with a post-read body and a write policy: the
 * RAPI-activated transaction the RRA write path runs in. Like rra_pull.c this
 * only adds the CeStartReplication activation hook; all protocol work is in
 * rra/ (rra_transaction_run_body, rra_write.h).
 *
 * The session is read-only unless options->endpoint.write_policy says
 * otherwise, so calling this with a body and no policy cannot change the
 * device.
 */
#ifndef SYNCD_RRA_PUSH_H
#define SYNCD_RRA_PUSH_H

#include "rra_pull.h"

rra_status_t rra_push_run(rapi_session_t *rapi, const rra_pull_options_t *options, rra_session_body_fn body,
	void *body_ctx, rra_pull_report_t *report);

#endif /* SYNCD_RRA_PUSH_H */
