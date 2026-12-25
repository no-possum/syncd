/* SPDX-License-Identifier: MIT */
/*
 * canon_store.h — PROVISIONAL stand-in for Syncd's canonical store.
 *
 * The real store (stable item identity, change sequence numbers, transactions,
 * host-side edits) is being designed separately; see the API/store design
 * document. This file exists so decoded PIM items have somewhere to land
 * today, and it is meant to be DELETED when the real store arrives. To keep
 * that swap cheap it follows the three rules the design has fixed:
 *
 *   - the store never calls a codec: the orchestrator decodes, then stores;
 *   - an item's UID is assigned by the store and never changes. The device's
 *     RRA object id is only a mapping (per partnership), not the identity;
 *   - the raw capture store (rra/store) stays the source of truth. Everything
 *     here can be rebuilt from it with `rra-pim-decode`.
 *
 * It links only `support`: no RRA, RAPI or pim includes.
 *
 * Layout (flat files, like the raw capture store):
 *     <root>/<device>/<contacts|calendar|tasks>/<key>.meta    key=value text, the COMMIT RECORD
 *     <root>/<device>/<contacts|calendar|tasks>/<key>.vcf|.ics the decoded body (absent when decoding failed)
 *     <root>/<device>/<contacts|calendar|tasks>/<key>.notes   decoder warnings (absent when there are none)
 * where <key> = p<partner id, 8 hex>-<object id, 8 hex>, or p--------<...> when
 * the partnership is unknown. Each file is written to a temp name, fsynced and
 * renamed; the .meta goes last, so a .meta never describes a half-written body.
 */
#ifndef SYNCD_CANON_STORE_H
#define SYNCD_CANON_STORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

typedef enum {
	CANON_OK = 0,
	CANON_ERR_ARG,
	CANON_ERR_NOT_FOUND,
	CANON_ERR_IO,     /* nothing was committed */
	CANON_ERR_NOMEM,
} canon_status_t;
const char *canon_status_str(canon_status_t status);

typedef enum { CANON_KIND_CONTACTS = 0, CANON_KIND_CALENDAR, CANON_KIND_TASKS } canon_kind_t;
const char *canon_kind_dir(canon_kind_t kind);

typedef enum { CANON_DECODE_OK = 0, CANON_DECODE_PARTIAL, CANON_DECODE_FAILED } canon_decode_status_t;
const char *canon_decode_status_str(canon_decode_status_t status);

#define CANON_UID_SIZE 37 /* UUID text + NUL */
#define CANON_SHA256_HEX 65

typedef struct {
	char root[512];
	char device[128];
	bool have_partner_id;
	uint32_t partner_id;
	uint64_t items_written;
	uint64_t items_unchanged;
} canon_store_t;

/* What the orchestrator hands over for one device object. */
typedef struct {
	canon_kind_t kind;
	const char *uid;               /* from canon_store_uid_for(); required */
	const char *source_datastore;  /* RRA datastore name, e.g. "Contact" */
	uint32_t source_type_id;
	uint32_t source_object_id;
	const char *raw_sha256;        /* of the raw payload this was decoded from */
	const char *media_type;        /* "text/vcard" / "text/calendar" */
	const char *extension;         /* "vcf" / "ics" */
	const uint8_t *body;           /* NULL when status is CANON_DECODE_FAILED */
	size_t length;
	const char *summary;           /* one line for listings; may be NULL */
	uint32_t decoder_version;
	canon_decode_status_t status;
	const char *notes;             /* decoder warnings, free text; may be NULL */
} canon_item_t;

typedef struct {
	char uid[CANON_UID_SIZE];
	canon_kind_t kind;
	bool have_partner_id;
	uint32_t partner_id;
	char source_datastore[128];
	uint32_t source_type_id;
	uint32_t source_object_id;
	char raw_sha256[CANON_SHA256_HEX];
	char media_type[48];
	char body_file[64];            /* "" when there is no body */
	uint64_t length;
	char summary[256];
	uint32_t decoder_version;
	canon_decode_status_t status;
	time_t updated_at;
} canon_entry_t;

/* Creates <root>/<device> if needed. `device` must be non-empty. */
canon_status_t canon_store_open(canon_store_t *store, const char *root, const char *device, bool have_partner_id,
	uint32_t partner_id);

/* The UID of the item mapped to (current partnership, object id): the one
 * already stored, or a fresh random UUID for an object not seen before. The
 * fresh UID becomes permanent when the item is put. */
canon_status_t canon_store_uid_for(const canon_store_t *store, canon_kind_t kind, uint32_t object_id,
	char uid[CANON_UID_SIZE]);

/* Stores (or replaces) the item mapped to item->source_object_id. *changed
 * (may be NULL) is false when the stored item already has the same raw
 * digest, decoder version, status and UID: nothing is rewritten then. */
canon_status_t canon_store_put(canon_store_t *store, const canon_item_t *item, canon_entry_t *out, bool *changed);

/* Reads an item back. *body (may be NULL) is malloc'd and NUL-terminated;
 * it is NULL when the item has no body. */
canon_status_t canon_store_get(const canon_store_t *store, canon_kind_t kind, uint32_t object_id, canon_entry_t *out,
	char **body, size_t *length);

/* The directory items of `kind` live in. */
void canon_store_kind_dir(const canon_store_t *store, canon_kind_t kind, char *out, size_t out_size);

#endif /* SYNCD_CANON_STORE_H */
