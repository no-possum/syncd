/* SPDX-License-Identifier: MIT */
/*
 * fake_host_firewall.h — an in-memory stand-in for the host's `nft` and
 * `iptables`, plugged into firewall_manager's exec hook. Lets the firewall and
 * network-manager tests run without root, nftables or a kernel that has
 * netfilter, and lets them assert on EVERY command Syncd issues.
 *
 * Models just what Syncd touches:
 *   nft -f -                 remembers the last script; tracks whether the
 *                            owned table exists afterwards
 *   nft list table ip NAME   exit 0 if it exists
 *   iptables -w 5 -S CHAIN   prints policy/-N plus "-A CHAIN <spec>" lines
 *   iptables -w 5 -C|-I|-D   check / insert-first / exact delete
 * Anything else aborts the test: Syncd is not supposed to run other commands.
 */
#ifndef FAKE_HOST_FIREWALL_H
#define FAKE_HOST_FIREWALL_H

#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FH_MAX_CHAINS 6
#define FH_MAX_RULES 32
#define FH_MAX_LOG 512

typedef struct {
	char name[32];
	bool builtin;        /* FORWARD: has a policy line */
	char policy[8];
	int count;
	char rules[FH_MAX_RULES][256]; /* canonical spec text, in chain order */
} fh_chain_t;

typedef struct {
	bool nft_installed;
	bool iptables_installed;
	bool nft_fail_next_load;      /* next `nft -f` exits 1 */
	bool iptables_fail_inserts;   /* every -I exits 1 */
	char table_name[32];          /* owned table the fake tracks */
	bool table_present;
	char last_script[16384];
	int nft_loads;
	fh_chain_t chains[FH_MAX_CHAINS];
	int chain_count;
	char log[FH_MAX_LOG][320];
	int log_count;
} fake_host_t;

static inline void fh_init(fake_host_t *h)
{
	memset(h, 0, sizeof(*h));
	h->nft_installed = h->iptables_installed = true;
	snprintf(h->table_name, sizeof(h->table_name), "syncd");
}

static inline fh_chain_t *fh_chain(fake_host_t *h, const char *name)
{
	for (int i = 0; i < h->chain_count; i++)
		if (strcmp(h->chains[i].name, name) == 0)
			return &h->chains[i];
	return NULL;
}

static inline fh_chain_t *fh_add_chain(fake_host_t *h, const char *name, const char *policy)
{
	assert(h->chain_count < FH_MAX_CHAINS);
	fh_chain_t *c = &h->chains[h->chain_count++];
	memset(c, 0, sizeof(*c));
	snprintf(c->name, sizeof(c->name), "%s", name);
	if (policy) {
		c->builtin = true;
		snprintf(c->policy, sizeof(c->policy), "%s", policy);
	}
	return c;
}

/* A rule the host (Docker, the admin...) owns. Spec in canonical order. */
static inline void fh_add_host_rule(fake_host_t *h, const char *chain, const char *spec)
{
	fh_chain_t *c = fh_chain(h, chain);
	assert(c && c->count < FH_MAX_RULES);
	snprintf(c->rules[c->count++], 256, "%s", spec);
}

/* A typical Docker host: FORWARD policy DROP that jumps to Docker's chains. */
static inline void fh_make_docker_host(fake_host_t *h)
{
	fh_add_chain(h, "FORWARD", "DROP");
	fh_add_chain(h, "DOCKER-USER", NULL);
	fh_add_chain(h, "DOCKER-FORWARD", NULL);
	fh_add_host_rule(h, "FORWARD", "-j DOCKER-USER");
	fh_add_host_rule(h, "FORWARD", "-j DOCKER-FORWARD");
	fh_add_host_rule(h, "DOCKER-FORWARD", "-i docker0 -j ACCEPT");
}

static inline int fh_rule_index(const fh_chain_t *c, const char *spec)
{
	for (int i = 0; i < c->count; i++)
		if (strcmp(c->rules[i], spec) == 0)
			return i;
	return -1;
}

static inline int fh_count_matching(fake_host_t *h, const char *chain, const char *needle)
{
	fh_chain_t *c = fh_chain(h, chain);
	int n = 0;
	for (int i = 0; c && i < c->count; i++)
		if (strstr(c->rules[i], needle))
			n++;
	return n;
}

static inline bool fh_log_contains(const fake_host_t *h, const char *needle)
{
	for (int i = 0; i < h->log_count; i++)
		if (strstr(h->log[i], needle))
			return true;
	return false;
}

/* Joins argv[from..] into canonical spec text. */
static inline void fh_join(const char *const argv[], int from, char *out, size_t out_size)
{
	out[0] = '\0';
	for (int i = from; argv[i]; i++) {
		if (i > from)
			strncat(out, " ", out_size - strlen(out) - 1);
		strncat(out, argv[i], out_size - strlen(out) - 1);
	}
}

