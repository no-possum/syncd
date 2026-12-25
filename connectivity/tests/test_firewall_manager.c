/* SPDX-License-Identifier: MIT */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "../network/firewall_manager.h"
#include "fake_host_firewall.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

/* The observed M013 fixture: ppp0, 192.168.131.1 <-> .129, upstream eth0. */
static firewall_session_t jornada(void)
{
	firewall_session_t s;
	memset(&s, 0, sizeof(s));
	snprintf(s.id, sizeof(s.id), "ttyUSB0");
	snprintf(s.ifname, sizeof(s.ifname), "ppp0");
	snprintf(s.local_ip, sizeof(s.local_ip), "192.168.131.1");
	snprintf(s.peer_ip, sizeof(s.peer_ip), "192.168.131.129");
	snprintf(s.upstream_if, sizeof(s.upstream_if), "eth0");
	s.forward = true;
	s.masquerade = true;
	s.dns_redirect_port = 5353;
	return s;
}

static firewall_session_t second_device(void)
{
	firewall_session_t s = jornada();
	snprintf(s.id, sizeof(s.id), "ttyUSB1");
	snprintf(s.ifname, sizeof(s.ifname), "ppp1");
	snprintf(s.local_ip, sizeof(s.local_ip), "192.168.131.2");
	snprintf(s.peer_ip, sizeof(s.peer_ip), "192.168.131.130");
	s.dns_redirect_port = 5354;
	return s;
}

static firewall_manager_t *make(fake_host_t *h, const char *bridge)
{
	firewall_config_t c = { .exec = fake_host_exec, .exec_ctx = h, .bridge_chain = bridge };
	firewall_manager_t *fw = firewall_manager_create(&c);
	assert(fw);
	return fw;
}

#define OUT_RULE "-i ppp0 -o eth0 -s 192.168.131.129/32 -m comment --comment syncd:ttyUSB0 -j ACCEPT"
#define IN_RULE "-i eth0 -o ppp0 -d 192.168.131.129/32 -m conntrack --ctstate RELATED,ESTABLISHED " \
	"-m comment --comment syncd:ttyUSB0 -j ACCEPT"

static void test_render_golden(void)
{
	firewall_session_t s = jornada();
	char out[4096];
	int n = firewall_render_ruleset("syncd", &s, 1, out, sizeof(out));
	assert(n > 0 && (size_t)n == strlen(out));
	const char *expect =
		"add table ip syncd\n"
		"delete table ip syncd\n"
		"table ip syncd {\n"
		"\tchain prerouting {\n"
		"\t\ttype nat hook prerouting priority -110; policy accept;\n"
		"\t\tiifname \"ppp0\" ip saddr 192.168.131.129 ip daddr 192.168.131.1 udp dport 53 counter redirect to :5353 comment \"syncd:ttyUSB0 dns-udp\"\n"
		"\t\tiifname \"ppp0\" ip saddr 192.168.131.129 ip daddr 192.168.131.1 tcp dport 53 counter redirect to :5353 comment \"syncd:ttyUSB0 dns-tcp\"\n"
		"\t}\n"
		"\tchain forward {\n"
		"\t\ttype filter hook forward priority -10; policy accept;\n"
		"\t\tiifname \"ppp0\" oifname \"eth0\" ip saddr 192.168.131.129 counter accept comment \"syncd:ttyUSB0 out\"\n"
		"\t\tiifname \"eth0\" oifname \"ppp0\" ip daddr 192.168.131.129 ct state established,related counter accept comment \"syncd:ttyUSB0 in\"\n"
		"\t}\n"
		"\tchain postrouting {\n"
		"\t\ttype nat hook postrouting priority 90; policy accept;\n"
		"\t\toifname \"eth0\" ip saddr 192.168.131.129 counter masquerade comment \"syncd:ttyUSB0 nat\"\n"
		"\t}\n"
		"}\n";
	if (strcmp(out, expect) != 0) {
		fprintf(stderr, "--- got ---\n%s--- expected ---\n%s", out, expect);
		assert(!"rendered ruleset differs from the golden text");
	}

	/* No sessions: the transaction only removes the owned table. */
	n = firewall_render_ruleset("syncd", NULL, 0, out, sizeof(out));
	assert(n > 0 && strcmp(out, "add table ip syncd\ndelete table ip syncd\n") == 0);

	/* Opt-in pieces really are separate. */
	s.masquerade = false;
	s.dns_redirect_port = 0;
	firewall_render_ruleset("syncd", &s, 1, out, sizeof(out));
	assert(!strstr(out, "masquerade") && !strstr(out, "redirect") && strstr(out, "counter accept"));
	s = jornada();
	s.forward = s.masquerade = false;
	s.upstream_if[0] = '\0';
	firewall_render_ruleset("syncd", &s, 1, out, sizeof(out));
	assert(strstr(out, "redirect to :5353") && !strstr(out, "masquerade") && !strstr(out, "oifname"));

	/* Too small a buffer is an error, never a truncated (partial) ruleset. */
	char tiny[64];
	s = jornada();
	assert(firewall_render_ruleset("syncd", &s, 1, tiny, sizeof(tiny)) == -1);
	printf("ok: the rendered nft transaction matches the golden text; each service renders independently\n");
}

