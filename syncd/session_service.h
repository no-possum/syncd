/* SPDX-License-Identifier: MIT */
/*
 * session_service.h -- sessions and connectivity on the public API.
 *
 * A session is one device link from "an adapter appeared" to "closed"
 * (syncd/device_session.h). This module keeps a table of them from the
 * daemon's state hook, adds what the connectivity and network managers know
 * about the link, and answers session.list, session.get, session.status,
 * session.network and session.reconnect. It never opens a connection.
 *
 * Events: session.started, session.changed (a new lifecycle state),
 * session.stopped, and network.changed when the network services of a link
 * differ from what was last reported (checked every two seconds).
 */
#ifndef SYNCD_SESSION_SERVICE_H
#define SYNCD_SESSION_SERVICE_H

#include "../connectivity/manager/connectivity_manager.h"
#include "../connectivity/network/network_manager.h"

#include <stdbool.h>
#include <stddef.h>

typedef enum {
	SESSION_RECONNECT_OK = 0,
	SESSION_RECONNECT_NO_SESSION,
	SESSION_RECONNECT_BUSY, /* it is already stopping */
} session_reconnect_result_t;

typedef struct {
	connectivity_manager_t *connectivity; /* may be NULL */
	network_manager_t *network;           /* may be NULL */
	/* Ends the session and starts it again on the same adapter. NULL = this
	 * process cannot (one-shot mode): session.reconnect answers unavailable. */
	session_reconnect_result_t (*reconnect)(const char *session_id);
} session_service_sources_t;

/* Call after syncd_api_runtime_start(). false when the API is not running. */
bool session_service_start(const session_service_sources_t *sources);
void session_service_stop(void);

/* From the daemon's state hook, for every state change. Never blocks. Works
 * before session_service_start(), so no early session is missed. */
void session_service_device_state(const char *session_id, const char *state, const char *device_name,
	const char *host_address, const char *device_address);
/* What the last attempt to open a RAPI session found. error NULL = it worked. */
void session_service_rapi_result(const char *session_id, const char *error);

#endif /* SYNCD_SESSION_SERVICE_H */
