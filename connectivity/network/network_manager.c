/* SPDX-License-Identifier: MIT */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "network_manager.h"
#include "../../support/log.h"

#include <arpa/inet.h>
#include <errno.h>
#include <net/if.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define FIREWALL_CHECK_INTERVAL_SECONDS 30
#define TICK_INTERVAL_SECONDS 2

typedef struct {
	bool in_use;
	network_link_t link;          /* id already sanitised */
	firewall_session_t fw;        /* desired firewall state for this link */
	dns_forwarder_t *dns;
	network_link_status_t status;
	bool upstream_auto;           /* upstream came from the default route */
} link_entry_t;

struct network_manager {
	pthread_mutex_t lock;
	network_config_t cfg;
	network_hooks_t hooks;
	address_allocator_t *allocator;
	firewall_manager_t *firewall;
	link_entry_t links[NETWORK_MANAGER_MAX_LINKS];
	bool ip_forward_changed;      /* Syncd turned net.ipv4.ip_forward on */
	time_t last_tick;
	time_t last_firewall_check;
};

/* ---------- helpers ---------- */

static void detail_add(network_link_status_t *st, const char *fmt, ...)
{
	size_t len = strlen(st->detail);
	if (len + 3 >= sizeof(st->detail))
		return;
	if (len) {
		st->detail[len++] = ';';
		st->detail[len++] = ' ';
		st->detail[len] = '\0';
	}
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(st->detail + len, sizeof(st->detail) - len, fmt, ap);
	va_end(ap);
}

static const char *ip_forward_path(const network_manager_t *nm)
{
	return nm->hooks.ip_forward_path ? nm->hooks.ip_forward_path : "/proc/sys/net/ipv4/ip_forward";
}

static const char *state_path(const network_manager_t *nm)
{
	return nm->hooks.state_path ? nm->hooks.state_path : NETWORK_DEFAULT_STATE_PATH;
}

/* 1 / 0, or -1 if unreadable. */
static int read_ip_forward(const network_manager_t *nm)
{
	FILE *fp = fopen(ip_forward_path(nm), "r");
	if (!fp)
		return -1;
	int c = fgetc(fp);
	fclose(fp);
	return c == '1' ? 1 : c == '0' ? 0 : -1;
}

static bool write_ip_forward(const network_manager_t *nm, int value)
{
	FILE *fp = fopen(ip_forward_path(nm), "w");
	if (!fp)
		return false;
	bool ok = fprintf(fp, "%d\n", value) > 0;
	return fclose(fp) == 0 && ok;
}

static void state_save(const network_manager_t *nm)
{
	if (nm->ip_forward_changed) {
		FILE *fp = fopen(state_path(nm), "w");
		if (fp) {
			fprintf(fp, "ip_forward_enabled_by_syncd=1\n");
			fclose(fp);
		}
	} else {
		unlink(state_path(nm));
	}
}

static bool state_load(const network_manager_t *nm)
{
	FILE *fp = fopen(state_path(nm), "r");
	if (!fp)
		return false;
	char line[64] = "";
	bool changed = fgets(line, sizeof(line), fp) && strncmp(line, "ip_forward_enabled_by_syncd=1", 29) == 0;
	fclose(fp);
	return changed;
}

static bool iface_exists(const network_manager_t *nm, const char *ifname)
{
	if (nm->hooks.iface_exists)
		return nm->hooks.iface_exists(nm->hooks.iface_ctx, ifname);
	return if_nametoindex(ifname) != 0;
}

static bool container_bridge_present(const network_manager_t *nm)
{
	if (nm->hooks.container_bridge_present)
		return nm->hooks.container_bridge_present(nm->hooks.iface_ctx);
	static const char *const prefixes[] = { "docker", "br-", "podman", "cni", "virbr", "lxc", "veth", NULL };
	struct if_nameindex *list = if_nameindex();
	if (!list)
		return true; /* cannot tell: err on the side of leaving forwarding on */
	bool found = false;
	for (struct if_nameindex *i = list; i->if_index != 0 && !found; i++)
		for (int p = 0; prefixes[p] && !found; p++)
			found = strncmp(i->if_name, prefixes[p], strlen(prefixes[p])) == 0;
	if_freenameindex(list);
	return found;
}

