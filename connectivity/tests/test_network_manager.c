/* SPDX-License-Identifier: MIT */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "../network/network_manager.h"
#include "fake_host_firewall.h"

#include <arpa/inet.h>
#include <assert.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

/*
 * No root, no hardware: nft/iptables are the in-memory fake host, the sysctl,
 * routing table, resolv.conf and state file are temp files, and the "PPP
 * link" is loopback (local 127.0.0.1, "device" 127.0.0.2) so the real DNS
 * forwarder can bind.
 */
#define DIR_TMPL "/tmp/syncd_test_netmgr_XXXXXX"
#define DNS_PORT 19960

typedef struct {
	char dir[64];
	char ip_forward[96], routes[96], resolv[96], state[96];
	fake_host_t host;
	bool iface_gone;
	bool container_bridge;
	network_hooks_t hooks;
} env_t;

static bool hook_iface_exists(void *ctx, const char *ifname)
{
	(void)ifname;
	return !((env_t *)ctx)->iface_gone;
}

static bool hook_container_bridge(void *ctx)
{
	return ((env_t *)ctx)->container_bridge;
}

static void write_file(const char *path, const char *text)
{
	FILE *fp = fopen(path, "w");
	assert(fp);
	fputs(text, fp);
	fclose(fp);
}

static int read_flag(const char *path)
{
	FILE *fp = fopen(path, "r");
	if (!fp)
		return -1;
	int c = fgetc(fp);
	fclose(fp);
	return c - '0';
}

#define ROUTE_HEADER "Iface\tDestination\tGateway \tFlags\tRefCnt\tUse\tMetric\tMask\t\tMTU\tWindow\tIRTT\n"
/* default via eth0 metric 100, plus a LAN route and the PPP peer route. */
#define ROUTES_ETH0 ROUTE_HEADER \
	"eth0\t00000000\tFE01A8C0\t0003\t0\t0\t100\t00000000\t0\t0\t0\n" \
	"eth0\t0001A8C0\t00000000\t0001\t0\t0\t100\t00FFFFFF\t0\t0\t0\n" \
	"ppp0\t8183A8C0\t00000000\t0005\t0\t0\t0\tFFFFFFFF\t0\t0\t0\n"
/* wlan0 becomes the better default. */
#define ROUTES_WLAN0 ROUTE_HEADER \
	"eth0\t00000000\tFE01A8C0\t0003\t0\t0\t600\t00000000\t0\t0\t0\n" \
	"wlan0\t00000000\tFE02A8C0\t0003\t0\t0\t50\t00000000\t0\t0\t0\n"
#define ROUTES_NONE ROUTE_HEADER \
	"eth0\t0001A8C0\t00000000\t0001\t0\t0\t100\t00FFFFFF\t0\t0\t0\n"

static void env_init(env_t *e, bool docker)
{
	memset(e, 0, sizeof(*e));
	snprintf(e->dir, sizeof(e->dir), "%s", DIR_TMPL);
	assert(mkdtemp(e->dir));
	snprintf(e->ip_forward, sizeof(e->ip_forward), "%s/ip_forward", e->dir);
	snprintf(e->routes, sizeof(e->routes), "%s/route", e->dir);
	snprintf(e->resolv, sizeof(e->resolv), "%s/resolv.conf", e->dir);
	snprintf(e->state, sizeof(e->state), "%s/state", e->dir);
	write_file(e->ip_forward, "0\n");
	write_file(e->routes, ROUTES_ETH0);
	write_file(e->resolv, "nameserver 127.0.0.7\n");

	fh_init(&e->host);
	if (docker)
		fh_make_docker_host(&e->host);
	else
		fh_add_chain(&e->host, "FORWARD", "ACCEPT");

	e->hooks = (network_hooks_t){
		.exec = fake_host_exec, .exec_ctx = &e->host,
		.ip_forward_path = e->ip_forward, .route_table_path = e->routes,
		.resolv_conf_path = e->resolv, .state_path = e->state,
		.iface_exists = hook_iface_exists, .container_bridge_present = hook_container_bridge,
		.iface_ctx = e,
		.dns_upstream_port = 19961, /* nothing needs to answer in these tests */
		.tick_interval_seconds = -1, .firewall_check_interval_seconds = -1,
	};
}

