/* SPDX-License-Identifier: MIT */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE /* pipe2() */
#endif
#include "firewall_manager.h"
#include "../../support/log.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define MAX_ARGV 40
#define IPTABLES_WAIT_SECONDS "5"

typedef struct {
	bool in_use;
	firewall_session_t session;
	char chain[32];
} bridge_entry_t;

struct firewall_manager {
	char table[32];
	char nft[128];
	char iptables[128];
	char bridge_pref[32]; /* "auto", "none" or a chain name */
	firewall_exec_fn exec;
	void *exec_ctx;

	bool table_present;   /* we installed a non-empty owned table */
	bridge_entry_t bridge[FIREWALL_MAX_SESSIONS];
	char bridge_chain[32]; /* chain the live bridge rules are in; "" if none */
};

/* ---------- small helpers ---------- */

static void set_err(char *err, size_t err_size, const char *fmt, ...)
{
	if (!err || !err_size)
		return;
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(err, err_size, fmt, ap);
	va_end(ap);
}

static bool token_ok(const char *s, size_t max)
{
	size_t n = strlen(s);
	if (n == 0 || n >= max)
		return false;
	for (size_t i = 0; i < n; i++) {
		unsigned char c = (unsigned char)s[i];
		bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
			c == '_' || c == '.' || c == '-';
		if (!ok)
			return false;
	}
	return true;
}

static bool ipv4_ok(const char *s)
{
	struct in_addr a;
	/* inet_pton accepts only strict dotted-quad, so the string is also safe
	 * to embed in a ruleset. */
	return s[0] && strlen(s) < 16 && inet_pton(AF_INET, s, &a) == 1;
}

void firewall_sanitize_id(const char *label, char *out, size_t out_size)
{
	if (!out || out_size == 0)
		return;
	if (!label)
		label = "";
	const char *slash = strrchr(label, '/');
	if (slash && slash[1])
		label = slash + 1;
	size_t n = 0;
	for (; label[n] && n + 1 < out_size; n++) {
		unsigned char c = (unsigned char)label[n];
		bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
			c == '_' || c == '.' || c == '-';
		out[n] = ok ? (char)c : '_';
	}
	out[n] = '\0';
	if (n == 0)
		snprintf(out, out_size, "link");
}

bool firewall_session_valid(const firewall_session_t *s, char *err, size_t err_size)
{
	if (!s) {
		set_err(err, err_size, "null session");
		return false;
	}
	if (!token_ok(s->id, sizeof(s->id))) {
		set_err(err, err_size, "invalid session id");
		return false;
	}
	if (!token_ok(s->ifname, 16)) { /* IFNAMSIZ */
		set_err(err, err_size, "session %s: invalid interface name", s->id);
		return false;
	}
	if (!ipv4_ok(s->local_ip) || !ipv4_ok(s->peer_ip)) {
		set_err(err, err_size, "session %s: invalid local/peer address", s->id);
		return false;
	}
	if (s->masquerade && !s->forward) {
		set_err(err, err_size, "session %s: masquerade requires forwarding", s->id);
		return false;
	}
	if (s->forward) {
		if (!token_ok(s->upstream_if, 16)) {
			set_err(err, err_size, "session %s: forwarding needs a valid upstream interface", s->id);
			return false;
		}
		if (strcmp(s->upstream_if, s->ifname) == 0) {
			set_err(err, err_size, "session %s: upstream interface is the device link itself", s->id);
			return false;
		}
	}
	return true;
}

/* ---------- pure ruleset rendering ---------- */

typedef struct {
	char *buf;
	size_t size;
	size_t len;
	bool overflow;
} sbuf_t;

static void sb_add(sbuf_t *b, const char *fmt, ...)
{
	if (b->overflow)
		return;
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(b->buf + b->len, b->size - b->len, fmt, ap);
	va_end(ap);
	if (n < 0 || (size_t)n >= b->size - b->len)
		b->overflow = true;
	else
		b->len += (size_t)n;
}

