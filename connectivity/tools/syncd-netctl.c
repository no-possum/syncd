/* SPDX-License-Identifier: MIT */
/*
 * syncd-netctl — drives Syncd's network manager by hand, without a device.
 *
 *   syncd-netctl render  --iface IF --local IP --peer IP [options]
 *       Print the nft transaction Syncd would load for that link. Touches
 *       nothing; needs no privileges.
 *
 *   syncd-netctl run     --iface IF --local IP --peer IP [options]
 *       Register the link with the network manager exactly as syncd does after
 *       a device authenticates, hold it until SIGINT/SIGTERM (or until the
 *       interface disappears), then tear everything down. Needs root. Used by
 *       connectivity/tests/netns_nat_test.sh and for diagnosing a live ppp0
 *       while syncd itself runs WITHOUT network sharing.
 *
 *   syncd-netctl cleanup [options]
 *       Remove whatever a crashed syncd/syncd-netctl left behind: the owned
 *       nft table and the tagged iptables bridge rules. Needs root. Do not run
 *       it while a syncd with network sharing is active: it would remove that
 *       daemon's rules too (syncd puts them back within ~30 s).
 *
 * Options (all subcommands):
 *   --config FILE            [network...] sections, same file syncd reads
 *   --set network.KEY=VALUE  any single setting (repeatable)
 *   --share                  shorthand: forwarding + masquerade + DNS on
 *   --id NAME                session id used in rule comments (default: IF)
 *   --state-file PATH        where "Syncd enabled ip_forward" is remembered
 *                            (default /run/syncd-network.state; the netns test
 *                            uses its own so it cannot disturb a live syncd)
 *
 * This is a diagnostic/test tool, not a second daemon: do not point it at a
 * link that a network-sharing syncd already manages (same table name).
 */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "../network/network_manager.h"
#include "../../support/version_flag.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static volatile sig_atomic_t g_stop = 0;

static void on_signal(int sig)
{
	(void)sig;
	g_stop = 1;
}

static int usage(void)
{
	fprintf(stderr,
		"usage: syncd-netctl render|run --iface IF --local IP --peer IP [--id NAME] [--share]\n"
		"                    [--config FILE] [--set network.KEY=VALUE]... [--state-file PATH]\n"
		"       syncd-netctl cleanup [--config FILE] [--set network.KEY=VALUE]... [--state-file PATH]\n");
	return 2;
}