static void test_validation_blocks_injection(void)
{
	char err[128], out[4096];
	firewall_session_t s = jornada();
	assert(firewall_session_valid(&s, err, sizeof(err)));

	s = jornada();
	snprintf(s.ifname, sizeof(s.ifname), "ppp0\"; flush ruleset");
	assert(!firewall_session_valid(&s, err, sizeof(err)));
	assert(firewall_render_ruleset("syncd", &s, 1, out, sizeof(out)) == -1);

	s = jornada();
	snprintf(s.peer_ip, sizeof(s.peer_ip), "1.2.3.4;drop");
	assert(!firewall_session_valid(&s, err, sizeof(err)));
	s = jornada();
	snprintf(s.peer_ip, sizeof(s.peer_ip), "192.168.131");
	assert(!firewall_session_valid(&s, err, sizeof(err)));
	s = jornada();
	snprintf(s.id, sizeof(s.id), "a b");
	assert(!firewall_session_valid(&s, err, sizeof(err)));
	s = jornada();
	s.upstream_if[0] = '\0';
	assert(!firewall_session_valid(&s, err, sizeof(err))); /* forwarding needs an upstream */
	s = jornada();
	snprintf(s.upstream_if, sizeof(s.upstream_if), "ppp0");
	assert(!firewall_session_valid(&s, err, sizeof(err))); /* ...that is not the link itself */
	s = jornada();
	s.forward = false;
	assert(!firewall_session_valid(&s, err, sizeof(err))); /* masquerade without forwarding */
	assert(firewall_render_ruleset("bad name", NULL, 0, out, sizeof(out)) == -1);

	char id[FIREWALL_ID_MAX];
	firewall_sanitize_id("/dev/ttyUSB0", id, sizeof(id));
	assert(strcmp(id, "ttyUSB0") == 0);
	firewall_sanitize_id("/devices/usb 1/1-1:1.0\"x", id, sizeof(id));
	assert(strcmp(id, "1-1_1.0_x") == 0);
	firewall_sanitize_id("", id, sizeof(id));
	assert(strcmp(id, "link") == 0);
	printf("ok: names and addresses are validated before they reach a ruleset; ids are sanitised\n");
}

