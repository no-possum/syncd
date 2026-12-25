/* SPDX-License-Identifier: MIT */
/*
 * syncd_client.h -- C client for Syncd's public API
 * (docs/design/SYNCD_API_AND_STORE_DESIGN.md section 7, docs/SYNCD_API.md).
 *
 * Links nothing but libc. Blocking calls, no threads inside; one file
 * descriptor to put in your own poll() loop when you wait for events.
 * One syncd_client_t must not be used from two threads at once.
 *
 * Every call returns 0 on success and -1 on failure; syncd_client_last_error()
 * then says why. `code` is the stable machine-readable name to switch on
 * ("not_found", "conflict", "permission_denied", "device_not_connected", ...);
 * "io" means the connection itself failed and the client must be closed.
 *
 *     syncd_client_t *c;
 *     char err[200];
 *     if (syncd_client_connect(&c, NULL, "my-app/1.0", err, sizeof(err)) != 0) { ... }
 *     syncd_collection_t *cols; size_t n;
 *     syncd_client_collections(c, NULL, &cols, &n);
 *     ...
 *     free(cols);
 *     syncd_client_close(c);
 */
#ifndef SYNCD_CLIENT_H
#define SYNCD_CLIENT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SYNCD_CLIENT_DEFAULT_SOCKET "/run/syncd/api.sock"
#define SYNCD_CLIENT_API_MAJOR 1

#define SYNCD_REV_ANY 0ULL          /* expected_rev: do not check */
#define SYNCD_REV_NEW UINT64_MAX    /* expected_rev: the item must not exist yet */

typedef struct syncd_client syncd_client_t;

typedef struct {
	char code[48];
	char message[300];
	int jsonrpc_code;
	bool have_current_rev;  /* on "conflict": the revision the item is at now */
	uint64_t current_rev;
} syncd_error_t;

typedef struct {
	char device[128];
	char platform[128];
	char model[128];
	char partner_id[16];    /* "0x7a04054c" */
	char last_seen[32];     /* ISO 8601 UTC, "" if never */
	bool connected;
	char state[32];         /* "ready", "need_password", "" when not connected */
	char host_address[32];
	char device_address[32];
} syncd_device_t;

typedef struct {
	char device[128];
	char kind[16];          /* "files", "contacts", "calendar", "tasks", "other" */
	char collection[64];
	char rra_datastore[64];
	uint64_t seq;           /* change cursor of the collection */
	uint64_t items;
	uint64_t pending;       /* items waiting to be sent to the device */
} syncd_collection_t;

typedef struct {
	char uid[129];
	char device[128];
	char kind[16];
	uint64_t rev;
	bool deleted;
	char origin[16];        /* "device", "api", "dav" */
	char modified[32];
	char summary[160];
	char path[512];         /* files */
	bool pending;           /* a host-side change is waiting for the device */
	char object_id[16];     /* device object id, "" when the device does not hold it */
	char media_type[64];    /* "" when the item has no decoded form */
	uint64_t decoded_length;
	uint64_t raw_length;
	char *text;             /* syncd_client_get only: decoded text, malloc'd, may be NULL */
	size_t text_length;
} syncd_item_t;

typedef struct {
	uint64_t seq;
	char topic[64];
	char device[128];
	char *data_json;        /* the event's data object as JSON text, malloc'd */
} syncd_event_t;

/* socket_path NULL = $SYNCD_API_SOCKET, else the default path. client_name is
 * shown in the daemon's records of who changed what. On failure *out is NULL
 * and err (may be NULL) holds the reason. */
int syncd_client_connect(syncd_client_t **out, const char *socket_path, const char *client_name, char *err,
	size_t err_size);
void syncd_client_close(syncd_client_t *c);

const char *syncd_client_api_version(const syncd_client_t *c);   /* "1.0" */
const char *syncd_client_daemon_version(const syncd_client_t *c);
const char *syncd_client_role(const syncd_client_t *c);          /* "admin", "user", "reader" */
bool syncd_client_has(const syncd_client_t *c, const char *capability);
const syncd_error_t *syncd_client_last_error(const syncd_client_t *c);

/* Any method. params_json: a JSON object as text, or NULL. *result_json
 * (may be NULL) receives the result as malloc'd JSON text. */
int syncd_client_call(syncd_client_t *c, const char *method, const char *params_json, char **result_json);

/* Arrays are malloc'd; free() them. */
int syncd_client_devices(syncd_client_t *c, syncd_device_t **out, size_t *count);
int syncd_client_collections(syncd_client_t *c, const char *device /* NULL = all */, syncd_collection_t **out,
	size_t *count);

/* Items changed after `since` (0 = everything), tombstones included. *cursor
 * is the value to pass as `since` next time; *more says another call is
 * needed right away. */
int syncd_client_changes(syncd_client_t *c, const char *device, const char *kind, uint64_t since,
	syncd_item_t **out, size_t *count, uint64_t *cursor, bool *more);

