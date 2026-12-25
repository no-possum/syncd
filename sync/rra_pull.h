/* SPDX-License-Identifier: MIT */
/*
 * rra_pull.h — the synchronization orchestrator's RRA entry point: the ONE
 * place where RAPI and RRA meet (brief section 6.3).
 *
 * The RRA library (rra/) knows nothing about RAPI; it asks its caller for an
 * "activate the device" hook. This file provides that hook on top of the
 * existing rapi/ops/system_ops (sys_request_replication, opcode 0x38), and
 * nothing else. Addresses are passed in explicitly: the orchestrator already
 * knows the PPP pair for the session it is driving.
 *
 * Read-only: the only RAPI call made is CeStartReplication, plus, strictly
 * when `launch_repllog` is set, the CeCreateProcess of repllog.exe that
 * sys_request_replication() already implements.
 */
#ifndef SYNCD_RRA_PULL_H
#define SYNCD_RRA_PULL_H

#include "../rapi/ops/system_ops.h"
#include "../rra/replication/rra_transaction.h"

typedef struct {
	rra_endpoint_t endpoint;   /* local_ip / device_ip / port / timeouts / trace */
	bool launch_repllog;       /* start repllog.exe /remote if it is not running (default false) */
	int launch_wait_seconds;   /* how long to retry 0x38 after launching; 0 = 5 */
	const rra_read_plan_t *plan;
} rra_pull_options_t;

typedef struct {
	bool activation_attempted;
	sys_status_t activation_status;     /* what sys_request_replication returned */
	uint32_t start_replication_result;  /* the HRESULT 0x38 produced */
	uint32_t activation_last_error;
	rra_transaction_report_t tx;        /* owned: rra_pull_report_free */
} rra_pull_report_t;

void rra_pull_report_free(rra_pull_report_t *report);

/* Runs one read-only RRA transaction for the device behind `rapi`. Always
 * fills `report`. The RAPI session is only used for the activation call and
 * stays open and usable afterwards. */
rra_status_t rra_pull_run(rapi_session_t *rapi, const rra_pull_options_t *options, rra_pull_report_t *report);

/* The PPP address pair of an established RAPI session, from its socket:
 * local = this host's address on the link, device = the peer. A convenience
 * for standalone tools; the daemon passes the pair it already holds. */
bool rra_pull_addresses_from_rapi(const rapi_session_t *rapi, char *local_ip, size_t local_size, char *device_ip,
	size_t device_size);

#endif /* SYNCD_RRA_PULL_H */
