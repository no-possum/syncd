/* SPDX-License-Identifier: MIT */
/*
 * rra_idset.h — the host-side list of object ids last known for one
 * (partnership, datastore), and the three librra operations built on it.
 * NONE of this talks to the device.
 *
 * Why it exists [V librra syncmgr.c]: the device's id lists after a
 * subscription contain only objects that still exist. An object deleted while
 * the device was disconnected is simply absent, so the host must remember the
 * previous list and diff:
 *     rra_syncmgr_get_deleted_object_ids    previous - current = deleted
 *     rra_syncmgr_purge_deleted_object_ids  drop ids from the remembered list
 *     rra_syncmgr_register_added_object_ids add ids (objects the host created)
 * librra keeps "partner-<id>-type-<type id>" files of hex lines in ~/.synce/rra.
 *
 * Differences from librra, on purpose:
 *   - keyed by the datastore NAME, not the runtime type id (ids are assigned
 *     by the device at run time; see rra_types.h)
 *   - computing the deleted set does not rewrite the file as a side effect;
 *     the caller saves explicitly once it has acted on the result
 *   - files are replaced atomically (temp file, fsync, rename)
 *
 * File: <root>/<device>/_ids/partner-<8 hex>-<datastore>.ids, one 8-digit hex
 * id per line, ascending. Names are reduced to [A-Za-z0-9._-] like the capture
 * store's.
 */
#ifndef SYNCD_RRA_IDSET_H
#define SYNCD_RRA_IDSET_H

#include "../rra_status.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
	uint32_t *ids; /* owned, ascending, unique */
	size_t count, cap;
} rra_idset_t;

void rra_idset_free(rra_idset_t *set);
rra_status_t rra_idset_add(rra_idset_t *set, uint32_t id);       /* no-op if present */
void rra_idset_remove(rra_idset_t *set, uint32_t id);            /* no-op if absent */
bool rra_idset_contains(const rra_idset_t *set, uint32_t id);

/* Builds the file path and creates the directories leading to it. */
rra_status_t rra_idset_path(const char *root, const char *device, uint32_t partner_id, const char *datastore,
	char *out, size_t out_size);

/* A missing file is an empty set (RRA_OK). RRA_ERR_STORE for an unreadable or
 * malformed file (nothing is guessed from a damaged list). */
rra_status_t rra_idset_load(const char *path, rra_idset_t *out);
rra_status_t rra_idset_save(const char *path, const rra_idset_t *set);

/* deleted = previous - current. `deleted` is filled (caller frees). */
rra_status_t rra_idset_missing(const rra_idset_t *previous, const rra_idset_t *current, rra_idset_t *deleted);

/* Load, remove `ids`, save. */
rra_status_t rra_idset_purge_deleted(const char *path, const uint32_t *ids, size_t count);
/* Load, add `ids`, save. */
rra_status_t rra_idset_register_added(const char *path, const uint32_t *ids, size_t count);

#endif /* SYNCD_RRA_IDSET_H */
