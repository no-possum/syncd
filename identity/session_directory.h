/* SPDX-License-Identifier: MIT */
/*
 * session_directory.h — the in-process table of LIVE device sessions.
 *
 * device_registry.h remembers every device that has ever connected (on disk);
 * this is the complement: what is connected right now, in memory, so that the
 * control socket can answer "syncd status" and so that a session thread that
 * is stuck at a password challenge can be handed a password by
 * "syncd password provide" (the gap documented in syncd/main.c's header:
 * a daemon session has no terminal to prompt on).
 *
 * One entry per session, keyed by the session id syncd already uses
 * everywhere (the tty path today; any transport-neutral session id works, the
 * key is an opaque string). Thread-safe: session threads publish/remove, the
 * control-socket thread reads and offers passwords.
 *
 * The device password is NOT stored here. A password offered through
 * session_directory_offer_password() lives in the entry only until the
 * session thread takes it, and is zeroed on take, on timeout and on remove.
 */
#ifndef SYNCD_SESSION_DIRECTORY_H
#define SYNCD_SESSION_DIRECTORY_H

#include "device_registry.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

#define SESSION_DIRECTORY_MAX 16
#define SESSION_PASSWORD_MAX 128

typedef enum {
	SESSION_STATE_NEED_PASSWORD = 0, /* DCCM handshake done, device is locked, waiting for a password */
	SESSION_STATE_READY = 1,         /* connected (and authenticated if it needed to be) */
} session_state_t;

const char *session_state_str(session_state_t state);

typedef struct {
	char id[128];            /* session key (tty path today) */
	char device_name[128];
	char model_name[128];
	char pseudo_guid[39];
	char local_ip[32];
	char remote_ip[32];
	uint32_t current_partner_id; /* as the device reported it in the DCCM info packet */
	uint8_t pw_key;          /* XOR key from the DCCM challenge; 0 = device has no password */
	session_state_t state;
	time_t since;            /* when the entry entered `state` */
} session_entry_t;

/* Creates or replaces the entry with entry->id. `since` is stamped here.
 * Returns false only if the table is full or the id is empty. */
bool session_directory_publish(const session_entry_t *entry);

/* Convenience for the session thread: builds the entry from a resolved
 * profile. Any string argument may be NULL. */
bool session_directory_publish_profile(const char *id, const device_profile_t *profile, const char *local_ip,
	const char *remote_ip, uint8_t pw_key, session_state_t state);

/* Removes the entry (and wipes any password still pending for it). Safe if
 * there is no such entry. */
void session_directory_remove(const char *id);

/* Copies up to `max` live entries into `out`; returns the count. */
int session_directory_snapshot(session_entry_t *out, int max);

/* Finds one entry by selector: a session id, or a device name (case-
 * insensitive). selector NULL/"" matches only if exactly one entry exists
 * (with `only_state` >= 0: exactly one entry in that state). Returns 1 and
 * fills *out on a unique match, 0 if nothing matches, -1 if ambiguous. */
int session_directory_find(const char *selector, int only_state, session_entry_t *out);

/* ---- password hand-off (control socket -> session thread) ---- */

typedef enum {
	SESSION_PW_ACCEPTED = 0,   /* the device accepted it */
	SESSION_PW_REJECTED,       /* the device said no; the session is still waiting */
	SESSION_PW_NO_SESSION,     /* nothing is waiting for a password (or selector matched nothing) */
	SESSION_PW_AMBIGUOUS,      /* several sessions are waiting; name one */
	SESSION_PW_BUSY,           /* another password is already being tried for that session */
	SESSION_PW_TIMEOUT,        /* the session thread did not report a result in time */
	SESSION_PW_FAILED,         /* I/O error talking to the device; the session is going away */
} session_pw_result_t;

const char *session_pw_result_str(session_pw_result_t r);

/* Control-socket side: offers `password` to the session selected by
 * `selector` (as session_directory_find, restricted to NEED_PASSWORD) and
 * waits up to timeout_ms for the session thread's verdict. */
session_pw_result_t session_directory_offer_password(const char *selector, const char *password, int timeout_ms);

/* Session-thread side: if a password has been offered for `id`, moves it
 * into `out` (wiping the directory's copy) and returns true. */
bool session_directory_take_password(const char *id, char *out, size_t out_size);

/* Session-thread side: reports the verdict for the password just taken,
 * waking the offerer. `result` is ACCEPTED, REJECTED or FAILED. */
void session_directory_password_verdict(const char *id, session_pw_result_t result);

#endif /* SYNCD_SESSION_DIRECTORY_H */