int firewall_render_ruleset(const char *table, const firewall_session_t *sessions, size_t count,
	char *out, size_t out_size)
{
	if (!table)
		table = FIREWALL_DEFAULT_TABLE;
	if (!out || out_size == 0 || !token_ok(table, 32) || count > FIREWALL_MAX_SESSIONS)
		return -1;
	for (size_t i = 0; i < count; i++)
		if (!firewall_session_valid(&sessions[i], NULL, 0))
			return -1;

	sbuf_t b = { .buf = out, .size = out_size };
	out[0] = '\0';

	/* "add" makes the following "delete" succeed whether or not the table
	 * existed; the whole file is one atomic transaction. */
	sb_add(&b, "add table ip %s\n", table);
	sb_add(&b, "delete table ip %s\n", table);
	if (count == 0)
		return b.overflow ? -1 : (int)b.len;

	sb_add(&b, "table ip %s {\n", table);

	sb_add(&b, "\tchain prerouting {\n");
	sb_add(&b, "\t\ttype nat hook prerouting priority -110; policy accept;\n");
	for (size_t i = 0; i < count; i++) {
		const firewall_session_t *s = &sessions[i];
		if (!s->dns_redirect_port)
			continue;
		sb_add(&b, "\t\tiifname \"%s\" ip saddr %s ip daddr %s udp dport 53 counter redirect to :%u "
			"comment \"%s:%s dns-udp\"\n",
			s->ifname, s->peer_ip, s->local_ip, (unsigned)s->dns_redirect_port, table, s->id);
		sb_add(&b, "\t\tiifname \"%s\" ip saddr %s ip daddr %s tcp dport 53 counter redirect to :%u "
			"comment \"%s:%s dns-tcp\"\n",
			s->ifname, s->peer_ip, s->local_ip, (unsigned)s->dns_redirect_port, table, s->id);
	}
	sb_add(&b, "\t}\n");

	sb_add(&b, "\tchain forward {\n");
	sb_add(&b, "\t\ttype filter hook forward priority -10; policy accept;\n");
	for (size_t i = 0; i < count; i++) {
		const firewall_session_t *s = &sessions[i];
		if (!s->forward)
			continue;
		sb_add(&b, "\t\tiifname \"%s\" oifname \"%s\" ip saddr %s counter accept comment \"%s:%s out\"\n",
			s->ifname, s->upstream_if, s->peer_ip, table, s->id);
		sb_add(&b, "\t\tiifname \"%s\" oifname \"%s\" ip daddr %s ct state established,related counter accept "
			"comment \"%s:%s in\"\n",
			s->upstream_if, s->ifname, s->peer_ip, table, s->id);
	}
	sb_add(&b, "\t}\n");

	sb_add(&b, "\tchain postrouting {\n");
	sb_add(&b, "\t\ttype nat hook postrouting priority 90; policy accept;\n");
	for (size_t i = 0; i < count; i++) {
		const firewall_session_t *s = &sessions[i];
		if (!s->masquerade)
			continue;
		sb_add(&b, "\t\toifname \"%s\" ip saddr %s counter masquerade comment \"%s:%s nat\"\n",
			s->upstream_if, s->peer_ip, table, s->id);
	}
	sb_add(&b, "\t}\n");

	sb_add(&b, "}\n");
	return b.overflow ? -1 : (int)b.len;
}

/* ---------- default exec ---------- */

static void exec_with_sbin_fallback(const char *const argv[])
{
	execvp(argv[0], (char *const *)argv);
	if (errno == ENOENT && !strchr(argv[0], '/')) {
		/* udev- or cron-launched daemons can have a $PATH without sbin. */
		static const char *const dirs[] = { "/usr/sbin", "/sbin", "/usr/bin", NULL };
		char path[256];
		for (int i = 0; dirs[i]; i++) {
			snprintf(path, sizeof(path), "%s/%s", dirs[i], argv[0]);
			execv(path, (char *const *)argv);
		}
	}
}

