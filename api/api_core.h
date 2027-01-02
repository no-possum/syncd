/* SPDX-License-Identifier: MIT */
/*
 * api_core.h -- the API core (docs/design/SYNCD_API_AND_STORE_DESIGN.md sections 5-6).
 *
 * One function table inside the daemon. Every front end goes through it: the
 * JSON-RPC socket (api_server.c) today, the embedded DAV server later. The
 * permission check and the event emission for an operation happen here and
 * nowhere else.
 *
 * A front end owns one api_conn_t per connected caller, fills in who the
 * caller is, and passes each request line to syncd_api_handle().
 */
#ifndef SYNCD_API_CORE_H
#define SYNCD_API_CORE_H

#include "../store/syncd_store.h"
#include "api_config.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

/* The version of the API contract, separate from the product version.
 * MINOR goes up when something is added (a method, a field, a topic); clients
 * must ignore fields and topics they do not know. MAJOR goes up only when
 * something is removed or changes meaning; syncd.hello refuses other majors. */
#define SYNCD_API_VERSION_MAJOR 1
#define SYNCD_API_VERSION_MINOR 0
#define SYNCD_API_MAX_MESSAGE (1024 * 1024)
#define SYNCD_API_MAX_TOPICS 16
#define SYNCD_API_BLOB_CHUNK_MAX (256 * 1024)
#define SYNCD_API_EVENT_RING 256

typedef enum { API_ROLE_NONE = 0, API_ROLE_READER, API_ROLE_USER, API_ROLE_ADMIN } api_role_t;
const char *api_role_str(api_role_t role);

typedef struct syncd_api syncd_api_t;
typedef struct api_conn api_conn_t;

struct api_conn {
	/* filled in by the front end */
	uid_t uid;
	gid_t gid;
	pid_t pid;
	api_role_t role;
	/* Delivers one event line (no newline) to this caller. Called with the
	 * core's lock held: it must only queue, never block. */
	void (*push)(api_conn_t *conn, const char *line);
	void *push_ctx;
	/* owned by the core */
	bool hello_done;
	char client[64];
	char topics[SYNCD_API_MAX_TOPICS][64];
	int topic_count;
	api_conn_t *next;
};

typedef struct {
	syncd_store_t *store;        /* may be NULL: store.* methods then answer store_error */
	const char *profile_dir;     /* device registry directory */
	const char *config_path;     /* syncd.conf, for sync preferences; NULL = default */
	const char *daemon_version;
	const syncd_api_config_t *config;
} syncd_api_options_t;

syncd_api_t *syncd_api_create(const syncd_api_options_t *options);
void syncd_api_destroy(syncd_api_t *api);

/* A front end registers each caller so events can reach it. */
void syncd_api_conn_attach(syncd_api_t *api, api_conn_t *conn);
void syncd_api_conn_detach(syncd_api_t *api, api_conn_t *conn);

/* Handles one request (one JSON-RPC message). Returns the malloc'd response
 * text without a newline, or NULL when the message was a notification. */
char *syncd_api_handle(syncd_api_t *api, api_conn_t *conn, const char *text, size_t length);

/* Emits an event to every subscribed caller and keeps it in the replay ring.
 * device may be NULL. data_json is a JSON value (normally an object) or NULL.
 * Returns the event's sequence number. Safe from any thread. */
uint64_t syncd_api_emit(syncd_api_t *api, const char *topic, const char *device, const char *data_json);

/*
 * Methods added by the daemon at run time (the sync service, device
 * operations). The core cannot implement these itself: they need RAPI and the
 * sync engine, which the API library does not link. They go through the same
 * dispatcher as built-in methods: hello, role check, error shape, and they are
 * listed by syncd.describe.
 */
struct sjson_value;
struct sjson_out;
typedef struct {
	int code;          /* 0 = the JSON-RPC application error -32000; or -32602 for invalid parameters */
	char name[32];     /* machine-readable: "not_found", "busy", "device_error", ... */
	char message[300];
} syncd_api_error_t;

/* Writes exactly one JSON value into `out` and returns true, or fills `err`
 * and returns false. `params` is the request's params object or NULL. */
typedef bool (*syncd_api_method_fn)(void *ctx, const struct sjson_value *params, api_role_t role,
	struct sjson_out *out, syncd_api_error_t *err);

#define SYNCD_API_MAX_EXT_METHODS 96
#define SYNCD_API_MAX_EXT_CAPABILITIES 24
/* name and summary must stay valid for the API's lifetime. Returns false when
 * the table is full or the name is taken. Register before clients connect, or
 * at any time (the table is locked). */
bool syncd_api_register_method(syncd_api_t *api, const char *name, api_role_t role, const char *summary,
	syncd_api_method_fn fn, void *ctx);
/* Adds a word to the capabilities list of syncd.hello / syncd.status (e.g. "sync.run"). */
void syncd_api_add_capability(syncd_api_t *api, const char *capability);

/* Who sent the request being handled on the calling thread. false outside a
 * registered method's call. */
typedef struct {
	uid_t uid;
	pid_t pid;
	api_role_t role;
	char client[64];
} syncd_api_caller_t;
bool syncd_api_current_caller(syncd_api_caller_t *out);

/* Writes the object device.get answers with. false (nothing written) = unknown device. */
bool syncd_api_write_device(syncd_api_t *api, const char *device, struct sjson_out *out);

/* For code that changes the store outside the API (the sync orchestrator):
 * emits store.changed for the collection with its current sequence number. */
void syncd_api_notify_store_changed(syncd_api_t *api, int64_t collection);

/* One in-process observer of store.changed (live sync waking on host writes).
 * Called on the thread that made the change; it must not block. NULL removes it. */
typedef void (*syncd_api_store_observer_fn)(void *ctx, const char *device_key);
void syncd_api_set_store_observer(syncd_api_t *api, syncd_api_store_observer_fn fn, void *ctx);

#endif /* SYNCD_API_CORE_H */
