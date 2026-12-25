/* SPDX-License-Identifier: MIT */
/*
 * dccm_control.h — the port-5679 "control connection" to a CE3/HPC2000-class
 * legacy-serial device (architecture doc §2.3/§4 transport/, informed by
 * RE findings §3 and §5 — this is Tier 2, source-confirmed-but-not-yet-
 * hardware-validated ground truth, not a guess).
 *
 * This is NOT the RAPI connection. It's a separate, lightweight protocol:
 * announce / device-info / auth / keepalive, entirely distinct from the
 * per-request port-990 RAPI session (rapi/, not yet built — Phase 3+).
 * See RE findings §3's "confirmed architectural conclusion" for why these
 * are modeled as separate concerns.
 *
 * Full sequence this module implements (RE findings §3, steps 4-9):
 *   4. Host sends one UDP byte (0x7f) to <device_ip>:DCCM_PORT —
 *      dccm_send_trigger() — but ONLY for RNDIS devices. Confirmed
 *      directly from source (synce-device-manager.c, Tier 1, correcting
 *      this module's earlier RE-findings-only assumption): the original
 *      only calls its equivalent trigger function "if (deventry->rndis)",
 *      explicitly logging that it is NOT triggering a connection
 *      otherwise. For the legacy/serial devices this project targets,
 *      completing the RAS/PPP dial-up is itself the trigger — do not call
 *      dccm_send_trigger() for that path; just have the listener ready
 *      (identity/session_orchestrator.c's send_trigger parameter defaults
 *      accordingly).
 *   5. Device dials back, TCP, to a host listener on DCCM_PORT — dccm_listener_create()
 *   6. Host reads a 4-byte LE header on the accepted connection and branches:
 *        header == 0                    -> empty keepalive, read again
 *        0x24 <= header < 512           -> an info packet of `header` bytes follows
 *        header >= 512                  -> this IS a password challenge; pw_key = header & 0xff
 *   7. Info packet -> dccm_device_info_t, parsed field-by-field (see .c for the
 *      exact byte layout; RE findings §3 step 7).
 *   8. If a password challenge was seen: caller must supply a password via
 *      dccm_control_conn_provide_password() before the connection is usable.
 *   9. Once connected: send a 4-byte magic ping (DCCM_PING_MAGIC) every
 *      DCCM_PING_INTERVAL_SEC; DCCM_MAX_MISSED_PINGS missed replies means the
 *      device is gone.
 *
 * What this module deliberately does NOT do: open the port-990 RAPI session
 * (RE findings §3 step 10 — that's transport "session/" territory once
 * rapi_session.* exists, Phase 3+), or drive pppd/serial setup (that's
 * transport/ppp — Phase 1, upstream of this).
 *
 * Not yet validated against the physical Jornada 728 — every numeric
 * constant and the info-packet layout below come from direct source reading
 * (synce-device-legacy.c, synce-device-internal.h, utils.c), not a captured
 * trace. Treat mismatches found during Phase 0/1 hardware testing as the
 * source of truth over this file, per the architecture doc's evidence
 * hierarchy.
 */
#ifndef SYNCD_DCCM_CONTROL_H
#define SYNCD_DCCM_CONTROL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

#define DCCM_PORT 5679
#define DCCM_MAX_PACKET_SIZE 512     /* header >= this means "password challenge", not "info packet length" */
#define DCCM_INFO_MIN_SIZE 0x24      /* below this, header==0 is the only other legal value (keepalive) */
#define DCCM_PING_MAGIC 0x12345678u
#define DCCM_PING_INTERVAL_SEC 5
#define DCCM_MAX_MISSED_PINGS 3
/* Pings with no echo before the device is declared gone. Hardware (two
 * tcpdump captures, Jornada 720) shows the device echoing every ping within
 * ~2 ms, so silence is meaningful — but a ping queued behind bulk PPP traffic
 * (115200 baud, ~11 KB/s) can be delayed by several seconds, so this is
 * deliberately much looser than the original's 3. */
#define DCCM_MAX_UNANSWERED_PINGS 6

typedef enum {
	DCCM_STATE_WAITING_HEADER,   /* about to read the next 4-byte control header */
	DCCM_STATE_GETTING_INFO,     /* header announced an info packet; reading its body */
	DCCM_STATE_GOT_INFO,         /* info parsed; pw_key tells us if auth is needed */
	DCCM_STATE_AUTH_PENDING,     /* pw_key != 0; waiting on dccm_control_conn_provide_password() */
	DCCM_STATE_CONNECTED,        /* usable: RequestConnection-equivalent may proceed */
	DCCM_STATE_ERROR,            /* protocol violation or I/O failure; connection is dead */
} dccm_state_t;