int firewall_exec_default(void *ctx, const char *const argv[], const char *stdin_data,
	char *out, size_t out_size)
{
	(void)ctx;
	if (out && out_size)
		out[0] = '\0';

	/* Plain pipes: `nft -f -` re-opens /dev/stdin and refuses anything that is
	 * not a pipe or regular file (a socketpair fails with "Not a regular
	 * file"). */
	int in_pipe[2], out_pipe[2];
	if (pipe2(in_pipe, O_CLOEXEC) != 0)
		return -1;
	if (pipe2(out_pipe, O_CLOEXEC) != 0) {
		close(in_pipe[0]);
		close(in_pipe[1]);
		return -1;
	}

	pid_t pid = fork();
	if (pid < 0) {
		close(in_pipe[0]); close(in_pipe[1]); close(out_pipe[0]); close(out_pipe[1]);
		return -1;
	}
	if (pid == 0) {
		dup2(in_pipe[0], STDIN_FILENO);   /* dup2 clears O_CLOEXEC on the copies */
		dup2(out_pipe[1], STDOUT_FILENO);
		dup2(out_pipe[1], STDERR_FILENO);
		exec_with_sbin_fallback(argv);
		_exit(127);
	}
	close(in_pipe[0]);
	close(out_pipe[1]);

	if (stdin_data && stdin_data[0]) {
		/* If the child died before reading (binary missing, early error), the
		 * write raises SIGPIPE, whose default action would kill the daemon.
		 * Block it for this thread, and swallow one if it became pending. */
		sigset_t pipe_set, old_set, pending;
		sigemptyset(&pipe_set);
		sigaddset(&pipe_set, SIGPIPE);
		pthread_sigmask(SIG_BLOCK, &pipe_set, &old_set);
		bool was_pending = sigpending(&pending) == 0 && sigismember(&pending, SIGPIPE);

		size_t left = strlen(stdin_data);
		const char *p = stdin_data;
		bool epipe = false;
		while (left > 0) {
			ssize_t n = write(in_pipe[1], p, left);
			if (n < 0 && errno == EINTR)
				continue;
			if (n <= 0) {
				epipe = errno == EPIPE;
				break;
			}
			p += n;
			left -= (size_t)n;
		}
		if (epipe && !was_pending) {
			struct timespec zero = { 0, 0 };
			while (sigtimedwait(&pipe_set, NULL, &zero) < 0 && errno == EINTR)
				;
		}
		pthread_sigmask(SIG_SETMASK, &old_set, NULL);
	}
	close(in_pipe[1]);

	size_t got = 0;
	char scratch[256];
	for (;;) {
		bool room_left = out && got + 1 < out_size;
		char *dst = room_left ? out + got : scratch;
		size_t room = room_left ? out_size - 1 - got : sizeof(scratch);
		ssize_t n = read(out_pipe[0], dst, room);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			break;
		if (room_left) {
			got += (size_t)n;
			out[got] = '\0';
		}
	}
	close(out_pipe[0]);
	/* Trim trailing newlines so messages embed cleanly in log lines. */
	while (out && got > 0 && (out[got - 1] == '\n' || out[got - 1] == '\r'))
		out[--got] = '\0';

	int status = 0;
	while (waitpid(pid, &status, 0) < 0) {
		if (errno != EINTR)
			return -1;
	}
	if (WIFEXITED(status))
		return WEXITSTATUS(status) == 127 ? -1 : WEXITSTATUS(status);
	return -1;
}

/* ---------- manager ---------- */

firewall_manager_t *firewall_manager_create(const firewall_config_t *config)
{
	firewall_config_t defaults = { 0 };
	if (!config)
		config = &defaults;

	const char *table = config->table_name ? config->table_name : FIREWALL_DEFAULT_TABLE;
	const char *bridge = (config->bridge_chain && config->bridge_chain[0]) ? config->bridge_chain : "auto";
	if (!token_ok(table, 32) || !token_ok(bridge, 29)) /* iptables chain names are < 29 chars */
		return NULL;

	firewall_manager_t *fw = calloc(1, sizeof(*fw));
	if (!fw)
		return NULL;
	snprintf(fw->table, sizeof(fw->table), "%s", table);
	snprintf(fw->nft, sizeof(fw->nft), "%s", config->nft_path ? config->nft_path : "nft");
	snprintf(fw->iptables, sizeof(fw->iptables), "%s", config->iptables_path ? config->iptables_path : "iptables");
	snprintf(fw->bridge_pref, sizeof(fw->bridge_pref), "%s", bridge);
	fw->exec = config->exec ? config->exec : firewall_exec_default;
	fw->exec_ctx = config->exec_ctx;
	return fw;
}

void firewall_manager_destroy(firewall_manager_t *fw)
{
	free(fw);
}

const char *firewall_manager_bridge_chain(const firewall_manager_t *fw)
{
	return fw ? fw->bridge_chain : "";
}

static int run_nft_script(firewall_manager_t *fw, const char *script, char *out, size_t out_size)
{
	const char *argv[] = { fw->nft, "-f", "-", NULL };
	return fw->exec(fw->exec_ctx, argv, script, out, out_size);
}

