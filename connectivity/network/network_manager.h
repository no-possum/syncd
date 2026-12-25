/* SPDX-License-Identifier: MIT */
/*
 * network_manager.h — network services layered on an ESTABLISHED device link.
 *
 * The manager is transport-independent: it is told "interface X is up, host
 * address A, device address B" and never learns whether that link is
 * USB-serial PPP, IrCOMM PPP or a native netdev. Providers do not contain any
 * forwarding/NAT/DNS code.
 *
 * It owns, per link and strictly opt-in:
 *     forwarding   device <-> upstream IPv4 forwarding (net.ipv4.ip_forward +
 *                  scoped firewall accepts)
 *     masquerade   source NAT of the device behind the upstream interface
 *     DNS          a forwarder on the link's local address + a redirect of the
 *                  device's port-53 traffic to it
 * and, globally, the address allocator for device links.
 *
 * Defaults are all OFF: a device can sync over PPP without getting internet
 * access. Nothing here can make a device session fail — link_up() reports a
 * degraded status and the caller carries on with RAPI regardless.
 *
 * Firewall state is owned through firewall_manager (see its header for the
 * exact ownership rules and the Docker/DROP-policy coexistence design).
 *
 * net.ipv4.ip_forward: set to 1 only when a forwarding link needs it and it
 * was 0. It is put back to 0 when the last forwarding link goes away ONLY IF
 * Syncd was the one that changed it and no container/VM bridge interface
 * (docker*, br-*, podman*, cni*, virbr*, lxc*, veth*) exists at that moment.
 * The "Syncd changed it" fact is persisted in a small state file so a daemon
 * restart does not forget it.
 *
 * Thread-safe: one internal mutex. network_manager_tick() is cheap and may be
 * called from every session's keepalive loop.
 */
#ifndef SYNCD_NETWORK_MANAGER_H
#define SYNCD_NETWORK_MANAGER_H

#include "address_allocator.h"
#include "dns_forwarder.h"
#include "firewall_manager.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define NETWORK_MANAGER_MAX_LINKS FIREWALL_MAX_SESSIONS
#define NETWORK_DEFAULT_CONFIG_PATH "/etc/syncd/syncd.conf"
#define NETWORK_DEFAULT_STATE_PATH "/run/syncd-network.state"

typedef struct {
	/* [network] */
	bool enabled;                 /* master switch for everything below (default true) */

	/* [network.ppp] */
	char address_pool[32];        /* default "192.168.131.0/24" */
	bool legacy_addressing;       /* default true: tty number picks the slot (ttyUSB0 -> .1/.129) */

	/* [network.forwarding] — all default false */
	bool forwarding;              /* enabled */
	bool masquerade;
	bool dns_forwarding;
	char upstream_interface[16];  /* "" or "auto": follow the IPv4 default route */
	char dns_upstreams[DNS_FORWARDER_MAX_UPSTREAMS][16]; /* empty: read /etc/resolv.conf */
	int dns_upstream_count;
	uint16_t dns_port;            /* 0 -> 5353 */
	bool restore_ip_forward;      /* default true (see header comment) */

	/* [network.firewall] */
	bool manage_rules;            /* default true; false = Syncd installs no firewall rules at all */
	char bridge_chain[32];        /* "auto" (default), "none", or an iptables chain name */
	char table_name[32];          /* default "syncd" */
} network_config_t;

void network_config_defaults(network_config_t *config);

/* Sets one dotted key, e.g. ("network.forwarding.enabled", "true"). Keys
 * outside "network." are ignored (returns true). false + err on a bad
 * key/value inside "network.". */
bool network_config_set(network_config_t *config, const char *key, const char *value,
	char *err, size_t err_size);

/* Loads the [network...] sections of a TOML-subset file: [section] headers,
 * `key = value`, booleans, integers, "quoted strings", # comments. Other
 * sections are skipped. 0 = ok, 1 = file does not exist, -1 = error (err). */
int network_config_load_file(network_config_t *config, const char *path, char *err, size_t err_size);

/* Test seams. Every member may be NULL/0 for the real behaviour. */
typedef struct {
	firewall_exec_fn exec;
	void *exec_ctx;
	const char *ip_forward_path;   /* default /proc/sys/net/ipv4/ip_forward */
	const char *route_table_path;  /* default /proc/net/route */
	const char *resolv_conf_path;  /* default /etc/resolv.conf */
	const char *state_path;        /* default NETWORK_DEFAULT_STATE_PATH */
	bool (*iface_exists)(void *ctx, const char *ifname);          /* default if_nametoindex */
	bool (*container_bridge_present)(void *ctx);                  /* default: scan interface names */
	void *iface_ctx;
	uint16_t dns_upstream_port;    /* default 53 */
	int tick_interval_seconds;     /* 0 -> 2; negative -> no rate limit (tests) */
	int firewall_check_interval_seconds; /* 0 -> 30; negative -> every tick (tests) */
} network_hooks_t;

typedef struct {
	char id[FIREWALL_ID_MAX];  /* session key; sanitised internally (firewall_sanitize_id) */
	char ifname[32];
	char local_ip[16];
	char peer_ip[16];
} network_link_t;

typedef struct {
	bool registered;
	bool forwarding_active;
	bool masquerade_active;
	bool dns_active;
	bool firewall_managed;      /* false when manage_rules is off */
	uint16_t dns_port;
	char upstream_if[32];
	char dns_upstream[16];      /* first upstream in use */
	char bridge_chain[32];      /* iptables chain carrying bridge rules, "" if none */
	char detail[256];           /* human-readable reasons for anything not active */
} network_link_status_t;

typedef struct network_manager network_manager_t;

network_manager_t *network_manager_create(const network_config_t *config, const network_hooks_t *hooks);

/* Removes anything a previous (crashed) Syncd left behind. Call once at
 * daemon start, before any link_up. Returns stale items removed, -1 if the
 * firewall tools are unavailable (not fatal: reported again at link_up). */
int network_manager_startup_reconcile(network_manager_t *nm);

/* Tears down every link, restores host state, frees the manager. */
void network_manager_destroy(network_manager_t *nm);

address_allocator_t *network_manager_allocator(network_manager_t *nm);
const network_config_t *network_manager_config(const network_manager_t *nm);

/* Registers the link and activates whatever the configuration asks for.
 * 0 = everything requested is active (including "nothing requested"),
 * 1 = registered but degraded (see status->detail), -1 = bad link description.
 * Calling it again for the same id replaces the previous registration. */
int network_manager_link_up(network_manager_t *nm, const network_link_t *link, network_link_status_t *status);

/* Idempotent; unknown ids are ignored. */
void network_manager_link_down(network_manager_t *nm, const char *id);

/* Housekeeping: drops links whose interface vanished, follows a changed
 * default route, and re-installs owned firewall state if something flushed
 * it. Rate-limited internally. */
void network_manager_tick(network_manager_t *nm);

bool network_manager_link_status(network_manager_t *nm, const char *id, network_link_status_t *out);
bool network_manager_dns_stats(network_manager_t *nm, const char *id, dns_forwarder_stats_t *out);
size_t network_manager_link_count(network_manager_t *nm);

/* One-line summary, e.g. "forwarding=on(eth0) masquerade=on dns=on(:5353 via 192.168.1.254) bridge=DOCKER-USER". */
void network_link_status_describe(const network_link_status_t *status, char *out, size_t out_size);

#endif