static void env_done(env_t *e)
{
	unlink(e->ip_forward);
	unlink(e->routes);
	unlink(e->resolv);
	unlink(e->state);
	rmdir(e->dir);
}

static network_config_t share_config(void)
{
	network_config_t c;
	network_config_defaults(&c);
	c.forwarding = c.masquerade = c.dns_forwarding = true;
	c.dns_port = DNS_PORT;
	return c;
}

static network_link_t loop_link(const char *id, const char *ifname)
{
	network_link_t l;
	memset(&l, 0, sizeof(l));
	snprintf(l.id, sizeof(l.id), "%s", id);
	snprintf(l.ifname, sizeof(l.ifname), "%s", ifname);
	snprintf(l.local_ip, sizeof(l.local_ip), "127.0.0.1");
	snprintf(l.peer_ip, sizeof(l.peer_ip), "127.0.0.2");
	return l;
}

/* true if a UDP socket can currently be bound on 127.0.0.1:port (i.e. nobody listens). */
static bool port_free(uint16_t port)
{
	int fd = socket(AF_INET, SOCK_DGRAM, 0);
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port) };
	a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	bool ok = bind(fd, (struct sockaddr *)&a, sizeof(a)) == 0;
	close(fd);
	return ok;
}

static void test_defaults_do_nothing(void)
{
	env_t e;
	env_init(&e, true);
	network_config_t c;
	network_config_defaults(&c);
	assert(c.enabled && !c.forwarding && !c.masquerade && !c.dns_forwarding && c.manage_rules);
	assert(strcmp(c.address_pool, "192.168.131.0/24") == 0 && c.legacy_addressing);

	network_manager_t *nm = network_manager_create(&c, &e.hooks);
	assert(nm);
	assert(network_manager_startup_reconcile(nm) == 0);
	int cmds_after_reconcile = e.host.log_count;

	/* The allocator hands the Jornada its proven pair. */
	address_lease_t lease;
	assert(address_allocator_acquire(network_manager_allocator(nm), "/dev/ttyUSB0", 0, &lease) == ADDRESS_ALLOC_OK);
	assert(!strcmp(lease.local_ip, "192.168.131.1") && !strcmp(lease.remote_ip, "192.168.131.129"));

	network_link_t l = loop_link("/dev/ttyUSB0", "ppp0");
	network_link_status_t st;
	assert(network_manager_link_up(nm, &l, &st) == 0);
	assert(st.registered && !st.forwarding_active && !st.masquerade_active && !st.dns_active);
	/* Sync-only: no firewall command, no sysctl change, no listener. */
	assert(e.host.log_count == cmds_after_reconcile);
	assert(!e.host.table_present && read_flag(e.ip_forward) == 0 && port_free(DNS_PORT));
	assert(fh_chain(&e.host, "DOCKER-USER")->count == 0);
	assert(access(e.state, F_OK) != 0);

	network_manager_tick(nm);
	network_manager_link_down(nm, "/dev/ttyUSB0");
	network_manager_link_down(nm, "/dev/ttyUSB0"); /* idempotent */
	network_manager_link_down(nm, "never-registered");
	assert(network_manager_link_count(nm) == 0);
	network_manager_destroy(nm);
	fh_assert_no_destructive_commands(&e.host);
	env_done(&e);
	printf("ok: default config = sync only: no rules, no forwarding sysctl, no DNS listener\n");
}

