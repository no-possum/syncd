/* SPDX-License-Identifier: MIT */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "control_server.h"
#include "../identity/session_directory.h"
#include "../support/log.h"
#include "../support/secure.h"

#include <fcntl.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

bool control_hex_encode(const char *in, char *out, size_t out_size)
{
	static const char digits[] = "0123456789abcdef";
	size_t n = strlen(in);
	if (n * 2 + 1 > out_size)
		return false;
	for (size_t i = 0; i < n; i++) {
		out[2 * i] = digits[((unsigned char)in[i]) >> 4];
		out[2 * i + 1] = digits[((unsigned char)in[i]) & 0xf];
	}
	out[2 * n] = '\0';
	return true;
}

static int hex_nibble(char c)
{
	if (c >= '0' && c <= '9') return c - '0';
	if (c >= 'a' && c <= 'f') return c - 'a' + 10;
	if (c >= 'A' && c <= 'F') return c - 'A' + 10;
	return -1;
}

bool control_hex_decode(const char *in, char *out, size_t out_size)
{
	size_t n = strlen(in);
	if (n % 2 != 0 || n / 2 + 1 > out_size)
		return false;
	for (size_t i = 0; i < n / 2; i++) {
		int hi = hex_nibble(in[2 * i]), lo = hex_nibble(in[2 * i + 1]);
		if (hi < 0 || lo < 0 || (hi == 0 && lo == 0))
			return false;
		out[i] = (char)((hi << 4) | lo);
	}
	out[n / 2] = '\0';
	return true;
}

/* Best-effort full write; a client that went away is not our problem. */
static void reply(int fd, const char *fmt, ...)
{
	char buf[1024];
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	if (n < 0)
		return;
	if ((size_t)n >= sizeof(buf))
		n = (int)sizeof(buf) - 1;
	for (int off = 0; off < n;) {
		ssize_t w = send(fd, buf + off, (size_t)(n - off), MSG_NOSIGNAL);
		if (w <= 0) {
			if (w < 0 && errno == EINTR)
				continue;
			return;
		}
		off += (int)w;
	}
}

/* Tabs and newlines would break the reply framing; device-supplied strings
 * (name, model) are the only ones that could carry them. */
static const char *clean(const char *in, char *out, size_t out_size)
{
	size_t i = 0;
	for (; in[i] && i + 1 < out_size; i++)
		out[i] = (in[i] == '\t' || in[i] == '\n' || in[i] == '\r') ? ' ' : in[i];
	out[i] = '\0';
	return out;
}

static void handle_status(int fd, const char *profile_dir)
{
	reply(fd, "daemon\tpid=%d\tprofile_dir=%s\n", (int)getpid(), profile_dir ? profile_dir : "");
	session_entry_t entries[SESSION_DIRECTORY_MAX];
	int n = session_directory_snapshot(entries, SESSION_DIRECTORY_MAX);
	for (int i = 0; i < n; i++) {
		const session_entry_t *e = &entries[i];
		char name[128], model[128];
		reply(fd, "session\tid=%s\tstate=%s\tname=%s\tmodel=%s\tguid=%s\tlocal=%s\tremote=%s\tkey=%u\t"
			"partner=%u\tsince=%ld\n",
			e->id, session_state_str(e->state), clean(e->device_name, name, sizeof(name)),
			clean(e->model_name, model, sizeof(model)), e->pseudo_guid, e->local_ip, e->remote_ip,
			(unsigned)e->pw_key, (unsigned)e->current_partner_id, (long)e->since);
	}
	reply(fd, "OK\n");
}