static bool is_link_ifname(const network_manager_t *nm, const char *ifname)
{
	for (int i = 0; i < NETWORK_MANAGER_MAX_LINKS; i++)
		if (nm->links[i].in_use && strcmp(nm->links[i].link.ifname, ifname) == 0)
			return true;
	return false;
}

/* Interface of the lowest-metric IPv4 default route that is not one of our own
 * device links. /proc/net/route: Iface Destination Gateway Flags RefCnt Use
 * Metric Mask ... (hex, host-endian words). */
static bool discover_upstream(const network_manager_t *nm, const char *exclude, char *out, size_t out_size)
{
	FILE *fp = fopen(nm->hooks.route_table_path ? nm->hooks.route_table_path : "/proc/net/route", "r");
	if (!fp)
		return false;
	char line[256];
	bool found = false;
	unsigned long best_metric = 0;
	while (fgets(line, sizeof(line), fp)) {
		char ifname[32];
		unsigned long dest, gw, flags, refcnt, use, metric, mask;
		if (sscanf(line, "%31s %lx %lx %lx %lu %lu %lu %lx", ifname, &dest, &gw, &flags, &refcnt, &use,
				&metric, &mask) != 8)
			continue; /* header line */
		if (dest != 0 || mask != 0 || !(flags & 0x1)) /* RTF_UP */
			continue;
		if ((exclude && strcmp(ifname, exclude) == 0) || is_link_ifname(nm, ifname))
			continue;
		if (!found || metric < best_metric) {
			snprintf(out, out_size, "%s", ifname);
			best_metric = metric;
			found = true;
		}
	}
	fclose(fp);
	return found;
}

static link_entry_t *find_link(network_manager_t *nm, const char *id)
{
	for (int i = 0; i < NETWORK_MANAGER_MAX_LINKS; i++)
		if (nm->links[i].in_use && strcmp(nm->links[i].link.id, id) == 0)
			return &nm->links[i];
	return NULL;
}

static bool any_forwarding(const network_manager_t *nm)
{
	for (int i = 0; i < NETWORK_MANAGER_MAX_LINKS; i++)
		if (nm->links[i].in_use && nm->links[i].fw.forward)
			return true;
	return false;
}

/* Pushes the desired state of every link to the firewall. Caller holds the lock. */
static int apply_firewall(network_manager_t *nm, char *err, size_t err_size)
{
	if (!nm->cfg.manage_rules || !nm->firewall)
		return 0;
	firewall_session_t sessions[NETWORK_MANAGER_MAX_LINKS];
	size_t n = 0;
	for (int i = 0; i < NETWORK_MANAGER_MAX_LINKS; i++) {
		const link_entry_t *e = &nm->links[i];
		if (e->in_use && (e->fw.forward || e->fw.dns_redirect_port))
			sessions[n++] = e->fw;
	}
	int rc = firewall_manager_apply(nm->firewall, sessions, n, err, err_size);
	const char *chain = firewall_manager_bridge_chain(nm->firewall);
	for (int i = 0; i < NETWORK_MANAGER_MAX_LINKS; i++) {
		link_entry_t *e = &nm->links[i];
		if (e->in_use)
			snprintf(e->status.bridge_chain, sizeof(e->status.bridge_chain), "%s",
				e->fw.forward ? chain : "");
	}
	return rc;
}

/* Turns forwarding off again if we turned it on and nobody else can need it. */
static void maybe_restore_ip_forward(network_manager_t *nm)
{
	if (!nm->ip_forward_changed || any_forwarding(nm))
		return;
	if (!nm->cfg.restore_ip_forward) {
		sr_info("network: leaving net.ipv4.ip_forward=1 (restore_ip_forward is off)");
	} else if (container_bridge_present(nm)) {
		sr_info("network: leaving net.ipv4.ip_forward=1 — a container/VM bridge interface exists and may need it");
	} else if (write_ip_forward(nm, 0)) {
		sr_info("network: restored net.ipv4.ip_forward=0 (Syncd had enabled it)");
	} else {
		sr_warning("network: could not restore net.ipv4.ip_forward: %s", strerror(errno));
		return; /* keep the marker so a later teardown retries */
	}
	nm->ip_forward_changed = false;
	state_save(nm);
}