typedef enum {
	DCCM_STEP_PROGRESS,      /* made progress; state may have changed, call again if not terminal */
	DCCM_STEP_WOULD_BLOCK,   /* no data available right now; try again later (non-blocking mode only) */
	DCCM_STEP_NEED_PASSWORD, /* now in DCCM_STATE_AUTH_PENDING; caller must provide one */
	DCCM_STEP_CONNECTED,     /* now in DCCM_STATE_CONNECTED */
	DCCM_STEP_ERROR,         /* now in DCCM_STATE_ERROR; see errno / logs */
} dccm_step_result_t;

/* RE findings §3 step 7 — the info packet's parsed fields. String fields are
 * heap-allocated UTF-8, or NULL if the packet didn't carry that field. */
typedef struct {
	uint8_t os_major;
	uint8_t os_minor;
	uint16_t cpu_type;
	uint32_t current_partner_id;
	uint32_t second_partner_id;   /* unused downstream in the reference implementation */
	char *device_name;            /* UTF-8, owned */
	char *platform_name;          /* UTF-8, owned */
	char *model_name;             /* UTF-8, owned */
	/* No GUID field exists on pre-WM5 devices like the 728 (confirmed in
	 * synce-device-legacy.c's info parser). synth_guid is a locally
	 * formatted stand-in — literally the packet's first 16 bytes printed
	 * as a Microsoft-GUID-shaped string (see dccm_control.c's
	 * format_pseudo_guid(), a faithful port of the original's
	 * synce_guid_to_string()) — NOT a value the device reports and NOT
	 * cryptographically meaningful. Do not treat it as stable identity
	 * across a device rename or firmware update; see the architecture
	 * doc's three-tier identity model (transport / CE device / partnership)
	 * before using this for anything but a cache key. */
	char synth_guid[39]; /* "{XXXXXXXX-XXXX-XXXX-XXXX-XXXXXXXXXXXX}" + NUL */
} dccm_device_info_t;

typedef struct dccm_control_conn dccm_control_conn_t;

/* --- setup (RE findings §3 steps 4-5) --- */

/* Sends the single 0x7f trigger byte to device_ip:DCCM_PORT over UDP.
 *
 * RNDIS devices only — see the file header's step 4 note. For the legacy
 * devices this project targets, do not call this at all; the CE side
 * connects back on its own once its PPP link is up. Kept as a primitive
 * here (rather than deleted) since a future RNDIS transport path would
 * still need it, and because it's a faithful, useful building block for
 * anyone extending this beyond the legacy path this project currently
 * targets.
 *
 * Prerequisite if it IS used: a dccm listener (below) must already be
 * accepting, or the device's callback connection will simply be refused. */
bool dccm_send_trigger(const char *device_ip);

/*
 * Creates and binds a TCP listening socket on DCCM_PORT.
 *
 * `bind_ip`: NULL binds to all interfaces (INADDR_ANY) — convenient for a
 * single shared listener serving multiple devices via
 * dccm_listener_accept_from()'s peer filtering (this project's current
 * approach). Passing a specific dotted-quad address instead binds only to
 * that address, matching the original's actual per-device listener model
 * confirmed in synce-device-manager.c/utils.c's synce_create_socket()
 * (one listener pair per device, bound to that device's ppp-assigned
 * local_ip) — useful once multiple simultaneous devices need listeners
 * that can't be confused with each other even before a connection is
 * accepted.
 *
 * Returns the listening fd, or -1 on failure. Caller accept()s on it and
 * passes the accepted fd to dccm_control_conn_new(). */
int dccm_listener_create(const char *bind_ip);

/*
 * Accepts the next connection on `listener_fd` whose peer IP matches
 * `expected_remote_ip` (a dotted-quad string), waiting up to
 * `timeout_seconds` total via poll(). Any connection from a DIFFERENT peer
 * is accepted and immediately closed (logged, not silently dropped) rather
 * than left to accumulate — with only one candidate device connecting at a
 * time this shouldn't happen, but a stray or unexpected connection
 * shouldn't be able to wedge the listener either.
 *
 * This exists because a single listener is meant to be shared across
 * however many devices might be brought up over the connection's lifetime
 * (transport/control doesn't own per-device listener setup) — the
 * accept-and-filter step is what lets the identity-resolution layer
 * (identity/session_orchestrator.h, not part of this module) know which
 * inbound connection actually belongs to the device it just triggered,
 * rather than assuming the very next accept() must be it.
 *
 * Returns the accepted, filtered fd on success, or -1 on timeout or error
 * (indistinguishable to the caller — check logs for which one).
 */
