/* SPDX-License-Identifier: MIT */
/*
 * firewall_manager.h — Syncd's scoped ownership of packet-filter state.
 *
 * WHAT SYNCD OWNS
 *
 * 1. One nftables table, `table ip syncd` (name configurable). Syncd is the only
 *    writer. It is never edited rule-by-rule: every change re-renders the whole
 *    table from the list of live sessions and swaps it in with a single atomic
 *    `nft -f` transaction ("add table; delete table; table { ... }"). No rule
 *    handles to track, nothing to leak, and tearing down the last session
 *    deletes the table. It contains:
 *      - prerouting  (nat,    priority -110): DNS redirect, device -> local proxy
 *      - forward     (filter, priority  -10): accept + counters for the device
 *      - postrouting (nat,    priority   90): masquerade toward the upstream
 *    Nothing outside this table is flushed, replaced or re-prioritised.
 *
 * 2. "Bridge" rules: at most two tagged rules per session inside ONE chain of
 *    the host's own iptables(-nft) filter table. They exist because of how
 *    netfilter composes base chains: an `accept` in Syncd's table does NOT
 *    stop a later chain at the same hook from dropping the packet. On a host
 *    whose iptables FORWARD policy is DROP (Docker sets exactly that — and it
 *    is what the M013 diagnostics found) the packet must ALSO be accepted
 *    inside that iptables table, or forwarding silently fails no matter what
 *    `table ip syncd` says. The proven PoC used DOCKER-USER for this.
 *
 *    The bridge rules are added with the host's own `iptables` binary (so they
 *    are stored in whatever form the host's iptables-nft expects), each
 *    carries the comment "<table>:<session>" (e.g. "syncd:ttyUSB0"), and they
 *    are removed one by one with an exact-match `iptables -D`. Chain choice
 *    ("auto"):
 *        DOCKER-USER exists                      -> DOCKER-USER
 *        else FORWARD policy is DROP or non-empty -> FORWARD (inserted first)
 *        else                                    -> no bridge rules needed
 *    "none" disables bridge rules; any other value names the chain to use.
 *
 * WHAT SYNCD NEVER DOES
 *    flush anything; change a chain policy; touch Docker's/Podman's own rules;
 *    delete a rule it cannot prove it owns (table name / comment tag).
 *
 * RECOVERY
 *    firewall_manager_reconcile() deletes a leftover `table ip syncd` and every
 *    iptables rule tagged "<table>:" in DOCKER-USER / FORWARD (and the
 *    configured chain) — call it at daemon start to clean up after a crash.
 *    firewall_manager_check() tells the caller whether the owned state is
 *    still in place (e.g. after `systemctl restart nftables` flushed the
 *    ruleset), so it can be re-applied.
 *
 * NOT COVERED (documented, not handled): a host whose OWN native nftables
 * ruleset (not iptables-nft) drops forwarded traffic, firewalld zones, a
 * restrictive INPUT policy blocking the DNS proxy port, and Docker's
 * experimental native-nftables backend. Those need an admin-provided allow.
 *
 * All external commands go through an injectable exec hook so the logic is
 * unit-testable without root, nft or iptables.
 */
#ifndef SYNCD_FIREWALL_MANAGER_H
#define SYNCD_FIREWALL_MANAGER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define FIREWALL_DEFAULT_TABLE "syncd"
#define FIREWALL_MAX_SESSIONS 16
#define FIREWALL_ID_MAX 48

/* Runs argv[0] with argv, feeding `stdin_data` (may be NULL) and capturing
 * stdout+stderr into out (NUL-terminated, truncated to out_size). Returns the
 * exit status (0 = success), or -1 if the program could not be run at all. */
typedef int (*firewall_exec_fn)(void *ctx, const char *const argv[], const char *stdin_data,
	char *out, size_t out_size);

/* The real implementation (fork/exec; falls back to /usr/sbin and /sbin when
 * a bare program name is not on $PATH). */
int firewall_exec_default(void *ctx, const char *const argv[], const char *stdin_data,
	char *out, size_t out_size);

typedef struct {
	const char *table_name;    /* NULL -> FIREWALL_DEFAULT_TABLE */
	const char *nft_path;      /* NULL -> "nft" */
	const char *iptables_path; /* NULL -> "iptables" */
	const char *bridge_chain;  /* NULL or "auto", "none", or a chain name */
	firewall_exec_fn exec;     /* NULL -> firewall_exec_default */
	void *exec_ctx;
} firewall_config_t;

/* One device link's desired firewall state. */
typedef struct {
	char id[FIREWALL_ID_MAX];  /* [A-Za-z0-9_.-]+ ; used in rule comments */
	char ifname[32];           /* device-facing interface, e.g. "ppp0" */
	char local_ip[16];         /* host address on that interface */
	char peer_ip[16];          /* device address */
	char upstream_if[32];      /* required when forward is set */
	bool forward;              /* allow device <-> upstream forwarding */
	bool masquerade;           /* source-NAT the device behind the upstream (needs forward) */
	uint16_t dns_redirect_port; /* 0 = no DNS redirect; else local proxy port */
} firewall_session_t;

typedef struct firewall_manager firewall_manager_t;

firewall_manager_t *firewall_manager_create(const firewall_config_t *config);
/* Frees memory only. It does NOT remove rules: apply an empty session list
 * first (network_manager does) so teardown is explicit and observable. */
void firewall_manager_destroy(firewall_manager_t *fw);

/* Makes the installed state equal to exactly `sessions[0..count)`. count == 0
 * removes everything Syncd owns. 0 on success; -1 on failure with a message
 * in err (the owned table is unchanged if the nft transaction failed). */
int firewall_manager_apply(firewall_manager_t *fw, const firewall_session_t *sessions, size_t count,
	char *err, size_t err_size);

/* Startup/crash recovery: remove any leftover owned table and tagged bridge
 * rules, whoever installed them. Returns the number of stale items removed,
 * or -1 if nft could not be run. */
int firewall_manager_reconcile(firewall_manager_t *fw);

/* true if everything this manager believes it installed is still present. */
bool firewall_manager_check(firewall_manager_t *fw);

/* Forget what was installed, so the next apply re-creates it (after check() failed). */
void firewall_manager_invalidate(firewall_manager_t *fw);

/* "" when no bridge rules are installed, else the iptables chain in use. */
const char *firewall_manager_bridge_chain(const firewall_manager_t *fw);

/* Pure: validates a session (charset/addresses/consistency). */
bool firewall_session_valid(const firewall_session_t *s, char *err, size_t err_size);

/* Pure: renders the nft transaction for the given sessions. Returns the length
 * written (excluding NUL), or -1 if it did not fit or a session is invalid. */
int firewall_render_ruleset(const char *table_name, const firewall_session_t *sessions, size_t count,
	char *out, size_t out_size);

/* Pure: makes an arbitrary label (tty path, devpath...) safe for use as a
 * session id: basename, then anything outside [A-Za-z0-9_.-] becomes '_'. */
void firewall_sanitize_id(const char *label, char *out, size_t out_size);

#endif
