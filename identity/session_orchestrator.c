/* SPDX-License-Identifier: MIT */
#define _DEFAULT_SOURCE
#include "session_orchestrator.h"
#include "../support/log.h"
#include "../support/secure.h"

#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* Builds a device_profile_t from a resolved dccm_control_conn_t's info,
 * plus the transport-layer context this module knows that dccm_control
 * itself doesn't (tty path, the addresses ppp assigned). Falls back to the
 * pseudo_guid as the registry key if the device didn't report a name at
 * all (an empty name would otherwise sanitize to a near-empty filename in
 * device_registry.c, and isn't something a user could recognize their
 * device by anyway). */
static void build_profile(const dccm_device_info_t *info, const syncd_connection_t *connection,
	const char *accepted_password, device_profile_t *out_profile)
{
	memset(out_profile, 0, sizeof(*out_profile));

	const char *name = (info->device_name && info->device_name[0] != '\0') ? info->device_name : info->synth_guid;
	strncpy(out_profile->name, name, sizeof(out_profile->name) - 1);

	if (info->platform_name)
		strncpy(out_profile->platform_name, info->platform_name, sizeof(out_profile->platform_name) - 1);
	if (info->model_name)
		strncpy(out_profile->model_name, info->model_name, sizeof(out_profile->model_name) - 1);

	out_profile->os_major = info->os_major;
	out_profile->os_minor = info->os_minor;
	out_profile->cpu_type = info->cpu_type;
	out_profile->current_partner_id = info->current_partner_id;
	strncpy(out_profile->pseudo_guid, info->synth_guid, sizeof(out_profile->pseudo_guid) - 1);

	if (accepted_password)
		strncpy(out_profile->cached_password, accepted_password, sizeof(out_profile->cached_password) - 1);

	strncpy(out_profile->last_local_ip, connection->local_ip, sizeof(out_profile->last_local_ip) - 1);
	strncpy(out_profile->last_remote_ip, connection->remote_ip, sizeof(out_profile->last_remote_ip) - 1);

	/* transport_hint keeps its pre-Phase-3 content (the tty path) whenever
	 * there is a tty, so existing profiles and tools read the same; a
	 * tty-less transport gets the generic "<transport>:<where>" form. */
	if (connection->tty_path[0])
		strncpy(out_profile->transport_hint, connection->tty_path, sizeof(out_profile->transport_hint) - 1);
	else
		syncd_connection_describe(connection, out_profile->transport_hint, sizeof(out_profile->transport_hint));

	strncpy(out_profile->last_transport, syncd_transport_name(connection->type),
		sizeof(out_profile->last_transport) - 1);
	strncpy(out_profile->last_provider, connection->provider_id, sizeof(out_profile->last_provider) - 1);
	strncpy(out_profile->last_interface, connection->interface_name, sizeof(out_profile->last_interface) - 1);
	strncpy(out_profile->last_adapter, connection->adapter_id, sizeof(out_profile->last_adapter) - 1);
	strncpy(out_profile->last_tty, connection->tty_path, sizeof(out_profile->last_tty) - 1);
	out_profile->last_seen = time(NULL);
}

/* Shared tail end for every non-error, non-timeout path below: build the
 * profile, upsert it, and decide what happens to `conn` based on the
 * upsert result. `conn` is ALWAYS consumed by this function — either handed
 * back via out_outcome->conn (transferring ownership to the caller) or
 * freed here on a name collision (see session_orchestrator.h: the caller
 * must resolve the conflict and re-run resolution from scratch, this
 * module doesn't keep a colliding connection alive for them to inspect). */
static orchestrator_result_t finish_with_profile(dccm_control_conn_t *conn, const dccm_device_info_t *info,
	const syncd_connection_t *connection, const char *accepted_password,
	const char *profile_dir, orchestrator_result_t success_result, orchestrator_outcome_t *out_outcome)
{
	build_profile(info, connection, accepted_password, &out_outcome->profile);

	device_registry_upsert_result_t upsert_result = device_registry_upsert(profile_dir, &out_outcome->profile);
	if (upsert_result == DEVICE_REGISTRY_ERROR) {
		dccm_control_conn_free(conn);
		return ORCHESTRATOR_ERROR;
	}
	if (upsert_result == DEVICE_REGISTRY_NAME_COLLISION) {
		dccm_control_conn_free(conn);
		return ORCHESTRATOR_NAME_COLLISION;
	}

	out_outcome->conn = conn;
	return success_result;
}