/* One item with its decoded text. Release with syncd_item_release(). */
int syncd_client_get(syncd_client_t *c, const char *uid, syncd_item_t *out);
void syncd_item_release(syncd_item_t *item);

/* Creates (uid NULL = the daemon picks one) or replaces an item with text
 * content. expected_rev: SYNCD_REV_ANY, SYNCD_REV_NEW, or the rev last seen.
 * out may be NULL. */
int syncd_client_put_text(syncd_client_t *c, const char *device, const char *kind, const char *uid,
	const char *media_type, const char *text, uint64_t expected_rev, syncd_item_t *out);
int syncd_client_delete(syncd_client_t *c, const char *uid, uint64_t expected_rev);

/* Events. Patterns: "device.connected", "sync.*", "*". */
int syncd_client_subscribe(syncd_client_t *c, const char *const *topics, size_t count);
int syncd_client_fd(const syncd_client_t *c);
/* 1 = an event was returned (free out->data_json), 0 = timeout, -1 = error.
 * timeout_ms < 0 waits forever. */
int syncd_client_next_event(syncd_client_t *c, int timeout_ms, syncd_event_t *out);

/* ------------------------------------------------------------------------
 * Operations: work on the device (docs/SYNCD_API.md, "Operations").
 *
 * The daemon runs one operation per device at a time. An operation is not tied
 * to the connection that started it: keep its id and look it up later, from
 * another process if you like. It is forgotten when the daemon restarts.
 * ------------------------------------------------------------------------ */

typedef struct {
	char id[40];
	char type[48];          /* the method that started it, "sync.run" included */
	char device[128];
	char target[300];       /* the path or key it works on, "" if none */
	char client[64];
	char state[24];         /* "queued", "running", "cancel_requested", "succeeded", "failed", "cancelled" */
	bool finished;
	bool succeeded;
	bool cancellable;       /* a cancel request would be accepted now */
	char phase[32];         /* "" before the first progress report */
	uint64_t completed;
	uint64_t total;         /* 0 = not known */
	char created[32], started[32], ended[32]; /* ISO 8601 UTC, "" if not yet */
	bool output_available;  /* bytes to fetch with syncd_client_operation_output() */
	uint64_t output_length;
	char error_code[48];    /* set when failed or cancelled */
	char error_message[300];
	char *result_json;      /* malloc'd; NULL until it succeeded, and in listings */
} syncd_operation_t;

typedef void (*syncd_progress_fn)(void *ctx, const syncd_operation_t *operation);

/* Starts any method that answers with an operation ("device.files.get",
 * "partnership.list", "sync.run", ...). Release with syncd_operation_release(). */
int syncd_client_operation_start(syncd_client_t *c, const char *method, const char *params_json, syncd_operation_t *out);
/* wait_seconds (0..50): block up to that long for it to finish. */
int syncd_client_operation_get(syncd_client_t *c, const char *id, int wait_seconds, syncd_operation_t *out);
/* Waits for the end, calling progress (may be NULL) about once a second.
 * timeout_seconds 0 = no limit. 0 = it has finished: look at out->succeeded.
 * -1 with code "timeout" = it is still going (and carries on). */
int syncd_client_operation_wait(syncd_client_t *c, const char *id, int timeout_seconds, syncd_progress_fn progress,
	void *ctx, syncd_operation_t *out);
/* Asks for it to stop. "not_cancellable" = it is past the point where that is safe. */
int syncd_client_operation_cancel(syncd_client_t *c, const char *id);
/* Newest first. device NULL = all; active_only leaves finished ones out. Free the array. */
int syncd_client_operations(syncd_client_t *c, const char *device, bool active_only, syncd_operation_t **out,
	size_t *count);
/* All output bytes of a finished operation, malloc'd (NUL-terminated for convenience). */
int syncd_client_operation_output(syncd_client_t *c, const char *id, uint8_t **data, size_t *length);
void syncd_operation_release(syncd_operation_t *operation);

/* Start, wait and check in one call: -1 also when the operation failed, with
 * its error in syncd_client_last_error(). The functions below work like this. */
int syncd_client_run(syncd_client_t *c, const char *method, const char *params_json, int timeout_seconds,
	syncd_operation_t *out);

/* ------------------------------------------------------------------------
 * The device. `device` NULL = the one that is connected. These block until the
 * device has answered. Paths are UTF-8, with \ or / between components.
 * ------------------------------------------------------------------------ */

typedef struct {
	char method[48];
	char role[16];          /* the role it needs */
	bool available;         /* the caller could use it right now */
	char reason[32];        /* else: "role", "disabled" ([api] device_writes), "not_connected" */
	bool changes_device;
	bool cancellable;
} syncd_device_method_t;
int syncd_client_device_methods(syncd_client_t *c, const char *device, syncd_device_method_t **out, size_t *count);