static void release_link(network_manager_t *nm, link_entry_t *e)
{
	/* Rules first (so the redirect never points at a closed port for long),
	 * then the forwarder. */
	dns_forwarder_t *dns = e->dns;
	memset(e, 0, sizeof(*e));
	char err[256];
	if (apply_firewall(nm, err, sizeof(err)) != 0)
		sr_warning("network: firewall update during teardown reported: %s", err);
	if (dns)
		dns_forwarder_stop(dns);
	maybe_restore_ip_forward(nm);
}

/* ---------- lifecycle ---------- */

network_manager_t *network_manager_create(const network_config_t *config, const network_hooks_t *hooks)
{
	network_config_t defaults;
	if (!config) {
		network_config_defaults(&defaults);
		config = &defaults;
	}

	network_manager_t *nm = calloc(1, sizeof(*nm));
	if (!nm)
		return NULL;
	pthread_mutex_init(&nm->lock, NULL);
	nm->cfg = *config;
	if (hooks)
		nm->hooks = *hooks;

	nm->allocator = address_allocator_create(nm->cfg.address_pool[0] ? nm->cfg.address_pool : NULL,
		nm->cfg.legacy_addressing ? ADDRESS_PROFILE_LEGACY : ADDRESS_PROFILE_POOL);
	if (!nm->allocator) {
		sr_error("network: invalid address pool '%s'", nm->cfg.address_pool);
		network_manager_destroy(nm);
		return NULL;
	}

	if (nm->cfg.manage_rules) {
		firewall_config_t fc = {
			.table_name = nm->cfg.table_name[0] ? nm->cfg.table_name : NULL,
			.bridge_chain = nm->cfg.bridge_chain[0] ? nm->cfg.bridge_chain : NULL,
			.exec = nm->hooks.exec,
			.exec_ctx = nm->hooks.exec_ctx,
		};
		nm->firewall = firewall_manager_create(&fc);
		if (!nm->firewall) {
			sr_error("network: invalid firewall table/chain name in configuration");
			network_manager_destroy(nm);
			return NULL;
		}
	}

	nm->ip_forward_changed = state_load(nm);
	if (nm->ip_forward_changed)
		sr_info("network: a previous run enabled net.ipv4.ip_forward; it will be restored when no link needs it");

	char overlap[32];
	if (address_allocator_host_overlap(nm->allocator, overlap, sizeof(overlap)))
		sr_warning("network: host interface %s already uses an address inside the device pool %s — "
			"choose a different [network.ppp] address_pool", overlap, nm->cfg.address_pool);
	return nm;
}

int network_manager_startup_reconcile(network_manager_t *nm)
{
	if (!nm)
		return -1;
	pthread_mutex_lock(&nm->lock);
	int removed = 0;
	if (nm->firewall) {
		removed = firewall_manager_reconcile(nm->firewall);
		if (removed > 0)
			sr_info("network: cleaned up %d stale firewall item(s) from a previous run", removed);
		else if (removed < 0 && (nm->cfg.forwarding || nm->cfg.dns_forwarding))
			sr_warning("network: nft could not be run — forwarding/DNS redirect will not work "
				"(install nftables)");
	}
	maybe_restore_ip_forward(nm);
	pthread_mutex_unlock(&nm->lock);
	return removed;
}

void network_manager_destroy(network_manager_t *nm)
{
	if (!nm)
		return;
	pthread_mutex_lock(&nm->lock);
	for (int i = 0; i < NETWORK_MANAGER_MAX_LINKS; i++)
		if (nm->links[i].in_use)
			release_link(nm, &nm->links[i]);
	pthread_mutex_unlock(&nm->lock);

	firewall_manager_destroy(nm->firewall);
	address_allocator_destroy(nm->allocator);
	pthread_mutex_destroy(&nm->lock);
	free(nm);
}

address_allocator_t *network_manager_allocator(network_manager_t *nm)
{
	return nm ? nm->allocator : NULL;
}

const network_config_t *network_manager_config(const network_manager_t *nm)
{
	return nm ? &nm->cfg : NULL;
}

/* ---------- link up / down ---------- */