static void test_docker_host_uses_docker_user_and_cleans_up(void)
{
	fake_host_t h;
	fh_init(&h);
	fh_make_docker_host(&h);
	/* An administrator's own DOCKER-USER rule that happens to look like ours. */
	fh_add_host_rule(&h, "DOCKER-USER", "-i ppp0 -o eth0 -s 192.168.131.129/32 -j ACCEPT");

	firewall_manager_t *fw = make(&h, NULL);
	firewall_session_t s = jornada();
	char err[256];
	assert(firewall_manager_apply(fw, &s, 1, err, sizeof(err)) == 0);

	assert(h.table_present && strstr(h.last_script, "masquerade"));
	assert(strcmp(firewall_manager_bridge_chain(fw), "DOCKER-USER") == 0);
	fh_chain_t *du = fh_chain(&h, "DOCKER-USER");
	assert(du->count == 3);
	assert(fh_rule_index(du, OUT_RULE) >= 0 && fh_rule_index(du, IN_RULE) >= 0);
	assert(fh_rule_index(du, OUT_RULE) < 2 && fh_rule_index(du, IN_RULE) < 2); /* inserted ahead of host rules */
	/* Docker's own chains: untouched. */
	assert(fh_chain(&h, "FORWARD")->count == 2 && strcmp(fh_chain(&h, "FORWARD")->policy, "DROP") == 0);
	assert(fh_chain(&h, "DOCKER-FORWARD")->count == 1);
	assert(firewall_manager_check(fw));

	/* Applying the same state again adds nothing. */
	assert(firewall_manager_apply(fw, &s, 1, err, sizeof(err)) == 0);
	assert(du->count == 3);

	/* Teardown: only Syncd's two rules and its table go away. */
	assert(firewall_manager_apply(fw, NULL, 0, err, sizeof(err)) == 0);
	assert(!h.table_present);
	assert(du->count == 1 && strcmp(du->rules[0], "-i ppp0 -o eth0 -s 192.168.131.129/32 -j ACCEPT") == 0);
	assert(fh_chain(&h, "FORWARD")->count == 2 && fh_chain(&h, "DOCKER-FORWARD")->count == 1);
	assert(firewall_manager_bridge_chain(fw)[0] == '\0');

	fh_assert_no_destructive_commands(&h);
	firewall_manager_destroy(fw);
	printf("ok: Docker host: accepts go into DOCKER-USER, Docker/admin rules untouched, exact cleanup\n");
}

