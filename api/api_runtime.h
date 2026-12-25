/* SPDX-License-Identifier: MIT */
/*
 * api_runtime.h -- what syncd/main.c calls: brings the store, the API core and
 * the JSON-RPC socket up and down as one unit, and forwards device lifecycle
 * changes as events. Kept apart from main.c so the supervisor only gains a few
 * lines.
 *
 * A failure here never stops the daemon: connectivity, RAPI and the control
 * socket keep working; the reason is logged and the API is simply absent.
 */
#ifndef SYNCD_API_RUNTIME_H
#define SYNCD_API_RUNTIME_H

#include "api_core.h"

#include <stdbool.h>

/* config_path NULL = /etc/syncd/syncd.conf. Returns true if the API is serving. */
bool syncd_api_runtime_start(const char *config_path, const char *profile_dir);
void syncd_api_runtime_stop(void);

/* NULL when the API is not running. For in-process users (the sync orchestrator, later the DAV server). */
syncd_api_t *syncd_api_runtime_api(void);
syncd_store_t *syncd_api_runtime_store(void);
store_conflict_policy_t syncd_api_runtime_conflict_policy(void);
/* [api] device_writes; false when the API is not running. */
bool syncd_api_runtime_device_writes(void);
/* The socket path the API is serving on, "" when it is not running. Copied into `out`. */
void syncd_api_runtime_socket_path(char *out, size_t out_size);

/* A device session changed state. `state` is the lifecycle state name;
 * device_name may be NULL before the device is identified. Emits device.state
 * always, plus device.connected on "ready" and device.disconnected on "closed". */
void syncd_api_runtime_device_state(const char *session_id, const char *state, const char *device_name,
	const char *host_address, const char *device_address);
/* A locked device is waiting for device.password.provide. */
void syncd_api_runtime_password_needed(const char *session_id, const char *device_name);

#endif /* SYNCD_API_RUNTIME_H */
