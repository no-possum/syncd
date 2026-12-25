/* SPDX-License-Identifier: MIT */
/*
 * session_orchestrator.h — the identity-resolution layer: given an
 * already-established connection (a transport-neutral syncd_connection_t;
 * historically "a candidate tty and a PPP address pair"), drives the DCCM control
 * connection to find out which device this is, and records it in the
 * device profile store.
 *
 * Deliberately does NOT call ppp_link_open() itself. Bringing up the link
 * and resolving identity over it are kept as separate, composable steps —
 * partly because a caller (or a test) may want to reuse an existing link,
 * and partly because it keeps this module testable without a real pppd/tty
 * (a fake local_ip/remote_ip pair over real loopback sockets, exactly like
 * rapi/tests/test_rapi_session.c already does, works just as well here).
 * Whatever wires up syncd is expected to call ppp_link_open() first, then
 * pass its local_ip/remote_ip into session_orchestrator_resolve().
 *
 * Also deliberately does NOT open a rapi_session itself — resolving "who is
 * this device" and "start using RAPI with it" are different concerns with
 * different lifetimes (the architecture doc's still-open question about
 * session multiplexing belongs to the RAPI-session-ownership layer, not
 * here). This module hands back everything a caller needs to open one
 * (remote_ip, the resolved pw_key, and whatever password was accepted or
 * cached) without doing it itself.
 */
#ifndef SYNCD_SESSION_ORCHESTRATOR_H
#define SYNCD_SESSION_ORCHESTRATOR_H

#include "../connectivity/connection.h"
#include "../transport/control/dccm_control.h"
#include "device_registry.h"

#include <stdbool.h>

typedef enum {
	ORCHESTRATOR_CONNECTED,       /* resolved and connected, no password was needed */
	ORCHESTRATOR_AUTHENTICATED,   /* resolved and connected, a password was needed and succeeded */
	ORCHESTRATOR_NEED_PASSWORD,   /* resolved enough to know a password is required, but none worked —
	                                * see out_result->needs_password / cached_password_tried */
	ORCHESTRATOR_NAME_COLLISION,  /* device_registry flagged this name against a different pseudo_guid */
	ORCHESTRATOR_TIMED_OUT,       /* the device never called back within the given window */
	ORCHESTRATOR_ERROR,
} orchestrator_result_t;

typedef struct {
	device_profile_t profile;      /* fully populated identity + last-seen state, valid whenever
	                                 * result is CONNECTED/AUTHENTICATED/NEED_PASSWORD */
	bool cached_password_tried;    /* true if a registry-cached password was tried (whether or not
	                                 * the device accepted it) */
	bool cached_password_rejected; /* true if that cached password was REJECTED. The stale password
	                                 * has already been cleared from the registry (so it is never
	                                 * re-sent on the next reconnect) and result == NEED_PASSWORD —
	                                 * the caller must obtain a fresh one from the user. */
	dccm_control_conn_t *conn;     /* the live control connection, ownership transferred to the
	                                 * caller whenever non-NULL — valid on CONNECTED, AUTHENTICATED,
	                                 * and NEED_PASSWORD (so an interactive caller can retry
	                                 * dccm_control_conn_provide_password() on the SAME connection
	                                 * rather than needing this module to loop on their behalf).
	                                 * Caller must eventually call dccm_control_conn_free() on it.
	                                 * NULL on TIMED_OUT/ERROR/NAME_COLLISION. */
} orchestrator_outcome_t;

/*
 * Runs the full identity-resolution sequence for one candidate device that
 * already has a PPP link up:
 *   1. if send_trigger: dccm_send_trigger(remote_ip)
 *   2. dccm_listener_accept_from(listener_fd, remote_ip, handshake_timeout_seconds)
 *   3. drive dccm_control_conn_step() until GOT_INFO or an error
 *   4. if a password is needed: try the registry's cached password for this
 *      device (looked up by name, once step 3 has parsed it) before giving
 *      up and returning ORCHESTRATOR_NEED_PASSWORD
 *   5. upsert the resolved identity into the device registry (profile_dir)
 *
 * `send_trigger` should be false for the legacy/serial devices this
 * project actually targets — confirmed directly from
 * synce-device-manager.c: the host only sends the UDP wake-up trigger for
 * RNDIS devices (guarded by "if (deventry->rndis)", with the else branch
 * explicitly logging that it is NOT triggering a connection); for legacy
 * devices, completing the RAS/PPP dial-up is itself the trigger, and the
 * CE side connects back on its own once IPCP is up. Passing true is only
 * meaningful for a not-yet-built RNDIS transport path — see
 * transport/ppp/ppp_link.h's own note on this same finding.
 *
 * `listener_fd` must already be listening (dccm_listener_create()) —
 * ownership stays with the caller; this function only accepts one
 * connection from it per call.
 *
 * `connection` (networking guide Phase 3) is the established link, as
 * produced by a connectivity provider: transport type, provider, adapter,
 * interface, optional tty, and the address pair. It replaces the old
 * "tty path + two addresses" arguments, so nothing here assumes a device has
 * a tty. Only remote_ip is REQUIRED (it is what the accept is filtered on);
 * local_ip is recorded when present. The descriptor is read, never modified
 * or retained. What is recorded from it in the profile:
 *     last_local_ip / last_remote_ip   the address pair
 *     last_transport / last_provider / last_interface / last_adapter / last_tty
 *     transport_hint                   the tty path when there is one (exactly
 *                                      what was stored before Phase 3),
 *                                      otherwise syncd_connection_describe()
 * All of it is best-effort "where was this device last seen", not identity —
 * see device_registry.h.
 *
 * On ORCHESTRATOR_NEED_PASSWORD, `out_outcome->conn` is handed back still
 * live in DCCM_STATE_AUTH_PENDING, so an interactive caller can call
 * dccm_control_conn_provide_password() on it directly to retry — this
 * function itself only tries the registry's cached password (if any) once,
 * it doesn't prompt or loop.
 */
orchestrator_result_t session_orchestrator_resolve_connection(int listener_fd, const syncd_connection_t *connection,
	const char *profile_dir, bool send_trigger, int handshake_timeout_seconds,
	orchestrator_outcome_t *out_outcome);

/*
 * Backward-compatible form of the call above for a caller that only has a
 * tty path and an address pair: builds a descriptor of unknown transport
 * type around them and calls session_orchestrator_resolve_connection().
 * Behaviour and the recorded transport_hint are unchanged from before
 * Phase 3; last_tty is filled, last_transport reads "unknown".
 */
orchestrator_result_t session_orchestrator_resolve(int listener_fd, const char *tty_path, const char *local_ip,
	const char *remote_ip, const char *profile_dir, bool send_trigger, int handshake_timeout_seconds,
	orchestrator_outcome_t *out_outcome);

#endif /* SYNCD_SESSION_ORCHESTRATOR_H */