static void test_bridge_chain_selection(void)
{
	char err[256];
	firewall_session_t s = jornada();

	/* DROP policy, no Docker: FORWARD itself. */
	fake_host_t h;
	fh_init(&h);
	fh_add_chain(&h, "FORWARD", "DROP");
	firewall_manager_t *fw = make(&h, NULL);
	assert(firewall_manager_apply(fw, &s, 1, err, sizeof(err)) == 0);
	assert(strcmp(firewall_manager_bridge_chain(fw), "FORWARD") == 0 && fh_chain(&h, "FORWARD")->count == 2);
	assert(firewall_manager_apply(fw, NULL, 0, err, sizeof(err)) == 0 && fh_chain(&h, "FORWARD")->count == 0);
	assert(strcmp(fh_chain(&h, "FORWARD")->policy, "DROP") == 0);
	fh_assert_no_destructive_commands(&h);
	firewall_manager_destroy(fw);

	/* ACCEPT policy but a non-empty FORWARD (ufw-style: rules may reject later). */
	fh_init(&h);
	fh_add_chain(&h, "FORWARD", "ACCEPT");
	fh_add_host_rule(&h, "FORWARD", "-j REJECT");
	fw = make(&h, NULL);
	assert(firewall_manager_apply(fw, &s, 1, err, sizeof(err)) == 0);
	assert(fh_chain(&h, "FORWARD")->count == 3 && strcmp(fh_chain(&h, "FORWARD")->rules[2], "-j REJECT") == 0);
	firewall_manager_apply(fw, NULL, 0, err, sizeof(err));
	firewall_manager_destroy(fw);

	/* Open host (ACCEPT, empty): the owned table is enough, iptables is left alone. */
	fh_init(&h);
	fh_add_chain(&h, "FORWARD", "ACCEPT");
	fw = make(&h, NULL);
	assert(firewall_manager_apply(fw, &s, 1, err, sizeof(err)) == 0);
	assert(h.table_present && fh_chain(&h, "FORWARD")->count == 0);
	assert(firewall_manager_bridge_chain(fw)[0] == '\0' && firewall_manager_check(fw));
	firewall_manager_apply(fw, NULL, 0, err, sizeof(err));
	firewall_manager_destroy(fw);

	/* No iptables binary at all (pure-nftables host). */
	fh_init(&h);
	h.iptables_installed = false;
	fw = make(&h, NULL);
	assert(firewall_manager_apply(fw, &s, 1, err, sizeof(err)) == 0 && h.table_present);
	assert(firewall_manager_apply(fw, NULL, 0, err, sizeof(err)) == 0 && !h.table_present);
	firewall_manager_destroy(fw);

	/* "none": never touches iptables even on a Docker host. */
	fh_init(&h);
	fh_make_docker_host(&h);
	fw = make(&h, "none");
	assert(firewall_manager_apply(fw, &s, 1, err, sizeof(err)) == 0);
	assert(fh_chain(&h, "DOCKER-USER")->count == 0 && !fh_log_contains(&h, "iptables"));
	firewall_manager_apply(fw, NULL, 0, err, sizeof(err));
	firewall_manager_destroy(fw);

	/* Explicit chain name wins over detection. */
	fh_init(&h);
	fh_make_docker_host(&h);
	fh_add_chain(&h, "MY-FWD", NULL);
	fw = make(&h, "MY-FWD");
	assert(firewall_manager_apply(fw, &s, 1, err, sizeof(err)) == 0);
	assert(fh_chain(&h, "MY-FWD")->count == 2 && fh_chain(&h, "DOCKER-USER")->count == 0);
	firewall_manager_apply(fw, NULL, 0, err, sizeof(err));
	assert(fh_chain(&h, "MY-FWD")->count == 0);
	firewall_manager_destroy(fw);

	/* DNS-only session (no forwarding): no bridge rules, iptables not even queried. */
	fh_init(&h);
	fh_make_docker_host(&h);
	fw = make(&h, NULL);
	firewall_session_t dns_only = jornada();
	dns_only.forward = dns_only.masquerade = false;
	dns_only.upstream_if[0] = '\0';
	assert(firewall_manager_apply(fw, &dns_only, 1, err, sizeof(err)) == 0);
	assert(h.table_present && !fh_log_contains(&h, "iptables"));
	firewall_manager_apply(fw, NULL, 0, err, sizeof(err));
	firewall_manager_destroy(fw);
	printf("ok: bridge chain: DOCKER-USER > FORWARD (drop/non-empty) > none; 'none' and explicit names honoured\n");
}

static void test_two_sessions_are_isolated(void)
{
	fake_host_t h;
	fh_init(&h);
	fh_make_docker_host(&h);
	firewall_manager_t *fw = make(&h, NULL);
	char err[256];

	firewall_session_t both[2] = { jornada(), second_device() };
	assert(firewall_manager_apply(fw, both, 2, err, sizeof(err)) == 0);
	assert(fh_chain(&h, "DOCKER-USER")->count == 4);
	assert(strstr(h.last_script, "syncd:ttyUSB0 nat") && strstr(h.last_script, "syncd:ttyUSB1 nat"));
	assert(strstr(h.last_script, "redirect to :5353") && strstr(h.last_script, "redirect to :5354"));

	/* First device leaves: the second one's rules must survive, unchanged. */
	assert(firewall_manager_apply(fw, &both[1], 1, err, sizeof(err)) == 0);
	assert(fh_chain(&h, "DOCKER-USER")->count == 2);
	assert(fh_count_matching(&h, "DOCKER-USER", "syncd:ttyUSB1") == 2);
	assert(fh_count_matching(&h, "DOCKER-USER", "syncd:ttyUSB0") == 0);
	assert(!strstr(h.last_script, "ttyUSB0") && strstr(h.last_script, "syncd:ttyUSB1 nat"));
	assert(firewall_manager_check(fw));

	/* Upstream change for the remaining device: old rules replaced, not duplicated. */
	snprintf(both[1].upstream_if, sizeof(both[1].upstream_if), "wlan0");
	assert(firewall_manager_apply(fw, &both[1], 1, err, sizeof(err)) == 0);
	assert(fh_chain(&h, "DOCKER-USER")->count == 2);
	assert(fh_count_matching(&h, "DOCKER-USER", "wlan0") == 2 && fh_count_matching(&h, "DOCKER-USER", "eth0") == 0);

	assert(firewall_manager_apply(fw, NULL, 0, err, sizeof(err)) == 0);
	assert(fh_chain(&h, "DOCKER-USER")->count == 0 && !h.table_present);
	fh_assert_no_destructive_commands(&h);
	firewall_manager_destroy(fw);
	printf("ok: multiple devices get separate rules; removing or changing one never disturbs another\n");
}

