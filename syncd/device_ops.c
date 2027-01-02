/* SPDX-License-Identifier: MIT */
/* device_ops.c -- see device_ops.h. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE /* pipe2 */
#endif
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "device_ops.h"

#include "../api/api_runtime.h"
#include "../api/sjson.h"
#include "../support/log.h"
#include "../udev/syncd_control_socket.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CLI_MAX_ARGS 12
#define CLI_MAX_ARG_LEN 200
#define CLI_MAX_OUTPUT (256 * 1024)
#define CLI_TIMEOUT_SECONDS 50 /* below the client library's 60 s call timeout */

static char g_profile_dir[512];
static char g_config_path[512];
static char g_control_socket[256] = SYNCD_CONTROL_SOCKET_DEFAULT;
static char g_executable[512] = "/proc/self/exe";

void device_ops_set_control_socket(const char *path)
{
	if (path && *path)
		snprintf(g_control_socket, sizeof(g_control_socket), "%s", path);
}

void device_ops_set_executable(const char *path)
{
	snprintf(g_executable, sizeof(g_executable), "%s", path && *path ? path : "/proc/self/exe");
}

static const struct {
	const char *group, *verb; /* verb NULL = the group alone is the command */
	int role;
} g_commands[] = {
	{"help", NULL, API_ROLE_READER},
	{"status", NULL, API_ROLE_READER},
	{"devices", NULL, API_ROLE_READER},
	{"device", "info", API_ROLE_READER},
	{"device", "forget", API_ROLE_ADMIN},
	{"password", "status", API_ROLE_READER},
	{"password", "forget", API_ROLE_ADMIN},
	{"partnership", "list", API_ROLE_READER},
	{"partnership", "show", API_ROLE_READER},
	{"partnership", "create", API_ROLE_ADMIN},
	{"partnership", "use", API_ROLE_ADMIN},
	{"partnership", "delete", API_ROLE_ADMIN},
	{"partnership", "clean", API_ROLE_ADMIN},
	{"partnership", "prune", API_ROLE_ADMIN},
	{"sync", "status", API_ROLE_READER},
	{"sync", "streams", API_ROLE_READER},
	{"sync", "types", API_ROLE_READER},
	{"sync", "enable", API_ROLE_ADMIN},
	{"sync", "disable", API_ROLE_ADMIN},
	{"sync", "default", API_ROLE_ADMIN},
};

int device_ops_classify(const char *const *argv, int argc, char *why, size_t why_size)
{
	const char *pos[CLI_MAX_ARGS];
	int npos = 0;
	if (argc < 1 || argc > CLI_MAX_ARGS) {
		snprintf(why, why_size, "between 1 and %d arguments are accepted", CLI_MAX_ARGS);
		return 0;
	}
	for (int i = 0; i < argc; i++) {
		const char *a = argv[i];
		size_t len = a ? strlen(a) : 0;
		if (!a || len == 0 || len > CLI_MAX_ARG_LEN) {
			snprintf(why, why_size, "argument %d is empty or too long", i + 1);
			return 0;
		}
		for (size_t k = 0; k < len; k++)
			if ((unsigned char)a[k] < 0x20 || a[k] == 0x7f) {
				snprintf(why, why_size, "argument %d contains a control character", i + 1);
				return 0;
			}
		if (a[0] != '-') {
			pos[npos++] = a;
			continue;
		}
		if (!strcmp(a, "--yes") || !strcmp(a, "-y") || !strcmp(a, "--force") || !strcmp(a, "--raw"))
			continue;
		if (!strcmp(a, "--name") || !strcmp(a, "--slot") || !strcmp(a, "--streams")) {
			if (i + 1 >= argc || !argv[i + 1] || argv[i + 1][0] == '-' || !argv[i + 1][0] ||
				strlen(argv[i + 1]) > CLI_MAX_ARG_LEN) {
				snprintf(why, why_size, "%s needs a value", a);
				return 0;
			}
			for (const char *p = argv[i + 1]; *p; p++)
				if ((unsigned char)*p < 0x20 || *p == 0x7f) {
					snprintf(why, why_size, "the value of %s contains a control character", a);
					return 0;
				}
			i++;
			continue;
		}
		snprintf(why, why_size, "option '%.40s' is only available when syncd is run directly (with sudo)", a);
		return 0;
	}
	if (npos == 0) {
		snprintf(why, why_size, "no command given");
		return 0;
	}
	const char *group = pos[0];
	if (!strcmp(group, "partnerships"))
		group = "partnership";
	if (!strcmp(group, "password") && npos > 1 && !strcmp(pos[1], "provide")) {
		snprintf(why, why_size, "use the device.password.provide method (the CLI does this for you)");
		return 0;
	}
	if (!strcmp(group, "sync") && npos > 1 && !strcmp(pos[1], "now")) {
		snprintf(why, why_size, "use the sync.run method (the CLI does this for you)");
		return 0;
	}
	for (size_t i = 0; i < sizeof(g_commands) / sizeof(g_commands[0]); i++) {
		if (strcmp(g_commands[i].group, group) != 0)
			continue;
		if (!g_commands[i].verb)
			return g_commands[i].role;
		if (npos > 1 && !strcmp(g_commands[i].verb, pos[1]))
			return g_commands[i].role;
	}
	snprintf(why, why_size, "unknown command: %.40s%s%.40s", pos[0], npos > 1 ? " " : "", npos > 1 ? pos[1] : "");
	return 0;
}