static void test_full_share_up_and_down(void)
{
	env_t e;
	env_init(&e, true);
	network_config_t c = share_config();
	network_manager_t *nm = network_manager_create(&c, &e.hooks);
	network_manager_startup_reconcile(nm);

	network_link_t l = loop_link("/dev/ttyUSB0", "ppp0");
	network_link_status_t st;
	assert(network_manager_link_up(nm, &l, &st) == 0);
	assert(st.forwarding_active && st.masquerade_active && st.dns_active && st.firewall_managed);
	assert(!strcmp(st.upstream_if, "eth0"));         /* discovered from the route table, not assumed */
	assert(st.dns_port == DNS_PORT && !strcmp(st.dns_upstream, "127.0.0.7"));
	assert(!strcmp(st.bridge_chain, "DOCKER-USER"));
	assert(st.detail[0] == '\0');

	assert(read_flag(e.ip_forward) == 1 && access(e.state, F_OK) == 0);
	assert(!port_free(DNS_PORT));
	assert(e.host.table_present);
	assert(strstr(e.host.last_script, "oifname \"eth0\" ip saddr 127.0.0.2 counter masquerade comment \"syncd:ttyUSB0 nat\""));
	assert(strstr(e.host.last_script, "udp dport 53 counter redirect to :19960"));
	assert(strstr(e.host.last_script, "tcp dport 53 counter redirect to :19960"));
	assert(fh_count_matching(&e.host, "DOCKER-USER", "--comment syncd:ttyUSB0") == 2);

	char text[256];
	network_link_status_describe(&st, text, sizeof(text));
	assert(!strcmp(text, "forwarding=on(eth0) masquerade=on dns=on(:19960 via 127.0.0.7) bridge=DOCKER-USER"));
	network_link_status_t again;
	assert(network_manager_link_status(nm, "ttyUSB0", &again) && again.forwarding_active);
	dns_forwarder_stats_t ds;
	assert(network_manager_dns_stats(nm, "/dev/ttyUSB0", &ds) && ds.port == DNS_PORT);

	/* A steady-state tick changes nothing. */
	int loads = e.host.nft_loads;
	network_manager_tick(nm);
	assert(e.host.nft_loads == loads);

	network_manager_link_down(nm, "/dev/ttyUSB0");
	assert(!e.host.table_present && fh_chain(&e.host, "DOCKER-USER")->count == 0);
	assert(port_free(DNS_PORT));
	/* Syncd turned forwarding on and nothing else needs it: restored. */
	assert(read_flag(e.ip_forward) == 0 && access(e.state, F_OK) != 0);
	/* Docker's rules: exactly as they were. */
	assert(fh_chain(&e.host, "FORWARD")->count == 2 && !strcmp(fh_chain(&e.host, "FORWARD")->policy, "DROP"));
	assert(fh_chain(&e.host, "DOCKER-FORWARD")->count == 1);

	network_manager_destroy(nm);
	fh_assert_no_destructive_commands(&e.host);
	env_done(&e);
	printf("ok: share on a Docker/DROP host: forwarding+NAT+DNS active, then a complete, exact teardown\n");
}

static void test_ip_forward_restore_policy(void)
{
	network_link_t l = loop_link("dev", "ppp0");
	network_config_t c = share_config();

	/* Already 1 (Docker enabled it): never written, never turned off. */
	env_t e;
	env_init(&e, true);
	write_file(e.ip_forward, "1\n");
	network_manager_t *nm = network_manager_create(&c, &e.hooks);
	assert(network_manager_link_up(nm, &l, NULL) == 0);
	assert(access(e.state, F_OK) != 0);
	network_manager_link_down(nm, "dev");
	assert(read_flag(e.ip_forward) == 1);
	network_manager_destroy(nm);
	env_done(&e);

	/* We enabled it, but a container bridge appeared meanwhile: left on. */
	env_init(&e, true);
	nm = network_manager_create(&c, &e.hooks);
	assert(network_manager_link_up(nm, &l, NULL) == 0 && read_flag(e.ip_forward) == 1);
	e.container_bridge = true;
	network_manager_link_down(nm, "dev");
	assert(read_flag(e.ip_forward) == 1 && access(e.state, F_OK) != 0);
	network_manager_destroy(nm);
	env_done(&e);

	/* restore_ip_forward = false: left on. */
	env_init(&e, false);
	network_config_t keep = c;
	keep.restore_ip_forward = false;
	nm = network_manager_create(&keep, &e.hooks);
	assert(network_manager_link_up(nm, &l, NULL) == 0);
	network_manager_link_down(nm, "dev");
	assert(read_flag(e.ip_forward) == 1);
	network_manager_destroy(nm);
	env_done(&e);

	/* Crash recovery: the daemon died with forwarding on. The next start finds
	 * the state file, the stale table and rules, and puts everything back. */
	env_init(&e, true);
	network_config_t doomed = c;
	doomed.dns_port = DNS_PORT + 5; /* its listener leaks with the "killed" manager below */
	nm = network_manager_create(&doomed, &e.hooks);
	assert(network_manager_link_up(nm, &l, NULL) == 0);
	assert(read_flag(e.ip_forward) == 1 && e.host.table_present);
	/* (simulate SIGKILL: the manager is simply abandoned, never destroyed) */
	network_hooks_t second = e.hooks;
	network_manager_t *nm2 = network_manager_create(&c, &second);
	assert(network_manager_startup_reconcile(nm2) == 3); /* table + 2 bridge rules */
	assert(!e.host.table_present && fh_chain(&e.host, "DOCKER-USER")->count == 0);
	assert(read_flag(e.ip_forward) == 0 && access(e.state, F_OK) != 0);
	network_manager_destroy(nm2);
	fh_assert_no_destructive_commands(&e.host);
	env_done(&e);
	printf("ok: ip_forward is only restored when Syncd enabled it and nothing else needs it, even after a crash\n");
}

