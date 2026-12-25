/* SPDX-License-Identifier: MIT */
/*
 * provider.h — what a connectivity provider is.
 *
 * A provider establishes ONE kind of physical/logical link to a device and
 * reports it as a syncd_connection_t. It does not implement DCCM, RAPI, RRA,
 * identity or NAT: those consume the connection it produces.
 *
 * Contract:
 *   open()       starts the link (spawns pppd, opens an IrCOMM tty, ...) and
 *                returns once it has survived its initial grace period.
 *                Fills `out` (type, provider_id, adapter_id, tty_path and the
 *                addresses it is configuring) but NOT has_ip.
 *   wait_ready() blocks (bounded) until the link is genuinely usable, then
 *                sets interface_name and has_ip. Must return early if the link
 *                dies while waiting.
 *   is_alive()   non-blocking health check.
 *   close()      tears the link down, releases provider_context, and is safe
 *                to call after the link has already died.
 *
 * Providers are normally driven through connectivity/manager/
 * connectivity_manager.h, which owns selection, address leasing, readiness,
 * teardown ordering and duplicate-session protection around these calls.
 *
 * `ctx` is whatever the provider was registered with (its configuration);
 * providers must not retain pointers into it past a call unless they copy.
 */
#ifndef SYNCD_PROVIDER_H
#define SYNCD_PROVIDER_H

#include "../connection.h"

#include <stdbool.h>

typedef enum {
	CONNECTIVITY_OPEN_OK = 0,
	CONNECTIVITY_OPEN_BAD_TARGET,
	CONNECTIVITY_OPEN_SPAWN_FAILED,
	CONNECTIVITY_OPEN_EXITED_EARLY,
} connectivity_open_result_t;

/* Capability flags: let the manager reason about a provider without knowing it. */
#define CONNECTIVITY_CAP_HAS_TTY              (1u << 0)
#define CONNECTIVITY_CAP_PPP_LINK             (1u << 1) /* link is PPP run by ppp_session */
#define CONNECTIVITY_CAP_NEEDS_CONNECT_HELPER (1u << 2) /* legacy CLIENT/CLIENTSERVER handshake */
#define CONNECTIVITY_CAP_NATIVE_NETDEV        (1u << 3) /* exposes a netdev directly (IrLAN-style) */

typedef struct {
	const char *adapter_id;  /* optional, informational */
	const char *device_path; /* tty or device node, when the provider uses one */
	const char *link_name;   /* optional label for the link (pppd "linkname") */
	/* Optional address pair chosen by the network manager's address allocator
	 * (Phase 2). Both or neither. When absent, a provider falls back to its
	 * own legacy scheme. */
	const char *local_ip;
	const char *remote_ip;
} connectivity_target_t;

typedef struct connectivity_provider_ops {
	const char *name;
	syncd_transport_type_t transport;
	unsigned capabilities;
	connectivity_open_result_t (*open)(void *ctx, const connectivity_target_t *target, syncd_connection_t *out);
	bool (*wait_ready)(void *ctx, syncd_connection_t *conn, int timeout_seconds);
	bool (*is_alive)(void *ctx, syncd_connection_t *conn);
	void (*close)(void *ctx, syncd_connection_t *conn);

	/* Optional (may be NULL), added in Phase 3 for the connectivity manager.
	 *
	 * address_slot_hint(): the provider's preferred address-allocator slot
	 * for this target, or -1 for none. Only the legacy addressing profile
	 * honours it (usb-serial: the tty number, so ttyUSB0 keeps .1/.129).
	 *
	 * process_id(): pid of the helper process carrying the link (pppd), or
	 * -1 when there is none. Diagnostics only. */
	int (*address_slot_hint)(void *ctx, const connectivity_target_t *target);
	long (*process_id)(void *ctx, const syncd_connection_t *conn);
} connectivity_provider_ops_t;

typedef struct {
	const connectivity_provider_ops_t *ops;
	void *context;
} connectivity_provider_t;

#endif