static inline int fake_host_exec(void *ctx, const char *const argv[], const char *stdin_data,
	char *out, size_t out_size)
{
	fake_host_t *h = ctx;
	if (out && out_size)
		out[0] = '\0';

	char line[320];
	fh_join(argv, 0, line, sizeof(line));
	assert(h->log_count < FH_MAX_LOG);
	snprintf(h->log[h->log_count++], sizeof(h->log[0]), "%s", line);

	const char *prog = strrchr(argv[0], '/') ? strrchr(argv[0], '/') + 1 : argv[0];

	if (strcmp(prog, "nft") == 0) {
		if (!h->nft_installed)
			return -1;
		if (argv[1] && strcmp(argv[1], "-f") == 0) {
			assert(argv[2] && strcmp(argv[2], "-") == 0 && stdin_data);
			h->nft_loads++;
			if (h->nft_fail_next_load) {
				h->nft_fail_next_load = false;
				snprintf(out, out_size, "Error: simulated nft failure");
				return 1; /* atomic: nothing changes */
			}
			snprintf(h->last_script, sizeof(h->last_script), "%s", stdin_data);
			char open_block[64];
			snprintf(open_block, sizeof(open_block), "table ip %s {", h->table_name);
			h->table_present = strstr(stdin_data, open_block) != NULL;
			return 0;
		}
		if (argv[1] && strcmp(argv[1], "list") == 0) {
			assert(argv[2] && !strcmp(argv[2], "table") && argv[3] && !strcmp(argv[3], "ip") && argv[4]);
			return (h->table_present && strcmp(argv[4], h->table_name) == 0) ? 0 : 1;
		}
		fprintf(stderr, "fake host: unexpected nft command: %s\n", line);
		abort();
	}

	if (strcmp(prog, "iptables") == 0) {
		if (!h->iptables_installed)
			return -1;
		assert(argv[1] && !strcmp(argv[1], "-w") && argv[2] && argv[3] && argv[4]);
		const char *op = argv[3];
		fh_chain_t *c = fh_chain(h, argv[4]);

		if (strcmp(op, "-S") == 0) {
			if (!c) {
				snprintf(out, out_size, "iptables: No chain/target/match by that name.");
				return 1;
			}
			size_t len = 0;
			if (c->builtin)
				len += (size_t)snprintf(out + len, out_size - len, "-P %s %s\n", c->name, c->policy);
			else
				len += (size_t)snprintf(out + len, out_size - len, "-N %s\n", c->name);
			for (int i = 0; i < c->count && len < out_size; i++) {
				/* Real iptables prints comments quoted. */
				char shown[300];
				const char *cm = strstr(c->rules[i], "--comment ");
				if (cm) {
					const char *val = cm + 10;
					const char *end = strchr(val, ' ');
					size_t vlen = end ? (size_t)(end - val) : strlen(val);
					snprintf(shown, sizeof(shown), "%.*s\"%.*s\"%s", (int)(val - c->rules[i]), c->rules[i],
						(int)vlen, val, end ? end : "");
				} else {
					snprintf(shown, sizeof(shown), "%s", c->rules[i]);
				}
				len += (size_t)snprintf(out + len, out_size - len, "-A %s %s\n", c->name, shown);
			}
			return 0;
		}

		char spec[256];
		if (strcmp(op, "-C") == 0) {
			fh_join(argv, 5, spec, sizeof(spec));
			return (c && fh_rule_index(c, spec) >= 0) ? 0 : 1;
		}
		if (strcmp(op, "-I") == 0) {
			assert(argv[5] && strcmp(argv[5], "1") == 0); /* Syncd always inserts first */
			if (!c || h->iptables_fail_inserts) {
				snprintf(out, out_size, "iptables: simulated insert failure");
				return 1;
			}
			fh_join(argv, 6, spec, sizeof(spec));
			assert(c->count < FH_MAX_RULES);
			memmove(c->rules[1], c->rules[0], sizeof(c->rules[0]) * (size_t)c->count);
			snprintf(c->rules[0], sizeof(c->rules[0]), "%s", spec);
			c->count++;
			return 0;
		}
		if (strcmp(op, "-D") == 0) {
			fh_join(argv, 5, spec, sizeof(spec));
			int idx = c ? fh_rule_index(c, spec) : -1;
			if (idx < 0) {
				snprintf(out, out_size, "iptables: Bad rule (does a matching rule exist in that chain?).");
				return 1;
			}
			memmove(c->rules[idx], c->rules[idx + 1], sizeof(c->rules[0]) * (size_t)(c->count - idx - 1));
			c->count--;
			return 0;
		}
		fprintf(stderr, "fake host: Syncd issued a forbidden/unexpected iptables command: %s\n", line);
		abort();
	}

	fprintf(stderr, "fake host: unexpected program: %s\n", line);
	abort();
}

/* The invariant behind "never flush the host firewall": across everything a
 * test did, Syncd only ever loaded its own table and added/removed/checked
 * single rules. */
static inline void fh_assert_no_destructive_commands(const fake_host_t *h)
{
	for (int i = 0; i < h->log_count; i++) {
		const char *l = h->log[i];
		assert(!strstr(l, "flush"));
		assert(!strstr(l, " -F"));
		assert(!strstr(l, " -X"));
		assert(!strstr(l, " -P "));
		assert(!strstr(l, " -Z"));
		assert(!strstr(l, "-t nat")); /* nothing of Syncd's lives in iptables' nat table */
	}
	/* The only nft table ever named in a script is the owned one. */
	const char *p = h->last_script;
	while ((p = strstr(p, "table ip ")) != NULL) {
		p += 9;
		assert(strncmp(p, h->table_name, strlen(h->table_name)) == 0);
	}
}

#endif