static bool api_fail(syncd_api_error_t *err, int code, const char *name, const char *fmt, const char *a)
{
	err->code = code;
	snprintf(err->name, sizeof(err->name), "%s", name);
	snprintf(err->message, sizeof(err->message), fmt, a ? a : "");
	return false;
}

typedef struct {
	char *buf;
	size_t len;
	bool truncated;
} capture_t;

static void capture_read(int fd, capture_t *c, bool *open)
{
	char tmp[4096];
	ssize_t n = read(fd, tmp, sizeof(tmp));
	if (n <= 0) {
		if (n < 0 && (errno == EINTR || errno == EAGAIN))
			return;
		*open = false;
		return;
	}
	size_t room = CLI_MAX_OUTPUT - c->len;
	size_t take = (size_t)n < room ? (size_t)n : room;
	if (take < (size_t)n)
		c->truncated = true;
	if (take) {
		char *grown = realloc(c->buf, c->len + take + 1);
		if (!grown) {
			c->truncated = true;
			return;
		}
		c->buf = grown;
		memcpy(c->buf + c->len, tmp, take);
		c->len += take;
		c->buf[c->len] = '\0';
	}
}

static bool m_cli_run(void *ctx, const sjson_value_t *params, api_role_t role, sjson_out_t *out,
	syncd_api_error_t *err)
{
	(void)ctx;
	const sjson_value_t *arr = sjson_get(params, "argv");
	if (!arr || arr->type != SJSON_ARRAY)
		return api_fail(err, -32602, "invalid_params", "'argv' must be an array of strings%s", NULL);
	const char *args[CLI_MAX_ARGS];
	int argc = 0;
	for (const sjson_value_t *v = arr->first_child; v; v = v->next) {
		if (v->type != SJSON_STRING || argc >= CLI_MAX_ARGS)
			return api_fail(err, -32602, "invalid_params", "'argv' must hold at most 12 strings%s", NULL);
		args[argc++] = v->string;
	}
	char why[200] = "";
	int need = device_ops_classify(args, argc, why, sizeof(why));
	if (!need)
		return api_fail(err, -32602, "invalid_params", "%s", why);
	if ((int)role < need)
		return api_fail(err, 0, "permission_denied",
			"this command changes the device or the host's records and needs the admin role%s "
			"(run it with sudo, or set admin_group in [api])", "");

	/* daemon's own settings first, then the caller's (already vetted) words */
	char *child_argv[CLI_MAX_ARGS + 8];
	int n = 0;
	child_argv[n++] = (char *)"syncd";
	for (int i = 0; i < argc; i++)
		child_argv[n++] = (char *)args[i];
	child_argv[n++] = (char *)"--control-socket";
	child_argv[n++] = g_control_socket;
	if (g_profile_dir[0]) {
		child_argv[n++] = (char *)"--profile-dir";
		child_argv[n++] = g_profile_dir;
	}
	if (g_config_path[0] && access(g_config_path, R_OK) == 0) {
		child_argv[n++] = (char *)"--config";
		child_argv[n++] = g_config_path;
	}
	child_argv[n] = NULL;
	char api_env[300] = "SYNCD_API_SOCKET=";
	syncd_api_runtime_socket_path(api_env + strlen(api_env), sizeof(api_env) - strlen(api_env));
	char who_env[40] = "SYNCD_CALLER_UID=0";
	syncd_api_caller_t caller;
	if (syncd_api_current_caller(&caller))
		snprintf(who_env, sizeof(who_env), "SYNCD_CALLER_UID=%lu", (unsigned long)caller.uid);
	char *child_env[] = {(char *)"PATH=/usr/sbin:/usr/bin:/sbin:/bin", (char *)"LANG=C.UTF-8", api_env, who_env,
		NULL};

	int po[2], pe[2];
	if (pipe2(po, O_CLOEXEC) != 0)
		return api_fail(err, 0, "internal_error", "pipe: %s", strerror(errno));
	if (pipe2(pe, O_CLOEXEC) != 0) {
		close(po[0]);
		close(po[1]);
		return api_fail(err, 0, "internal_error", "pipe: %s", strerror(errno));
	}
	long max_fd = sysconf(_SC_OPEN_MAX);
	if (max_fd < 0 || max_fd > 65536)
		max_fd = 65536;
	pid_t pid = fork();
	if (pid < 0) {
		close(po[0]); close(po[1]); close(pe[0]); close(pe[1]);
		return api_fail(err, 0, "internal_error", "fork: %s", strerror(errno));
	}
	if (pid == 0) {
		/* child: only async-signal-safe calls until exec */
		int devnull = open("/dev/null", O_RDONLY);
		if (devnull >= 0)
			dup2(devnull, 0);
		dup2(po[1], 1);
		dup2(pe[1], 2);
		for (int fd = 3; fd < (int)max_fd; fd++)
			close(fd);
		signal(SIGPIPE, SIG_DFL);
		execve(g_executable, child_argv, child_env);
		_exit(127);
	}
	close(po[1]);
	close(pe[1]);

	capture_t so = {0}, se = {0};
	bool so_open = true, se_open = true, killed = false;
	time_t deadline = time(NULL) + CLI_TIMEOUT_SECONDS;
	while (so_open || se_open) {
		struct pollfd p[2] = {{.fd = so_open ? po[0] : -1, .events = POLLIN}, {.fd = se_open ? pe[0] : -1, .events = POLLIN}};
		int left = (int)(deadline - time(NULL));
		if (left <= 0) {
			kill(pid, SIGKILL);
			killed = true;
			break;
		}
		int rc = poll(p, 2, left * 1000);
		if (rc < 0 && errno != EINTR)
			break;
		if (rc <= 0)
			continue;
		if (p[0].revents)
			capture_read(po[0], &so, &so_open);
		if (p[1].revents)
			capture_read(pe[0], &se, &se_open);
	}
	close(po[0]);
	close(pe[0]);
	int status = 0;
	while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
		;
	int exit_code = killed ? 124 : WIFEXITED(status) ? WEXITSTATUS(status) : 128 + (WIFSIGNALED(status) ? WTERMSIG(status) : 0);

	sjson_object_begin(out);
	sjson_kv_int(out, "exit", exit_code);
	sjson_kv_string(out, "stdout", so.buf ? so.buf : "");
	sjson_kv_string(out, "stderr", killed ? "the command did not finish in time and was stopped\n" : (se.buf ? se.buf : ""));
	if (so.truncated || se.truncated)
		sjson_kv_bool(out, "truncated", true);
	sjson_object_end(out);
	free(so.buf);
	free(se.buf);
	return true;
}

bool device_ops_start(const char *profile_dir, const char *config_path)
{
	syncd_api_t *api = syncd_api_runtime_api();
	if (!api)
		return false;
	snprintf(g_profile_dir, sizeof(g_profile_dir), "%s", profile_dir ? profile_dir : "");
	snprintf(g_config_path, sizeof(g_config_path), "%s", config_path ? config_path : "");
	syncd_api_register_method(api, "cli.run", API_ROLE_READER,
		"Run a housekeeping command (as `syncd <command>` prints it); changing commands need admin", m_cli_run, NULL);
	syncd_api_add_capability(api, "cli.run");
	return true;
}
