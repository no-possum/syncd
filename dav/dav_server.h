/* SPDX-License-Identifier: MIT */
/*
 * dav_server.h -- the embedded CalDAV / CardDAV front end
 * (docs/design/SYNCD_API_AND_STORE_DESIGN.md section 8.3, docs/SYNCD_DAV.md).
 *
 * A front end over the canonical store. It holds no state of its own: every
 * answer is computed from the store, and every change is one syncd_store_put
 * or syncd_store_delete with origin "dav". Such a change is "pending for the
 * device" in the store, and the sync engine sends it to the device at the
 * next sync.
 *
 * URL layout (below base_path, default /dav):
 *     /                                  root
 *     /principals/<user>/                the logged-in user
 *     /devices/<device>/                 one home per device (calendar and address book home)
 *     /devices/<device>/calendar/        VEVENT collection       <uid>.ics
 *     /devices/<device>/tasks/           VTODO collection        <uid>.ics
 *     /devices/<device>/contacts/        vCard 3.0 address book  <uid>.vcf
 * plus /.well-known/caldav and /.well-known/carddav, which redirect to the root.
 *
 * A collection appears once the store has it, that is after the first sync of
 * that datastore. ETag = "<rev>", CTag and sync-token come from the
 * collection's sequence number.
 *
 * This library links the store and libc. It includes no RRA, RAPI, codec or
 * API header; the daemon glue (dav_runtime) connects it to the API's events.
 */
#ifndef SYNCD_DAV_SERVER_H
#define SYNCD_DAV_SERVER_H

#include "../store/syncd_store.h"
#include "dav_config.h"
#include "dav_http.h"

#define DAV_MAX_RESOURCE_SIZE (1024 * 1024) /* one event, task or contact */
#define DAV_SYNC_TOKEN_PREFIX "http://syncd.invalid/ns/sync/"

typedef struct dav_server dav_server_t;

typedef struct {
	syncd_store_t *store;       /* not owned; must outlive the server */
	const dav_config_t *config; /* copied */
	/* Called after a DAV client changed a collection (may be NULL). */
	void (*changed)(void *ctx, int64_t collection);
	void *changed_ctx;
	int auth_fail_delay_ms; /* pause after a failed login; < 0 = default (500), tests use 0 */
} dav_server_options_t;

/* Creates the server and starts listening. NULL with a message in err on failure. */
dav_server_t *dav_server_start(const dav_server_options_t *options, char *err, size_t err_size);
void dav_server_stop(dav_server_t *server);
int dav_server_port(const dav_server_t *server);

/* Creates the request handler without a listener (tests, and anything that
 * wants to embed the handler elsewhere). Free with dav_server_stop. */
dav_server_t *dav_server_create(const dav_server_options_t *options, char *err, size_t err_size);
/* The HTTP handler itself; `ctx` is the dav_server_t. */
void dav_server_handle(void *ctx, const dav_http_request_t *req, dav_http_response_t *res);

/* The store uid a resource name maps to: the name without ".ics"/".vcf" when
 * that is a valid store uid, otherwise "x-" + 40 hex digits of its SHA-256. */
void dav_resource_uid(const char *resource_name, char uid[STORE_UID_SIZE]);

#endif /* SYNCD_DAV_SERVER_H */