int main(int argc, char **argv)
{
	if (version_flag(argc, argv, "syncd-netctl"))
		return 0;
	if (argc < 2)
		return usage();
	const char *cmd = argv[1];

	network_config_t cfg;
	network_config_defaults(&cfg);
	network_link_t link;
	memset(&link, 0, sizeof(link));
	const char *id = NULL;
	char err[256];
	network_hooks_t hooks;
	memset(&hooks, 0, sizeof(hooks));

	/* --config first, so --set/--share override the file regardless of order. */
	for (int i = 2; i + 1 < argc; i++) {
		if (strcmp(argv[i], "--config") == 0) {
			int rc = network_config_load_file(&cfg, argv[i + 1], err, sizeof(err));
			if (rc != 0) {
				fprintf(stderr, "syncd-netctl: %s\n", rc < 0 ? err : "config file does not exist");
				return 2;
			}
		}
	}
	for (int i = 2; i < argc; i++) {
		const char *a = argv[i];
		const char *v = i + 1 < argc ? argv[i + 1] : NULL;
		if (!strcmp(a, "--config") && v) {
			i++;
		} else if (!strcmp(a, "--iface") && v) {
			snprintf(link.ifname, sizeof(link.ifname), "%s", v);
			i++;
		} else if (!strcmp(a, "--local") && v) {
			snprintf(link.local_ip, sizeof(link.local_ip), "%s", v);
			i++;
		} else if (!strcmp(a, "--peer") && v) {
			snprintf(link.peer_ip, sizeof(link.peer_ip), "%s", v);
			i++;
		} else if (!strcmp(a, "--id") && v) {
			id = v;
			i++;
		} else if (!strcmp(a, "--state-file") && v) {
			hooks.state_path = v;
			i++;
		} else if (!strcmp(a, "--share")) {
			cfg.forwarding = cfg.masquerade = cfg.dns_forwarding = true;
		} else if (!strcmp(a, "--set") && v) {
			char kv[200];
			snprintf(kv, sizeof(kv), "%s", v);
			char *eq = strchr(kv, '=');
			if (!eq || strncmp(kv, "network.", 8) != 0) {
				fprintf(stderr, "syncd-netctl: --set expects network.<key>=<value>\n");
				return 2;
			}
			*eq = '\0';
			if (!network_config_set(&cfg, kv, eq + 1, err, sizeof(err))) {
				fprintf(stderr, "syncd-netctl: %s\n", err);
				return 2;
			}
			i++;
		} else {
			return usage();
		}
	}
	snprintf(link.id, sizeof(link.id), "%s", id ? id : link.ifname);

	if (!strcmp(cmd, "cleanup")) {
		network_manager_t *nm = network_manager_create(&cfg, &hooks);
		if (!nm)
			return 1;
		int removed = network_manager_startup_reconcile(nm);
		network_manager_destroy(nm);
		if (removed < 0) {
			fprintf(stderr, "syncd-netctl: nft could not be run\n");
			return 1;
		}
		printf("removed %d stale item(s)\n", removed);
		return 0;
	}

	if (!link.ifname[0] || !link.local_ip[0] || !link.peer_ip[0])
		return usage();

	if (!strcmp(cmd, "render")) {
		/* Shows the shape of the rules; the upstream interface and DNS port are
		 * resolved at run time, so placeholders stand in when not configured. */
		firewall_session_t s;
		memset(&s, 0, sizeof(s));
		firewall_sanitize_id(link.id, s.id, sizeof(s.id));
		snprintf(s.ifname, sizeof(s.ifname), "%s", link.ifname);
		snprintf(s.local_ip, sizeof(s.local_ip), "%s", link.local_ip);
		snprintf(s.peer_ip, sizeof(s.peer_ip), "%s", link.peer_ip);
		s.forward = cfg.enabled && cfg.forwarding;
		s.masquerade = s.forward && cfg.masquerade;
		if (s.forward)
			snprintf(s.upstream_if, sizeof(s.upstream_if), "%s",
				cfg.upstream_interface[0] ? cfg.upstream_interface : "UPSTREAM");
		if (cfg.enabled && cfg.dns_forwarding)
			s.dns_redirect_port = cfg.dns_port ? cfg.dns_port : DNS_FORWARDER_DEFAULT_PORT;
		char script[8192];
		if (!firewall_session_valid(&s, err, sizeof(err)) ||
		    firewall_render_ruleset(cfg.table_name, &s, (s.forward || s.dns_redirect_port) ? 1 : 0,
				script, sizeof(script)) < 0) {
			fprintf(stderr, "syncd-netctl: cannot render: %s\n", err);
			return 1;
		}
		fputs(script, stdout);
		return 0;
	}

	if (strcmp(cmd, "run") != 0)
		return usage();

	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);
	signal(SIGPIPE, SIG_IGN);
	setvbuf(stdout, NULL, _IOLBF, 0);

	network_manager_t *nm = network_manager_create(&cfg, &hooks);
	if (!nm)
		return 1;
	network_manager_startup_reconcile(nm);

	network_link_status_t st;
	int rc = network_manager_link_up(nm, &link, &st);
	if (rc < 0) {
		fprintf(stderr, "syncd-netctl: %s\n", st.detail);
		network_manager_destroy(nm);
		return 1;
	}
	char summary[256];
	network_link_status_describe(&st, summary, sizeof(summary));
	printf("%s: %s%s%s\n", link.ifname, summary, rc ? " — DEGRADED: " : "", rc ? st.detail : "");
	printf("ready\n");

	while (!g_stop && network_manager_link_count(nm) > 0) {
		network_manager_tick(nm);
		usleep(200 * 1000);
	}

	dns_forwarder_stats_t ds;
	if (network_manager_dns_stats(nm, link.id, &ds))
		printf("dns: udp=%lu tcp=%lu answered=%lu servfail=%lu failovers=%lu foreign=%lu overload=%lu\n",
			ds.udp_queries, ds.tcp_queries, ds.answered, ds.servfail, ds.failovers,
			ds.dropped_foreign, ds.dropped_overload);
	network_manager_destroy(nm);
	printf("torn down\n");
	return rc;
}
