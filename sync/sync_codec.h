/* SPDX-License-Identifier: MIT */
/*
 * sync_codec.h -- the one seam between the sync engine and the codecs.
 *
 * The canonical store never calls a codec and the codecs never see the store
 * (store rule 5). The engine sits between them and calls exactly these two
 * functions:
 *
 *   sync_codec_decode   device payload -> the store's decoded form
 *   sync_codec_encode   the store's decoded form -> device payload
 *
 * Kinds:
 *   files      rra/replication/rra_file_object (both directions; the layout is
 *              hardware-verified for reads and for host-written files)
 *   contacts   pim_decode and pim_encode (pim/). Encoding is behind
 *   calendar   allow_pim_encode; when it is off, or the text needs something
 *   tasks      the encoder does not write (a changed recurrence rule), the answer
 *              is SYNC_CODEC_UNSUPPORTED and the engine leaves the item pending.
 *   other      raw only, no decoded form, never sent
 *
 * Pure functions: no device I/O, no store access.
 */
#ifndef SYNCD_SYNC_CODEC_H
#define SYNCD_SYNC_CODEC_H

#include "../pim/pim.h"
#include "../store/syncd_store.h"

typedef enum {
	SYNC_CODEC_OK = 0,
	SYNC_CODEC_UNSUPPORTED, /* no codec for that kind and direction */
	SYNC_CODEC_INVALID,     /* the input cannot be turned into a payload (bad path, not a vCard, ...) */
	SYNC_CODEC_NOMEM,
} sync_codec_status_t;
const char *sync_codec_status_str(sync_codec_status_t s);

/* RRA datastore name <-> store kind. Unknown names are STORE_KIND_OTHER. */
store_kind_t sync_codec_kind_for_datastore(const char *datastore);

typedef struct {
	const char *uid;      /* the item's UID (PIM kinds write it into the text); required for PIM */
	const pim_tz_t *tz;   /* the device's time zone, NULL = unknown */
	const char *dtstamp;  /* "YYYYMMDDTHHMMSSZ" for DTSTAMP, NULL = the decoder's default */
	bool allow_pim_encode; /* encode only: build contact / calendar / task records. Off (the
	                          default, also with NULL options) = SYNC_CODEC_UNSUPPORTED, the item
	                          stays pending. The three encoders passed `rra-write pim-selftest` on a
	                          Jornada 720 (2026-12-20); pushing stays an explicit opt-in:
	                          docs/architecture/PIM.md. */
} sync_codec_options_t;

/* The UID property of a stored iCalendar (first VEVENT/VTODO) or vCard body, copied unescaped into
 * out. False when there is none. The store's own uid is the item's identity (a CalDAV client's
 * resource name); the UID *inside* the text is what the client knows the object by and must not
 * change when the device edits the object, so a re-decode carries the previous one forward. */
bool sync_codec_text_uid(const uint8_t *body, size_t length, char *out, size_t size);

/* A decoded form plus the memory that backs it. `decoded` is what goes to
 * syncd_store_sync_put; it is only meaningful when `have` is true. */
typedef struct {
	bool have;
	store_decoded_t decoded;
	char path[1024];
	char summary[256];
	char *body;     /* owned (PIM text); NULL for files, whose content stays in the raw payload */
	char *warnings; /* owned */
} sync_decoded_t;

/* Never fails outright: a payload that does not decode gives `have` = true
 * with status STORE_DECODE_FAILED and the reason in warnings (the raw payload
 * is still stored), and a kind without a decoder gives `have` = false. */
void sync_codec_decode(store_kind_t kind, const uint8_t *payload, size_t length, const sync_codec_options_t *options,
	sync_decoded_t *out);
void sync_decoded_free(sync_decoded_t *d);

/*
 * Builds the device payload for `item`. `body` is the item's decoded content
 * (file bytes, vCard or iCalendar text). `previous` is the raw payload the
 * device last held for the item, or NULL for an item the device never had:
 * a PIM encoder must start from it so properties it does not understand
 * survive. *payload is malloc'd. `why` receives a short reason on failure.
 */
sync_codec_status_t sync_codec_encode(store_kind_t kind, const store_item_info_t *item, const uint8_t *body,
	size_t body_length, const uint8_t *previous, size_t previous_length, const sync_codec_options_t *options,
	uint8_t **payload, size_t *length, char *why, size_t why_size);

#endif /* SYNCD_SYNC_CODEC_H */