static void test_degraded_paths_never_fail_the_link(void)
{
	network_link_t l = loop_link("dev", "ppp0");
	network_config_t c = share_config();
	network_link_status_t st;

	/* No default route: forwarding off, DNS still on, link registered. */
	env_t e;
	env_init(&e, true);
	write_file(e.routes, ROUTES_NONE);
	network_manager_t *nm = network_manager_create(&c, &e.hooks);
	assert(network_manager_link_up(nm, &l, &st) == 1);
	assert(st.registered && !st.forwarding_active && !st.masquerade_active && st.dns_active);
	assert(strstr(st.detail, "no IPv4 default route"));
	assert(read_flag(e.ip_forward) == 0);
	assert(fh_chain(&e.host, "DOCKER-USER")->count == 0 && strstr(e.host.last_script, "redirect"));
	network_manager_destroy(nm);
	assert(!e.host.table_present && port_free(DNS_PORT));
	env_done(&e);

	/* No resolver known: DNS off, forwarding still on. */
	env_init(&e, true);
	write_file(e.resolv, "# nothing here\nnameserver fe80::1\n");
	nm = network_manager_create(&c, &e.hooks);
	assert(network_manager_link_up(nm, &l, &st) == 1);
	assert(st.forwarding_active && st.masquerade_active && !st.dns_active && strstr(st.detail, "dns off"));
	assert(!strstr(e.host.last_script, "redirect") && strstr(e.host.last_script, "masquerade"));
	network_manager_destroy(nm);
	env_done(&e);

	/* nft fails: everything for this link is rolled back, sysctl included. */
	env_init(&e, true);
	e.host.nft_fail_next_load = true;
	nm = network_manager_create(&c, &e.hooks);
	assert(network_manager_link_up(nm, &l, &st) == 1);
	assert(st.registered && !st.forwarding_active && !st.masquerade_active && !st.dns_active);
	assert(strstr(st.detail, "firewall:"));
	assert(!e.host.table_present && fh_chain(&e.host, "DOCKER-USER")->count == 0);
	assert(port_free(DNS_PORT) && read_flag(e.ip_forward) == 0);
	assert(network_manager_link_count(nm) == 1); /* still a registered link: RAPI is unaffected */
	network_manager_destroy(nm);
	env_done(&e);

	/* nft not installed at all. */
	env_init(&e, true);
	e.host.nft_installed = false;
	nm = network_manager_create(&c, &e.hooks);
	assert(network_manager_startup_reconcile(nm) == -1);
	assert(network_manager_link_up(nm, &l, &st) == 1 && !st.forwarding_active && strstr(st.detail, "nftables"));
	network_manager_destroy(nm);
	env_done(&e);

	/* ip_forward not writable. */
	env_init(&e, true);
	e.hooks.ip_forward_path = "/nonexistent/dir/ip_forward";
	nm = network_manager_create(&c, &e.hooks);
	assert(network_manager_link_up(nm, &l, &st) == 1);
	assert(!st.forwarding_active && st.dns_active && strstr(st.detail, "ip_forward"));
	network_manager_destroy(nm);
	env_done(&e);

	/* Garbage link descriptions are refused outright (the only -1). */
	env_init(&e, true);
	nm = network_manager_create(&c, &e.hooks);
	network_link_t bad = loop_link("dev", "ppp0\"; flush ruleset");
	assert(network_manager_link_up(nm, &bad, &st) == -1 && e.host.log_count == 0);
	bad = loop_link("dev", "ppp0");
	snprintf(bad.peer_ip, sizeof(bad.peer_ip), "nope");
	assert(network_manager_link_up(nm, &bad, &st) == -1);
	assert(network_manager_link_count(nm) == 0);
	network_manager_destroy(nm);
	env_done(&e);
	printf("ok: missing route/resolver/nft/sysctl degrade one service each, roll back cleanly, never block the link\n");
}

