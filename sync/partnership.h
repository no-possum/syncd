/* SPDX-License-Identifier: MIT */
/*
 * partnership.h — device partnerships, the way the desktop side of
 * ActiveSync 3.x managed them for a Windows CE 3.0 (RAPI1) device.
 *
 * What a partnership is on the device (all under HKEY_LOCAL_MACHINE):
 *
 *   Software\Microsoft\Windows CE Services\Partners
 *       PCur   REG_DWORD   index (1 or 2) of the partner in use
 *   Software\Microsoft\Windows CE Services\Partners\P1   (and \P2)
 *       PId    REG_DWORD   partner id; 0 = slot empty
 *       PName  REG_SZ      the desktop computer's name
 *
 * Evidence:
 *   [ROM]  The key path, the "Partners\P%d" format string and the value names
 *          PName / PId / PCur are string constants in the Jornada 720 ROM's
 *          \Windows\repllog.exe (the device-side ActiveSync agent).
 *   [SRC]  Types, the two-slot limit, "PId 0 = empty" and the create/clear
 *          sequences are from librra 0.14 lib/matchmaker.c (the pre-WM5
 *          implementation); sync-engine's pshipmgr.py reads the same keys.
 *   [HW]   2026-12-18, Jornada 720: PCur and P1 read correctly (id matched the
 *          partner id the device reports over DCCM and RRA). A value that is
 *          missing (PId in a never-used P2) is reported by the device as
 *          status 87 (ERROR_INVALID_PARAMETER), not 2; see partnership.c.
 *   [UNVERIFIED on hardware] everything this module WRITES, and what the
 *          device's ActiveSync UI shows afterwards.
 *
 * Destructive behaviour: clearing a slot follows librra — PId := 0 and
 * PName := "" — and never deletes a key or value (registry_ops.h's delete
 * policy is not requested anywhere in this module). Creating only ever fills
 * an EMPTY slot; a slot that holds another computer's partnership is never
 * overwritten.
 *
 * Every write is a verified write (set, read back, compare bytes).
 *
 * The registry is reached through a small backend vtable so the logic can be
 * unit-tested against an in-memory registry; partnership_rapi_backend() is
 * the real one, on top of rapi/ops/registry_ops.h.
 */
#ifndef SYNCD_PARTNERSHIP_H
#define SYNCD_PARTNERSHIP_H

#include "../rapi/session/rapi_session.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define PARTNERSHIP_KEY_PARTNERS "Software\\Microsoft\\Windows CE Services\\Partners"
#define PARTNERSHIP_VALUE_CURRENT "PCur"
#define PARTNERSHIP_VALUE_ID "PId"
#define PARTNERSHIP_VALUE_NAME "PName"
#define PARTNERSHIP_SLOTS 2
#define PARTNERSHIP_NAME_MAX 64

/* Backend results. */
#define PREG_OK 0
#define PREG_NOT_FOUND 1   /* key or value does not exist */
#define PREG_ERROR (-1)    /* anything else; backend->describe() says what */

typedef struct partnership_backend {
	void *ctx;
	/* `key` is a path under HKLM. Reads never create anything. */
	int (*get_dword)(void *ctx, const char *key, const char *value, uint32_t *out);
	int (*get_string)(void *ctx, const char *key, const char *value, char *out, size_t out_size);
	/* Writes create the key if it is missing and must verify by read-back. */
	int (*set_dword)(void *ctx, const char *key, const char *value, uint32_t v);
	int (*set_string)(void *ctx, const char *key, const char *value, const char *v);
	/* Human-readable text for the last PREG_ERROR. May be NULL. */
	const char *(*describe)(void *ctx);
} partnership_backend_t;

typedef struct {
	bool key_present;   /* the P<n> key (or at least one of its values) exists */
	uint32_t id;        /* 0 = empty */
	char name[PARTNERSHIP_NAME_MAX];
} partnership_slot_t;

typedef struct {
	bool current_known;            /* PCur exists */
	uint32_t current;              /* PCur as stored (normally 1 or 2) */
	partnership_slot_t slot[PARTNERSHIP_SLOTS + 1]; /* 1-based; [0] unused */
} partnership_table_t;

typedef enum {
	PARTNERSHIP_OK = 0,
	PARTNERSHIP_ERR_ARGS,
	PARTNERSHIP_ERR_REGISTRY,     /* a registry call failed; see partnership_last_error() */
	PARTNERSHIP_ERR_SLOT_IN_USE,  /* asked for a specific slot that holds a partnership */
	PARTNERSHIP_ERR_NO_FREE_SLOT, /* both slots hold partnerships */
	PARTNERSHIP_ERR_SLOT_EMPTY,   /* use/delete on an empty slot */
	PARTNERSHIP_ERR_RANDOM,       /* could not get random bytes for a new id */
} partnership_status_t;

const char *partnership_status_str(partnership_status_t s);

/* Reads PCur and both slots. A device that has never had a partnership (no
 * Partners key at all) reads as two empty slots, not as an error. */
partnership_status_t partnership_read(const partnership_backend_t *be, partnership_table_t *out);

/* 1 or 2 if a slot is free, 0 if not. Slot 1 is preferred. */
int partnership_first_free_slot(const partnership_table_t *t);

/* Slot whose id equals `id` (id != 0), else 0. */
int partnership_find_id(const partnership_table_t *t, uint32_t id);

/* True if `id` may be used as a new partner id: not 0, not 0xffffffff, not in
 * the table, and not rejected by `taken` (optional: ids this host already has
 * on record for other partnerships). */
typedef bool (*partnership_id_taken_fn)(uint32_t id, void *user);

/*
 * Creates a partnership in `slot` (1 or 2), or in the first free slot when
 * slot == 0, then makes it current (PCur := slot), as librra's
 * rra_matchmaker_create_partnership() does. `name` is the computer name to
 * store (truncated to what a CE "PName" can reasonably hold: 15 characters is
 * the NetBIOS limit ActiveSync used; longer names are sent as given, up to
 * PARTNERSHIP_NAME_MAX-1 — [UNVERIFIED] whether the device UI copes).
 * Write order: PId, PName, PCur. If a later write fails the earlier ones are
 * NOT rolled back (a rollback is itself a write that can fail); the caller
 * should re-read and report.
 */
partnership_status_t partnership_create(const partnership_backend_t *be, int slot, const char *name,
	partnership_id_taken_fn taken, void *taken_user, int *out_slot, uint32_t *out_id);

/* PCur := slot. Refuses an empty slot. */
partnership_status_t partnership_set_current(const partnership_backend_t *be, int slot);

/* PId := 0, PName := "". *out_old_id (may be NULL) gets the id that was
 * there. Refuses an already-empty slot unless `force` (force re-zeroes a slot
 * whose values are missing or inconsistent). PCur is left alone. */
partnership_status_t partnership_clear(const partnership_backend_t *be, int slot, bool force, uint32_t *out_old_id);

/* Text of the backend's last failure, or "". */
const char *partnership_last_error(const partnership_backend_t *be);

/* The short host name ActiveSync-style: gethostname() up to the first '.'. */
void partnership_default_host_name(char *out, size_t out_size);

/* The real backend. `storage` must outlive `*out`. */
typedef struct {
	rapi_session_t *session;
	char error[200];
	int missing_reported_as_87; /* value queries the device answered with status 87, read as "no such value" */
} partnership_rapi_ctx_t;
void partnership_rapi_backend(rapi_session_t *session, partnership_rapi_ctx_t *storage, partnership_backend_t *out);

#endif /* SYNCD_PARTNERSHIP_H */