orchestrator_result_t session_orchestrator_resolve_connection(int listener_fd, const syncd_connection_t *connection,
	const char *profile_dir, bool send_trigger, int handshake_timeout_seconds,
	orchestrator_outcome_t *out_outcome)
{
	memset(out_outcome, 0, sizeof(*out_outcome));
	out_outcome->conn = NULL;

	if (!connection || connection->remote_ip[0] == '\0') {
		sr_error("session_orchestrator: connection descriptor has no device address to resolve over");
		return ORCHESTRATOR_ERROR;
	}
	const char *remote_ip = connection->remote_ip;

	if (send_trigger && !dccm_send_trigger(remote_ip)) {
		sr_error("session_orchestrator: failed to send DCCM trigger to %s", remote_ip);
		return ORCHESTRATOR_ERROR;
	}

	int accepted_fd = dccm_listener_accept_from(listener_fd, remote_ip, handshake_timeout_seconds);
	if (accepted_fd < 0)
		return ORCHESTRATOR_TIMED_OUT;

	dccm_control_conn_t *conn = dccm_control_conn_new(accepted_fd);
	if (!conn) {
		close(accepted_fd);
		return ORCHESTRATOR_ERROR;
	}

	/* Drive the control-connection handshake to completion (or failure)
	 * within the same overall time budget as the accept wait. */
	time_t deadline = time(NULL) + handshake_timeout_seconds;
	dccm_step_result_t step_result = DCCM_STEP_PROGRESS;
	while (step_result == DCCM_STEP_PROGRESS || step_result == DCCM_STEP_WOULD_BLOCK) {
		int remaining = (int)(deadline - time(NULL));
		if (remaining <= 0) {
			sr_error("session_orchestrator: control handshake did not complete within %d seconds",
				handshake_timeout_seconds);
			dccm_control_conn_free(conn);
			return ORCHESTRATOR_TIMED_OUT;
		}
		step_result = dccm_control_conn_step(conn, remaining);
	}

	if (step_result == DCCM_STEP_ERROR) {
		dccm_control_conn_free(conn);
		return ORCHESTRATOR_ERROR;
	}

	const dccm_device_info_t *info = dccm_control_conn_info(conn);
	if (!info) {
		sr_error("session_orchestrator: control connection reached a terminal state with no info parsed");
		dccm_control_conn_free(conn);
		return ORCHESTRATOR_ERROR;
	}

	if (step_result == DCCM_STEP_CONNECTED) {
		/* No password was needed at all. */
		return finish_with_profile(conn, info, connection, NULL,
			profile_dir, ORCHESTRATOR_CONNECTED, out_outcome);
	}

	/* step_result == DCCM_STEP_NEED_PASSWORD: try a registry-cached
	 * password once before handing back an unauthenticated connection for
	 * an interactive retry. */
	const char *lookup_name = (info->device_name && info->device_name[0] != '\0') ? info->device_name : info->synth_guid;
	device_profile_t existing;
	bool have_cached_password = device_registry_load(profile_dir, lookup_name, &existing) &&
		existing.cached_password[0] != '\0';

	bool cached_password_rejected = false;
	if (have_cached_password) {
		bool correct = false;
		if (!dccm_control_conn_provide_password(conn, existing.cached_password, &correct)) {
			sr_secure_zero(&existing, sizeof(existing));
			dccm_control_conn_free(conn);
			return ORCHESTRATOR_ERROR;
		}

		if (correct) {
			orchestrator_result_t r = finish_with_profile(conn, info, connection,
				existing.cached_password, profile_dir, ORCHESTRATOR_AUTHENTICATED, out_outcome);
			if (r == ORCHESTRATOR_AUTHENTICATED)
				out_outcome->cached_password_tried = true;
			sr_secure_zero(&existing, sizeof(existing));
			return r;
		}

		/* Rejected. dccm_control_conn_provide_password() already dropped
		 * conn back to DCCM_STATE_AUTH_PENDING for a retry. The stale
		 * password must NOT survive in the registry: device_registry_upsert()
		 * preserves an existing password when the new record carries none,
		 * so without an explicit clear this same wrong password would be
		 * sent again on every reconnect (and the device may count or
		 * throttle failed attempts). */
		sr_warning("session_orchestrator: cached password for '%s' was rejected by the device; clearing it",
			lookup_name);
		device_registry_clear_password(profile_dir, lookup_name);
		cached_password_rejected = true;
	}
	sr_secure_zero(&existing, sizeof(existing));

	orchestrator_result_t result = finish_with_profile(conn, info, connection, NULL,
		profile_dir, ORCHESTRATOR_NEED_PASSWORD, out_outcome);
	if (result == ORCHESTRATOR_NEED_PASSWORD) {
		out_outcome->cached_password_tried = have_cached_password;
		out_outcome->cached_password_rejected = cached_password_rejected;
	}
	return result;
}

orchestrator_result_t session_orchestrator_resolve(int listener_fd, const char *tty_path, const char *local_ip,
	const char *remote_ip, const char *profile_dir, bool send_trigger, int handshake_timeout_seconds,
	orchestrator_outcome_t *out_outcome)
{
	syncd_connection_t connection;
	memset(&connection, 0, sizeof(connection));
	connection.type = SYNCD_TRANSPORT_UNKNOWN;
	if (tty_path) {
		snprintf(connection.tty_path, sizeof(connection.tty_path), "%s", tty_path);
		snprintf(connection.adapter_id, sizeof(connection.adapter_id), "%s", tty_path);
	}
	if (local_ip)
		snprintf(connection.local_ip, sizeof(connection.local_ip), "%s", local_ip);
	if (remote_ip)
		snprintf(connection.remote_ip, sizeof(connection.remote_ip), "%s", remote_ip);
	connection.has_ip = true; /* the old contract: the caller only calls this once the link is up */

	return session_orchestrator_resolve_connection(listener_fd, &connection, profile_dir, send_trigger,
		handshake_timeout_seconds, out_outcome);
}