static void test_opt_in_combinations(void)
{
	network_link_t l = loop_link("dev", "ppp0");
	network_link_status_t st;
	env_t e;

	/* Forwarding without masquerade (routed setup). */
	env_init(&e, true);
	network_config_t c;
	network_config_defaults(&c);
	c.forwarding = true;
	network_manager_t *nm = network_manager_create(&c, &e.hooks);
	assert(network_manager_link_up(nm, &l, &st) == 0);
	assert(st.forwarding_active && !st.masquerade_active && !st.dns_active);
	assert(!strstr(e.host.last_script, "masquerade") && !strstr(e.host.last_script, "redirect"));
	assert(port_free(DNS_PORT));
	network_manager_destroy(nm);
	env_done(&e);

	/* Masquerade without forwarding is ignored and says so. */
	env_init(&e, true);
	network_config_defaults(&c);
	c.masquerade = true;
	nm = network_manager_create(&c, &e.hooks);
	assert(network_manager_link_up(nm, &l, &st) == 0);
	assert(!st.forwarding_active && !st.masquerade_active && strstr(st.detail, "masquerade ignored"));
	assert(e.host.log_count == 0 && read_flag(e.ip_forward) == 0);
	network_manager_destroy(nm);
	env_done(&e);

	/* DNS only. */
	env_init(&e, true);
	network_config_defaults(&c);
	c.dns_forwarding = true;
	c.dns_port = DNS_PORT;
	nm = network_manager_create(&c, &e.hooks);
	assert(network_manager_link_up(nm, &l, &st) == 0);
	assert(!st.forwarding_active && st.dns_active && read_flag(e.ip_forward) == 0);
	assert(!fh_log_contains(&e.host, "iptables"));
	network_manager_destroy(nm);
	env_done(&e);

	/* Master switch off overrides everything. */
	env_init(&e, true);
	c = share_config();
	c.enabled = false;
	nm = network_manager_create(&c, &e.hooks);
	assert(network_manager_link_up(nm, &l, &st) == 0);
	assert(!st.forwarding_active && !st.dns_active && e.host.log_count == 0 && strstr(st.detail, "disabled"));
	network_manager_destroy(nm);
	env_done(&e);

	/* manage_rules = false: sysctl + DNS forwarder, but not one firewall command. */
	env_init(&e, true);
	c = share_config();
	c.manage_rules = false;
	nm = network_manager_create(&c, &e.hooks);
	assert(network_manager_startup_reconcile(nm) == 0);
	assert(network_manager_link_up(nm, &l, &st) == 0);
	assert(st.forwarding_active && st.dns_active && !st.firewall_managed && strstr(st.detail, "manage_rules"));
	assert(e.host.log_count == 0 && read_flag(e.ip_forward) == 1 && !port_free(DNS_PORT));
	network_manager_tick(nm);
	network_manager_destroy(nm);
	assert(e.host.log_count == 0 && port_free(DNS_PORT));
	env_done(&e);

	/* Explicit upstream interface and resolvers bypass discovery. */
	env_init(&e, true);
	write_file(e.routes, ROUTES_NONE);
	write_file(e.resolv, "");
	c = share_config();
	char err[128];
	assert(network_config_set(&c, "network.forwarding.upstream_interface", "wlan0", err, sizeof(err)));
	assert(network_config_set(&c, "network.forwarding.dns_upstreams", "192.168.1.254, 9.9.9.9", err, sizeof(err)));
	nm = network_manager_create(&c, &e.hooks);
	assert(network_manager_link_up(nm, &l, &st) == 0);
	assert(!strcmp(st.upstream_if, "wlan0") && !strcmp(st.dns_upstream, "192.168.1.254"));
	network_manager_destroy(nm);
	env_done(&e);
	printf("ok: forwarding, masquerade and DNS are independent opt-ins; manage_rules=false issues no firewall commands\n");
}