static void handle_password(int fd, char *args)
{
	char *sel_hex = strtok(args, " ");
	char *pw_hex = strtok(NULL, " ");
	char selector[128] = "", password[SESSION_PASSWORD_MAX];
	if (!sel_hex || !pw_hex) {
		reply(fd, "ERR malformed PASSWORD request\n");
		return;
	}
	if (strcmp(sel_hex, "-") != 0 && !control_hex_decode(sel_hex, selector, sizeof(selector))) {
		reply(fd, "ERR malformed device selector\n");
		return;
	}
	if (!control_hex_decode(pw_hex, password, sizeof(password))) {
		sr_secure_zero(password, sizeof(password));
		reply(fd, "ERR malformed or empty password\n");
		return;
	}
	session_pw_result_t r = session_directory_offer_password(selector, password,
		CONTROL_PASSWORD_VERDICT_TIMEOUT_MS);
	sr_secure_zero(password, sizeof(password));
	if (r == SESSION_PW_ACCEPTED)
		reply(fd, "OK accepted\n");
	else
		reply(fd, "ERR %s\n", session_pw_result_str(r));
}

bool control_server_try_handle(int client_fd, const char *buf, size_t len, const char *profile_dir)
{
	char line[512];
	if (len >= sizeof(line))
		len = sizeof(line) - 1;
	memcpy(line, buf, len);
	line[len] = '\0';
	char *nl = strpbrk(line, "\r\n");
	if (nl)
		*nl = '\0';

	bool handled = true;
	if (strcmp(line, "PING") == 0)
		reply(client_fd, "OK\n");
	else if (strcmp(line, "STATUS") == 0)
		handle_status(client_fd, profile_dir);
	else if (strncmp(line, "PASSWORD ", 9) == 0)
		handle_password(client_fd, line + 9);
	else
		handled = false;

	sr_secure_zero(line, sizeof(line)); /* may have held a hex-encoded password */
	return handled;
}

static bool stop_wanted(const volatile sig_atomic_t *a, const volatile sig_atomic_t *b)
{
	return (a && *a) || (b && *b);
}

bool control_server_await_password(const char *session_id, dccm_control_conn_t *conn, device_profile_t *profile,
	const char *local_ip, const char *remote_ip, const char *profile_dir, int timeout_seconds, int max_attempts,
	const volatile sig_atomic_t *stop_a, const volatile sig_atomic_t *stop_b)
{
	if (!session_id || !conn || !profile || timeout_seconds <= 0)
		return false;

	if (!session_directory_publish_profile(session_id, profile, local_ip, remote_ip,
			dccm_control_conn_pw_key(conn), SESSION_STATE_NEED_PASSWORD)) {
		sr_warning("[%s] session directory is full; cannot wait for a password", session_id);
		return false;
	}
	sr_warning("[%s] device '%s' is locked — waiting up to %ds for:  syncd password provide \"%s\"",
		session_id, profile->name, timeout_seconds, profile->name);

	struct timespec start;
	clock_gettime(CLOCK_MONOTONIC, &start);
	int attempts = 0;
	bool ok = false;

	while (!stop_wanted(stop_a, stop_b)) {
		struct timespec now;
		clock_gettime(CLOCK_MONOTONIC, &now);
		if (now.tv_sec - start.tv_sec >= timeout_seconds) {
			sr_warning("[%s] no password was provided within %ds; disconnecting", session_id, timeout_seconds);
			break;
		}

		char password[SESSION_PASSWORD_MAX];
		if (!session_directory_take_password(session_id, password, sizeof(password))) {
			usleep(200 * 1000);
			continue;
		}

		bool correct = false;
		if (!dccm_control_conn_provide_password(conn, password, &correct)) {
			sr_secure_zero(password, sizeof(password));
			sr_warning("[%s] I/O error while sending the password; disconnecting", session_id);
			session_directory_password_verdict(session_id, SESSION_PW_FAILED);
			break;
		}
		if (correct) {
			/* Same persistence as the interactive path in syncd/main.c. */
			snprintf(profile->cached_password, sizeof(profile->cached_password), "%s", password);
			sr_secure_zero(password, sizeof(password));
			if (profile_dir && device_registry_upsert(profile_dir, profile) == DEVICE_REGISTRY_ERROR)
				sr_warning("[%s] password accepted but could not be cached in the registry", session_id);
			session_directory_password_verdict(session_id, SESSION_PW_ACCEPTED);
			sr_info("[%s] password accepted for '%s'", session_id, profile->name);
			ok = true;
			break;
		}
		sr_secure_zero(password, sizeof(password));
		attempts++;
		session_directory_password_verdict(session_id, SESSION_PW_REJECTED);
		if (max_attempts > 0 && attempts >= max_attempts) {
			sr_warning("[%s] %d wrong passwords; disconnecting (the device may throttle further attempts)",
				session_id, attempts);
			break;
		}
		sr_warning("[%s] password rejected (%d of %d attempts used)", session_id, attempts, max_attempts);
	}

	if (!ok)
		session_directory_remove(session_id);
	return ok;
}

