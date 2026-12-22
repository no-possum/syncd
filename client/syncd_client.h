/*
 * syncd_client.h -- C client for Syncd's public API
 * (docs/SYNCD_API_AND_STORE_DESIGN.md section 7, docs/SYNCD_API.md).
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

#define SYNCD_CLIENT_DEFAULT_SOCKET "/run/synce-revisited/api.sock"
#define SYNCD_CLIENT_API_MAJOR 0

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

const char *syncd_client_api_version(const syncd_client_t *c);   /* "0.1" */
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

#ifdef __cplusplus
}
#endif

#endif /* SYNCD_CLIENT_H */
