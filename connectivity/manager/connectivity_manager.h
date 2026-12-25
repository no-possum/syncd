/* SPDX-License-Identifier: MIT */
/*
 * connectivity_manager.h — the owner of provider selection and of every
 * device link's lifecycle (networking guide §3.1, §6, Phase 3).
 *
 * Before Phase 3 syncd/main.c did all of this inline for one transport:
 * lease an address pair, start pppd, wait for IPCP, register the interface
 * with the network manager, and undo it all in the right order. That
 * sequence now lives here, behind an interface that never mentions a tty:
 *
 *     candidate  --select-->  provider  --open-->  link  --wait_ready-->
 *     ready link (a syncd_connection_t)  --[device session runs]-->  close
 *
 * The manager does not implement PPP, DCCM, RAPI or identity. It drives
 * providers (connectivity/providers/provider.h), asks the network manager
 * (connectivity/network/network_manager.h) for addresses and network
 * services, and hands the resulting syncd_connection_t to the device-session
 * machinery (syncd/device_session.h -> identity/session_orchestrator.h).
 *
 * What it owns, per link:
 *   - the address lease (acquired before open, released after close)
 *   - the provider connection (open / wait_ready / is_alive / close)
 *   - the network-manager registration (only after the caller says the
 *     device is authenticated — connectivity_manager_network_up())
 *   - the device-identity claim used for duplicate-session protection
 *
 * Teardown order in connectivity_manager_close() is fixed, and is the one
 * that Phase 2 validated on hardware: network services down (while the
 * interface still exists), then the provider link, then the address lease.
 *
 * Duplicate protection (guide §6.4). Two layers:
 *   1. Adapter level: a second open() for a device path / adapter that
 *      already has a live link is refused (CONNECTIVITY_CONNECT_BUSY).
 *   2. Device level: after identity resolution the session calls
 *      connectivity_manager_claim_device() with the resolved identity. If
 *      another HEALTHY link already holds that identity the claim is refused
 *      and the existing connection is preserved (policy items 1 and 4: never
 *      switch transports under a running session). The refused link is
 *      remembered on the holder as its "alternative transport". If the
 *      holder is dead or already closing, the caller is told to wait for its
 *      teardown (policy item 5) and may take the claim over afterwards.
 *   "Prefer USB over IrDA" (item 2) is expressed in provider selection:
 *   providers are tried in registration order, and usb-serial is registered
 *   first. There is no automatic handover (not a 1.0 requirement).
 *
 * Thread-safe: one internal mutex guards the link table. A link itself is
 * driven by the one thread that opened it; only the claim/snapshot paths
 * look at other threads' links, and they do so under the mutex against
 * links that are not yet marked closing.
 *
 * The provider registry underneath (provider_registry.h) is process-global,
 * so use one manager per process.
 */
#ifndef SYNCD_CONNECTIVITY_MANAGER_H
#define SYNCD_CONNECTIVITY_MANAGER_H

#include "../connection.h"
#include "../network/network_manager.h"
#include "../providers/provider.h"

#include <stdbool.h>
#include <stddef.h>

#define CONNECTIVITY_MANAGER_MAX_LINKS 32
#define CONNECTIVITY_DEVICE_ID_MAX 192
#define CONNECTIVITY_DEFAULT_LINK_NAME "syncd"

typedef struct connectivity_manager connectivity_manager_t;
typedef struct connectivity_link connectivity_link_t;

/* Something that might be a device: what a hotplug event, a scan or a
 * command line knows before any link exists. Strings are copied. */
typedef struct {
	syncd_transport_type_t transport; /* SYNCD_TRANSPORT_UNKNOWN: let the manager pick */
	const char *provider;             /* optional: force a provider by registry name */
	const char *adapter_id;           /* optional: physical adapter (udev DEVPATH, ...) */
	const char *device_path;          /* tty or device node, when the transport has one */
	const char *link_name;            /* optional pppd linkname; NULL -> CONNECTIVITY_DEFAULT_LINK_NAME */
} connectivity_candidate_t;

typedef enum {
	CONNECTIVITY_CONNECT_OK = 0,
	CONNECTIVITY_CONNECT_NO_PROVIDER,   /* nothing registered can carry this candidate */
	CONNECTIVITY_CONNECT_BUSY,          /* this adapter/device path already has a live link */
	CONNECTIVITY_CONNECT_OPEN_FAILED,   /* the provider could not start the link */
	CONNECTIVITY_CONNECT_ERROR,         /* bad arguments, table full, out of memory */
} connectivity_connect_result_t;

typedef enum {
	CONNECTIVITY_LINK_OPENING = 0, /* provider started, readiness not yet confirmed */
	CONNECTIVITY_LINK_READY,       /* wait_ready succeeded: addresses installed */
	CONNECTIVITY_LINK_CLOSING,     /* teardown in progress */
} connectivity_link_state_t;

