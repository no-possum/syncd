/* SPDX-License-Identifier: MIT */
/*
 * sync_service.h -- the sync engine inside the daemon.
 *
 * Owns one worker thread per device that is being synchronized. A run is
 * started
 *   - automatically, a few seconds after a device session becomes READY, when
 *     automatic sync is on for that device (sync_prefs: [services.sync]
 *     automatic, per-device override), or
 *   - on request: API method sync.run (and `syncd sync now`).
 * A run opens its OWN RAPI session to the device (as the tools do; concurrent
 * RAPI sessions are hardware-confirmed), asks it to start replication, and
 * hands the RRA session to sync/sync_engine.
 *
 * Which streams run comes from sync_prefs (global switches AND the device's
 * preferences). What the run may change on the device comes from the [sync]
 * section of syncd.conf:
 *
 *     [sync]
 *     acknowledge = true     # tell the device an object is in sync once the store has it
 *     push = false           # send host-side creates and updates to the device
 *     push_deletes = false   # delete on the device what was deleted on the host
 *     push_pim = false       # with push: also write contacts, appointments and tasks
 *                            # (leave off until `rra-write pim-selftest` has passed)
 *     settle_seconds = 3     # wait after "ready" before an automatic run
 *     live = false           # keep the session open after a run and apply changes
 *                            # as they happen, while the device stays connected
 *
 * With live = true a run's catch-up finishes as usual (its operation ends and
 * sync.finished is sent) and the thread then holds the session. No operation
 * turn and no store transaction are held while it waits. Each batch is its own
 * operation and its own store run, reported with reason "live".
 *
 * The conflict policy is [store] conflict (api_config.h).
 *
 * API surface registered here: sync.run, sync.status; events sync.started,
 * sync.progress, sync.finished (plus store.changed for touched collections).
 *
 * Needs the public API runtime (for the store). Without a store the service
 * does not start and nothing is synchronized.
 */
#ifndef SYNCD_SYNC_SERVICE_H
#define SYNCD_SYNC_SERVICE_H

#include <stdbool.h>
#include <stddef.h>

typedef struct {
	bool acknowledge;
	bool push;
	bool push_deletes;
	bool push_pim;
	bool live;
	int settle_seconds;
} sync_service_config_t;

void sync_service_config_defaults(sync_service_config_t *cfg);
/* Reads [sync] from a syncd.conf. 0 = loaded, 1 = no such file (defaults kept),
 * -1 = syntax error or unknown key in [sync] (message in err). */
int sync_service_config_load_file(sync_service_config_t *cfg, const char *path, char *err, size_t err_size);

/* Call after syncd_api_runtime_start(). Returns false (logged) when there is
 * no store or the configuration is invalid. config_path NULL = the default. */
bool sync_service_start(const char *profile_dir, const char *config_path);
/* Cancels and joins every run. Call before syncd_api_runtime_stop(). */
void sync_service_stop(void);

/* Device-session lifecycle, from the daemon's state hook. `state` is the
 * lifecycle state name ("ready", "closing", ...). Never blocks. */
void sync_service_device_state(const char *session_id, const char *state, const char *device_name);

typedef enum {
	SYNC_REQUEST_STARTED = 0,
	SYNC_REQUEST_ALREADY_RUNNING,
	SYNC_REQUEST_NOT_CONNECTED,   /* no READY session for that device */
	SYNC_REQUEST_AMBIGUOUS,       /* several devices are connected; name one */
	SYNC_REQUEST_DISABLED,        /* replication is switched off for the device (sync_prefs) */
	SYNC_REQUEST_UNAVAILABLE,     /* the service is not running */
} sync_request_result_t;
const char *sync_request_result_str(sync_request_result_t r);

/* device NULL/"" = the only connected device. reason is recorded ("api",
 * "automatic", "cli"). resolved_name (may be NULL) receives the device name. */
sync_request_result_t sync_service_request(const char *device, bool full, const char *reason, char *resolved_name,
	size_t resolved_size);

/* Test seam: replaces how a run reaches the device. NULL restores the real
 * RAPI-backed runner. See sync_service.c. */
struct sync_service_test_hooks;
void sync_service_set_test_hooks(const struct sync_service_test_hooks *hooks);

#endif /* SYNCD_SYNC_SERVICE_H */
