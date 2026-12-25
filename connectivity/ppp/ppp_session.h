/* SPDX-License-Identifier: MIT */
/*
 * ppp_session.h — the transport-agnostic PPP process manager.
 *
 * Owns exactly what is common to every PPP-over-something link: spawn pppd as
 * a direct child (so the daemon owns its lifecycle), bounded grace-period
 * check, health query, bounded SIGTERM->SIGKILL teardown, readiness
 * detection, and discovery of which netdev the link ended up on.
 *
 * It knows nothing about USB, TTY numbering, address schemes or the legacy
 * CLIENT/CLIENTSERVER handshake: callers hand it a fully-resolved ppp_config_t
 * (the USB-serial provider builds one from a tty; an IrCOMM provider will
 * build a different one). Static pppd options belong in a peers file named by
 * peer_name — see transport/ppp/syncd.peers.in for why privileged
 * options (noauth, connect) must live there.
 *
 * Argument order on the pppd command line, when each field is set:
 *   <pppd> <device> <speed> <local>:<remote> ms-dns <dns> linkname <name>
 *   call <peer> <extra...>
 * (identical to the previously hardware-proven ppp_link_open() invocation).
 */
#ifndef SYNCD_PPP_SESSION_H
#define SYNCD_PPP_SESSION_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#define PPP_SESSION_PROBE_PORT 990 /* the original's bind-probe port */

typedef struct ppp_session ppp_session_t;

typedef enum {
	PPP_SESSION_OK = 0,
	PPP_SESSION_BAD_CONFIG,
	PPP_SESSION_SPAWN_FAILED,
	PPP_SESSION_EXITED_EARLY,
} ppp_session_result_t;

typedef struct {
	const char *pppd_path;            /* NULL -> "pppd" via $PATH */
	const char *device_path;          /* NULL for channels with no tty argument */
	const char *speed;                /* e.g. "115200"; NULL to omit */
	const char *local_ip;             /* both or neither of local_ip/remote_ip */
	const char *remote_ip;
	const char *dns_ip;               /* "ms-dns <ip>" if set (the IPCP DNS hand-off) */
	const char *link_name;            /* "linkname <name>" if set */
	const char *peer_name;            /* "call <peer>" if set */
	const char *const *extra_args;    /* NULL-terminated, appended last */
	int grace_period_seconds;         /* pppd must still be running after this */
} ppp_config_t;

ppp_session_result_t ppp_session_open(const ppp_config_t *config, ppp_session_t **out_session);

/* Waits (bounded) until local_ip is bindable — IPCP finished and the kernel
 * installed the address — then resolves the netdev name. Returns false on
 * timeout OR as soon as pppd is seen to have exited (the original would keep
 * polling a dead link for the full timeout). */
bool ppp_session_wait_ready(ppp_session_t *session, int timeout_seconds);
bool ppp_session_wait_ready_at(ppp_session_t *session, uint16_t port, int timeout_seconds);

/* Session-less form of the bind probe (what ppp_link_wait_for_address_at did). */
bool ppp_session_wait_for_address_at(const char *ip, uint16_t port, int timeout_seconds);

/* Finds the IPv4 interface carrying exactly `ip` (getifaddrs). */
bool ppp_session_resolve_interface(const char *ip, char *out_name, size_t out_size);

bool ppp_session_is_alive(ppp_session_t *session);
const char *ppp_session_local_ip(const ppp_session_t *session);
const char *ppp_session_remote_ip(const ppp_session_t *session);
const char *ppp_session_interface(const ppp_session_t *session); /* "" until ready */
pid_t ppp_session_pid(const ppp_session_t *session);

/* SIGTERM, bounded wait, escalate to SIGKILL; never signals a reaped pid. Frees the session. */
void ppp_session_close(ppp_session_t *session);

#endif
