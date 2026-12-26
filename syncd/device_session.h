/* SPDX-License-Identifier: MIT */
/*
 * device_session.h — the unified device-session lifecycle (networking guide
 * §6.2, Phase 3).
 *
 * This is run_device_session() from syncd/main.c, moved out and made
 * transport-neutral. One call drives one device from "something was plugged
 * in" to "session over":
 *
 *     CANDIDATE            a hotplug event / scan / --tty named an adapter
 *     CONNECTING           provider selected, link being established (pppd)
 *     LINK_READY           addresses installed (IPCP done)
 *     DCCM_WAIT            waiting for the device's control connection
 *     IDENTIFIED           identity resolved, registry updated
 *     AUTHENTICATED        no password needed, or one was accepted
 *     READY                network services registered, RAPI probed, mount
 *                          supervised, keepalive running
 *     CLOSING / CLOSED     teardown
 *
 * Who does what:
 *   connectivity manager   provider selection, address lease, link up/down,
 *                          network-service registration, duplicate claims
 *   session_orchestrator   DCCM accept, identity, cached password, registry
 *   this module            the order of the steps, the DCCM accept
 *                          serialization, password hand-off, the RAPI probe,
 *                          the supervised FUSE mount and the keepalive loop
 *   syncd/main.c           configuration, control socket, session slots,
 *                          shutdown — and nothing transport-specific
 *
 * DCCM, RAPI and (later) RRA stay separate protocol connections with their
 * own authentication; this module only sequences them.
 *
 * DCCM listener serialization (guide §6.3): all sessions share one listener,
 * and dccm_listener_accept_from() closes connections from peers it is not
 * waiting for. So only ONE session at a time may be between "link being
 * established" and "identity resolved". That window is serialized here by a
 * process-wide lock, taken before the link is opened and released when
 * session_orchestrator returns. (Before Phase 3 the lock was taken only
 * around the accept itself, which let a second device's link come up — and
 * its callback be discarded — while the first was still being accepted. For
 * a single device the two are indistinguishable.) A session waiting for the
 * lock still honours its stop flag. The single-dispatcher design is still
 * the eventual replacement.
 *
 * The blocking calls are the same hardware-proven ones as before, in the
 * same order, with the same timeouts; one thread per device, as before.
 */
#ifndef SYNCD_DEVICE_SESSION_H
#define SYNCD_DEVICE_SESSION_H

#include "../connectivity/manager/connectivity_manager.h"
#include "../identity/device_registry.h"
#include "../transport/control/dccm_control.h"

#include <signal.h>
#include <stdbool.h>
#include <stddef.h>

typedef enum {
	DEVICE_SESSION_CANDIDATE = 0,
	DEVICE_SESSION_CONNECTING,
	DEVICE_SESSION_LINK_READY,
	DEVICE_SESSION_DCCM_WAIT,
	DEVICE_SESSION_IDENTIFIED,
	DEVICE_SESSION_AUTHENTICATED,
	DEVICE_SESSION_READY,
	DEVICE_SESSION_CLOSING,
	DEVICE_SESSION_CLOSED,
} device_session_state_t;

const char *device_session_state_name(device_session_state_t state);

typedef enum {
	DEVICE_SESSION_ENDED = 0,      /* reached READY and ran until stopped or the device went away */
	DEVICE_SESSION_FAILED = 1,     /* never reached a connected state */
	DEVICE_SESSION_DUPLICATE = 2,  /* the device already has a healthy session on another link */
} device_session_result_t;

/*
 * What observers see at each state change. Pointers are valid only for the
 * duration of the callback.
 *   connection  NULL before CONNECTING succeeded
 *   profile     NULL before IDENTIFIED; its cached_password is always empty
 *   control     the live DCCM connection from IDENTIFIED until CLOSING
 *               (for dccm_control_conn_pw_key() etc.), NULL otherwise. Do not
 *               free it, and do not read from or write to it from another
 *               thread.
 */
typedef struct {
	device_session_state_t state;
	const char *label;                       /* log prefix: the tty path, else the adapter id */
	const char *adapter_id;                  /* as given in the candidate, may be NULL */
	const syncd_connection_t *connection;
	const device_profile_t *profile;
	dccm_control_conn_t *control;
} device_session_info_t;

typedef struct {
	/* Required. */
	connectivity_manager_t *connectivity;
	int dccm_listener;             /* shared listener fd (dccm_listener_create) */
	const char *profile_dir;

	/* NULL-safe: ticked from the keepalive loop, as before. */
	network_manager_t *network;

	int link_ready_timeout_seconds;   /* <=0 -> 30 */
	int dccm_timeout_seconds;         /* <=0 -> 60 */
	int duplicate_wait_seconds;       /* how long to wait for a closing holder; <0 -> 15 */

	bool rapi_probe_enabled;
	int rapi_wait_seconds;

	bool fuse_mount_enabled;
	bool fuse_read_write;
	const char *rapi_fuse_path;
	const char *mount_user;           /* /run/media/<mount_user>/syncd-<pseudo_guid>; NULL: chosen at attach */

	/* Process-wide shutdown flag (may be NULL). */
	const volatile sig_atomic_t *shutdown_requested;

	/*
	 * Called on ORCHESTRATOR_NEED_PASSWORD with the control connection in
	 * DCCM_STATE_AUTH_PENDING. The hook obtains a password however it likes
	 * (terminal prompt, control-socket command), tries it with
	 * dccm_control_conn_provide_password(), and on success copies the
	 * accepted password into `accepted` and returns true; this module then
	 * stores it in the registry and wipes the buffer. Returning false ends
	 * the session. NULL: no way to ask — warn and disconnect (what daemon
	 * mode did before Phase 3).
	 */
	bool (*obtain_password)(void *hook_ctx, const device_session_info_t *info, char *accepted,
		size_t accepted_size);

	/* Called on every state change, on the session's own thread. May be NULL. */
	void (*on_state)(void *hook_ctx, const device_session_info_t *info);

	void *hook_ctx;
} device_session_config_t;

void device_session_config_defaults(device_session_config_t *config);

/*
 * Runs one device session to completion on the calling thread.
 *
 * `stop_requested` is the per-session stop flag (may be NULL); it is polled
 * together with config->shutdown_requested.
 *
 * Returns DEVICE_SESSION_ENDED (0) for a clean connect-and-run-until-stopped,
 * non-zero if a connected state was never reached.
 */
device_session_result_t device_session_run(const device_session_config_t *config,
	const connectivity_candidate_t *candidate, const volatile sig_atomic_t *stop_requested);

#endif