/* Runs: iptables -w 5 <args...>. */
static int run_iptables(firewall_manager_t *fw, const char *const args[], char *out, size_t out_size)
{
	const char *argv[MAX_ARGV];
	int n = 0;
	argv[n++] = fw->iptables;
	argv[n++] = "-w";
	argv[n++] = IPTABLES_WAIT_SECONDS;
	for (int i = 0; args[i] && n < MAX_ARGV - 1; i++)
		argv[n++] = args[i];
	argv[n] = NULL;
	return fw->exec(fw->exec_ctx, argv, NULL, out, out_size);
}

/* Which iptables chain (if any) needs bridge rules on this host right now. */
static void detect_bridge_chain(firewall_manager_t *fw, char *chain, size_t chain_size)
{
	chain[0] = '\0';
	if (strcmp(fw->bridge_pref, "none") == 0)
		return;
	if (strcmp(fw->bridge_pref, "auto") != 0) {
		snprintf(chain, chain_size, "%s", fw->bridge_pref);
		return;
	}

	char out[4096];
	const char *docker_user[] = { "-S", "DOCKER-USER", NULL };
	int rc = run_iptables(fw, docker_user, out, sizeof(out));
	if (rc == 0) {
		snprintf(chain, chain_size, "DOCKER-USER");
		return;
	}
	if (rc < 0) {
		sr_info("firewall: no usable iptables binary; relying on table ip %s alone", fw->table);
		return;
	}

	const char *forward[] = { "-S", "FORWARD", NULL };
	if (run_iptables(fw, forward, out, sizeof(out)) != 0)
		return;
	bool policy_drop = strstr(out, "-P FORWARD DROP") != NULL;
	bool has_rules = strstr(out, "-A FORWARD") != NULL;
	if (policy_drop || has_rules)
		snprintf(chain, chain_size, "FORWARD");
}

#define BRIDGE_RULES 2
#define BRIDGE_SPEC_MAX 20

/* Fills spec with the match/target part of bridge rule `which` (0 = device ->
 * upstream, 1 = established return traffic). `tag`/`src` are caller storage. */
static void bridge_spec(const firewall_manager_t *fw, const firewall_session_t *s, int which,
	char tag[96], char peer_cidr[24], const char *spec[BRIDGE_SPEC_MAX])
{
	snprintf(tag, 96, "%s:%s", fw->table, s->id);
	snprintf(peer_cidr, 24, "%s/32", s->peer_ip);
	int n = 0;
	if (which == 0) {
		spec[n++] = "-i"; spec[n++] = s->ifname;
		spec[n++] = "-o"; spec[n++] = s->upstream_if;
		spec[n++] = "-s"; spec[n++] = peer_cidr;
	} else {
		spec[n++] = "-i"; spec[n++] = s->upstream_if;
		spec[n++] = "-o"; spec[n++] = s->ifname;
		spec[n++] = "-d"; spec[n++] = peer_cidr;
		spec[n++] = "-m"; spec[n++] = "conntrack";
		spec[n++] = "--ctstate"; spec[n++] = "RELATED,ESTABLISHED";
	}
	spec[n++] = "-m"; spec[n++] = "comment";
	spec[n++] = "--comment"; spec[n++] = tag;
	spec[n++] = "-j"; spec[n++] = "ACCEPT";
	spec[n] = NULL;
}

/* op: "-C" (check), "-I" (insert first), "-D" (delete). */
static int bridge_rule_op(firewall_manager_t *fw, const char *op, const char *chain,
	const firewall_session_t *s, int which, char *out, size_t out_size)
{
	char tag[96], peer_cidr[24];
	const char *spec[BRIDGE_SPEC_MAX];
	bridge_spec(fw, s, which, tag, peer_cidr, spec);

	const char *args[MAX_ARGV];
	int n = 0;
	args[n++] = op;
	args[n++] = chain;
	if (strcmp(op, "-I") == 0)
		args[n++] = "1";
	for (int i = 0; spec[i]; i++)
		args[n++] = spec[i];
	args[n] = NULL;
	return run_iptables(fw, args, out, out_size);
}

static bool same_bridge_session(const firewall_session_t *a, const firewall_session_t *b)
{
	return strcmp(a->id, b->id) == 0 && strcmp(a->ifname, b->ifname) == 0 &&
		strcmp(a->peer_ip, b->peer_ip) == 0 && strcmp(a->upstream_if, b->upstream_if) == 0;
}