typedef enum {
	CONNECTIVITY_CLAIM_OK = 0,          /* this link now holds the device identity */
	CONNECTIVITY_CLAIM_DUPLICATE,       /* a healthy link already holds it: keep that one */
	CONNECTIVITY_CLAIM_HOLDER_CLOSING,  /* the holder is dead/closing: retry shortly */
	CONNECTIVITY_CLAIM_ERROR,
} connectivity_claim_result_t;

/* Read-only view of one link, for diagnostics and for explaining a refused claim. */
typedef struct {
	char key[128];                 /* session key: device path, else adapter id */
	syncd_connection_t connection; /* provider_context is cleared in snapshots */
	connectivity_link_state_t state;
	bool network_registered;
	char device_id[CONNECTIVITY_DEVICE_ID_MAX]; /* "" until claimed */
	char device_name[128];
	char alternative[96];          /* last transport refused in favour of this link, "" if none */
} connectivity_link_info_t;

/* `network` may be NULL: links then use each provider's own legacy address
 * scheme and no network services, exactly as syncd did without a network
 * manager. The manager does not own `network`. */
connectivity_manager_t *connectivity_manager_create(network_manager_t *network);

/* Does not close links that are still open (their owning threads do);
 * warns if any are left. Resets the provider registry. */
void connectivity_manager_destroy(connectivity_manager_t *manager);

/* Registration order is preference order for candidates that do not name a
 * transport or provider. `context` must outlive the manager. */
bool connectivity_manager_register_provider(connectivity_manager_t *manager,
	const connectivity_provider_ops_t *ops, void *context);

/* Provider selection: explicit provider name, else exact transport type,
 * else (a device path was given) the first registered provider that drives a
 * tty. NULL when nothing fits. */
const connectivity_provider_t *connectivity_manager_select(connectivity_manager_t *manager,
	const connectivity_candidate_t *candidate);

/* Selects a provider, leases an address pair (when a network manager is
 * present; falls back to the provider's legacy scheme if the allocator
 * cannot supply one), and starts the link. On success *out_link is a link in
 * state OPENING whose connection carries the addresses being configured
 * (has_ip still false). On any failure nothing is left allocated. */
connectivity_connect_result_t connectivity_manager_open(connectivity_manager_t *manager,
	const connectivity_candidate_t *candidate, connectivity_link_t **out_link);

/* Blocks (bounded) until the link is genuinely usable; fills interface_name
 * and has_ip. false on timeout or if the link died while waiting. */
bool connectivity_manager_wait_ready(connectivity_manager_t *manager, connectivity_link_t *link,
	int timeout_seconds);

/* Registers the READY link with the network manager (forwarding / NAT / DNS,
 * all opt-in). Call only once the device is authenticated. Never a reason to
 * fail a session:
 *    0  everything requested is active      1  registered but degraded
 *   -1  the network manager rejected the link description
 *   -2  not attempted: no network manager, or no interface known for the link
 * `status` may be NULL. */
int connectivity_manager_network_up(connectivity_manager_t *manager, connectivity_link_t *link,
	network_link_status_t *status);

/* Device-level duplicate protection, see the file comment. `device_id` is
 * the resolved identity (see connectivity_device_id()); `device_name` is for
 * messages only. On DUPLICATE / HOLDER_CLOSING, `holder` (if given)
 * describes the link that holds the identity. */
connectivity_claim_result_t connectivity_manager_claim_device(connectivity_manager_t *manager,
	connectivity_link_t *link, const char *device_id, const char *device_name,
	connectivity_link_info_t *holder);

/* Takes the claim even though a previous holder has not finished closing.
 * For use after waiting out CONNECTIVITY_CLAIM_HOLDER_CLOSING; refuses
 * (false) while the holder is healthy. */
bool connectivity_manager_claim_takeover(connectivity_manager_t *manager, connectivity_link_t *link,
	const char *device_id, const char *device_name);

/* The one teardown path: network services, provider link, address lease,
 * identity claim, then frees the link. NULL-safe. */
void connectivity_manager_close(connectivity_manager_t *manager, connectivity_link_t *link);

/* Accessors for the thread that owns the link. */
const syncd_connection_t *connectivity_link_connection(const connectivity_link_t *link);
const char *connectivity_link_key(const connectivity_link_t *link);
bool connectivity_link_is_alive(connectivity_link_t *link);
long connectivity_link_process_id(const connectivity_link_t *link); /* -1 if none */

/* Copies up to `max` live links into `out`; returns how many exist. */
size_t connectivity_manager_snapshot(connectivity_manager_t *manager, connectivity_link_info_t *out, size_t max);

/* Builds the identity string used for claims from the two registry identity
 * tiers. The pseudo GUID alone is NOT unique (it is the first 16 bytes of the
 * device's info packet: OS version, CPU, partner id), so the device name —
 * the registry's own key — is part of it. Always NUL-terminates. */
void connectivity_device_id(const char *device_name, const char *pseudo_guid, char *out, size_t out_size);

const char *connectivity_connect_result_name(connectivity_connect_result_t result);

#endif
