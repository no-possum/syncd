/* SPDX-License-Identifier: MIT */
/*
 * rra_store.h — the raw object capture store (brief section 8): keeps exactly
 * what the device sent, plus enough metadata to find and re-verify it. No
 * normalized schema, no database: flat files, like identity/device_registry.
 *
 * Layout under the root directory:
 *     <device>/<datastore>/<object id, 8 hex>.meta          key=value text, 0600
 *     <device>/<datastore>/<object id>-<sha256[0..15]>.bin  the payload, 0600
 *
 * The .meta file is the COMMIT RECORD. Write order for one object:
 *     1. payload -> temp file, fsync, rename to its content-named .bin
 *     2. metadata -> temp file, fsync, rename over <id>.meta
 *     3. remove the previous .bin of that object, if its content differed
 * so at every instant <id>.meta either does not exist or names a payload file
 * that is completely on disk. An interrupted capture can leave an orphan .bin
 * or temp file, never a metadata record pointing at partial data, and never
 * damages an earlier good capture of the same object. rra_store_verify()
 * re-hashes the payload against the recorded digest.
 *
 * Device and datastore names are reduced to [A-Za-z0-9._-] for use as path
 * components (anything else becomes '_'); the original strings are kept in
 * the metadata.
 */
#ifndef SYNCD_RRA_STORE_H
#define SYNCD_RRA_STORE_H

#include "../replication/rra_read.h"
#include "rra_sha256.h"

#include <time.h>

typedef struct {
	char root[512];
	char device[128];      /* device identity, as given by the caller */
	bool have_partner_id;
	uint32_t partner_id;   /* partnership id, when known */
	uint64_t objects_written;
	uint64_t bytes_written;
} rra_store_t;

typedef struct {
	char device[128];
	bool have_partner_id;
	uint32_t partner_id;
	char datastore[128];
	uint32_t type_id;
	uint32_t object_id;
	uint32_t flags;
	uint64_t length;
	char sha256[RRA_SHA256_HEX_SIZE];
	time_t captured_at;        /* host clock, UTC */
	char payload_file[64];     /* file name inside the datastore directory */
} rra_store_entry_t;

/* Creates root (and the device directory) if needed. `device` must be non-empty. */
rra_status_t rra_store_open(rra_store_t *store, const char *root, const char *device, bool have_partner_id,
	uint32_t partner_id);

/* Persists one object. Only returns RRA_OK once payload AND metadata are
 * durably in place. `captured_at` 0 = now. `out` may be NULL. */
rra_status_t rra_store_put(rra_store_t *store, const char *datastore, uint32_t type_id, uint32_t object_id,
	uint32_t flags, const uint8_t *payload, size_t length, time_t captured_at, rra_store_entry_t *out);

/* Loads the metadata for an object and re-hashes its payload.
 * RRA_ERR_NOT_FOUND: no committed capture. RRA_ERR_STORE: metadata unreadable,
 * payload missing, wrong length or digest mismatch. */
rra_status_t rra_store_verify(const rra_store_t *store, const char *datastore, uint32_t object_id,
	rra_store_entry_t *out);

/* Reads a committed payload back (malloc'd, caller frees). Verifies the digest. */
rra_status_t rra_store_read(const rra_store_t *store, const char *datastore, uint32_t object_id, uint8_t **payload,
	size_t *length, rra_store_entry_t *out);

/* rra_object_sink_fn adapter: ctx is an rra_store_t *. Stores under the type's
 * name1 and verifies the capture before reporting success. */
rra_status_t rra_store_sink(void *ctx, const rra_object_t *object);

/* The directory objects of `datastore` live in. */
void rra_store_datastore_dir(const rra_store_t *store, const char *datastore, char *out, size_t out_size);

/* TEST HOOK. When non-zero, rra_store_put fails at that point, leaving on disk
 * whatever a crash there would leave: 1 = before the payload rename,
 * 2 = after the payload rename and before the metadata is written,
 * 3 = before the metadata rename. Never set outside tests. */
extern int rra_store_fault_stage;

#endif /* SYNCD_RRA_STORE_H */
