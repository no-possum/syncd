/* SPDX-License-Identifier: MIT */
/*
 * api_server.h -- the JSON-RPC front end of the API core: a unix stream socket,
 * one JSON-RPC 2.0 message per line (docs/design/SYNCD_API_AND_STORE_DESIGN.md 6.2).
 *
 * Who is calling is taken from the kernel (SO_PEERCRED), never from the
 * message. Roles:
 *     admin   root, the user the daemon runs as, members of [api] admin_group
 *     user    members of [api] socket_group (default "syncd")
 *     reader  members of [api] read_group
 * Anyone else is stopped by the socket's file mode before reaching this code;
 * if they do connect (a permissive mode was configured) they get role "none"
 * and every call is refused.
 *
 * Each caller gets a thread and a bounded event queue. A caller that does not
 * read its events fast enough loses events, is told so with one
 * "events.overflow" event, and resynchronises from store.changes.
 */
#ifndef SYNCD_API_SERVER_H
#define SYNCD_API_SERVER_H

#include "api_core.h"

#define SYNCD_API_MAX_CLIENTS 32
#define SYNCD_API_EVENT_QUEUE 128

typedef struct syncd_api_server syncd_api_server_t;

/* Binds config->socket_path (replacing a stale socket file), applies the group
 * and mode, and starts serving on a background thread. NULL on failure, with
 * the reason in err. If the configured group does not exist the socket stays
 * root-only and a warning is logged. */
syncd_api_server_t *syncd_api_server_start(syncd_api_t *api, const syncd_api_config_t *config, char *err,
	size_t err_size);

/* Disconnects every caller, stops the thread, removes the socket file. */
void syncd_api_server_stop(syncd_api_server_t *server);

/* The role this configuration gives to a local user. Exposed for tests. */
api_role_t syncd_api_role_for(const syncd_api_config_t *config, uid_t uid, gid_t gid);

#endif /* SYNCD_API_SERVER_H */