static void bridge_remove(firewall_manager_t *fw, bridge_entry_t *e)
{
	char out[512];
	for (int which = 0; which < BRIDGE_RULES; which++) {
		int rc = bridge_rule_op(fw, "-D", e->chain, &e->session, which, out, sizeof(out));
		if (rc != 0)
			sr_warning("firewall: could not remove bridge rule %d for %s from %s (already gone?): %s",
				which, e->session.id, e->chain, out);
	}
	memset(e, 0, sizeof(*e));
}

static bool any_bridge(const firewall_manager_t *fw)
{
	for (int i = 0; i < FIREWALL_MAX_SESSIONS; i++)
		if (fw->bridge[i].in_use)
			return true;
	return false;
}

int firewall_manager_apply(firewall_manager_t *fw, const firewall_session_t *sessions, size_t count,
	char *err, size_t err_size)
{
	if (err && err_size)
		err[0] = '\0';
	if (!fw || count > FIREWALL_MAX_SESSIONS || (count && !sessions)) {
		set_err(err, err_size, "bad arguments");
		return -1;
	}
	for (size_t i = 0; i < count; i++)
		if (!firewall_session_valid(&sessions[i], err, err_size))
			return -1;

	/* 1. The owned table: one atomic transaction. */
	char script[16384];
	if (firewall_render_ruleset(fw->table, sessions, count, script, sizeof(script)) < 0) {
		set_err(err, err_size, "could not render the ruleset");
		return -1;
	}
	char out[1024];
	int rc = run_nft_script(fw, script, out, sizeof(out));
	if (rc != 0) {
		set_err(err, err_size, "nft %s: %s", rc < 0 ? "could not be run (is nftables installed?)" : "failed",
			out);
		return -1;
	}
	fw->table_present = count > 0;

	/* 2. Bridge rules: drop the ones no longer wanted... */
	for (int i = 0; i < FIREWALL_MAX_SESSIONS; i++) {
		bridge_entry_t *e = &fw->bridge[i];
		if (!e->in_use)
			continue;
		bool wanted = false;
		for (size_t j = 0; j < count && !wanted; j++)
			wanted = sessions[j].forward && same_bridge_session(&e->session, &sessions[j]);
		if (!wanted)
			bridge_remove(fw, e);
	}
	if (!any_bridge(fw))
		fw->bridge_chain[0] = '\0';

	/* ...and add the ones that are missing. */
	int result = 0;
	for (size_t j = 0; j < count; j++) {
		const firewall_session_t *s = &sessions[j];
		if (!s->forward)
			continue;
		bool have = false;
		for (int i = 0; i < FIREWALL_MAX_SESSIONS && !have; i++)
			have = fw->bridge[i].in_use && same_bridge_session(&fw->bridge[i].session, s);
		if (have)
			continue;

		if (!fw->bridge_chain[0])
			detect_bridge_chain(fw, fw->bridge_chain, sizeof(fw->bridge_chain));
		if (!fw->bridge_chain[0])
			continue; /* host does not need (or does not allow) bridge rules */

		bridge_entry_t *slot = NULL;
		for (int i = 0; i < FIREWALL_MAX_SESSIONS && !slot; i++)
			if (!fw->bridge[i].in_use)
				slot = &fw->bridge[i];
		if (!slot) {
			set_err(err, err_size, "too many sessions");
			result = -1;
			continue;
		}
		slot->in_use = true;
		slot->session = *s;
		snprintf(slot->chain, sizeof(slot->chain), "%s", fw->bridge_chain);

		for (int which = 0; which < BRIDGE_RULES; which++) {
			if (bridge_rule_op(fw, "-C", slot->chain, s, which, out, sizeof(out)) == 0)
				continue; /* already there (e.g. left by a previous run): adopt it */
			if (bridge_rule_op(fw, "-I", slot->chain, s, which, out, sizeof(out)) != 0) {
				set_err(err, err_size, "iptables could not add a rule to %s for %s: %s",
					slot->chain, s->id, out);
				result = -1;
			}
		}
		if (result != 0) {
			bridge_remove(fw, slot); /* never leave half a session behind */
			if (!any_bridge(fw))
				fw->bridge_chain[0] = '\0';
		}
	}
	return result;
}