typedef struct {
	char device[128];
	uint32_t os_major, os_minor, os_build;
	char architecture[16];  /* "ARM", "" if unknown */
	bool have_storage;
	uint64_t storage_total, storage_free; /* bytes */
	bool have_power;
	char ac_line[16];       /* "online", "offline", "backup", "unknown" */
	int battery_percent;    /* -1 = unknown */
} syncd_device_info_t;
int syncd_client_device_info(syncd_client_t *c, const char *device, syncd_device_info_t *out);

typedef struct {
	char id[128];
	char device[128];       /* "" until it is identified */
	char state[32];
	bool active, ready, waiting_for_password;
	char transport[32], interface[32];
	char host_address[46], device_address[46];
	char started[32], since[32], ended[32];
} syncd_session_t;
int syncd_client_sessions(syncd_client_t *c, bool include_ended, syncd_session_t **out, size_t *count);

typedef struct {
	bool link_up;
	bool known;             /* false: no network services are managed for the link (yet) */
	bool forwarding, masquerade, dns;
	char interface[32], upstream_interface[32], dns_upstream[64];
	char detail[256];       /* why something is not active */
} syncd_network_t;
int syncd_client_network(syncd_client_t *c, const char *device, syncd_network_t *out);

typedef struct {
	char name[784];
	bool directory;
	uint64_t size;
	char modified[32], created[32];
	bool read_only, hidden, system;
} syncd_file_t;
/* The whole directory, however many requests it takes. Free the array. */
int syncd_client_files(syncd_client_t *c, const char *device, const char *path, syncd_file_t **out, size_t *count);
int syncd_client_file_info(syncd_client_t *c, const char *device, const char *path, syncd_file_t *out);
/* The whole file, malloc'd (NUL-terminated for convenience). */
int syncd_client_file_get(syncd_client_t *c, const char *device, const char *path, uint8_t **data, size_t *length);
/* One request carries at most SYNCD_FILE_PUT_MAX bytes; "too_large" beyond that. */
#define SYNCD_FILE_PUT_MAX (760u * 1024)
int syncd_client_file_put(syncd_client_t *c, const char *device, const char *path, const void *data, size_t length,
	bool overwrite);
int syncd_client_file_delete(syncd_client_t *c, const char *device, const char *path);

typedef struct {
	bool is_key;            /* a subkey: only `name` is set */
	char *name;             /* "" = the key's default value */
	char type[20];          /* "sz", "dword", "binary", "multi_sz", ... */
	uint32_t number;        /* dword types */
	char *text;             /* sz and expand_sz; multi_sz as its strings joined by newlines; else NULL */
	uint8_t *data;          /* other types, and content that does not fit its type; else NULL */
	size_t data_length;
	uint64_t size;          /* bytes on the device; larger than what is here if it was left out of a listing */
} syncd_registry_entry_t;
/* path: "HKLM\\Software\\..." Release with syncd_registry_release(entries, count). */
int syncd_client_registry_list(syncd_client_t *c, const char *device, const char *path, syncd_registry_entry_t **out,
	size_t *count);
int syncd_client_registry_get(syncd_client_t *c, const char *device, const char *path, const char *name,
	syncd_registry_entry_t **out);
int syncd_client_registry_set_text(syncd_client_t *c, const char *device, const char *path, const char *name,
	const char *text);
int syncd_client_registry_set_dword(syncd_client_t *c, const char *device, const char *path, const char *name,
	uint32_t value);
void syncd_registry_release(syncd_registry_entry_t *entries, size_t count);

typedef struct {
	char oid[16];           /* "0x01000321" */
	char name[256];
	uint32_t type;
	uint32_t records;
	uint64_t size;
	char modified[32];
} syncd_database_t;
int syncd_client_databases(syncd_client_t *c, const char *device, syncd_database_t **out, size_t *count);
/* One page of records as the JSON result of device.databases.records, with
 * `next` to pass as `after` ("" = no more). after NULL = from the start. */
int syncd_client_records(syncd_client_t *c, const char *device, const char *database, const char *after, int limit,
	char **result_json, char next[16]);

typedef struct {
	int slot;               /* 1 or 2 */
	bool empty, current, this_host;
	char id[16];            /* "0x7a04054c", "" when empty */
	char name[64];
	char created[32];       /* known only for this host's own */
} syncd_partnership_t;
int syncd_client_partnerships(syncd_client_t *c, const char *device, syncd_partnership_t **out, size_t *count);
/* slot 0 = the first free one; name NULL = this computer's name. */
int syncd_client_partnership_create(syncd_client_t *c, const char *device, int slot, const char *name);
int syncd_client_partnership_delete(syncd_client_t *c, const char *device, int slot, const char *id);

#ifdef __cplusplus
}
#endif

#endif /* SYNCD_CLIENT_H */
