/* SPDX-License-Identifier: MIT */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "ppp_session.h"
#include "../../support/log.h"

#include <arpa/inet.h>
#include <errno.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define MAX_ARGS 32
#define IP_STR_MAX 46

struct ppp_session {
	pid_t pid;
	bool reaped; /* waitpid() already collected the child: never signal a possibly recycled pid */
	char local_ip[IP_STR_MAX];
	char remote_ip[IP_STR_MAX];
	char ifname[IFNAMSIZ];
};

static void sleep_100ms(void)
{
	struct timespec t = { .tv_sec = 0, .tv_nsec = 100 * 1000 * 1000 };
	nanosleep(&t, NULL);
}

ppp_session_result_t ppp_session_open(const ppp_config_t *cfg, ppp_session_t **out_session)
{
	*out_session = NULL;

	if (!cfg || ((cfg->local_ip != NULL) != (cfg->remote_ip != NULL))) {
		sr_error("ppp_session: local_ip and remote_ip must be given together");
		return PPP_SESSION_BAD_CONFIG;
	}
	if ((cfg->local_ip && strlen(cfg->local_ip) >= IP_STR_MAX) ||
	    (cfg->remote_ip && strlen(cfg->remote_ip) >= IP_STR_MAX)) {
		sr_error("ppp_session: address string too long");
		return PPP_SESSION_BAD_CONFIG;
	}

	const char *pppd = cfg->pppd_path ? cfg->pppd_path : "pppd";
	char ipaddr[2 * IP_STR_MAX + 2];
	char *argv[MAX_ARGS];
	int n = 0;

	argv[n++] = (char *)pppd;
	if (cfg->device_path)
		argv[n++] = (char *)cfg->device_path;
	if (cfg->speed)
		argv[n++] = (char *)cfg->speed;
	if (cfg->local_ip) {
		snprintf(ipaddr, sizeof(ipaddr), "%s:%s", cfg->local_ip, cfg->remote_ip);
		argv[n++] = ipaddr;
	}
	if (cfg->dns_ip) {
		argv[n++] = (char *)"ms-dns";
		argv[n++] = (char *)cfg->dns_ip;
	}
	if (cfg->link_name) {
		argv[n++] = (char *)"linkname";
		argv[n++] = (char *)cfg->link_name;
	}
	if (cfg->peer_name) {
		argv[n++] = (char *)"call";
		argv[n++] = (char *)cfg->peer_name;
	}
	for (const char *const *x = cfg->extra_args; x && *x && n < MAX_ARGS - 1; x++)
		argv[n++] = (char *)*x;
	argv[n] = NULL;

	{
		char line[512] = "";
		for (int i = 0; i < n; i++) {
			strncat(line, i ? " " : "", sizeof(line) - strlen(line) - 1);
			strncat(line, argv[i], sizeof(line) - strlen(line) - 1);
		}
		sr_info("spawning pppd: %s", line);
	}

	pid_t pid = fork();
	if (pid < 0) {
		sr_error("fork() failed: %s", strerror(errno));
		return PPP_SESSION_SPAWN_FAILED;
	}
	if (pid == 0) {
		execvp(pppd, argv);
		fprintf(stderr, "syncd: execvp(%s) failed: %s\n", pppd, strerror(errno));
		_exit(127);
	}

	/* Grace period: necessary-but-not-sufficient evidence the link is coming up
	 * (rules out spawn/permission/connect-script failures). wait_ready() is the
	 * real confirmation. */
	int grace_ms = (cfg->grace_period_seconds > 0 ? cfg->grace_period_seconds : 0) * 1000;
	for (int elapsed = 0; elapsed < grace_ms; elapsed += 100) {
		int status;
		pid_t r = waitpid(pid, &status, WNOHANG);
		if (r == pid) {
			if (WIFEXITED(status))
				sr_error("pppd exited early with status %d", WEXITSTATUS(status));
			else if (WIFSIGNALED(status))
				sr_error("pppd was killed early by signal %d", WTERMSIG(status));
			return PPP_SESSION_EXITED_EARLY;
		}
		if (r < 0) {
			sr_error("waitpid() failed: %s", strerror(errno));
			return PPP_SESSION_SPAWN_FAILED;
		}
		sleep_100ms();
	}

	ppp_session_t *s = calloc(1, sizeof(*s));
	if (!s) {
		kill(pid, SIGTERM);
		waitpid(pid, NULL, 0);
		return PPP_SESSION_SPAWN_FAILED;
	}
	s->pid = pid;
	if (cfg->local_ip) {
		snprintf(s->local_ip, sizeof(s->local_ip), "%s", cfg->local_ip);
		snprintf(s->remote_ip, sizeof(s->remote_ip), "%s", cfg->remote_ip);
	}
	*out_session = s;
	return PPP_SESSION_OK;
}