int network_manager_link_up(network_manager_t *nm, const network_link_t *link, network_link_status_t *status)
{
	network_link_status_t scratch;
	if (!status)
		status = &scratch;
	memset(status, 0, sizeof(*status));
	if (!nm || !link)
		return -1;

	network_link_t l = *link;
	firewall_sanitize_id(link->id, l.id, sizeof(l.id));

	/* Validate through the firewall layer's own rules (charset + addresses). */
	firewall_session_t probe;
	memset(&probe, 0, sizeof(probe));
	snprintf(probe.id, sizeof(probe.id), "%s", l.id);
	snprintf(probe.ifname, sizeof(probe.ifname), "%s", l.ifname);
	snprintf(probe.local_ip, sizeof(probe.local_ip), "%s", l.local_ip);
	snprintf(probe.peer_ip, sizeof(probe.peer_ip), "%s", l.peer_ip);
	char why[160];
	if (!firewall_session_valid(&probe, why, sizeof(why))) {
		sr_error("network: refusing link: %s", why);
		detail_add(status, "%s", why);
		return -1;
	}

	pthread_mutex_lock(&nm->lock);

	link_entry_t *e = find_link(nm, l.id);
	if (e)
		release_link(nm, e); /* re-registration: start from a clean slate */
	e = NULL;
	for (int i = 0; i < NETWORK_MANAGER_MAX_LINKS && !e; i++)
		if (!nm->links[i].in_use)
			e = &nm->links[i];
	if (!e) {
		pthread_mutex_unlock(&nm->lock);
		detail_add(status, "too many links");
		return -1;
	}

	memset(e, 0, sizeof(*e));
	e->in_use = true;
	e->link = l;
	e->fw = probe;
	network_link_status_t *st = &e->status;
	st->registered = true;
	st->firewall_managed = nm->cfg.manage_rules;

	bool want_forward = nm->cfg.enabled && nm->cfg.forwarding;
	bool want_masq = want_forward && nm->cfg.masquerade;
	bool want_dns = nm->cfg.enabled && nm->cfg.dns_forwarding;
	int degraded = 0;

	if (!nm->cfg.enabled)
		detail_add(st, "network services disabled");
	if (nm->cfg.enabled && nm->cfg.masquerade && !nm->cfg.forwarding)
		detail_add(st, "masquerade ignored: forwarding is off");

	/* --- forwarding --- */
	if (want_forward) {
		if (nm->cfg.upstream_interface[0]) {
			snprintf(e->fw.upstream_if, sizeof(e->fw.upstream_if), "%s", nm->cfg.upstream_interface);
		} else if (discover_upstream(nm, l.ifname, e->fw.upstream_if, sizeof(e->fw.upstream_if))) {
			e->upstream_auto = true;
		} else {
			detail_add(st, "forwarding off: the host has no IPv4 default route");
			want_forward = want_masq = false;
			degraded = 1;
		}
	}
	if (want_forward && strcmp(e->fw.upstream_if, l.ifname) == 0) {
		detail_add(st, "forwarding off: upstream interface is the device link itself");
		want_forward = want_masq = false;
		degraded = 1;
	}
	if (want_forward) {
		int cur = read_ip_forward(nm);
		if (cur == 0) {
			if (write_ip_forward(nm, 1)) {
				nm->ip_forward_changed = true;
				state_save(nm);
				sr_info("network: enabled net.ipv4.ip_forward (was 0)");
			} else {
				detail_add(st, "forwarding off: cannot enable net.ipv4.ip_forward (%s)", strerror(errno));
				want_forward = want_masq = false;
				degraded = 1;
			}
		} else if (cur < 0) {
			detail_add(st, "forwarding off: cannot read net.ipv4.ip_forward");
			want_forward = want_masq = false;
			degraded = 1;
		}
	}
	e->fw.forward = want_forward;
	e->fw.masquerade = want_masq;
	if (!want_forward)
		e->fw.upstream_if[0] = '\0';

	/* --- DNS forwarder --- */
	if (want_dns) {
		dns_forwarder_config_t dc;
		memset(&dc, 0, sizeof(dc));
		snprintf(dc.listen_ip, sizeof(dc.listen_ip), "%s", l.local_ip);
		snprintf(dc.peer_ip, sizeof(dc.peer_ip), "%s", l.peer_ip);
		dc.listen_port = nm->cfg.dns_port;
		dc.upstream_port = nm->hooks.dns_upstream_port;
		if (nm->cfg.dns_upstream_count > 0) {
			dc.upstream_count = nm->cfg.dns_upstream_count;
			memcpy(dc.upstreams, nm->cfg.dns_upstreams, sizeof(dc.upstreams));
		} else {
			dc.upstream_count = dns_forwarder_discover_upstreams(nm->hooks.resolv_conf_path, l.local_ip,
				dc.upstreams, DNS_FORWARDER_MAX_UPSTREAMS);
		}
		char err[200];
		if (dc.upstream_count == 0) {
			detail_add(st, "dns off: no IPv4 resolver found (set [network.forwarding] dns_upstreams)");
			degraded = 1;
		} else if (!(e->dns = dns_forwarder_start(&dc, err, sizeof(err)))) {
			detail_add(st, "dns off: %s", err);
			degraded = 1;
		} else {
			e->fw.dns_redirect_port = dns_forwarder_port(e->dns);
			snprintf(st->dns_upstream, sizeof(st->dns_upstream), "%s", dc.upstreams[0]);
		}
	}

	/* --- firewall --- */
	bool rules_ok = true;
	if (e->fw.forward || e->fw.dns_redirect_port) {
		if (!nm->cfg.manage_rules) {
			detail_add(st, "manage_rules is off: firewall accept/NAT/DNS-redirect rules are the administrator's job");
		} else {
			char err[256];
			if (apply_firewall(nm, err, sizeof(err)) != 0) {
				rules_ok = false;
				degraded = 1;
				detail_add(st, "firewall: %s", err);
				/* Roll this link back to "registered, no services" and make
				 * sure nothing half-installed is left. */
				e->fw.forward = e->fw.masquerade = false;
				e->fw.upstream_if[0] = '\0';
				e->fw.dns_redirect_port = 0;
				dns_forwarder_t *dns = e->dns;
				e->dns = NULL;
				char err2[256];
				if (apply_firewall(nm, err2, sizeof(err2)) != 0)
					sr_warning("network: rollback after a failed firewall update also failed: %s", err2);
				if (dns)
					dns_forwarder_stop(dns);
				maybe_restore_ip_forward(nm);
			}
		}
	}

	st->forwarding_active = e->fw.forward;
	st->masquerade_active = e->fw.masquerade;
	st->dns_active = e->dns != NULL;
	st->dns_port = e->fw.dns_redirect_port;
	snprintf(st->upstream_if, sizeof(st->upstream_if), "%s", e->fw.upstream_if);
	if (!st->dns_active)
		st->dns_upstream[0] = '\0';
	(void)rules_ok;

	*status = *st;
	char summary[256];
	network_link_status_describe(st, summary, sizeof(summary));
	if (degraded)
		sr_warning("network: link %s (%s %s<->%s): %s — %s", l.id, l.ifname, l.local_ip, l.peer_ip,
			summary, st->detail);
	else
		sr_info("network: link %s (%s %s<->%s): %s", l.id, l.ifname, l.local_ip, l.peer_ip, summary);

	pthread_mutex_unlock(&nm->lock);
	return degraded;
}

