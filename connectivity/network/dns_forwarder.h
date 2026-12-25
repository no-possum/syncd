/* SPDX-License-Identifier: MIT */
/*
 * dns_forwarder.h — a small per-link DNS forwarder (native replacement for
 * the syncd-dns-forwarder.py proof of concept).
 *
 * Why it exists: pppd advertises the host's PPP address to the device as its
 * DNS server (ms-dns, unchanged). The host's own resolver (dnsmasq with
 * --local-service on M013) refuses queries from the PPP peer, and must not be
 * reconfigured. So Syncd listens on the PPP local address on a HIGH port
 * (default 5353, next free port if taken — port 53 belongs to the host), and
 * the firewall manager redirects the device's port-53 traffic to it.
 *
 * Behaviour:
 *   - UDP and TCP, bound only to the link's local address.
 *   - Only the configured peer address is served; anything else is dropped
 *     and counted (never an open resolver).
 *   - Queries are relayed verbatim to the upstream resolvers in order; a
 *     timeout or socket error fails over to the next one. Replies are matched
 *     on source socket and transaction id and returned verbatim (rcodes are
 *     preserved; AAAA answers are passed through even though this link has no
 *     IPv6 route — see the test checklist).
 *   - If every upstream fails, the device gets SERVFAIL (so it fails fast
 *     instead of waiting out its own timeout). Success is never synthesised.
 *   - Bounded: at most DNS_FORWARDER_MAX_PENDING in-flight UDP queries and
 *     DNS_FORWARDER_MAX_TCP concurrent TCP clients; excess is dropped/refused
 *     and counted.
 *   - Query names are not logged.
 *
 * Upstreams are plain IPv4 addresses. Because the forwarder runs ON the host,
 * a loopback stub (127.0.0.1 dnsmasq, 127.0.0.53 systemd-resolved) is a
 * perfectly good upstream — the "non-local network" refusal only applies to
 * the device talking to the stub directly. dns_forwarder_discover_upstreams()
 * therefore takes resolv.conf at face value.
 *
 * One thread per forwarder plus one short-lived thread per TCP client.
 */
#ifndef SYNCD_DNS_FORWARDER_H
#define SYNCD_DNS_FORWARDER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define DNS_FORWARDER_DEFAULT_PORT 5353
#define DNS_FORWARDER_PORT_TRIES 16
#define DNS_FORWARDER_MAX_UPSTREAMS 3
#define DNS_FORWARDER_MAX_PENDING 32
#define DNS_FORWARDER_MAX_TCP 4

typedef struct {
	char listen_ip[16];
	uint16_t listen_port;       /* 0 -> DNS_FORWARDER_DEFAULT_PORT; tries the next
	                             * DNS_FORWARDER_PORT_TRIES-1 ports if busy */
	char peer_ip[16];           /* only this source is served; "" = any (tests only) */
	char upstreams[DNS_FORWARDER_MAX_UPSTREAMS][16];
	int upstream_count;
	uint16_t upstream_port;     /* 0 -> 53 */
	int timeout_ms;             /* per upstream attempt; <=0 -> 2000 */
} dns_forwarder_config_t;

typedef struct {
	uint16_t port;              /* the port actually bound */
	unsigned long udp_queries;
	unsigned long tcp_queries;
	unsigned long answered;
	unsigned long servfail;     /* all upstreams failed */
	unsigned long failovers;    /* moved on to a later upstream */
	unsigned long dropped_foreign;  /* source was not the peer */
	unsigned long dropped_overload; /* pending table / TCP slots full */
	unsigned long dropped_malformed;
} dns_forwarder_stats_t;

typedef struct dns_forwarder dns_forwarder_t;

/* NULL on failure, with a reason in err. */
dns_forwarder_t *dns_forwarder_start(const dns_forwarder_config_t *config, char *err, size_t err_size);
void dns_forwarder_stop(dns_forwarder_t *f);
uint16_t dns_forwarder_port(const dns_forwarder_t *f);
void dns_forwarder_get_stats(dns_forwarder_t *f, dns_forwarder_stats_t *out);

/* Reads "nameserver" lines (IPv4 only) from a resolv.conf-format file, skipping
 * `exclude_ip` (the link's own address, to avoid a loop). NULL path ->
 * /etc/resolv.conf. Returns how many were stored (0..max). */
int dns_forwarder_discover_upstreams(const char *resolv_conf_path, const char *exclude_ip,
	char out[][16], int max);

#endif