/* 1 = bindable, 0 = not yet, -1 = hard error (no point retrying). */
static int probe_bind_once(const char *ip, uint16_t port)
{
	int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0) {
		sr_error("socket() failed while probing %s: %s", ip, strerror(errno));
		return -1;
	}
	int one = 1;
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

	struct sockaddr_in a;
	memset(&a, 0, sizeof(a));
	a.sin_family = AF_INET;
	a.sin_port = htons(port);
	if (inet_pton(AF_INET, ip, &a.sin_addr) != 1) {
		sr_error("invalid address '%s' passed to the PPP readiness probe", ip);
		close(fd);
		return -1;
	}
	int rc = bind(fd, (struct sockaddr *)&a, sizeof(a));
	int saved = errno;
	close(fd); /* a probe, not the real listener */
	if (rc == 0)
		return 1;
	sr_trace("address %s not yet ready (bind: %s)", ip, strerror(saved));
	return 0;
}

/* Shared poll loop. `session` may be NULL (then pppd liveness isn't checked). */
static bool wait_loop(ppp_session_t *session, const char *ip, uint16_t port, int timeout_seconds)
{
	int timeout_ms = timeout_seconds * 1000;
	for (int elapsed = 0; elapsed < timeout_ms; elapsed += 100) {
		int p = probe_bind_once(ip, port);
		if (p < 0)
			return false;
		if (p > 0) {
			sr_info("address %s is now bindable (interface is up)", ip);
			return true;
		}
		if (session && !ppp_session_is_alive(session)) {
			sr_error("pppd exited while waiting for %s to come up", ip);
			return false;
		}
		sleep_100ms();
	}
	sr_error("address %s did not become bindable within %d seconds", ip, timeout_seconds);
	return false;
}

bool ppp_session_wait_for_address_at(const char *ip, uint16_t port, int timeout_seconds)
{
	return wait_loop(NULL, ip, port, timeout_seconds);
}

bool ppp_session_resolve_interface(const char *ip, char *out_name, size_t out_size)
{
	struct in_addr want;
	if (!out_name || out_size == 0 || inet_pton(AF_INET, ip, &want) != 1)
		return false;

	struct ifaddrs *list = NULL;
	if (getifaddrs(&list) != 0) {
		sr_warning("getifaddrs() failed: %s", strerror(errno));
		return false;
	}
	bool found = false;
	for (struct ifaddrs *a = list; a; a = a->ifa_next) {
		if (!a->ifa_addr || a->ifa_addr->sa_family != AF_INET)
			continue;
		if (((struct sockaddr_in *)a->ifa_addr)->sin_addr.s_addr == want.s_addr) {
			snprintf(out_name, out_size, "%s", a->ifa_name);
			found = true;
			break;
		}
	}
	freeifaddrs(list);
	return found;
}

bool ppp_session_wait_ready_at(ppp_session_t *s, uint16_t port, int timeout_seconds)
{
	if (!s || !s->local_ip[0]) {
		sr_error("ppp_session_wait_ready: session has no local address to wait for");
		return false;
	}
	if (!wait_loop(s, s->local_ip, port, timeout_seconds))
		return false;
	if (!ppp_session_resolve_interface(s->local_ip, s->ifname, sizeof(s->ifname)))
		sr_warning("link is up but no interface was found carrying %s", s->local_ip);
	return true;
}

bool ppp_session_wait_ready(ppp_session_t *s, int timeout_seconds)
{
	return ppp_session_wait_ready_at(s, PPP_SESSION_PROBE_PORT, timeout_seconds);
}

bool ppp_session_is_alive(ppp_session_t *s)
{
	if (!s || s->reaped)
		return false;
	int status;
	pid_t r = waitpid(s->pid, &status, WNOHANG);
	if (r == 0)
		return true;
	s->reaped = true;
	return false;
}

const char *ppp_session_local_ip(const ppp_session_t *s)  { return s->local_ip; }
const char *ppp_session_remote_ip(const ppp_session_t *s) { return s->remote_ip; }
const char *ppp_session_interface(const ppp_session_t *s) { return s->ifname; }
pid_t ppp_session_pid(const ppp_session_t *s)             { return s->pid; }

void ppp_session_close(ppp_session_t *s)
{
	if (!s)
		return;

	if (!s->reaped && kill(s->pid, SIGTERM) == 0) {
		bool exited = false;
		for (int i = 0; i < 30 && !exited; i++) {
			int status;
			pid_t r = waitpid(s->pid, &status, WNOHANG);
			if (r == s->pid || (r < 0 && errno == ECHILD)) {
				exited = true;
				break;
			}
			sleep_100ms();
		}
		if (!exited) {
			sr_warning("pppd (pid %d) ignored SIGTERM for 3s; sending SIGKILL", (int)s->pid);
			kill(s->pid, SIGKILL);
			waitpid(s->pid, NULL, 0);
		}
	}
	free(s);
}
