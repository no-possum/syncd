/* SPDX-License-Identifier: MIT */
/* sync_service_test.h -- test seam of the sync service (see sync_service.h). */
#ifndef SYNCD_SYNC_SERVICE_TEST_H
#define SYNCD_SYNC_SERVICE_TEST_H

#include "../sync/sync_engine.h"

struct sync_service_test_hooks {
	/* Replaces "open RAPI, start replication, run the engine": the hook gets
	 * the options the service prepared (store, device, streams, policy) and
	 * must fill `report`, normally by calling sync_engine_run with its own runner. */
	void (*run)(void *ctx, const sync_engine_options_t *options, sync_engine_report_t *report);
	void *ctx;
	/* With run == NULL the real RAPI-backed path is used; these let a test
	 * point it at a fake RAPI server and listener on loopback. 0 = the real ports. */
	int rapi_port;
	int rra_port;
	int notify_idle_ms, accept_timeout_ms;
	int live_quiet_ms, live_max_wait_ms, live_retry_ms; /* 0 = 2000, 10000, 2000 */
	int live_host_quiet_ms; /* 0 = 500 */
};

#endif
