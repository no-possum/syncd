/* SPDX-License-Identifier: MIT */
/*
 * control_server.h — the QUERY half of syncd's control socket.
 *
 * The control socket (udev/syncd_control_socket.h) used to carry only the two
 * one-way notifications from the udev shim, "ATTACH <devpath> <devname>" and
 * "REMOVE <devpath>", which get no reply. This module adds request/reply
 * verbs for the `syncd <command>` CLI on the same socket, without changing
 * those two:
 *
 *   PING                      -> "OK"
 *   STATUS                    -> "daemon ...", one "session ..." line per live
 *                                session, then "OK"
 *   PASSWORD <sel> <pw>       -> "OK accepted" | "ERR <reason>"
 *                                (<sel> and <pw> are hex-encoded; <sel> is "-"
 *                                for "the only session that is waiting")
 *
 * Wire format: one request line, a reply of text lines, the LAST of which
 * starts with "OK" or "ERR". Reply fields are "key=value" separated by tabs.
 * The socket stays root-only (0600): STATUS exposes addresses and the
 * (non-secret) password XOR key, PASSWORD carries a secret.
 *
 * The device password never travels daemon -> client. The CLI reads it from
 * the device registry (same root-only trust as this socket) when it opens its
 * own RAPI session.
 */
#ifndef SYNCD_CONTROL_SERVER_H
#define SYNCD_CONTROL_SERVER_H

#include "../identity/device_registry.h"
#include "../transport/control/dccm_control.h"

#include <signal.h>
#include <stdbool.h>
#include <stddef.h>

#define CONTROL_PASSWORD_VERDICT_TIMEOUT_MS 20000

/*
 * If the request in `buf` (`len` bytes as read from the client, not yet
 * NUL/newline processed by the caller) is one of the query verbs above,
 * answers it on client_fd and returns true; the caller then just closes the
 * fd. Returns false, having written nothing and left `buf` untouched, for
 * anything else (ATTACH/REMOVE/unknown) so the caller's own handling runs.
 */
bool control_server_try_handle(int client_fd, const char *buf, size_t len, const char *profile_dir);

/*
 * Daemon-mode password wait, for a session whose DCCM connection is in
 * DCCM_STATE_AUTH_PENDING with no usable cached password. Publishes the
 * session as NEED_PASSWORD in the session directory and waits up to
 * timeout_seconds for `syncd password provide`. Each offered password is
 * tried on `conn`; a rejected one leaves the session waiting (up to
 * max_attempts). On success the password is cached in the registry (as the
 * interactive path does), `profile->cached_password` is filled for the caller,
 * and true is returned with the directory entry left in place for the caller
 * to republish as READY. On false (timeout, stop requested, I/O error, too
 * many wrong attempts) the directory entry has been removed.
 *
 * stop_a / stop_b: optional flags polled every 200 ms (the session's own stop
 * flag and the process-wide shutdown flag).
 *
 * [UNVERIFIED on hardware] how long a CE 3.0 device keeps the control
 * connection open while the host has not answered its password challenge.
 */
bool control_server_await_password(const char *session_id, dccm_control_conn_t *conn, device_profile_t *profile,
	const char *local_ip, const char *remote_ip, const char *profile_dir, int timeout_seconds, int max_attempts,
	const volatile sig_atomic_t *stop_a, const volatile sig_atomic_t *stop_b);

/*
 * One-shot mode (`syncd --tty/--scan`) has no control-socket loop. This starts
 * a small background thread serving ONLY the query verbs on `socket_path`, so
 * the CLI works there too. Refuses (returns false, changes nothing) if a live
 * daemon already answers on that path. control_server_stop_query_thread()
 * closes and unlinks the socket.
 */
bool control_server_start_query_thread(const char *socket_path, const char *profile_dir);
void control_server_stop_query_thread(void);

/* ---- helpers shared with the CLI and tests ---- */

/* Lower-case hex of `in` (any bytes of a C string). Returns false if it does not fit. */
bool control_hex_encode(const char *in, char *out, size_t out_size);
/* Inverse; rejects odd length, non-hex and embedded NUL. */
bool control_hex_decode(const char *in, char *out, size_t out_size);

#endif /* SYNCD_CONTROL_SERVER_H */