static void test_two_links_and_reregistration(void)
{
	env_t e;
	env_init(&e, true);
	network_config_t c = share_config();
	network_manager_t *nm = network_manager_create(&c, &e.hooks);

	network_link_t a = loop_link("/dev/ttyUSB0", "ppp0");
	network_link_t b = loop_link("/dev/ttyUSB1", "ppp1");
	snprintf(b.local_ip, sizeof(b.local_ip), "127.0.0.4");
	snprintf(b.peer_ip, sizeof(b.peer_ip), "127.0.0.5");
	network_link_status_t sa, sb;
	assert(network_manager_link_up(nm, &a, &sa) == 0);
	assert(network_manager_link_up(nm, &b, &sb) == 0);
	assert(sa.dns_port == DNS_PORT && sb.dns_port == DNS_PORT); /* different addresses, same port is fine */
	assert(network_manager_link_count(nm) == 2);
	assert(fh_chain(&e.host, "DOCKER-USER")->count == 4);
	assert(strstr(e.host.last_script, "syncd:ttyUSB0 nat") && strstr(e.host.last_script, "syncd:ttyUSB1 nat"));

	/* Registering the same id again replaces it (no duplicate rules, no second listener). */
	assert(network_manager_link_up(nm, &a, &sa) == 0);
	assert(network_manager_link_count(nm) == 2 && fh_chain(&e.host, "DOCKER-USER")->count == 4);

	/* One device leaves: the other keeps everything, forwarding stays on. */
	network_manager_link_down(nm, "/dev/ttyUSB0");
	assert(fh_chain(&e.host, "DOCKER-USER")->count == 2);
	assert(fh_count_matching(&e.host, "DOCKER-USER", "syncd:ttyUSB1") == 2);
	assert(!strstr(e.host.last_script, "ttyUSB0") && strstr(e.host.last_script, "syncd:ttyUSB1 nat"));
	assert(read_flag(e.ip_forward) == 1);
	assert(network_manager_link_status(nm, "/dev/ttyUSB1", &sb) && sb.forwarding_active);

	/* destroy() is the safety net for whatever is still registered. */
	network_manager_destroy(nm);
	assert(!e.host.table_present && fh_chain(&e.host, "DOCKER-USER")->count == 0);
	assert(read_flag(e.ip_forward) == 0);
	fh_assert_no_destructive_commands(&e.host);
	env_done(&e);
	printf("ok: two devices are tracked separately; re-registration replaces; destroy releases the rest\n");
}

static void test_tick_housekeeping(void)
{
	env_t e;
	env_init(&e, true);
	network_config_t c = share_config();
	network_manager_t *nm = network_manager_create(&c, &e.hooks);
	network_link_t l = loop_link("dev", "ppp0");
	network_link_status_t st;
	assert(network_manager_link_up(nm, &l, &st) == 0);

	/* Default route moves to wlan0: rules follow, old ones are gone. */
	write_file(e.routes, ROUTES_WLAN0);
	network_manager_tick(nm);
	assert(network_manager_link_status(nm, "dev", &st) && !strcmp(st.upstream_if, "wlan0"));
	assert(strstr(e.host.last_script, "oifname \"wlan0\"") && !strstr(e.host.last_script, "eth0"));
	assert(fh_count_matching(&e.host, "DOCKER-USER", "wlan0") == 2);
	assert(fh_count_matching(&e.host, "DOCKER-USER", "eth0") == 0);

	/* Something flushed the nft ruleset: noticed and re-installed. */
	e.host.table_present = false;
	network_manager_tick(nm);
	assert(e.host.table_present && fh_chain(&e.host, "DOCKER-USER")->count == 2);

	/* pppd died / cable pulled: the interface is gone, services are released
	 * without anyone calling link_down. */
	e.iface_gone = true;
	network_manager_tick(nm);
	assert(network_manager_link_count(nm) == 0);
	assert(!e.host.table_present && fh_chain(&e.host, "DOCKER-USER")->count == 0);
	assert(port_free(DNS_PORT) && read_flag(e.ip_forward) == 0);
	network_manager_link_down(nm, "dev"); /* the session's own teardown arriving later is harmless */

	network_manager_destroy(nm);
	network_manager_tick(NULL);
	fh_assert_no_destructive_commands(&e.host);
	env_done(&e);
	printf("ok: tick follows a moved default route, repairs flushed rules, and cleans up a vanished interface\n");
}

