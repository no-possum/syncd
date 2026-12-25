/* SPDX-License-Identifier: MIT */
/*
 * pim_ingest.h — the orchestration step between the raw RRA capture store and
 * the canonical store for PIM objects:
 *
 *     raw payload (rra/store)  ->  pim decode  ->  canon_store_put
 *
 * This is the only place the three libraries meet; none of them knows the
 * others. It never talks to the device: it works from payloads that are
 * already captured, so it can be re-run at any time (after a decoder fix, or
 * to rebuild the canonical store from the raw capture).
 *
 * A decode failure is not an ingest failure: the item is recorded with status
 * "failed" and the decoder's notes, and the raw capture is untouched.
 */
#ifndef SYNCD_PIM_INGEST_H
#define SYNCD_PIM_INGEST_H

#include "../canon/canon_store.h"
#include "../pim/pim.h"
#include "../rra/store/rra_store.h"

typedef struct {
	uint32_t object_id;
	pim_kind_t kind;
	pim_decode_state_t state;
	unsigned warnings, unmapped;
	bool stored;                 /* handed to the canonical store successfully */
	bool changed;                /* the canonical store rewrote the item */
	canon_status_t store_status; /* CANON_OK when stored or when no store was given */
	char uid[CANON_UID_SIZE];    /* "" when no store was given */
	char summary[256];
} pim_ingest_result_t;

typedef struct {
	unsigned objects, ok, partial, failed, unchanged, store_errors, read_errors;
} pim_ingest_totals_t;

/* Decodes one captured object and, when `canon` is not NULL, stores the
 * result. `raw` is the capture's metadata (datastore, ids, digest, capture
 * time). `decoded` (may be NULL) receives the decoder output for the caller to
 * show; free it with pim_decoded_free().
 * Returns RRA_ERR_ARG when the datastore is not a PIM one, RRA_ERR_STORE when
 * the canonical store refused the item, RRA_OK otherwise (including when the
 * payload did not decode: see result->state). */
rra_status_t pim_ingest_object(canon_store_t *canon, const rra_store_entry_t *raw, const uint8_t *payload, size_t len,
	const pim_tz_t *tz, pim_ingest_result_t *result, pim_decoded_t *decoded);

/* Called once per object by pim_ingest_datastore. `payload` and `decoded` are
 * only valid during the call. */
typedef void (*pim_ingest_fn)(void *ctx, const rra_store_entry_t *raw, const uint8_t *payload, size_t len,
	const pim_ingest_result_t *result, const pim_decoded_t *decoded);

/* Ingests every committed capture of `datastore` (ascending object id).
 * RRA_ERR_NOT_FOUND when the raw store has no such datastore directory. */
rra_status_t pim_ingest_datastore(const rra_store_t *raw, const char *datastore, canon_store_t *canon,
	const pim_tz_t *tz, pim_ingest_fn fn, void *ctx, pim_ingest_totals_t *totals);

/* The device's TIME_ZONE_INFORMATION blob is kept with the raw capture, at
 * <raw root>/<device>/_device/TimeZoneInformation.bin, so decoding can be
 * repeated without the device. */
void pim_ingest_tz_path(const rra_store_t *raw, char *out, size_t out_size);
rra_status_t pim_ingest_save_tz(const rra_store_t *raw, const uint8_t *blob, size_t len);
/* RRA_OK and *tz filled; RRA_ERR_NOT_FOUND when no blob was saved;
 * RRA_ERR_STORE when the file is unreadable or not a valid zone. */
rra_status_t pim_ingest_load_tz(const rra_store_t *raw, pim_tz_t *tz);
rra_status_t pim_ingest_load_tz_file(const char *path, pim_tz_t *tz);

canon_kind_t pim_ingest_canon_kind(pim_kind_t kind);

#endif /* SYNCD_PIM_INGEST_H */
