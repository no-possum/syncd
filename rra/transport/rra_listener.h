/* SPDX-License-Identifier: MIT */
/*
 * rra_listener.h — the host-side TCP listener the device connects BACK to.
 *
 * [V librra rrac.c rrac_connect()] The host listens on its PPP-local address,
 * port 5678, BEFORE CeStartReplication is invoked over RAPI; the device then
 * opens two connections: the first accepted is the command channel, the second
 * the data channel. This module knows nothing about RAPI: the caller opens the
 * listener, triggers replication however it likes, then calls accept_pair.
 *
 * Differences from librra, all deliberate: both accepts have a deadline (the
 * original blocks forever), the listener binds one explicit address rather
 * than whatever the RAPI socket used, and connections from any address other
 * than the expected device are closed and counted instead of being adopted.
 */
#ifndef SYNCD_RRA_LISTENER_H
#define SYNCD_RRA_LISTENER_H

#include "../rra_status.h"

#include <stdbool.h>
#include <stdint.h>

typedef struct rra_listener rra_listener_t;

typedef struct {
	bool command_accepted;      /* true even when the pair then failed for want of a data channel */
	bool data_accepted;
	unsigned rejected_peers;    /* connections closed because of their source address */
	char last_rejected_ip[46];
	char peer_ip[46];
	uint16_t command_peer_port;
	uint16_t data_peer_port;
	int elapsed_ms;
} rra_accept_info_t;

/* Binds and listens on local_ip:port (IPv4 dotted quad; port 0 = RRA_PORT).
 * When this returns RRA_OK the socket is already queueing connections, so the
 * caller may trigger the device immediately. RRA_ERR_BIND with *out_errno
 * (may be NULL) on failure; RRA_ERR_ARG for an unparsable address. */
rra_status_t rra_listener_open(const char *local_ip, uint16_t port, rra_listener_t **out, int *out_errno);

/* The port actually bound (useful when a test asked for an ephemeral one via
 * rra_listener_open_ephemeral). */
uint16_t rra_listener_port(const rra_listener_t *l);

/* Test helper: like rra_listener_open but lets the kernel choose the port. */
rra_status_t rra_listener_open_ephemeral(const char *local_ip, rra_listener_t **out);

/*
 * Accepts the command channel, then the data channel, both from
 * `expected_peer_ip` (required), within one overall `timeout_ms`.
 * On RRA_OK the caller owns both fds. On any failure both are closed and set
 * to -1; RRA_ERR_TIMEOUT with info->command_accepted tells "device connected
 * once but never opened the data channel" apart from "nothing connected".
 * `info` may be NULL.
 */
rra_status_t rra_listener_accept_pair(rra_listener_t *l, const char *expected_peer_ip, int timeout_ms,
	int *out_cmd_fd, int *out_data_fd, rra_accept_info_t *info);

void rra_listener_close(rra_listener_t *l);

#endif /* SYNCD_RRA_LISTENER_H */