static void test_reconcile_after_crash(void)
{
	fake_host_t h;
	fh_init(&h);
	fh_make_docker_host(&h);
	/* State a crashed daemon left behind. */
	h.table_present = true;
	fh_add_host_rule(&h, "DOCKER-USER", OUT_RULE);
	fh_add_host_rule(&h, "DOCKER-USER", IN_RULE);
	fh_add_host_rule(&h, "FORWARD", "-i ppp3 -o eth0 -s 192.168.131.132/32 -m comment --comment syncd:ttyUSB3 -j ACCEPT");
	/* Things that are NOT Syncd's, including look-alikes. */
	fh_add_host_rule(&h, "DOCKER-USER", "-i ppp0 -o eth0 -s 192.168.131.129/32 -j ACCEPT");
	fh_add_host_rule(&h, "DOCKER-USER", "-s 10.0.0.0/8 -m comment --comment not-syncd:x -j DROP");
	fh_add_host_rule(&h, "DOCKER-USER", "-s 10.1.0.0/16 -m comment --comment mysyncd:ttyUSB0 -j DROP");

	firewall_manager_t *fw = make(&h, NULL);
	assert(firewall_manager_reconcile(fw) == 4); /* table + 3 tagged rules */
	assert(!h.table_present);
	assert(fh_chain(&h, "DOCKER-USER")->count == 3);
	assert(fh_count_matching(&h, "DOCKER-USER", "--comment syncd:") == 0);
	assert(fh_chain(&h, "FORWARD")->count == 2);
	assert(fh_chain(&h, "DOCKER-FORWARD")->count == 1);

	/* Nothing left: a second pass is a no-op. */
	assert(firewall_manager_reconcile(fw) == 0);
	fh_assert_no_destructive_commands(&h);
	firewall_manager_destroy(fw);

	/* nft missing: reported, not fatal. */
	fh_init(&h);
	h.nft_installed = false;
	fw = make(&h, NULL);
	assert(firewall_manager_reconcile(fw) == -1);
	firewall_manager_destroy(fw);
	printf("ok: startup reconcile removes exactly the stale owned table and tagged rules\n");
}

static void test_failures_roll_back(void)
{
	char err[256];
	firewall_session_t s = jornada();

	/* nft transaction fails: nothing installed anywhere. */
	fake_host_t h;
	fh_init(&h);
	fh_make_docker_host(&h);
	h.nft_fail_next_load = true;
	firewall_manager_t *fw = make(&h, NULL);
	assert(firewall_manager_apply(fw, &s, 1, err, sizeof(err)) == -1);
	assert(strstr(err, "simulated nft failure"));
	assert(!h.table_present && fh_chain(&h, "DOCKER-USER")->count == 0);
	firewall_manager_destroy(fw);

	/* nft not installed. */
	fh_init(&h);
	h.nft_installed = false;
	fw = make(&h, NULL);
	assert(firewall_manager_apply(fw, &s, 1, err, sizeof(err)) == -1 && strstr(err, "nftables"));
	firewall_manager_destroy(fw);

	/* iptables refuses the insert: no half-installed session is left in the chain. */
	fh_init(&h);
	fh_make_docker_host(&h);
	h.iptables_fail_inserts = true;
	fw = make(&h, NULL);
	assert(firewall_manager_apply(fw, &s, 1, err, sizeof(err)) == -1);
	assert(fh_chain(&h, "DOCKER-USER")->count == 0);
	/* The caller's rollback (apply without the session) then removes the table too. */
	assert(firewall_manager_apply(fw, NULL, 0, err, sizeof(err)) == 0 && !h.table_present);
	firewall_manager_destroy(fw);

	/* Invalid session: rejected before any command runs. */
	fh_init(&h);
	fw = make(&h, NULL);
	firewall_session_t bad = jornada();
	snprintf(bad.ifname, sizeof(bad.ifname), "p p");
	assert(firewall_manager_apply(fw, &bad, 1, err, sizeof(err)) == -1 && h.log_count == 0);
	firewall_manager_destroy(fw);
	printf("ok: failed nft/iptables steps leave nothing half-installed\n");
}