void network_manager_link_down(network_manager_t *nm, const char *id)
{
	if (!nm || !id)
		return;
	char clean[FIREWALL_ID_MAX];
	firewall_sanitize_id(id, clean, sizeof(clean));

	pthread_mutex_lock(&nm->lock);
	link_entry_t *e = find_link(nm, clean);
	if (e) {
		release_link(nm, e);
		sr_info("network: link %s released", clean);
	}
	pthread_mutex_unlock(&nm->lock);
}

void network_manager_tick(network_manager_t *nm)
{
	if (!nm)
		return;
	pthread_mutex_lock(&nm->lock);
	time_t now = time(NULL);
	int tick_every = nm->hooks.tick_interval_seconds == 0 ? TICK_INTERVAL_SECONDS
		: nm->hooks.tick_interval_seconds < 0 ? 0 : nm->hooks.tick_interval_seconds;
	int check_every = nm->hooks.firewall_check_interval_seconds == 0 ? FIREWALL_CHECK_INTERVAL_SECONDS
		: nm->hooks.firewall_check_interval_seconds < 0 ? 0 : nm->hooks.firewall_check_interval_seconds;
	if (now - nm->last_tick < tick_every) {
		pthread_mutex_unlock(&nm->lock);
		return;
	}
	nm->last_tick = now;

	bool reapply = false;
	for (int i = 0; i < NETWORK_MANAGER_MAX_LINKS; i++) {
		link_entry_t *e = &nm->links[i];
		if (!e->in_use)
			continue;
		if (!iface_exists(nm, e->link.ifname)) {
			sr_warning("network: interface %s of link %s disappeared; releasing its network services",
				e->link.ifname, e->link.id);
			release_link(nm, e);
			continue;
		}
		if (e->fw.forward && e->upstream_auto) {
			char up[32];
			if (discover_upstream(nm, e->link.ifname, up, sizeof(up)) && strcmp(up, e->fw.upstream_if) != 0) {
				sr_info("network: default route moved from %s to %s; updating link %s",
					e->fw.upstream_if, up, e->link.id);
				snprintf(e->fw.upstream_if, sizeof(e->fw.upstream_if), "%s", up);
				snprintf(e->status.upstream_if, sizeof(e->status.upstream_if), "%s", up);
				reapply = true;
			}
		}
	}

	if (nm->firewall && nm->cfg.manage_rules && now - nm->last_firewall_check >= check_every) {
		nm->last_firewall_check = now;
		if (!firewall_manager_check(nm->firewall)) {
			sr_warning("network: Syncd's firewall rules are missing (ruleset flushed or firewall restarted?); "
				"re-installing them");
			firewall_manager_invalidate(nm->firewall);
			reapply = true;
		}
	}

	if (reapply) {
		char err[256];
		if (apply_firewall(nm, err, sizeof(err)) != 0)
			sr_warning("network: could not re-install firewall rules: %s", err);
	}
	pthread_mutex_unlock(&nm->lock);
}