int dccm_listener_accept_from(int listener_fd, const char *expected_remote_ip, int timeout_seconds);

/* --- connection lifecycle --- */

/* Takes ownership of an already-accepted fd (from accept() on the listener
 * above). Does not close it on failure paths — dccm_control_conn_free()
 * always closes it. */
dccm_control_conn_t *dccm_control_conn_new(int accepted_fd);
void dccm_control_conn_free(dccm_control_conn_t *conn);

dccm_state_t dccm_control_conn_state(const dccm_control_conn_t *conn);

/* Returns a pointer owned by conn (valid only in DCCM_STATE_GOT_INFO or
 * later, until the conn is freed). NULL before that. */
const dccm_device_info_t *dccm_control_conn_info(const dccm_control_conn_t *conn);

/* True if step 6's header indicated a password challenge (pw_key != 0).
 * Only meaningful from DCCM_STATE_GOT_INFO onward. */
bool dccm_control_conn_needs_password(const dccm_control_conn_t *conn);

/* Advances the state machine by reading and processing whatever is
 * available on the connection's fd right now. `timeout_seconds` bounds how
 * long to wait for the next byte via poll() (pass 0 to poll without
 * blocking, for use inside an external event loop; Phase 6's daemon owns
 * that loop — this function doesn't run one itself). Call repeatedly (e.g.
 * once the fd is readable) until it returns DCCM_STEP_CONNECTED,
 * DCCM_STEP_NEED_PASSWORD, or DCCM_STEP_ERROR. */
dccm_step_result_t dccm_control_conn_step(dccm_control_conn_t *conn, int timeout_seconds);

/* Encodes and sends `ascii_password` (RE findings §5 item 1: UTF-16LE XORed
 * against pw_key, sent as [u16 LE size][XORed bytes]), then reads the 2-byte
 * LE boolean reply. On success, *out_correct reports whether the device
 * accepted it; if not correct, state returns to DCCM_STATE_AUTH_PENDING for
 * a retry (matching RE findings §3 step 8). The password is cached in `conn`
 * on success, for reuse when a port-990 RAPI session later needs to repeat
 * this check (RE findings §5 item 2 — a SEPARATE 1-byte-reply exchange this
 * module does not perform; that belongs to transport/session, Phase 3+). */
bool dccm_control_conn_provide_password(dccm_control_conn_t *conn, const char *ascii_password, bool *out_correct);

/* Returns the password most recently accepted by provide_password(), or
 * NULL if none has been. Needed by the future session layer to repeat the
 * port-990 check (RE findings §5 item 2) without re-prompting the user. */
const char *dccm_control_conn_cached_password(const dccm_control_conn_t *conn);

/* Returns the XOR key learned from step 6's password-challenge header (see
 * dccm_control_conn_needs_password()), or 0 if no challenge was ever seen
 * on this connection. RE findings §5 item 2: the port-990 RAPI session's
 * own password check (rapi_session.h's rapi_session_open()) reuses this
 * SAME key, not a separately negotiated one — this getter is what lets a
 * caller open that session correctly without re-deriving the key itself. */
uint8_t dccm_control_conn_pw_key(const dccm_control_conn_t *conn);

/* --- keepalive (RE findings §3 step 9) --- */

/* Sends a DCCM_PING_MAGIC ping if DCCM_PING_INTERVAL_SEC has elapsed since
 * the last one. Safe to call frequently (e.g. once per event-loop tick);
 * it's a no-op if not yet due. Returns false only on I/O failure. */
bool dccm_control_conn_maybe_ping(dccm_control_conn_t *conn);

/* Call after observing no reply activity for a while (the reference
 * implementation ties this to missed replies to its own pings, not a
 * separate response payload — the "reply" is just any further readable
 * traffic on the connection, most commonly the next keepalive-or-header
 * byte). Returns true if DCCM_MAX_MISSED_PINGS has been exceeded and the
 * connection should be considered dead. */
bool dccm_control_conn_ping_timed_out(const dccm_control_conn_t *conn);

/* The device closed the control connection (EOF/HUP seen while draining
 * replies). Only detected while maybe_ping() is being called. */
bool dccm_control_conn_peer_closed(const dccm_control_conn_t *conn);

/* Counters for diagnostics: pings sent, echoes received, and pings currently
 * awaiting an echo. "Control link healthy but RAPI refused" is the signature
 * of the device-side RAPI listener being down. */
unsigned dccm_control_conn_pings_sent(const dccm_control_conn_t *conn);
unsigned dccm_control_conn_ping_replies(const dccm_control_conn_t *conn);
int dccm_control_conn_unanswered_pings(const dccm_control_conn_t *conn);

#endif /* SYNCD_DCCM_CONTROL_H */