static void test_check_detects_external_flush_and_reapply_is_clean(void)
{
	fake_host_t h;
	fh_init(&h);
	fh_make_docker_host(&h);
	firewall_manager_t *fw = make(&h, NULL);
	firewall_session_t s = jornada();
	char err[256];
	assert(firewall_manager_apply(fw, &s, 1, err, sizeof(err)) == 0);
	assert(firewall_manager_check(fw));

	/* `systemctl restart nftables` flushed our table but left iptables' chains. */
	h.table_present = false;
	assert(!firewall_manager_check(fw));
	firewall_manager_invalidate(fw);
	assert(firewall_manager_apply(fw, &s, 1, err, sizeof(err)) == 0);
	assert(h.table_present && firewall_manager_check(fw));
	assert(fh_chain(&h, "DOCKER-USER")->count == 2); /* adopted via -C, not duplicated */

	/* Someone deleted one bridge rule by hand. */
	fh_chain_t *du = fh_chain(&h, "DOCKER-USER");
	int idx = fh_rule_index(du, IN_RULE);
	memmove(du->rules[idx], du->rules[idx + 1], sizeof(du->rules[0]) * (size_t)(du->count - idx - 1));
	du->count--;
	assert(!firewall_manager_check(fw));
	firewall_manager_invalidate(fw);
	assert(firewall_manager_apply(fw, &s, 1, err, sizeof(err)) == 0);
	assert(du->count == 2 && firewall_manager_check(fw));

	assert(firewall_manager_apply(fw, NULL, 0, err, sizeof(err)) == 0);
	assert(du->count == 0);
	fh_assert_no_destructive_commands(&h);
	firewall_manager_destroy(fw);
	printf("ok: missing owned state is detected and re-installed without duplicates\n");
}

static void test_custom_table_name_tags_everything(void)
{
	fake_host_t h;
	fh_init(&h);
	snprintf(h.table_name, sizeof(h.table_name), "syncd_test");
	fh_make_docker_host(&h);
	firewall_config_t c = { .exec = fake_host_exec, .exec_ctx = &h, .table_name = "syncd_test" };
	firewall_manager_t *fw = firewall_manager_create(&c);
	firewall_session_t s = jornada();
	char err[256];
	assert(firewall_manager_apply(fw, &s, 1, err, sizeof(err)) == 0);
	assert(strstr(h.last_script, "table ip syncd_test {") && !strstr(h.last_script, "table ip syncd {"));
	assert(fh_count_matching(&h, "DOCKER-USER", "--comment syncd_test:ttyUSB0") == 2);
	firewall_manager_apply(fw, NULL, 0, err, sizeof(err));
	firewall_manager_destroy(fw);

	firewall_config_t bad = { .table_name = "no spaces allowed" };
	assert(!firewall_manager_create(&bad));
	printf("ok: table name is configurable and is also the ownership tag on bridge rules\n");
}

int main(void)
{
	test_render_golden();
	test_validation_blocks_injection();
	test_docker_host_uses_docker_user_and_cleans_up();
	test_bridge_chain_selection();
	test_two_sessions_are_isolated();
	test_reconcile_after_crash();
	test_failures_roll_back();
	test_check_detects_external_flush_and_reapply_is_clean();
	test_custom_table_name_tags_everything();
	printf("All firewall manager tests passed.\n");
	return 0;
}