/* Splits one `iptables -S` line into argv, honouring double quotes. */
static int split_rule_line(char *line, const char *argv[], int max)
{
	int n = 0;
	char *p = line;
	while (*p && n < max - 1) {
		while (*p == ' ' || *p == '\t')
			p++;
		if (!*p)
			break;
		if (*p == '"') {
			argv[n++] = ++p;
			while (*p && *p != '"')
				p++;
		} else {
			argv[n++] = p;
			while (*p && *p != ' ' && *p != '\t')
				p++;
		}
		if (*p)
			*p++ = '\0';
	}
	argv[n] = NULL;
	return n;
}

static int reconcile_chain(firewall_manager_t *fw, const char *chain)
{
	char listing[16384];
	const char *list_args[] = { "-S", chain, NULL };
	if (run_iptables(fw, list_args, listing, sizeof(listing)) != 0)
		return 0; /* no such chain, or no iptables: nothing of ours can be there */

	char prefix[40];
	snprintf(prefix, sizeof(prefix), "%s:", fw->table);

	int removed = 0;
	char *save = NULL;
	for (char *line = strtok_r(listing, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
		const char *tok[MAX_ARGV];
		int n = split_rule_line(line, tok, MAX_ARGV - 4);
		if (n < 3 || strcmp(tok[0], "-A") != 0)
			continue;
		const char *tag = NULL;
		for (int i = 0; i + 1 < n && !tag; i++)
			if (strcmp(tok[i], "--comment") == 0 && strncmp(tok[i + 1], prefix, strlen(prefix)) == 0)
				tag = tok[i + 1];
		if (!tag)
			continue;

		tok[0] = "-D";
		char out[512];
		if (run_iptables(fw, tok, out, sizeof(out)) == 0) {
			removed++;
			sr_info("firewall: removed stale rule from %s (%s)", chain, tag);
		} else {
			sr_warning("firewall: could not remove a stale rule from %s: %s", chain, out);
		}
	}
	return removed;
}

int firewall_manager_reconcile(firewall_manager_t *fw)
{
	if (!fw)
		return -1;
	int removed = 0;

	/* Is there a leftover owned table? (Only for the count: deleting is idempotent.) */
	char out[512];
	const char *list_argv[] = { fw->nft, "list", "table", "ip", fw->table, NULL };
	int rc = fw->exec(fw->exec_ctx, list_argv, NULL, out, sizeof(out));
	if (rc < 0)
		return -1;
	if (rc == 0) {
		char script[128];
		firewall_render_ruleset(fw->table, NULL, 0, script, sizeof(script));
		if (run_nft_script(fw, script, out, sizeof(out)) == 0) {
			removed++;
			sr_info("firewall: removed stale table ip %s", fw->table);
		} else {
			sr_warning("firewall: could not remove stale table ip %s: %s", fw->table, out);
		}
	}

	if (strcmp(fw->bridge_pref, "none") != 0) {
		removed += reconcile_chain(fw, "DOCKER-USER");
		removed += reconcile_chain(fw, "FORWARD");
		if (strcmp(fw->bridge_pref, "auto") != 0 && strcmp(fw->bridge_pref, "DOCKER-USER") != 0 &&
		    strcmp(fw->bridge_pref, "FORWARD") != 0)
			removed += reconcile_chain(fw, fw->bridge_pref);
	}

	fw->table_present = false;
	memset(fw->bridge, 0, sizeof(fw->bridge));
	fw->bridge_chain[0] = '\0';
	return removed;
}

bool firewall_manager_check(firewall_manager_t *fw)
{
	if (!fw)
		return false;
	char out[256];
	if (fw->table_present) {
		const char *argv[] = { fw->nft, "list", "table", "ip", fw->table, NULL };
		if (fw->exec(fw->exec_ctx, argv, NULL, out, sizeof(out)) != 0)
			return false;
	}
	for (int i = 0; i < FIREWALL_MAX_SESSIONS; i++) {
		bridge_entry_t *e = &fw->bridge[i];
		if (!e->in_use)
			continue;
		for (int which = 0; which < BRIDGE_RULES; which++)
			if (bridge_rule_op(fw, "-C", e->chain, &e->session, which, out, sizeof(out)) != 0)
				return false;
	}
	return true;
}

void firewall_manager_invalidate(firewall_manager_t *fw)
{
	if (!fw)
		return;
	fw->table_present = false;
	memset(fw->bridge, 0, sizeof(fw->bridge));
	fw->bridge_chain[0] = '\0';
}
