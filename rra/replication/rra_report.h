/* SPDX-License-Identifier: MIT */
/*
 * rra_report.h — plain-text rendering of a transaction report, shared by
 * rra-pull and any later CLI so they describe a run the same way. The text
 * keeps observed facts and inferences apart on purpose (brief stage 4).
 */
#ifndef SYNCD_RRA_REPORT_H
#define SYNCD_RRA_REPORT_H

#include "rra_transaction.h"

#include <stdio.h>

/* `list_objects`: also print one line per reported object id. */
void rra_report_print(FILE *out, const rra_transaction_report_t *report, bool list_objects);

/* True when the run completed and every requested stream is RRA_STREAM_OK. */
bool rra_report_all_ok(const rra_transaction_report_t *report);

#endif /* SYNCD_RRA_REPORT_H */