/* ---------- status ---------- */

bool network_manager_link_status(network_manager_t *nm, const char *id, network_link_status_t *out)
{
	if (!nm || !id)
		return false;
	char clean[FIREWALL_ID_MAX];
	firewall_sanitize_id(id, clean, sizeof(clean));
	pthread_mutex_lock(&nm->lock);
	link_entry_t *e = find_link(nm, clean);
	if (e && out)
		*out = e->status;
	pthread_mutex_unlock(&nm->lock);
	return e != NULL;
}

bool network_manager_dns_stats(network_manager_t *nm, const char *id, dns_forwarder_stats_t *out)
{
	if (!nm || !id || !out)
		return false;
	char clean[FIREWALL_ID_MAX];
	firewall_sanitize_id(id, clean, sizeof(clean));
	pthread_mutex_lock(&nm->lock);
	link_entry_t *e = find_link(nm, clean);
	bool ok = e && e->dns;
	if (ok)
		dns_forwarder_get_stats(e->dns, out);
	pthread_mutex_unlock(&nm->lock);
	return ok;
}

size_t network_manager_link_count(network_manager_t *nm)
{
	if (!nm)
		return 0;
	size_t n = 0;
	pthread_mutex_lock(&nm->lock);
	for (int i = 0; i < NETWORK_MANAGER_MAX_LINKS; i++)
		if (nm->links[i].in_use)
			n++;
	pthread_mutex_unlock(&nm->lock);
	return n;
}

void network_link_status_describe(const network_link_status_t *st, char *out, size_t out_size)
{
	if (!out || !out_size)
		return;
	if (!st || !st->registered) {
		snprintf(out, out_size, "not registered");
		return;
	}
	char fwd[40] = "off", dns[64] = "off";
	if (st->forwarding_active)
		snprintf(fwd, sizeof(fwd), "on(%s)", st->upstream_if);
	if (st->dns_active)
		snprintf(dns, sizeof(dns), "on(:%u via %s)", (unsigned)st->dns_port, st->dns_upstream);
	snprintf(out, out_size, "forwarding=%s masquerade=%s dns=%s bridge=%s%s", fwd,
		st->masquerade_active ? "on" : "off", dns, st->bridge_chain[0] ? st->bridge_chain : "none",
		st->firewall_managed ? "" : " (rules unmanaged)");
}