/* ---- one-shot mode query thread ---- */

static pthread_t g_query_thread;
static int g_query_fd = -1;
static atomic_bool g_query_stop; /* set by the stop call, read by the query thread */
static char g_query_path[108];
static char g_query_profile_dir[512];

static bool live_daemon_answers(const char *path)
{
	int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return false;
	struct sockaddr_un addr;
	memset(&addr, 0, sizeof(addr));
	addr.sun_family = AF_UNIX;
	snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);
	bool live = connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0;
	close(fd);
	return live;
}

static void *query_thread_main(void *arg)
{
	(void)arg;
	while (!g_query_stop) {
		struct pollfd pfd = { .fd = g_query_fd, .events = POLLIN };
		int rc = poll(&pfd, 1, 500);
		if (rc <= 0 || !(pfd.revents & POLLIN))
			continue;
		int client = accept(g_query_fd, NULL, NULL);
		if (client < 0)
			continue;
		fcntl(client, F_SETFD, FD_CLOEXEC);
		struct timeval tv = { .tv_sec = 2 };
		setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
		char buf[512];
		ssize_t n = read(client, buf, sizeof(buf) - 1);
		if (n > 0 && !control_server_try_handle(client, buf, (size_t)n, g_query_profile_dir)) {
			static const char msg[] = "ERR this syncd runs in one-shot mode and accepts query commands only\n";
			(void)!write(client, msg, sizeof(msg) - 1);
		}
		sr_secure_zero(buf, sizeof(buf));
		close(client);
	}
	return NULL;
}

bool control_server_start_query_thread(const char *socket_path, const char *profile_dir)
{
	if (g_query_fd >= 0 || !socket_path || strlen(socket_path) >= sizeof(g_query_path))
		return false;
	if (live_daemon_answers(socket_path)) {
		sr_warning("a syncd daemon already owns %s; this one-shot run will not answer CLI queries", socket_path);
		return false;
	}

	char dir[108];
	snprintf(dir, sizeof(dir), "%s", socket_path);
	char *slash = strrchr(dir, '/');
	if (slash && slash != dir) {
		*slash = '\0';
		mkdir(dir, 0700); /* one level is enough for the default /run/syncd */
	}

	unlink(socket_path); /* stale: nothing answered above */
	int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return false;
	struct sockaddr_un addr;
	memset(&addr, 0, sizeof(addr));
	addr.sun_family = AF_UNIX;
	snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", socket_path);
	if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || chmod(socket_path, 0600) != 0 ||
			listen(fd, 4) != 0) {
		sr_warning("could not serve CLI queries on %s: %s", socket_path, strerror(errno));
		close(fd);
		return false;
	}

	snprintf(g_query_path, sizeof(g_query_path), "%s", socket_path);
	snprintf(g_query_profile_dir, sizeof(g_query_profile_dir), "%s", profile_dir ? profile_dir : "");
	g_query_fd = fd;
	g_query_stop = false;
	if (pthread_create(&g_query_thread, NULL, query_thread_main, NULL) != 0) {
		close(fd);
		unlink(socket_path);
		g_query_fd = -1;
		return false;
	}
	return true;
}

void control_server_stop_query_thread(void)
{
	if (g_query_fd < 0)
		return;
	g_query_stop = true;
	pthread_join(g_query_thread, NULL);
	close(g_query_fd);
	unlink(g_query_path);
	g_query_fd = -1;
}