static void test_config_file(void)
{
	const char *path = "/tmp/syncd_test_syncd.conf";
	write_file(path,
		"# Syncd configuration\n"
		"[connectivity]\n"
		"preferred_transport = \"usb\"   # some other subsystem's section: skipped\n"
		"\n"
		"[network]\n"
		"enabled = true\n"
		"[network.ppp]\n"
		"enabled = true\n"
		"address_pool = \"192.168.131.0/24\"\n"
		"addressing = \"legacy\"\n"
		"[network.forwarding]\n"
		"enabled = true\n"
		"masquerade = true\n"
		"dns_forwarding = true\n"
		"upstream_interface = \"auto\"\n"
		"dns_upstreams = \"192.168.1.254,1.1.1.1\"  # comment after a string\n"
		"dns_port = 5400\n"
		"[network.firewall]\n"
		"manage_rules = true\n"
		"bridge_chain = \"DOCKER-USER\"\n"
		"[services]\n"
		"rra_enabled = true\n");
	network_config_t c;
	network_config_defaults(&c);
	char err[200];
	assert(network_config_load_file(&c, path, err, sizeof(err)) == 0);
	assert(c.enabled && c.forwarding && c.masquerade && c.dns_forwarding && c.manage_rules && c.legacy_addressing);
	assert(c.upstream_interface[0] == '\0' && c.dns_port == 5400);
	assert(c.dns_upstream_count == 2 && !strcmp(c.dns_upstreams[0], "192.168.1.254") && !strcmp(c.dns_upstreams[1], "1.1.1.1"));
	assert(!strcmp(c.bridge_chain, "DOCKER-USER"));

	assert(network_config_load_file(&c, "/tmp/syncd_test_no_such.conf", err, sizeof(err)) == 1);

	/* Errors name the file and line; nothing is silently ignored inside [network...]. */
	write_file(path, "[network.forwarding]\nenabled = maybe\n");
	assert(network_config_load_file(&c, path, err, sizeof(err)) == -1 && strstr(err, ":2:") && strstr(err, "maybe"));
	write_file(path, "[network.forwarding]\nenbaled = true\n");
	assert(network_config_load_file(&c, path, err, sizeof(err)) == -1 && strstr(err, "unknown setting"));
	write_file(path, "[network.ppp]\naddress_pool = \"192.168.131.9/24\"\n");
	assert(network_config_load_file(&c, path, err, sizeof(err)) == -1);
	write_file(path, "[network\nenabled = true\n");
	assert(network_config_load_file(&c, path, err, sizeof(err)) == -1);
	write_file(path, "[network.firewall]\nbridge_chain = \"FORWARD; -F\"\n");
	assert(network_config_load_file(&c, path, err, sizeof(err)) == -1);
	write_file(path, "[network.forwarding]\ndns_port = 53\n"); /* privileged/host-owned ports refused */
	assert(network_config_load_file(&c, path, err, sizeof(err)) == -1);
	unlink(path);

	network_config_defaults(&c);
	assert(network_config_set(&c, "connectivity.irda.enabled", "true", err, sizeof(err))); /* not ours: ignored */
	assert(network_config_set(&c, "network.ppp.addressing", "pool", err, sizeof(err)) && !c.legacy_addressing);
	assert(!network_config_set(&c, "network.forwarding.upstream_interface", "eth0; x", err, sizeof(err)));
	assert(!network_config_set(&c, "network.forwarding.dns_upstreams", "1.1.1.1,2.2.2.2,3.3.3.3,4.4.4.4", err, sizeof(err)));

	/* A bad pool in a hand-built config makes create() fail instead of misallocating. */
	network_config_defaults(&c);
	snprintf(c.address_pool, sizeof(c.address_pool), "garbage");
	assert(!network_manager_create(&c, NULL));
	printf("ok: the [network...] config sections load, validate, and report errors with file:line\n");
}

int main(void)
{
	test_defaults_do_nothing();
	test_full_share_up_and_down();
	test_ip_forward_restore_policy();
	test_degraded_paths_never_fail_the_link();
	test_opt_in_combinations();
	test_two_links_and_reregistration();
	test_tick_housekeeping();
	test_config_file();
	printf("All network manager tests passed.\n");
	return 0;
}
