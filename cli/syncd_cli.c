/* SPDX-License-Identifier: MIT */
/*
 * syncd_cli.c — `syncd <command>`: the host-side housekeeping that the desktop
 * half of ActiveSync used to do, as ordinary commands.
 *
 *   syncd status
 *   syncd devices
 *   syncd device info [DEVICE]
 *   syncd device forget DEVICE --yes
 *   syncd password provide [DEVICE]
 *   syncd password forget DEVICE
 *   syncd password status
 *   syncd partnership list|show [DEVICE] [--raw]
 *   syncd partnership create [DEVICE] [--name HOST] [--slot 1|2] [--streams LIST]
 *   syncd partnership use SLOT [DEVICE]
 *   syncd partnership delete SLOT [DEVICE] --yes
 *   syncd partnership clean [DEVICE] --yes
 *   syncd partnership prune [DEVICE]
 *   syncd sync status|streams [DEVICE]
 *   syncd sync types [DEVICE]
 *   syncd sync enable|disable|default STREAM [DEVICE]
 *   syncd sync now [DEVICE] [--full]
 *   syncd rapi [--device DEVICE] version|files|invoke|cedb|registry|system ...
 *
 * WITHOUT SUDO. Run by an ordinary user, a command goes to the running syncd
 * over the public API socket (group "syncd"): the daemon runs the command and
 * returns what it printed (API method cli.run, see syncd/device_ops.h).
 * Read-only commands need only API access; commands that change the device or
 * the host's records need the API's admin role. `sync now` always goes through
 * the API (the sync engine lives in the daemon), and `password provide`
 * prompts here and hands the password to device.password.provide. Run as
 * root, or with any of --ip / --profile-dir / --config / --control-socket /
 * a password option / --direct, a command takes the direct path below.
 *
 * How a command reaches a device: it asks the running syncd (daemon or
 * one-shot) over the control socket which sessions are live (STATUS), then
 * opens ITS OWN port-990 RAPI session to that device, exactly like rapi-reg
 * and rapi-cedb do. Concurrent RAPI sessions are confirmed on real hardware
 * (see syncd/main.c). The device password comes from the device registry's
 * cache (or --password-fd / $SYNCD_PASSWORD / -W), the XOR key from
 * the live session. With no syncd running, `--ip IP [-k KEY]` talks to a
 * device directly.
 *
 * Nothing here deletes a registry key or value on the device. Commands that
 * change the device's partnership table say what they will do and need --yes
 * when they remove something.
 *
 * Exit codes: 0 success, 1 failure, 2 usage / confirmation missing.
 */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "syncd_cli.h"

#include "../identity/device_registry.h"
#include "../identity/profile_dir.h"
#include "../identity/session_directory.h"
#include "../rapi/ops/registry_ops.h"
#include "../rapi/ops/system_ops.h"
#include "../rapi/ops/version_ops.h"
#include "../rapi/session/rapi_session.h"
#include "../rapi/tools/tool_creds.h"
#include "../support/secure.h"
#include "../sync/partnership.h"
#include "../sync/sync_prefs.h"
#include "../syncd/control_server.h"
#include "../udev/syncd_control_socket.h"
#include "../api/sjson.h"
#include "../client/syncd_client.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define MAX_DEVICES 64
#define MAX_POSITIONALS 8
#define KEY_SYNC_OBJECTS "Windows CE Services\\Synchronization\\Objects"
#define KEY_CE_SERVICES "Software\\Microsoft\\Windows CE Services"

typedef struct {
	const char *socket_path;
	const char *profile_dir_opt;
	const char *config_path;
	const char *ip_opt;
	const char *name_opt;
	const char *streams_opt;
	int slot_opt;
	int rapi_port;
	bool yes, force, raw;
	bool full;             /* sync now --full */
	bool direct;           /* an option that only makes sense on the direct (root) path was given */
	const char *api_socket; /* --api-socket PATH, NULL = $SYNCD_API_SOCKET or the default */
	tool_creds_t creds;
	bool creds_resolved;

	const char *pos[MAX_POSITIONALS];
	int npos;

	bool daemon_asked, daemon_up;
	int daemon_pid;
	char daemon_profile_dir[512];
	session_entry_t sessions[SESSION_DIRECTORY_MAX];
	int session_count;

	char profile_dir[512];
} cli_t;

typedef struct {
	char name[128];
	char ip[32];
	uint8_t key;
	bool live;            /* found as a READY session of a running syncd */
	uint32_t dccm_partner; /* partner id the device reported at connect (live only) */
} target_t;

/* ===================== small utilities ===================== */

static void usage(FILE *out)
{
	fprintf(out,
		"usage: syncd <command> [options]          (daemon itself: syncd --daemon | --tty PATH | --scan)\n"
		"\n"
		"status and devices\n"
		"  status                               the running syncd and its live sessions\n"
		"  devices                              every device this host knows\n"
		"  version                              the version of this program\n"
		"  device info [DEVICE]                 version, CPU, storage, memory, power (live)\n"
		"  device forget DEVICE --yes           drop the host's profile, cached password and sync settings\n"
		"\n"
		"passwords\n"
		"  password provide [DEVICE]            unlock a session that is waiting on a locked device\n"
		"  password forget DEVICE               clear the cached password\n"
		"  password status                      which devices have a cached password / are waiting\n"
		"\n"
		"partnerships (device registry, two slots)\n"
		"  partnership list [DEVICE]            both slots, the current one, which is this host's\n"
		"  partnership show [DEVICE] [--raw]    the same with detail; --raw dumps the Partners key\n"
		"  partnership create [DEVICE] [--name HOST] [--slot 1|2] [--streams files,contacts,...]\n"
		"                                       fill an EMPTY slot and make it current\n"
		"  partnership use SLOT [DEVICE]        make SLOT the current partner\n"
		"  partnership delete SLOT [DEVICE] --yes   empty one slot\n"
		"  partnership clean [DEVICE] --yes     empty every slot\n"
		"  partnership prune [DEVICE]           forget host records the device no longer has\n"
		"\n"
		"sync housekeeping\n"
		"  sync status [DEVICE]                 partnership match, streams, device sync folder\n"
		"  sync streams [DEVICE]                global switch, device preference, effective result\n"
		"  sync types [DEVICE]                  replication object types the device registers\n"
		"  sync enable|disable|default STREAM [DEVICE]\n"
		"                                       per-device preference; STREAM: files contacts calendar tasks\n"
		"  sync now [DEVICE] [--full]           synchronize now and show the result; --full re-reads every object\n"
		"\n"
		"device companion (needs [services.companion] enabled = true)\n"
		"  companion install [DEVICE]           put the taskbar program on the device, or update it\n"
		"  companion remove [DEVICE]            take it off again\n"
		"\n"
		"direct RAPI access (what the standalone rapi-* tools do)\n"
		"  rapi [--device DEVICE] version|files|invoke|cedb|registry|system ...\n"
		"                                       see: syncd rapi help\n"
		"\n"
		"DEVICE is a device name or a session id (tty). It may be omitted when exactly one fits.\n"
		"\n"
		"options\n"
		"  --yes                 confirm a removal          --force   override a safety refusal\n"
		"  --config FILE         syncd.conf to read (default %s)\n"
		"  --profile-dir DIR     device registry (default: the running syncd's)\n"
		"  --control-socket PATH (default %s)\n"
		"  --ip IP               talk to a device directly, without a running syncd\n"
		"  --api-socket PATH     the running syncd's API socket (default $SYNCD_API_SOCKET or %s)\n"
		"  --direct              do not go through the API even when not root\n"
		"\n"
		"Without sudo, commands go through the running syncd's API (group \"syncd\"). Commands that\n"
		"change the device or the host's records need the API's admin role.\n"
		"  %s\n",
		SYNC_PREFS_DEFAULT_CONFIG_PATH, SYNCD_CONTROL_SOCKET_DEFAULT, SYNCD_CLIENT_DEFAULT_SOCKET, tool_creds_usage());
}

static void default_profile_dir(char *out, size_t out_size)
{
	/* The same rule as the daemon's (identity/profile_dir.h). Only used when no syncd is running
	 * to tell us where its registry is. */
	profile_dir_default(geteuid() == 0, getenv("HOME"), out, out_size);
}

static void format_age(time_t then, char *out, size_t out_size)
{
	if (then <= 0) {
		snprintf(out, out_size, "never");
		return;
	}
	long d = (long)(time(NULL) - then);
	if (d < 0)
		d = 0;
	if (d < 90)
		snprintf(out, out_size, "%lds ago", d);
	else if (d < 90 * 60)
		snprintf(out, out_size, "%ldm ago", d / 60);
	else if (d < 48 * 3600)
		snprintf(out, out_size, "%ldh ago", d / 3600);
	else
		snprintf(out, out_size, "%ldd ago", d / 86400);
}

static void format_time(time_t t, char *out, size_t out_size)
{
	struct tm tm;
	if (t <= 0 || !localtime_r(&t, &tm) || strftime(out, out_size, "%Y-%m-%d %H:%M", &tm) == 0)
		snprintf(out, out_size, "-");
}

/* ===================== control socket client ===================== */

/* Sends one request line and collects the whole reply. Returns a malloc'd
 * NUL-terminated string, or NULL if nothing is listening / I/O failed. */
static char *daemon_request(const char *socket_path, const char *request, int timeout_seconds)
{
	int fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0)
		return NULL;
	struct sockaddr_un addr;
	memset(&addr, 0, sizeof(addr));
	addr.sun_family = AF_UNIX;
	snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", socket_path);
	if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
		close(fd);
		return NULL;
	}
	struct timeval tv = { .tv_sec = timeout_seconds };
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

	size_t req_len = strlen(request);
	if (send(fd, request, req_len, MSG_NOSIGNAL) != (ssize_t)req_len) {
		close(fd);
		return NULL;
	}

	size_t cap = 4096, len = 0;
	char *buf = malloc(cap);
	while (buf) {
		if (len + 1 >= cap) {
			char *grown = realloc(buf, cap * 2);
			if (!grown) {
				free(buf);
				buf = NULL;
				break;
			}
			buf = grown;
			cap *= 2;
		}
		ssize_t n = recv(fd, buf + len, cap - 1 - len, 0);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			break;
		len += (size_t)n;
	}
	close(fd);
	if (buf)
		buf[len] = '\0';
	return buf;
}

/* Last non-empty line of a reply ("OK..." / "ERR ..."). Points into `reply`. */
static const char *reply_verdict(char *reply)
{
	size_t len = strlen(reply);
	while (len > 0 && (reply[len - 1] == '\n' || reply[len - 1] == '\r'))
		reply[--len] = '\0';
	char *last = strrchr(reply, '\n');
	return last ? last + 1 : reply;
}

static const char *field(char *fields[], int nfields, const char *key)
{
	size_t klen = strlen(key);
	for (int i = 0; i < nfields; i++)
		if (strncmp(fields[i], key, klen) == 0 && fields[i][klen] == '=')
			return fields[i] + klen + 1;
	return "";
}

/* Asks the running syncd for its sessions (once per invocation). */
static void query_daemon(cli_t *cli)
{
	if (cli->daemon_asked)
		return;
	cli->daemon_asked = true;

	char *reply = daemon_request(cli->socket_path, "STATUS\n", 5);
	if (!reply)
		return;

	char *save = NULL;
	bool ok = false;
	for (char *line = strtok_r(reply, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
		if (strcmp(line, "OK") == 0) {
			ok = true;
			continue;
		}
		char *fields[16];
		int nf = 0;
		char *fsave = NULL;
		for (char *f = strtok_r(line, "\t", &fsave); f && nf < 16; f = strtok_r(NULL, "\t", &fsave))
			fields[nf++] = f;
		if (nf == 0)
			continue;
		if (strcmp(fields[0], "daemon") == 0) {
			cli->daemon_pid = atoi(field(fields, nf, "pid"));
			snprintf(cli->daemon_profile_dir, sizeof(cli->daemon_profile_dir), "%s",
				field(fields, nf, "profile_dir"));
		} else if (strcmp(fields[0], "session") == 0 && cli->session_count < SESSION_DIRECTORY_MAX) {
			session_entry_t *e = &cli->sessions[cli->session_count++];
			memset(e, 0, sizeof(*e));
			snprintf(e->id, sizeof(e->id), "%s", field(fields, nf, "id"));
			snprintf(e->device_name, sizeof(e->device_name), "%s", field(fields, nf, "name"));
			snprintf(e->model_name, sizeof(e->model_name), "%s", field(fields, nf, "model"));
			snprintf(e->pseudo_guid, sizeof(e->pseudo_guid), "%s", field(fields, nf, "guid"));
			snprintf(e->local_ip, sizeof(e->local_ip), "%s", field(fields, nf, "local"));
			snprintf(e->remote_ip, sizeof(e->remote_ip), "%s", field(fields, nf, "remote"));
			e->pw_key = (uint8_t)strtoul(field(fields, nf, "key"), NULL, 10);
			e->current_partner_id = (uint32_t)strtoul(field(fields, nf, "partner"), NULL, 10);
			e->since = (time_t)strtol(field(fields, nf, "since"), NULL, 10);
			e->state = strcmp(field(fields, nf, "state"), "ready") == 0 ? SESSION_STATE_READY
				: SESSION_STATE_NEED_PASSWORD;
		}
	}
	free(reply);
	if (!ok) {
		/* Something answered, but not with our protocol: an older syncd. */
		fprintf(stderr, "note: the syncd on %s did not answer STATUS (older build?); treating it as not running\n",
			cli->socket_path);
		cli->session_count = 0;
		return;
	}
	cli->daemon_up = true;
}

static const char *profile_dir(cli_t *cli)
{
	if (cli->profile_dir[0])
		return cli->profile_dir;
	if (cli->profile_dir_opt) {
		snprintf(cli->profile_dir, sizeof(cli->profile_dir), "%s", cli->profile_dir_opt);
	} else {
		query_daemon(cli);
		if (cli->daemon_up && cli->daemon_profile_dir[0])
			snprintf(cli->profile_dir, sizeof(cli->profile_dir), "%s", cli->daemon_profile_dir);
		else
			default_profile_dir(cli->profile_dir, sizeof(cli->profile_dir));
	}
	return cli->profile_dir;
}

/* ===================== device selection ===================== */

static int list_devices(cli_t *cli, char names[][128], int max)
{
	if (access(profile_dir(cli), R_OK | X_OK) != 0)
		return 0; /* no registry yet: no devices (and no opendir() error noise) */
	int n = device_registry_list(profile_dir(cli), names, max);
	return n < 0 ? 0 : n;
}

static const session_entry_t *find_session(cli_t *cli, const char *selector, int state, bool *ambiguous)
{
	const session_entry_t *match = NULL;
	*ambiguous = false;
	query_daemon(cli);
	for (int i = 0; i < cli->session_count; i++) {
		const session_entry_t *e = &cli->sessions[i];
		if (state >= 0 && (int)e->state != state)
			continue;
		if (selector && selector[0] && strcmp(e->id, selector) != 0 && strcasecmp(e->device_name, selector) != 0)
			continue;
		if (match) {
			*ambiguous = true;
			return NULL;
		}
		match = e;
	}
	return match;
}

static void list_live(cli_t *cli, FILE *out)
{
	for (int i = 0; i < cli->session_count; i++)
		fprintf(out, "  %s (%s, %s)\n", cli->sessions[i].device_name, cli->sessions[i].id,
			session_state_str(cli->sessions[i].state));
}

/* Resolves a LIVE device to talk RAPI to. Prints why on failure. */
static bool resolve_target(cli_t *cli, const char *selector, target_t *t)
{
	memset(t, 0, sizeof(*t));

	if (cli->ip_opt) {
		snprintf(t->ip, sizeof(t->ip), "%s", cli->ip_opt);
		t->key = cli->creds.key;
		if (selector && selector[0]) {
			snprintf(t->name, sizeof(t->name), "%s", selector);
		} else {
			/* Most recently seen profile that last used this address. */
			char names[MAX_DEVICES][128];
			int n = list_devices(cli, names, MAX_DEVICES);
			time_t best = 0;
			for (int i = 0; i < n; i++) {
				device_profile_t p;
				if (!device_registry_load(profile_dir(cli), names[i], &p))
					continue;
				if (strcmp(p.last_remote_ip, cli->ip_opt) == 0 && p.last_seen >= best) {
					best = p.last_seen;
					snprintf(t->name, sizeof(t->name), "%s", p.name);
				}
				sr_secure_zero(&p, sizeof(p));
			}
		}
		return true;
	}

	query_daemon(cli);
	if (!cli->daemon_up) {
		fprintf(stderr, "syncd is not running (nothing answers on %s).\n"
			"Start it (syncd --daemon, or syncd --scan), or name the device address with --ip IP.\n",
			cli->socket_path);
		return false;
	}

	bool ambiguous;
	const session_entry_t *e = find_session(cli, selector, SESSION_STATE_READY, &ambiguous);
	if (!e) {
		if (ambiguous) {
			fprintf(stderr, "several devices are connected; name one:\n");
			list_live(cli, stderr);
		} else if (selector && selector[0]) {
			const session_entry_t *waiting = find_session(cli, selector, SESSION_STATE_NEED_PASSWORD, &ambiguous);
			if (waiting)
				fprintf(stderr, "device '%s' is connected but locked; run:  syncd password provide \"%s\"\n",
					waiting->device_name, waiting->device_name);
			else
				fprintf(stderr, "device '%s' is not connected.\n", selector);
		} else if (cli->session_count > 0) {
			fprintf(stderr, "no device is ready yet:\n");
			list_live(cli, stderr);
		} else {
			fprintf(stderr, "no device is connected.\n");
		}
		return false;
	}

	snprintf(t->name, sizeof(t->name), "%s", e->device_name);
	snprintf(t->ip, sizeof(t->ip), "%s", e->remote_ip);
	t->key = e->pw_key;
	t->live = true;
	t->dccm_partner = e->current_partner_id;
	return true;
}

/* Resolves a device NAME for host-side (registry / preference) commands: a
 * connected device, or a known profile. Prints why on failure. */
static bool resolve_name(cli_t *cli, const char *selector, char *out, size_t out_size)
{
	bool ambiguous;
	const session_entry_t *e = find_session(cli, selector, -1, &ambiguous);
	if (e) {
		snprintf(out, out_size, "%s", e->device_name);
		return true;
	}

	char names[MAX_DEVICES][128];
	int n = list_devices(cli, names, MAX_DEVICES);
	if (selector && selector[0]) {
		for (int i = 0; i < n; i++)
			if (strcasecmp(names[i], selector) == 0) {
				snprintf(out, out_size, "%s", names[i]);
				return true;
			}
		fprintf(stderr, "unknown device '%s' (see: syncd devices)\n", selector);
		return false;
	}
	if (ambiguous) {
		fprintf(stderr, "several devices are connected; name one:\n");
		list_live(cli, stderr);
		return false;
	}
	if (n == 1) {
		snprintf(out, out_size, "%s", names[0]);
		return true;
	}
	if (n == 0)
		fprintf(stderr, "no device is connected and none is known yet.\n");
	else
		fprintf(stderr, "no device is connected and %d are known; name one (see: syncd devices)\n", n);
	return false;
}

/* The password for `t`: the one given on this command, else the cached one, else "".
 * False when a source the caller asked for failed (already reported). */
static bool device_password(cli_t *cli, const target_t *t, char *password, size_t size)
{
	password[0] = '\0';
	if (!cli->creds_resolved) {
		if (!tool_creds_resolve(&cli->creds))
			return false;
		cli->creds_resolved = true;
	}
	if (tool_creds_password(&cli->creds)) {
		snprintf(password, size, "%s", tool_creds_password(&cli->creds));
	} else if (t->name[0]) {
		device_profile_t p;
		if (device_registry_load(profile_dir(cli), t->name, &p))
			snprintf(password, size, "%s", p.cached_password);
		sr_secure_zero(&p, sizeof(p));
	}
	return true;
}

static rapi_session_t *open_rapi(cli_t *cli, const target_t *t)
{
	char password[TOOL_CREDS_MAX_PASSWORD];
	if (!device_password(cli, t, password, sizeof(password)))
		return NULL;

	rapi_session_t *s = NULL;
	uint16_t port = cli->rapi_port ? (uint16_t)cli->rapi_port : RAPI_PORT;
	rapi_session_open_result_t r = rapi_session_open_at(t->ip, port, password[0] ? password : NULL, t->key, &s);
	sr_secure_zero(password, sizeof(password));

	switch (r) {
	case RAPI_SESSION_OK:
		return s;
	case RAPI_SESSION_CONNECT_FAILED:
		fprintf(stderr, "cannot connect to %s port %u: the device's RAPI service is not answering.\n", t->ip,
			(unsigned)port);
		break;
	case RAPI_SESSION_ACCESS_DENIED:
		fprintf(stderr, "the device at %s refused the password%s.\n"
			"Give it with -W (prompt), --password-fd N or $%s%s.\n", t->ip,
			t->key ? "" : " (no key known: add -k KEY when using --ip on a locked device)",
			TOOL_CREDS_ENV_VAR, t->live ? "" : ", plus -k KEY");
		break;
	default:
		fprintf(stderr, "I/O error while opening a RAPI session to %s.\n", t->ip);
		break;
	}
	return NULL;
}

/* ===================== the public API (no sudo) ===================== */

static syncd_client_t *api_connect(cli_t *cli, bool quiet)
{
	syncd_client_t *c = NULL;
	char err[300] = "";
	if (syncd_client_connect(&c, cli->api_socket, "syncd-cli", err, sizeof(err)) != 0) {
		if (!quiet)
			fprintf(stderr, "cannot reach the running syncd through its API socket: %s\n"
				"Is syncd running, and is your user in the \"syncd\" group (log out and in after being added)?\n"
				"Running the same command with sudo uses the direct path instead.\n", err);
		return NULL;
	}
	return c;
}

static void api_print_error(syncd_client_t *c, const char *what)
{
	const syncd_error_t *e = syncd_client_last_error(c);
	fprintf(stderr, "%s: %s\n", what, e && e->message[0] ? e->message : "the request failed");
}

static uint64_t jnum(const sjson_value_t *o, const char *key)
{
	int64_t v = 0;
	return sjson_get_int(o, key, &v) && v > 0 ? (uint64_t)v : 0;
}

/* One run report (the "last" / "report" object of sync.status and sync.finished). */
static void print_sync_report(const sjson_value_t *rep, const char *indent)
{
	const char *result = sjson_get_string(rep, "result", "?");
	const char *error = sjson_get_string(rep, "error", "");
	printf("%sresult: %s%s%s\n", indent, result, error[0] ? ": " : "", error);
	const sjson_value_t *streams = sjson_get(rep, "streams");
	for (const sjson_value_t *s = streams ? streams->first_child : NULL; s; s = s->next) {
		if (!sjson_get_bool(s, "on_device", false)) {
			printf("%s%-9s not on the device\n", indent, sjson_get_string(s, "stream", "?"));
			continue;
		}
		printf("%s%-9s device lists %llu (%llu changed); read %llu: %llu new, %llu recognised, %llu updated, %llu unchanged; "
			"%llu removed; %llu acknowledged\n", indent, sjson_get_string(s, "stream", "?"),
			(unsigned long long)jnum(s, "listed"), (unsigned long long)jnum(s, "changed"),
			(unsigned long long)jnum(s, "fetched"),
			(unsigned long long)jnum(s, "created"), (unsigned long long)jnum(s, "relinked"),
			(unsigned long long)jnum(s, "updated"),
			(unsigned long long)jnum(s, "unchanged"), (unsigned long long)jnum(s, "removed"),
			(unsigned long long)jnum(s, "acknowledged"));
		uint64_t sent = jnum(s, "pushed_created") + jnum(s, "pushed_updated") + jnum(s, "pushed_deleted");
		uint64_t waiting = jnum(s, "push_off") + jnum(s, "push_no_encoder") + jnum(s, "push_held") + jnum(s, "push_failed");
		if (sent || waiting || jnum(s, "pending"))
			printf("%s          to the device: %llu sent (%llu new, %llu updated, %llu deleted), %llu still waiting\n",
				indent, (unsigned long long)sent, (unsigned long long)jnum(s, "pushed_created"),
				(unsigned long long)jnum(s, "pushed_updated"), (unsigned long long)jnum(s, "pushed_deleted"),
				(unsigned long long)waiting);
		if (jnum(s, "conflicts") || jnum(s, "errors") || jnum(s, "decode_failed") || jnum(s, "not_acknowledged"))
			printf("%s          %llu conflict(s), %llu error(s), %llu not decoded, %llu changed but not acknowledged\n",
				indent, (unsigned long long)jnum(s, "conflicts"), (unsigned long long)jnum(s, "errors"),
				(unsigned long long)jnum(s, "decode_failed"), (unsigned long long)jnum(s, "not_acknowledged"));
		const char *note = sjson_get_string(s, "note", "");
		if (note[0])
			printf("%s          note: %s\n", indent, note);
	}
}

/* sync.status for one device (or all). Returns the parsed result; caller frees with sjson_free. */
static sjson_value_t *api_sync_status(syncd_client_t *c, const char *device)
{
	sjson_out_t o;
	sjson_out_init(&o);
	sjson_object_begin(&o);
	if (device && *device)
		sjson_kv_string(&o, "device", device);
	sjson_object_end(&o);
	char *json = NULL;
	int rc = syncd_client_call(c, "sync.status", sjson_out_text(&o), &json);
	sjson_out_free(&o);
	if (rc != 0 || !json) {
		free(json);
		return NULL;
	}
	char perr[64];
	sjson_value_t *v = sjson_parse(json, strlen(json), perr, sizeof(perr));
	free(json);
	return v;
}

/* The "engine:" part of `sync status`: what the daemon's sync engine may do and what it last did. */
static void print_engine_status(cli_t *cli, const char *device)
{
	syncd_client_t *c = api_connect(cli, true);
	if (!c) {
		printf("engine:      not reachable (syncd's API socket does not answer); `syncd sync now` needs it\n");
		return;
	}
	sjson_value_t *st = syncd_client_has(c, "sync.run") ? api_sync_status(c, device) : NULL;
	if (!st) {
		printf("engine:      the running syncd has no sync engine (no canonical store, or an older build)\n");
		syncd_client_close(c);
		return;
	}
	const sjson_value_t *pol = sjson_get(st, "policy");
	printf("engine:      acknowledge %s, send host changes %s, send host deletes %s, conflicts: %s wins\n",
		sjson_get_bool(pol, "acknowledge", false) ? "on" : "off", sjson_get_bool(pol, "push", false) ? "on" : "off",
		sjson_get_bool(pol, "push_deletes", false) ? "on" : "off", sjson_get_string(pol, "conflict", "device"));
	const sjson_value_t *devs = sjson_get(st, "devices");
	bool any = false;
	for (const sjson_value_t *d = devs ? devs->first_child : NULL; d; d = d->next) {
		any = true;
		if (sjson_get_bool(d, "running", false)) {
			printf("             '%s': synchronizing now (%s %s)\n", sjson_get_string(d, "device", "?"),
				sjson_get_string(d, "phase", ""), sjson_get_string(d, "datastore", ""));
			continue;
		}
		printf("             '%s': last run finished %s (%s)\n", sjson_get_string(d, "device", "?"),
			sjson_get_string(d, "finished", "?"), sjson_get_string(d, "reason", "?"));
		const char *live = sjson_get_string(d, "live", "off");
		if (strcmp(live, "off") != 0)
			printf("               live: %s, last batch %s\n", live, sjson_get_string(d, "last_batch", "none yet"));
		const sjson_value_t *last = sjson_get(d, "last");
		if (last)
			print_sync_report(last, "               ");
	}
	if (!any)
		printf("             no synchronization has run since syncd started (syncd sync now)\n");
	sjson_free(st);
	syncd_client_close(c);
}

static int cmd_companion(cli_t *cli, const char *verb, const char *selector)
{
	bool install = !strcmp(verb, "install");
	if (!install && strcmp(verb, "remove")) {
		fprintf(stderr, "usage: syncd companion install|remove [DEVICE]\n");
		return 2;
	}
	syncd_client_t *c = api_connect(cli, false);
	if (!c)
		return 1;
	sjson_out_t o;
	sjson_out_init(&o);
	sjson_object_begin(&o);
	if (selector && *selector)
		sjson_kv_string(&o, "device", selector);
	sjson_object_end(&o);
	syncd_operation_t op;
	memset(&op, 0, sizeof(op));
	int rc = syncd_client_run(c, install ? "device.companion.install" : "device.companion.remove",
		sjson_out_text(&o), 120, &op);
	sjson_out_free(&o);
	if (rc != 0)
		api_print_error(c, install ? "companion not installed" : "companion not removed");
	else if (install)
		printf("Companion installed. It starts by itself after a soft reset; if its icon is not\n"
			"in the taskbar now, run \\Program Files\\Syncd\\synccomp.exe on the device.\n");
	else
		printf("Companion removed.\n");
	syncd_operation_release(&op);
	syncd_client_close(c);
	return rc != 0;
}

static int cmd_sync_now(cli_t *cli, const char *selector)
{
	syncd_client_t *c = api_connect(cli, false);
	if (!c)
		return 1;
	if (!syncd_client_has(c, "sync.run")) {
		fprintf(stderr, "the running syncd has no sync engine (its canonical store is not available).\n");
		syncd_client_close(c);
		return 1;
	}
	sjson_out_t o;
	sjson_out_init(&o);
	sjson_object_begin(&o);
	if (selector && *selector)
		sjson_kv_string(&o, "device", selector);
	sjson_kv_bool(&o, "full", cli->full);
	sjson_object_end(&o);
	char *json = NULL;
	int rc = syncd_client_call(c, "sync.run", sjson_out_text(&o), &json);
	sjson_out_free(&o);
	if (rc != 0) {
		api_print_error(c, "sync not started");
		syncd_client_close(c);
		return 1;
	}
	char perr[64], device[128] = "";
	sjson_value_t *v = json ? sjson_parse(json, strlen(json), perr, sizeof(perr)) : NULL;
	free(json);
	snprintf(device, sizeof(device), "%s", sjson_get_string(v, "device", ""));
	printf("%s '%s'...\n", sjson_get_bool(v, "already_running", false) ? "a synchronization is already running for"
		: "synchronizing", device);
	sjson_free(v);
	fflush(stdout);

	/* follow it: poll the status once a second, say when the phase changes */
	char last_phase[64] = "";
	int result = 1;
	for (int waited = 0; waited < 3600; waited++) {
		sjson_value_t *st = api_sync_status(c, device);
		const sjson_value_t *devs = st ? sjson_get(st, "devices") : NULL;
		const sjson_value_t *d = devs ? devs->first_child : NULL;
		if (!d) {
			fprintf(stderr, "lost contact with syncd while waiting.\n");
			sjson_free(st);
			break;
		}
		if (!sjson_get_bool(d, "running", false)) {
			const sjson_value_t *last = sjson_get(d, "last");
			if (last) {
				print_sync_report(last, "  ");
				result = strcmp(sjson_get_string(last, "result", ""), "failed") == 0 ? 1 : 0;
			}
			sjson_free(st);
			break;
		}
		char phase[64];
		snprintf(phase, sizeof(phase), "%s %s", sjson_get_string(d, "phase", ""), sjson_get_string(d, "datastore", ""));
		if (strcmp(phase, last_phase) != 0) {
			printf("  %s\n", phase);
			fflush(stdout);
			snprintf(last_phase, sizeof(last_phase), "%s", phase);
		}
		sjson_free(st);
		sleep(1);
	}
	syncd_client_close(c);
	return result;
}

/* `password provide` without sudo: prompt here, hand the password to the daemon. */
static int api_password_provide(cli_t *cli, syncd_client_t *c, const char *selector)
{
	(void)cli;
	char password[TOOL_CREDS_MAX_PASSWORD] = "";
	printf("Password for the locked device%s%s:\n", selector ? " " : "", selector ? selector : "");
	if (!tool_creds_prompt(password, sizeof(password)) || !password[0]) {
		fprintf(stderr, "no password read from the terminal; nothing sent.\n");
		return 1;
	}
	sjson_out_t o;
	sjson_out_init(&o);
	sjson_object_begin(&o);
	if (selector && *selector)
		sjson_kv_string(&o, "device", selector);
	sjson_kv_string(&o, "password", password);
	sjson_object_end(&o);
	sr_secure_zero(password, sizeof(password));
	char *json = NULL;
	int rc = syncd_client_call(c, "device.password.provide", sjson_out_text(&o), &json);
	if (o.buf)
		sr_secure_zero(o.buf, o.len);
	sjson_out_free(&o);
	if (rc != 0) {
		api_print_error(c, "not unlocked");
		free(json);
		return 1;
	}
	bool accepted = json && strstr(json, "\"accepted\":true") != NULL;
	free(json);
	if (accepted)
		printf("password accepted; the device is unlocked and the password is cached for next time.\n");
	else
		fprintf(stderr, "not unlocked: the device rejected the password.\n");
	return accepted ? 0 : 1;
}

/* Everything else without sudo: the daemon runs the command (cli.run) and we print what it printed. */
static int run_via_api(cli_t *cli, int argc, char **argv)
{
	syncd_client_t *c = api_connect(cli, false);
	if (!c)
		return 1;
	if (cli->npos >= 2 && !strcmp(cli->pos[0], "password") && !strcmp(cli->pos[1], "provide")) {
		int rc = api_password_provide(cli, c, cli->npos > 2 ? cli->pos[2] : NULL);
		syncd_client_close(c);
		return rc;
	}
	if (!syncd_client_has(c, "cli.run")) {
		fprintf(stderr, "the running syncd is an older build without the CLI on its API; use sudo.\n");
		syncd_client_close(c);
		return 1;
	}
	sjson_out_t o;
	sjson_out_init(&o);
	sjson_object_begin(&o);
	sjson_key(&o, "argv");
	sjson_array_begin(&o);
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--api-socket")) {
			i++;
			continue;
		}
		sjson_string(&o, argv[i]);
	}
	sjson_array_end(&o);
	sjson_object_end(&o);
	char *json = NULL;
	int rc = syncd_client_call(c, "cli.run", sjson_out_text(&o), &json);
	sjson_out_free(&o);
	if (rc != 0) {
		api_print_error(c, "syncd refused the command");
		syncd_client_close(c);
		return 1;
	}
	char perr[64];
	sjson_value_t *v = json ? sjson_parse(json, strlen(json), perr, sizeof(perr)) : NULL;
	free(json);
	int64_t code = 1;
	sjson_get_int(v, "exit", &code);
	fputs(sjson_get_string(v, "stdout", ""), stdout);
	fputs(sjson_get_string(v, "stderr", ""), stderr);
	if (sjson_get_bool(v, "truncated", false))
		fprintf(stderr, "(output truncated)\n");
	sjson_free(v);
	syncd_client_close(c);
	return (int)code;
}

/* ===================== status / devices ===================== */

static bool load_global(cli_t *cli, sync_global_config_t *g)
{
	sync_global_defaults(g);
	char err[256];
	const char *path = cli->config_path ? cli->config_path : SYNC_PREFS_DEFAULT_CONFIG_PATH;
	int rc = sync_global_load_file(g, path, err, sizeof(err));
	if (rc < 0) {
		fprintf(stderr, "configuration error: %s\n", err);
		return false;
	}
	if (rc == 1 && cli->config_path) {
		fprintf(stderr, "configuration error: %s does not exist\n", path);
		return false;
	}
	return true;
}

static int cmd_status(cli_t *cli)
{
	query_daemon(cli);
	if (!cli->daemon_up) {
		printf("syncd:     not running (nothing answers on %s)\n", cli->socket_path);
	} else {
		printf("syncd:     running, pid %d\n", cli->daemon_pid);
		printf("registry:  %s\n", cli->daemon_profile_dir);
		if (cli->session_count == 0)
			printf("sessions:  none (no device connected)\n");
		for (int i = 0; i < cli->session_count; i++) {
			const session_entry_t *e = &cli->sessions[i];
			char age[32];
			format_age(e->since, age, sizeof(age));
			printf("session:   %s\n", e->id);
			printf("  device:    %s%s%s%s\n", e->device_name, e->model_name[0] ? " (" : "", e->model_name,
				e->model_name[0] ? ")" : "");
			if (e->state == SESSION_STATE_READY)
				printf("  state:     ready, since %s\n", age);
			else
				printf("  state:     LOCKED, waiting for a password since %s\n"
					"             run:  syncd password provide \"%s\"\n", age, e->device_name);
			printf("  addresses: host %s, device %s\n", e->local_ip, e->remote_ip);
			printf("  password:  %s\n", e->pw_key ? "device has one" : "none");
			if (e->current_partner_id)
				printf("  partner:   0x%08x (current partner id the device reported)\n", e->current_partner_id);
			else
				printf("  partner:   none reported by the device\n");
		}
	}

	sync_global_config_t g;
	if (!load_global(cli, &g))
		return 1;
	printf("sync:      replication %s, automatic %s; streams:", g.rra_enabled ? "allowed" : "DISABLED",
		g.automatic ? "on" : "off");
	for (int i = 0; i < SYNC_STREAM_COUNT; i++)
		printf(" %s=%s", sync_stream_name((sync_stream_t)i), g.stream[i] ? "on" : "off");
	printf("\n");
	return 0;
}

static int cmd_devices(cli_t *cli)
{
	char names[MAX_DEVICES][128];
	int n = list_devices(cli, names, MAX_DEVICES);
	query_daemon(cli);
	printf("registry: %s\n", profile_dir(cli));
	if (n == 0) {
		printf("no devices known yet.\n");
		return 0;
	}
	printf("%-20s %-22s %-6s %-11s %-16s %-9s %s\n", "NAME", "MODEL", "CE", "CONNECTED", "LAST ADDRESS",
		"PASSWORD", "LAST SEEN");
	for (int i = 0; i < n; i++) {
		device_profile_t p;
		if (!device_registry_load(profile_dir(cli), names[i], &p))
			continue;
		bool ambiguous;
		const session_entry_t *e = find_session(cli, p.name, -1, &ambiguous);
		char ver[16], seen[32];
		snprintf(ver, sizeof(ver), "%u.%u", p.os_major, p.os_minor);
		format_time(p.last_seen, seen, sizeof(seen));
		printf("%-20s %-22s %-6s %-11s %-16s %-9s %s\n", p.name, p.model_name[0] ? p.model_name : "-", ver,
			e ? (e->state == SESSION_STATE_READY ? "yes" : "locked") : (ambiguous ? "yes" : "no"),
			p.last_remote_ip[0] ? p.last_remote_ip : "-", p.cached_password[0] ? "cached" : "-", seen);
		sr_secure_zero(&p, sizeof(p));
	}
	return 0;
}

static int cmd_device_info(cli_t *cli, const char *selector)
{
	target_t t;
	if (!resolve_target(cli, selector, &t))
		return 1;

	device_profile_t p;
	bool have_profile = t.name[0] && device_registry_load(profile_dir(cli), t.name, &p);
	printf("device:    %s\n", t.name[0] ? t.name : "(unknown name)");
	if (have_profile) {
		printf("model:     %s (%s)\n", p.model_name[0] ? p.model_name : "-", p.platform_name[0] ? p.platform_name : "-");
		printf("identity:  %s\n", p.pseudo_guid);
		sr_secure_zero(&p, sizeof(p));
	}
	printf("address:   %s\n", t.ip);

	rapi_session_t *s = open_rapi(cli, &t);
	if (!s)
		return 1;

	int failures = 0;
	uint32_t le = 0;
	rapi_version_info_t v;
	if (rapi_op_get_version_ex(s, &v, &le)) {
		printf("system:    Windows CE %u.%u build %u%s%s\n", v.major_version, v.minor_version, v.build_number,
			v.csd_version && v.csd_version[0] ? " " : "", v.csd_version ? v.csd_version : "");
		rapi_version_info_free(&v);
	} else {
		printf("system:    (CeGetVersionEx failed)\n");
		failures++;
	}

	sys_system_info_t si;
	sys_status_t st = rapi_op_get_system_info(s, &si, &le);
	if (st == SYS_OK)
		printf("cpu:       type %u, architecture %u, level %u, revision 0x%04x, page size %u\n",
			si.processor_type, si.processor_architecture, si.processor_level, si.processor_revision, si.page_size);
	else
		printf("cpu:       (%s)\n", sys_status_str(st)), failures++;

	sys_store_info_t store;
	st = rapi_op_get_store_information(s, &store, &le);
	if (st == SYS_OK)
		printf("storage:   %.1f MB total, %.1f MB free\n", store.store_size / 1048576.0, store.free_size / 1048576.0);
	else
		printf("storage:   (%s)\n", sys_status_str(st)), failures++;

	sys_memory_division_t md;
	st = rapi_op_get_memory_division(s, &md, &le);
	if (st == SYS_OK)
		printf("memory:    %.1f MB storage + %.1f MB program\n",
			(double)md.storage_pages * md.page_size / 1048576.0, (double)md.ram_pages * md.page_size / 1048576.0);
	else
		printf("memory:    (%s)\n", sys_status_str(st)), failures++;

	sys_power_status_t pw;
	st = rapi_op_get_power_status(s, false, &pw, &le);
	if (st == SYS_OK) {
		printf("power:     %s", pw.ac_line_status == 1 ? "on AC" : pw.ac_line_status == 0 ? "on battery" : "AC unknown");
		if (pw.battery_life_percent <= 100)
			printf(", main battery %u%%", pw.battery_life_percent);
		if (pw.backup_battery_life_percent <= 100)
			printf(", backup battery %u%%", pw.backup_battery_life_percent);
		printf("\n");
	} else {
		printf("power:     (%s)\n", sys_status_str(st));
		failures++;
	}

	rapi_session_close(s);
	return failures ? 1 : 0;
}

static int cmd_device_forget(cli_t *cli, const char *selector)
{
	if (!selector) {
		fprintf(stderr, "usage: syncd device forget DEVICE --yes\n");
		return 2;
	}
	char names[MAX_DEVICES][128];
	int n = list_devices(cli, names, MAX_DEVICES);
	const char *name = NULL;
	for (int i = 0; i < n; i++)
		if (strcasecmp(names[i], selector) == 0)
			name = names[i];
	if (!name) {
		fprintf(stderr, "unknown device '%s' (see: syncd devices)\n", selector);
		return 1;
	}

	bool ambiguous;
	if ((find_session(cli, name, -1, &ambiguous) || ambiguous) && !cli->force) {
		fprintf(stderr, "'%s' is connected right now; syncd would simply re-create its profile.\n"
			"Disconnect it first, or add --force.\n", name);
		return 1;
	}

	sync_device_prefs_t prefs;
	bool have_prefs = sync_device_prefs_load(profile_dir(cli), name, &prefs);
	if (!cli->yes) {
		printf("This would remove from THIS HOST only (the device is not touched):\n"
			"  - the profile of '%s', including its cached password\n"
			"  - its sync preferences%s\n", name,
			have_prefs && prefs.partner_count ? " and this host's record of its partnership(s)" : "");
		if (have_prefs && prefs.partner_count)
			printf("The partnership stays on the device; delete it there first with\n"
				"  syncd partnership delete SLOT --yes\nif you do not want to leave it behind.\n");
		printf("Re-run with --yes to do it.\n");
		return 2;
	}

	bool ok = device_registry_remove(profile_dir(cli), name);
	ok = sync_device_prefs_remove(profile_dir(cli), name) && ok;
	char mirror[700]; /* the files folder's state; the folder itself is the user's and stays */
	device_registry_sidecar_path(profile_dir(cli), name, ".mirror", mirror, sizeof(mirror));
	ok = (unlink(mirror) == 0 || errno == ENOENT) && ok;
	printf(ok ? "forgot '%s'.\n" : "could not completely remove '%s' (see errors above).\n", name);
	return ok ? 0 : 1;
}

/* ===================== passwords ===================== */

static int cmd_password_provide(cli_t *cli, const char *selector)
{
	query_daemon(cli);
	if (!cli->daemon_up) {
		fprintf(stderr, "syncd is not running (nothing answers on %s).\n", cli->socket_path);
		return 1;
	}
	bool ambiguous;
	const session_entry_t *e = find_session(cli, selector, SESSION_STATE_NEED_PASSWORD, &ambiguous);
	if (!e) {
		if (ambiguous) {
			fprintf(stderr, "several devices are waiting for a password; name one:\n");
			list_live(cli, stderr);
		} else {
			fprintf(stderr, "no %ssession is waiting for a password.\n", selector ? "matching " : "");
		}
		return 1;
	}

	char password[TOOL_CREDS_MAX_PASSWORD] = "";
	if (cli->creds.password_fd >= 0 || getenv(TOOL_CREDS_ENV_VAR) || cli->creds.have_legacy) {
		if (!tool_creds_resolve(&cli->creds))
			return 1;
		if (tool_creds_password(&cli->creds))
			snprintf(password, sizeof(password), "%s", tool_creds_password(&cli->creds));
	} else {
		printf("Device '%s' (%s) is locked.\n", e->device_name, e->id);
		if (!tool_creds_prompt(password, sizeof(password))) {
			fprintf(stderr, "could not read a password from the terminal (use --password-fd N or $%s)\n",
				TOOL_CREDS_ENV_VAR);
			return 1;
		}
	}
	if (password[0] == '\0') {
		fprintf(stderr, "empty password; nothing sent.\n");
		return 1;
	}

	char sel_hex[2 * sizeof(e->id) + 1], pw_hex[2 * TOOL_CREDS_MAX_PASSWORD + 1], request[700];
	bool encoded = control_hex_encode(e->id, sel_hex, sizeof(sel_hex)) &&
		control_hex_encode(password, pw_hex, sizeof(pw_hex));
	sr_secure_zero(password, sizeof(password));
	if (!encoded || snprintf(request, sizeof(request), "PASSWORD %s %s\n", sel_hex, pw_hex) >= 500) {
		sr_secure_zero(pw_hex, sizeof(pw_hex));
		fprintf(stderr, "password or session id too long to send.\n");
		return 1;
	}
	sr_secure_zero(pw_hex, sizeof(pw_hex));

	char *reply = daemon_request(cli->socket_path, request, CONTROL_PASSWORD_VERDICT_TIMEOUT_MS / 1000 + 5);
	sr_secure_zero(request, sizeof(request));
	if (!reply) {
		fprintf(stderr, "syncd did not answer.\n");
		return 1;
	}
	const char *verdict = reply_verdict(reply);
	int rc = 1;
	if (strncmp(verdict, "OK", 2) == 0) {
		printf("password accepted; '%s' is unlocked and the password is cached for next time.\n", e->device_name);
		rc = 0;
	} else {
		fprintf(stderr, "not unlocked: %s\n", strncmp(verdict, "ERR ", 4) == 0 ? verdict + 4 : verdict);
	}
	free(reply);
	return rc;
}

static int cmd_password_forget(cli_t *cli, const char *selector)
{
	char name[128];
	if (!selector) {
		fprintf(stderr, "usage: syncd password forget DEVICE\n");
		return 2;
	}
	if (!resolve_name(cli, selector, name, sizeof(name)))
		return 1;
	if (!device_registry_clear_password(profile_dir(cli), name)) {
		fprintf(stderr, "no profile for '%s' in %s\n", name, profile_dir(cli));
		return 1;
	}
	printf("cached password for '%s' cleared. The next connection will ask for it.\n", name);
	return 0;
}

static int cmd_password_status(cli_t *cli)
{
	char names[MAX_DEVICES][128];
	int n = list_devices(cli, names, MAX_DEVICES);
	query_daemon(cli);
	for (int i = 0; i < n; i++) {
		device_profile_t p;
		if (!device_registry_load(profile_dir(cli), names[i], &p))
			continue;
		printf("%-20s cached password: %s\n", p.name, p.cached_password[0] ? "yes" : "no");
		sr_secure_zero(&p, sizeof(p));
	}
	int waiting = 0;
	for (int i = 0; i < cli->session_count; i++)
		if (cli->sessions[i].state == SESSION_STATE_NEED_PASSWORD) {
			printf("WAITING: '%s' on %s — run:  syncd password provide \"%s\"\n", cli->sessions[i].device_name,
				cli->sessions[i].id, cli->sessions[i].device_name);
			waiting++;
		}
	if (n == 0 && waiting == 0)
		printf("no devices known yet.\n");
	return 0;
}

/* ===================== partnerships ===================== */

/* "  <backend error>\n", or nothing when the failure was not a registry call. */
static void print_backend_error(const partnership_backend_t *be)
{
	const char *e = partnership_last_error(be);
	if (e[0])
		fprintf(stderr, "  %s\n", e);
}

typedef struct {
	target_t target;
	rapi_session_t *session;
	partnership_rapi_ctx_t rapi_ctx;
	partnership_backend_t be;
	sync_device_prefs_t prefs;
	bool prefs_usable; /* we know the device's name, so host records can be kept */
} pship_t;

static bool pship_open(cli_t *cli, const char *selector, pship_t *ps)
{
	memset(ps, 0, sizeof(*ps));
	if (!resolve_target(cli, selector, &ps->target))
		return false;
	ps->session = open_rapi(cli, &ps->target);
	if (!ps->session)
		return false;
	partnership_rapi_backend(ps->session, &ps->rapi_ctx, &ps->be);
	if (ps->target.name[0]) {
		if (!sync_device_prefs_load(profile_dir(cli), ps->target.name, &ps->prefs)) {
			fprintf(stderr, "cannot read the sync preferences of '%s' in %s\n", ps->target.name, profile_dir(cli));
			rapi_session_close(ps->session);
			return false;
		}
		ps->prefs_usable = true;
	} else {
		fprintf(stderr, "note: device name unknown (no profile matches %s); host-side partnership records "
			"are not kept. Add the name:  --ip %s DEVICE\n", ps->target.ip, ps->target.ip);
	}
	return true;
}

static void pship_close(pship_t *ps)
{
	if (ps->session)
		rapi_session_close(ps->session);
	ps->session = NULL;
}

static bool pship_save(cli_t *cli, pship_t *ps)
{
	if (!ps->prefs_usable)
		return true;
	if (sync_device_prefs_save(profile_dir(cli), ps->target.name, &ps->prefs))
		return true;
	fprintf(stderr, "warning: could not save the host record in %s: %s\n", profile_dir(cli), strerror(errno));
	return false;
}

static bool pship_read(pship_t *ps, partnership_table_t *t)
{
	partnership_status_t st = partnership_read(&ps->be, t);
	if (st == PARTNERSHIP_OK)
		return true;
	fprintf(stderr, "cannot read the device's partnership table: %s\n", partnership_status_str(st));
	print_backend_error(&ps->be);
	return false;
}

/* Is the partnership in `slot` one this host created? (librra's test: we
 * have a record for the id, and the name on the device is the one we wrote.) */
static bool slot_is_ours(const pship_t *ps, const partnership_slot_t *slot)
{
	if (slot->id == 0)
		return false;
	const sync_partner_record_t *r = sync_device_prefs_find_partner(&ps->prefs, slot->id);
	return r && strcmp(r->name, slot->name) == 0;
}

static int our_slot(const pship_t *ps, const partnership_table_t *t)
{
	for (int i = 1; i <= PARTNERSHIP_SLOTS; i++)
		if (slot_is_ours(ps, &t->slot[i]))
			return i;
	return 0;
}

static void print_table(const pship_t *ps, const partnership_table_t *t, bool detail)
{
	printf("device:   %s (%s)\n", ps->target.name[0] ? ps->target.name : "?", ps->target.ip);
	if (!t->current_known)
		printf("current:  not set (PCur is missing: the device has never had a partnership)\n");
	else if (t->current < 1 || t->current > PARTNERSHIP_SLOTS)
		printf("current:  %u (unexpected value)\n", t->current);
	else
		printf("current:  slot %u\n", t->current);

	for (int i = 1; i <= PARTNERSHIP_SLOTS; i++) {
		const partnership_slot_t *s = &t->slot[i];
		const char *mark = (t->current_known && t->current == (uint32_t)i) ? "*" : " ";
		if (s->id == 0) {
			printf("slot %d %s  empty%s\n", i, mark,
				s->name[0] ? "  (PId is 0 but a name is still stored)" : (s->key_present ? "" : "  (never used)"));
			if (s->name[0] && detail)
				printf("          leftover name: \"%s\"\n", s->name);
			continue;
		}
		const sync_partner_record_t *r = sync_device_prefs_find_partner(&ps->prefs, s->id);
		const char *owner = slot_is_ours(ps, s) ? "this host"
			: r ? "this host's id, but the name on the device changed" : "another computer";
		printf("slot %d %s  0x%08x  \"%s\"  (%s)\n", i, mark, s->id, s->name, owner);
		if (detail && r) {
			char when[32];
			format_time(r->created, when, sizeof(when));
			printf("          created by this host %s as \"%s\" in slot %d\n", when, r->name, r->slot);
		}
	}

	if (detail) {
		if (ps->target.live)
			printf("reported: the device announced current partner id 0x%08x when it connected\n",
				ps->target.dccm_partner);
		int stale = 0;
		for (int i = 0; i < ps->prefs.partner_count; i++)
			if (partnership_find_id(t, ps->prefs.partners[i].id) == 0)
				stale++;
		if (stale)
			printf("host:     %d record(s) for partnerships the device no longer has (syncd partnership prune)\n",
				stale);
	}
}

/* Prints a registry key's values and subkeys, `depth` levels down. Read-only. */
static void dump_key(rapi_session_t *s, rapi_hkey_t parent, const char *subkey, int depth, int indent)
{
	reg_detail_t d = {0};
	rapi_hkey_t h = 0;
	reg_status_t st = rapi_op_reg_open_key(s, parent, subkey, &h, &d);
	if (st != REG_OK) {
		printf("%*s(cannot open: %s, status %d)\n", indent, "", reg_status_str(st), d.status);
		return;
	}
	for (uint32_t i = 0; i < 256; i++) {
		char *name = NULL;
		reg_value_t v;
		memset(&v, 0, sizeof(v));
		st = rapi_op_reg_enum_value(s, h, i, &name, &v, &d);
		if (st != REG_OK) {
			if (st != REG_END)
				printf("%*s(value enumeration stopped: %s)\n", indent, "", reg_status_str(st));
			break;
		}
		printf("%*s%s = ", indent, "", name && name[0] ? name : "(default)");
		if (v.type == RAPI_REG_SZ || v.type == RAPI_REG_EXPAND_SZ)
			printf("\"%s\"\n", v.str ? v.str : "");
		else if (v.type == RAPI_REG_DWORD && v.byte_len == 4)
			printf("0x%08x (%u)\n", v.dword, v.dword);
		else {
			printf("type %u, %u bytes:", v.type, v.byte_len);
			for (uint32_t b = 0; b < v.byte_len && b < 32; b++)
				printf(" %02x", v.bytes[b]);
			printf(v.byte_len > 32 ? " ...\n" : "\n");
		}
		free(name);
		reg_value_free(&v);
	}
	for (uint32_t i = 0; i < 256; i++) {
		char *name = NULL;
		st = rapi_op_reg_enum_key(s, h, i, &name, NULL, NULL, &d);
		if (st != REG_OK) {
			if (st != REG_END)
				printf("%*s(subkey enumeration stopped: %s)\n", indent, "", reg_status_str(st));
			break;
		}
		printf("%*s[%s]\n", indent, "", name);
		if (depth > 0)
			dump_key(s, h, name, depth - 1, indent + 2);
		free(name);
	}
	rapi_op_reg_close_key(s, h, NULL);
}

static int cmd_partnership_show(cli_t *cli, const char *selector, bool detail)
{
	pship_t ps;
	if (!pship_open(cli, selector, &ps))
		return 1;
	partnership_table_t t;
	int rc = 1;
	if (pship_read(&ps, &t)) {
		print_table(&ps, &t, detail);
		rc = 0;
		if (detail && ps.rapi_ctx.missing_reported_as_87)
			printf("note:     the device answered status 87 for %d value(s) that are not there; read as \"no such value\"\n",
				ps.rapi_ctx.missing_reported_as_87);
	}
	/* The raw dump enumerates what is really there and does not depend on
	 * the table read having worked, so it is still useful when that fails. */
	if (cli->raw) {
		printf("\nHKLM\\%s (raw, read-only):\n", PARTNERSHIP_KEY_PARTNERS);
		dump_key(ps.session, RAPI_HKEY_LOCAL_MACHINE, PARTNERSHIP_KEY_PARTNERS, 3, 2);
	}
	pship_close(&ps);
	return rc;
}

static bool id_taken_by_host(uint32_t id, void *user)
{
	return sync_device_prefs_find_partner(&((pship_t *)user)->prefs, id) != NULL;
}

/* "--streams files,contacts": listed streams on, the others off. */
static bool apply_streams(const char *list, sync_device_prefs_t *prefs)
{
	sync_pref_t wanted[SYNC_STREAM_COUNT];
	for (int i = 0; i < SYNC_STREAM_COUNT; i++)
		wanted[i] = SYNC_PREF_OFF;
	char copy[200];
	snprintf(copy, sizeof(copy), "%s", list);
	char *save = NULL;
	for (char *tok = strtok_r(copy, ", ", &save); tok; tok = strtok_r(NULL, ", ", &save)) {
		sync_stream_t s;
		if (strcasecmp(tok, "all") == 0) {
			for (int i = 0; i < SYNC_STREAM_COUNT; i++)
				wanted[i] = SYNC_PREF_ON;
		} else if (strcasecmp(tok, "none") == 0) {
			continue;
		} else if (sync_stream_parse(tok, &s)) {
			wanted[s] = SYNC_PREF_ON;
		} else {
			fprintf(stderr, "unknown stream '%s' (known: files contacts calendar tasks, or all / none)\n", tok);
			return false;
		}
	}
	memcpy(prefs->stream, wanted, sizeof(wanted));
	return true;
}

/* The person at the keyboard: the daemon says who asked (cli.run has a clean
 * environment), sudo says who ran it. "" for root. */
static void invoking_user(char *out, size_t size)
{
	const char *id = getenv("SYNCD_CALLER_UID");
	if (!id)
		id = getenv("SUDO_UID");
	char *end = NULL;
	unsigned long n = id && *id ? strtoul(id, &end, 10) : 0;
	sync_user_name(id && end && !*end ? (uid_t)n : getuid(), out, size);
}

static int cmd_partnership_create(cli_t *cli, const char *selector)
{
	char name[PARTNERSHIP_NAME_MAX];
	if (cli->name_opt) {
		if (cli->name_opt[0] == '\0' || strlen(cli->name_opt) >= sizeof(name)) {
			fprintf(stderr, "--name must be 1 to %d characters\n", PARTNERSHIP_NAME_MAX - 1);
			return 2;
		}
		snprintf(name, sizeof(name), "%s", cli->name_opt);
	} else {
		partnership_default_host_name(name, sizeof(name));
	}
	if (strlen(name) > 15)
		fprintf(stderr, "note: \"%s\" is longer than 15 characters (the Windows computer-name limit ActiveSync "
			"worked within); whether the device shows it correctly is untested.\n", name);

	/* Validate --streams before anything touches the device. */
	sync_device_prefs_t scratch;
	memset(&scratch, 0, sizeof(scratch));
	if (cli->streams_opt && !apply_streams(cli->streams_opt, &scratch))
		return 2;

	pship_t ps;
	if (!pship_open(cli, selector, &ps))
		return 1;

	int rc = 1;
	partnership_table_t t;
	if (!pship_read(&ps, &t))
		goto out;

	int mine = our_slot(&ps, &t);
	if (mine) {
		printf("this host already has a partnership with '%s' in slot %d (0x%08x \"%s\").\n", ps.target.name, mine,
			t.slot[mine].id, t.slot[mine].name);
		if (!t.current_known || t.current != (uint32_t)mine) {
			partnership_status_t st = partnership_set_current(&ps.be, mine);
			if (st != PARTNERSHIP_OK) {
				fprintf(stderr, "could not make it current: %s\n", partnership_status_str(st));
				print_backend_error(&ps.be);
				goto out;
			}
			printf("made slot %d the current partner.\n", mine);
		}
		char who[64];
		invoking_user(who, sizeof(who));
		bool claimed = sync_device_prefs_claim_user(&ps.prefs, t.slot[mine].id, who);
		if (cli->streams_opt)
			apply_streams(cli->streams_opt, &ps.prefs);
		if ((claimed || cli->streams_opt) && pship_save(cli, &ps)) {
			if (claimed)
				printf("recorded %s as the owner of the device's files folder.\n", who);
			if (cli->streams_opt)
				printf("stream preferences updated.\n");
		}
		rc = 0;
		goto out;
	}

	int slot = 0;
	uint32_t id = 0;
	partnership_status_t st = partnership_create(&ps.be, cli->slot_opt, name, id_taken_by_host, &ps, &slot, &id);
	if (st != PARTNERSHIP_OK) {
		fprintf(stderr, "partnership not created: %s\n", partnership_status_str(st));
		if (st == PARTNERSHIP_ERR_REGISTRY) {
			fprintf(stderr, "  %s\n  A write may have partly gone through. Current state of the device:\n",
				partnership_last_error(&ps.be));
			if (pship_read(&ps, &t))
				print_table(&ps, &t, false);
		} else if (st == PARTNERSHIP_ERR_NO_FREE_SLOT || st == PARTNERSHIP_ERR_SLOT_IN_USE) {
			print_table(&ps, &t, false);
			fprintf(stderr, "Free a slot first:  syncd partnership delete SLOT --yes\n");
		}
		goto out;
	}

	sync_device_prefs_put_partner(&ps.prefs, id, slot, name, time(NULL));
	char who[64];
	invoking_user(who, sizeof(who));
	sync_device_prefs_claim_user(&ps.prefs, id, who);
	if (cli->streams_opt)
		apply_streams(cli->streams_opt, &ps.prefs);
	bool saved = pship_save(cli, &ps);

	printf("partnership created with '%s': slot %d, id 0x%08x, computer name \"%s\"; it is now the current partner.\n",
		ps.target.name[0] ? ps.target.name : ps.target.ip, slot, id, name);
	if (!saved)
		printf("WARNING: the host record was not saved, so this host will not recognise the partnership as its own.\n");
	rc = saved ? 0 : 1;

out:
	pship_close(&ps);
	return rc;
}

static int parse_slot(const char *text)
{
	if (text && (strcmp(text, "1") == 0 || strcmp(text, "2") == 0))
		return text[0] - '0';
	return 0;
}

static int cmd_partnership_use(cli_t *cli, const char *slot_text, const char *selector)
{
	int slot = parse_slot(slot_text);
	if (!slot) {
		fprintf(stderr, "usage: syncd partnership use SLOT [DEVICE]     (SLOT is 1 or 2)\n");
		return 2;
	}
	pship_t ps;
	if (!pship_open(cli, selector, &ps))
		return 1;
	partnership_status_t st = partnership_set_current(&ps.be, slot);
	if (st == PARTNERSHIP_OK)
		printf("slot %d is now the current partner.\n", slot);
	else {
		fprintf(stderr, "not changed: %s\n", partnership_status_str(st));
		print_backend_error(&ps.be);
	}
	pship_close(&ps);
	return st == PARTNERSHIP_OK ? 0 : 1;
}

/* Empties the slots flagged in `which`. Shared by delete and clean. */
static int clear_slots(cli_t *cli, const char *selector, const bool which[PARTNERSHIP_SLOTS + 1])
{
	pship_t ps;
	if (!pship_open(cli, selector, &ps))
		return 1;

	int rc = 1;
	partnership_table_t t;
	if (!pship_read(&ps, &t))
		goto out;

	int todo = 0;
	for (int i = 1; i <= PARTNERSHIP_SLOTS; i++) {
		if (!which[i])
			continue;
		const partnership_slot_t *s = &t.slot[i];
		if (s->id == 0 && s->name[0] == '\0' && !cli->force) {
			printf("slot %d is already empty.\n", i);
			continue;
		}
		todo++;
		if (!cli->yes)
			printf("would empty slot %d: 0x%08x \"%s\" (%s)%s\n", i, s->id, s->name,
				slot_is_ours(&ps, s) ? "this host" : "another computer",
				(t.current_known && t.current == (uint32_t)i) ? "  <- the CURRENT partner" : "");
	}
	if (todo == 0) {
		rc = 0;
		goto out;
	}
	if (!cli->yes) {
		printf("This sets PId to 0 and PName to \"\" on the device (no registry key is deleted). The device will\n"
			"treat the next computer that claims that slot as a new partner; data already on the device stays.\n"
			"Re-run with --yes to do it.\n");
		rc = 2;
		goto out;
	}

	rc = 0;
	for (int i = 1; i <= PARTNERSHIP_SLOTS; i++) {
		if (!which[i] || (t.slot[i].id == 0 && t.slot[i].name[0] == '\0' && !cli->force))
			continue;
		uint32_t old_id = 0;
		partnership_status_t st = partnership_clear(&ps.be, i, cli->force, &old_id);
		if (st != PARTNERSHIP_OK) {
			fprintf(stderr, "slot %d NOT emptied: %s\n", i, partnership_status_str(st));
			print_backend_error(&ps.be);
			rc = 1;
			continue;
		}
		printf("slot %d emptied (was 0x%08x \"%s\").\n", i, old_id, t.slot[i].name);
		if (old_id && sync_device_prefs_drop_partner(&ps.prefs, old_id))
			pship_save(cli, &ps);
	}
	if (rc == 0 && pship_read(&ps, &t) && t.current_known && t.current >= 1 && t.current <= PARTNERSHIP_SLOTS &&
			t.slot[t.current].id == 0) {
		int other = 3 - (int)t.current;
		if (t.slot[other].id != 0)
			printf("note: the current partner still points at empty slot %u; slot %d holds a partnership "
				"(syncd partnership use %d).\n", t.current, other, other);
		else
			printf("note: the device now has no partnership; PCur still says slot %u, which is left as is.\n",
				t.current);
	}

out:
	pship_close(&ps);
	return rc;
}

static int cmd_partnership_delete(cli_t *cli, const char *slot_text, const char *selector)
{
	int slot = parse_slot(slot_text);
	if (!slot) {
		fprintf(stderr, "usage: syncd partnership delete SLOT [DEVICE] --yes     (SLOT is 1 or 2)\n");
		return 2;
	}
	bool which[PARTNERSHIP_SLOTS + 1] = { false };
	which[slot] = true;
	return clear_slots(cli, selector, which);
}

static int cmd_partnership_clean(cli_t *cli, const char *selector)
{
	bool which[PARTNERSHIP_SLOTS + 1] = { false, true, true };
	return clear_slots(cli, selector, which);
}

static int cmd_partnership_prune(cli_t *cli, const char *selector)
{
	pship_t ps;
	if (!pship_open(cli, selector, &ps))
		return 1;
	int rc = 1;
	partnership_table_t t;
	if (pship_read(&ps, &t)) {
		int dropped = 0;
		for (int i = ps.prefs.partner_count - 1; i >= 0; i--) {
			uint32_t id = ps.prefs.partners[i].id;
			if (partnership_find_id(&t, id) != 0)
				continue;
			printf("forgetting host record 0x%08x \"%s\" (not on the device any more)\n", id, ps.prefs.partners[i].name);
			sync_device_prefs_drop_partner(&ps.prefs, id);
			dropped++;
		}
		if (dropped == 0) {
			printf("nothing to prune.\n");
			rc = 0;
		} else {
			rc = pship_save(cli, &ps) ? 0 : 1;
		}
	}
	pship_close(&ps);
	return rc;
}

/* ===================== sync housekeeping ===================== */

static void print_streams(const sync_global_config_t *g, const sync_device_prefs_t *dev, const char *device_name)
{
	if (device_name)
		printf("streams for '%s':\n", device_name);
	else
		printf("streams (global configuration only; no device selected):\n");
	printf("  %-9s %-12s %-7s %-7s %-9s %s\n", "STREAM", "RRA TYPE", "GLOBAL", "DEVICE", "EFFECTIVE", "WHY");
	sync_device_prefs_t none;
	memset(&none, 0, sizeof(none));
	if (!dev)
		dev = &none;
	for (int i = 0; i < SYNC_STREAM_COUNT; i++) {
		sync_effective_t e = sync_prefs_effective_stream(g, dev, (sync_stream_t)i);
		printf("  %-9s %-12s %-7s %-7s %-9s %s\n", sync_stream_name((sync_stream_t)i),
			sync_stream_rra_type((sync_stream_t)i), g->stream[i] ? "on" : "off",
			device_name ? sync_pref_str(dev->stream[i]) : "-", e.enabled ? "ON" : "off", e.reason);
	}
	sync_effective_t a = sync_prefs_effective_automatic(g, dev);
	printf("  automatic replication on connect: %s (%s)\n", a.enabled ? "ON" : "off", a.reason);
}

static int cmd_sync_streams(cli_t *cli, const char *selector)
{
	sync_global_config_t g;
	if (!load_global(cli, &g))
		return 1;

	char name[128];
	bool ambiguous;
	bool have_name = false;
	if (selector) {
		if (!resolve_name(cli, selector, name, sizeof(name)))
			return 1;
		have_name = true;
	} else {
		const session_entry_t *e = find_session(cli, NULL, -1, &ambiguous);
		char names[MAX_DEVICES][128];
		if (e) {
			snprintf(name, sizeof(name), "%s", e->device_name);
			have_name = true;
		} else if (!ambiguous && list_devices(cli, names, MAX_DEVICES) == 1) {
			snprintf(name, sizeof(name), "%s", names[0]);
			have_name = true;
		}
	}

	if (!have_name) {
		print_streams(&g, NULL, NULL);
		return 0;
	}
	sync_device_prefs_t dev;
	if (!sync_device_prefs_load(profile_dir(cli), name, &dev)) {
		fprintf(stderr, "cannot read the sync preferences of '%s'\n", name);
		return 1;
	}
	print_streams(&g, &dev, name);
	return 0;
}

static int cmd_sync_set(cli_t *cli, sync_pref_t pref, const char *stream_text, const char *selector)
{
	sync_stream_t s;
	if (!stream_text || !sync_stream_parse(stream_text, &s)) {
		fprintf(stderr, "usage: syncd sync enable|disable|default STREAM [DEVICE]\n"
			"       STREAM: files contacts calendar tasks\n");
		return 2;
	}
	sync_global_config_t g;
	if (!load_global(cli, &g))
		return 1;
	char name[128];
	if (!resolve_name(cli, selector, name, sizeof(name)))
		return 1;

	sync_device_prefs_t dev;
	if (!sync_device_prefs_load(profile_dir(cli), name, &dev)) {
		fprintf(stderr, "cannot read the sync preferences of '%s'\n", name);
		return 1;
	}
	dev.stream[s] = pref;
	if (!sync_device_prefs_save(profile_dir(cli), name, &dev)) {
		fprintf(stderr, "cannot save the sync preferences of '%s' in %s: %s\n", name, profile_dir(cli), strerror(errno));
		return 1;
	}
	sync_effective_t e = sync_prefs_effective_stream(&g, &dev, s);
	printf("%s for '%s': device preference %s; effective %s (%s)\n", sync_stream_name(s), name, sync_pref_str(pref),
		e.enabled ? "ON" : "off", e.reason);
	if (pref == SYNC_PREF_ON && !e.enabled)
		printf("The global configuration has it off, and that wins. To allow it, set in %s:\n"
			"  [services]\n  rra_enabled = true\n  [services.sync]\n  %s = true\n",
			cli->config_path ? cli->config_path : SYNC_PREFS_DEFAULT_CONFIG_PATH, sync_stream_name(s));
	return 0;
}

/* Lists HKLM\Windows CE Services\Synchronization\Objects\<Type>. Returns the
 * number of types printed, -1 if the key could not be opened. */
static int print_sync_types(rapi_session_t *s, const sync_global_config_t *g, const sync_device_prefs_t *dev)
{
	reg_detail_t d = {0};
	rapi_hkey_t h = 0;
	reg_status_t st = rapi_op_reg_open_key(s, RAPI_HKEY_LOCAL_MACHINE, KEY_SYNC_OBJECTS, &h, &d);
	if (st != REG_OK) {
		printf("  (cannot open HKLM\\%s: %s, status %d)\n", KEY_SYNC_OBJECTS, reg_status_str(st), d.status);
		return -1;
	}
	printf("  %-16s %-22s %-18s %s\n", "TYPE", "DISPLAY NAME", "STORE", "SYNCD STREAM");
	int count = 0;
	for (uint32_t i = 0; i < 64; i++) {
		char *name = NULL;
		st = rapi_op_reg_enum_key(s, h, i, &name, NULL, NULL, &d);
		if (st != REG_OK) {
			if (st != REG_END)
				printf("  (enumeration stopped: %s)\n", reg_status_str(st));
			break;
		}
		char display[64] = "-", store[64] = "-";
		rapi_hkey_t sub = 0;
		if (rapi_op_reg_open_key(s, h, name, &sub, &d) == REG_OK) {
			reg_value_t v;
			memset(&v, 0, sizeof(v));
			if (rapi_op_reg_query_value(s, sub, "Display Name", &v, &d) == REG_OK && v.str)
				snprintf(display, sizeof(display), "%s", v.str);
			reg_value_free(&v);
			memset(&v, 0, sizeof(v));
			if (rapi_op_reg_query_value(s, sub, "Store", &v, &d) == REG_OK && v.str)
				snprintf(store, sizeof(store), "%s", v.str);
			reg_value_free(&v);
			rapi_op_reg_close_key(s, sub, NULL);
		}
		const char *mapped = "not handled by syncd";
		char buf[64];
		for (int k = 0; k < SYNC_STREAM_COUNT; k++)
			if (strcasecmp(name, sync_stream_rra_type((sync_stream_t)k)) == 0) {
				sync_effective_t e = sync_prefs_effective_stream(g, dev, (sync_stream_t)k);
				snprintf(buf, sizeof(buf), "%s (%s)", sync_stream_name((sync_stream_t)k), e.enabled ? "ON" : "off");
				mapped = buf;
			}
		printf("  %-16s %-22s %-18s %s\n", name, display, store, mapped);
		free(name);
		count++;
	}
	rapi_op_reg_close_key(s, h, NULL);
	return count;
}

static int cmd_sync_types(cli_t *cli, const char *selector)
{
	sync_global_config_t g;
	if (!load_global(cli, &g))
		return 1;
	target_t t;
	if (!resolve_target(cli, selector, &t))
		return 1;
	sync_device_prefs_t dev;
	memset(&dev, 0, sizeof(dev));
	if (t.name[0])
		sync_device_prefs_load(profile_dir(cli), t.name, &dev);
	rapi_session_t *s = open_rapi(cli, &t);
	if (!s)
		return 1;
	printf("replication object types registered on '%s':\n", t.name[0] ? t.name : t.ip);
	int n = print_sync_types(s, &g, &dev);
	rapi_session_close(s);
	return n < 0 ? 1 : 0;
}

static int cmd_sync_status(cli_t *cli, const char *selector)
{
	sync_global_config_t g;
	if (!load_global(cli, &g))
		return 1;

	/* Live part first, if the device is reachable; the host-side part works
	 * without it. */
	query_daemon(cli);
	bool ambiguous;
	bool live = cli->ip_opt || find_session(cli, selector, SESSION_STATE_READY, &ambiguous) != NULL;
	char name[128] = "";

	if (live) {
		pship_t ps;
		if (!pship_open(cli, selector, &ps))
			return 1;
		snprintf(name, sizeof(name), "%s", ps.target.name);
		partnership_table_t t;
		if (pship_read(&ps, &t)) {
			int mine = our_slot(&ps, &t);
			if (mine && t.current_known && t.current == (uint32_t)mine)
				printf("partnership: OK — this host is the current partner (slot %d, 0x%08x \"%s\")\n", mine,
					t.slot[mine].id, t.slot[mine].name);
			else if (mine)
				printf("partnership: this host has slot %d but it is NOT current (syncd partnership use %d)\n",
					mine, mine);
			else if (partnership_first_free_slot(&t))
				printf("partnership: none with this host (syncd partnership create)\n");
			else
				printf("partnership: none with this host, and both slots are taken by other computers\n");
		}
		reg_detail_t d = {0};
		rapi_hkey_t h = 0;
		if (rapi_op_reg_open_key(ps.session, RAPI_HKEY_LOCAL_MACHINE, KEY_CE_SERVICES, &h, &d) == REG_OK) {
			reg_value_t v;
			memset(&v, 0, sizeof(v));
			if (rapi_op_reg_query_value(ps.session, h, "FileSyncPath", &v, &d) == REG_OK && v.str)
				printf("file folder: %s (the device's synchronized-files folder)\n", v.str);
			reg_value_free(&v);
			rapi_op_reg_close_key(ps.session, h, NULL);
		}
		pship_close(&ps);
	} else {
		if (!resolve_name(cli, selector, name, sizeof(name)))
			return 1;
		printf("partnership: '%s' is not connected; cannot check the device\n", name);
	}

	if (name[0]) {
		sync_device_prefs_t dev;
		if (!sync_device_prefs_load(profile_dir(cli), name, &dev)) {
			fprintf(stderr, "cannot read the sync preferences of '%s'\n", name);
			return 1;
		}
		print_streams(&g, &dev, name);
	} else {
		print_streams(&g, NULL, NULL);
	}
	print_engine_status(cli, name[0] ? name : NULL);
	return 0;
}

/* ===================== entry point ===================== */

static bool parse_args(cli_t *cli, int argc, char **argv)
{
	for (int i = 1; i < argc; i++) {
		const char *a = argv[i];
		int r = tool_creds_parse_option(&cli->creds, argc, argv, &i);
		if (r < 0)
			return false;
		if (r > 0) {
			cli->direct = true;
			continue;
		}

#define NEED_VALUE() do { if (i + 1 >= argc) { fprintf(stderr, "%s needs a value\n", a); return false; } } while (0)
		if (!strcmp(a, "--yes") || !strcmp(a, "-y")) cli->yes = true;
		else if (!strcmp(a, "--force")) cli->force = true;
		else if (!strcmp(a, "--raw")) cli->raw = true;
		else if (!strcmp(a, "--full")) cli->full = true;
		else if (!strcmp(a, "--direct")) cli->direct = true;
		else if (!strcmp(a, "--api-socket")) { NEED_VALUE(); cli->api_socket = argv[++i]; }
		else if (!strcmp(a, "--control-socket")) { NEED_VALUE(); cli->direct = true; cli->socket_path = argv[++i]; }
		else if (!strcmp(a, "--profile-dir")) { NEED_VALUE(); cli->direct = true; cli->profile_dir_opt = argv[++i]; }
		else if (!strcmp(a, "--config")) { NEED_VALUE(); cli->direct = true; cli->config_path = argv[++i]; }
		else if (!strcmp(a, "--ip")) { NEED_VALUE(); cli->direct = true; cli->ip_opt = argv[++i]; }
		else if (!strcmp(a, "--name")) { NEED_VALUE(); cli->name_opt = argv[++i]; }
		else if (!strcmp(a, "--streams")) { NEED_VALUE(); cli->streams_opt = argv[++i]; }
		else if (!strcmp(a, "--slot")) {
			NEED_VALUE();
			cli->slot_opt = parse_slot(argv[++i]);
			if (!cli->slot_opt) {
				fprintf(stderr, "--slot must be 1 or 2\n");
				return false;
			}
		} else if (!strcmp(a, "--rapi-port")) { /* testing: a fake device on loopback */
			NEED_VALUE();
			cli->direct = true;
			cli->rapi_port = atoi(argv[++i]);
			if (cli->rapi_port < 1 || cli->rapi_port > 65535) {
				fprintf(stderr, "--rapi-port must be 1..65535\n");
				return false;
			}
		} else if (!strcmp(a, "--help") || !strcmp(a, "-h")) {
			usage(stdout);
			exit(0);
		} else if (a[0] == '-' && a[1] != '\0') {
			fprintf(stderr, "unknown option '%s'\n", a);
			return false;
		} else if (cli->npos < MAX_POSITIONALS) {
			cli->pos[cli->npos++] = a;
		} else {
			fprintf(stderr, "too many arguments\n");
			return false;
		}
#undef NEED_VALUE
	}
	return true;
}

static bool too_many(const cli_t *cli, int max)
{
	if (cli->npos <= max)
		return false;
	fprintf(stderr, "unexpected argument '%s'\n", cli->pos[max]);
	return true;
}

/* ===================== rapi: the rapi-* tools as subcommands ===================== */

/* The main() of each rapi/tools/rapi-*.c, renamed by CMakeLists.txt. */
int rapi_get_version_main(int argc, char **argv);
int rapi_probe_main(int argc, char **argv);
int rapi_invoke_main(int argc, char **argv);
int rapi_cedb_main(int argc, char **argv);
int rapi_reg_main(int argc, char **argv);
int rapi_sys_main(int argc, char **argv);

static const struct {
	const char *name, *alias;
	const char *title; /* what the tool prints as its own name */
	int (*run)(int argc, char **argv);
	const char *help;
} g_rapi[] = {
	{"version", NULL, "syncd rapi version", rapi_get_version_main,
		"  version                              Windows CE version of the device\n"},
	{"files", "probe", "syncd rapi files", rapi_probe_main,
		"  files ls|attrs|size|cat PATH         e.g. files ls '\\My Documents\\*.*'  (also: rapi probe)\n"
		"  files pull REMOTE LOCAL [--force]    copy a device file to this host\n"
		"  files cp SRC DST | rm PATH           on the device; needs --allow-write\n"},
	{"invoke", NULL, "syncd rapi invoke", rapi_invoke_main,
		"  invoke DLL FUNCTION [--text S | --hex H] [--stream] ...\n"
		"                                       call an exported function of a device DLL\n"},
	{"cedb", NULL, "syncd rapi cedb", rapi_cedb_main,
		"  cedb ls | info OID | records OID | dump OID | dump-all --out DIR\n"
		"  cedb create-db | write | delete-record | delete-db | selftest\n"
		"                                       need --allow-write and/or --allow-delete\n"},
	{"registry", "reg", "syncd rapi registry", rapi_reg_main,
		"  registry ls|dump HIVE [PATH]         HIVE: HKLM HKCU HKCR HKU\n"
		"  registry get HIVE PATH [VALUE]\n"},
	{"system", "sys", "syncd rapi system", rapi_sys_main,
		"  system info|store|memory|power|folders|programs\n"
		"  system clock|exec|shortcut|reg-backup    need --allow-write\n"
		"  system kill-all|sync-time|memory-set|reg-restore   need --allow-danger\n"},
};
#define RAPI_FAMILIES (sizeof(g_rapi) / sizeof(g_rapi[0]))

static void rapi_usage(FILE *out)
{
	fprintf(out, "usage: syncd rapi [options] <command> ...\n\n");
	for (size_t i = 0; i < RAPI_FAMILIES; i++)
		fputs(g_rapi[i].help, out);
	fprintf(out,
		"\n"
		"These run the same code as the standalone rapi-* tools; everything after the command word\n"
		"goes to it unchanged. Where a tool's own usage text says <device_ip>, leave it out here.\n"
		"\n"
		"options, before the command word\n"
		"  --device DEVICE       which connected device; not needed when only one is connected\n"
		"  --ip IP               talk to this address without asking the running syncd\n"
		"  --profile-dir DIR, --control-socket PATH, --api-socket PATH\n"
		"  %s\n"
		"\n"
		"With sudo, a locked device is opened with the password syncd has cached. Without sudo the\n"
		"device's address comes from the API (group \"syncd\"), and a locked device also needs -W and -k KEY.\n",
		tool_creds_usage());
}

/* Not root: find the device through the public API. */
static bool resolve_target_api(cli_t *cli, const char *selector, target_t *t)
{
	memset(t, 0, sizeof(*t));
	syncd_client_t *c = api_connect(cli, false);
	if (!c)
		return false;
	syncd_device_t *list = NULL;
	size_t n = 0;
	if (syncd_client_devices(c, &list, &n) != 0) {
		api_print_error(c, "cannot list the devices");
		syncd_client_close(c);
		return false;
	}
	int matches = 0;
	for (size_t i = 0; i < n; i++) {
		if (!list[i].connected || strcmp(list[i].state, "ready") != 0 || !list[i].device_address[0])
			continue;
		if (selector && strcasecmp(list[i].device, selector) != 0)
			continue;
		if (matches++ == 0) {
			snprintf(t->name, sizeof(t->name), "%s", list[i].device);
			snprintf(t->ip, sizeof(t->ip), "%s", list[i].device_address);
			t->live = true;
		}
	}
	free(list);
	syncd_client_close(c);
	if (matches == 1)
		return true;
	if (matches > 1)
		fprintf(stderr, "several devices are connected; name one with --device (see: syncd devices)\n");
	else if (selector)
		fprintf(stderr, "device '%s' is not connected and ready.\n", selector);
	else
		fprintf(stderr, "no device is connected and ready.\n");
	return false;
}

/* True when the words for the tool already bring their own password source. */
static bool has_credentials(int argc, char **argv)
{
	for (int i = 0; i < argc && strcmp(argv[i], "--") != 0; i++)
		if (!strcmp(argv[i], "--password-fd") || !strcmp(argv[i], "-W") ||
			!strcmp(argv[i], "--prompt-password") || !strcmp(argv[i], "-P"))
			return true;
	return false;
}

/* argv[1] is "rapi". Options up to the command word are ours, the rest is the tool's. */
static int cmd_rapi(cli_t *cli, int argc, char **argv)
{
	static const char *const with_value[] = {"--ip", "--rapi-port", "--profile-dir", "--control-socket",
		"--api-socket", "--password-fd", "-k", "-P"};
	const char *selector = NULL;
	char *ours[32];
	int nours = 0, i = 2;
	ours[nours++] = argv[0];
	for (; i < argc && argv[i][0] == '-'; i++) {
		if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) {
			rapi_usage(stdout);
			return 0;
		}
		if (!strcmp(argv[i], "--device")) {
			if (++i >= argc) {
				fprintf(stderr, "--device needs a value\n");
				return 2;
			}
			selector = argv[i];
			continue;
		}
		bool value = false, known = !strcmp(argv[i], "-W") || !strcmp(argv[i], "--prompt-password");
		for (size_t k = 0; k < sizeof(with_value) / sizeof(with_value[0]); k++)
			value |= !strcmp(argv[i], with_value[k]);
		if ((!known && !value) || nours + 2 > (int)(sizeof(ours) / sizeof(ours[0]))) {
			fprintf(stderr, "unexpected option '%s' before the command word (try: syncd rapi help)\n", argv[i]);
			return 2;
		}
		ours[nours++] = argv[i];
		if (value && i + 1 < argc)
			ours[nours++] = argv[++i];
	}
	if (!parse_args(cli, nours, ours))
		return 2;
	if (i >= argc || !strcmp(argv[i], "help")) {
		rapi_usage(i >= argc ? stderr : stdout);
		return i >= argc ? 2 : 0;
	}

	size_t f = 0;
	while (f < RAPI_FAMILIES && strcmp(argv[i], g_rapi[f].name) != 0 &&
		(!g_rapi[f].alias || strcmp(argv[i], g_rapi[f].alias) != 0))
		f++;
	if (f == RAPI_FAMILIES) {
		fprintf(stderr, "unknown command: syncd rapi %s\n\n", argv[i]);
		rapi_usage(stderr);
		return 2;
	}
	char **rest = argv + i + 1;
	int nrest = argc - i - 1;
	if (nrest > 0 && (!strcmp(rest[0], "--help") || !strcmp(rest[0], "-h") || !strcmp(rest[0], "help"))) {
		fputs(g_rapi[f].help, stdout);
		return 0;
	}

	target_t t;
	/* The control socket is root's; an explicitly named one is used as asked. */
	bool via_api = geteuid() != 0 && !cli->ip_opt && !strcmp(cli->socket_path, SYNCD_CONTROL_SOCKET_DEFAULT);
	if (!(via_api ? resolve_target_api(cli, selector, &t) : resolve_target(cli, selector, &t)))
		return 1;

	/* ip, --password-fd N, -k KEY, then the caller's words */
	char **av = calloc((size_t)nrest + 7, sizeof(*av));
	if (!av)
		return 1;
	char fdnum[16], key[16];
	int ac = 0, rc = 1, pfd[2] = {-1, -1};
	av[ac++] = (char *)g_rapi[f].title;
	av[ac++] = t.ip;
	if (t.key) {
		snprintf(key, sizeof(key), "%u", (unsigned)t.key);
		av[ac++] = (char *)"-k";
		av[ac++] = key;
	}
	if (!has_credentials(nrest, rest)) {
		char password[TOOL_CREDS_MAX_PASSWORD] = "";
		if (!device_password(cli, &t, password, sizeof(password)))
			goto out;
		if (password[0]) {
			/* Through a pipe, like the rapi-fuse handoff: never on argv. It fits the pipe buffer. */
			size_t len = strlen(password);
			bool sent = pipe(pfd) == 0 && write(pfd[1], password, len) == (ssize_t)len;
			if (pfd[1] >= 0)
				close(pfd[1]);
			sr_secure_zero(password, sizeof(password));
			if (!sent) {
				fprintf(stderr, "cannot hand over the password: %s\n", strerror(errno));
				goto out;
			}
			snprintf(fdnum, sizeof(fdnum), "%d", pfd[0]);
			av[ac++] = (char *)"--password-fd";
			av[ac++] = fdnum;
		}
	}
	for (int k = 0; k < nrest; k++)
		av[ac++] = rest[k];

	rapi_session_set_default_port((uint16_t)cli->rapi_port);
	rc = g_rapi[f].run(ac, av);
	if (rc == 2)
		fprintf(stderr, "(with `syncd rapi`, leave <device_ip> out; see: syncd rapi help)\n");
out:
	free(av);
	return rc;
}

int syncd_cli_main(int argc, char **argv)
{
	cli_t cli;
	memset(&cli, 0, sizeof(cli));
	cli.socket_path = SYNCD_CONTROL_SOCKET_DEFAULT;
	tool_creds_init(&cli.creds);

	if (argc > 1 && !strcmp(argv[1], "rapi")) {
		int rapi_rc = cmd_rapi(&cli, argc, argv);
		tool_creds_wipe(&cli.creds);
		return rapi_rc;
	}

	if (!parse_args(&cli, argc, argv)) {
		fprintf(stderr, "try: syncd help\n");
		return 2;
	}

	const char *group = cli.npos > 0 ? cli.pos[0] : "help";
	const char *verb = cli.npos > 1 ? cli.pos[1] : NULL;
	const char *arg1 = cli.npos > 2 ? cli.pos[2] : NULL;
	const char *arg2 = cli.npos > 3 ? cli.pos[3] : NULL;
	int rc = 2;

	/* Only the daemon knows the address and token the companion needs. */
	if (!strcmp(group, "companion")) {
		rc = too_many(&cli, 3) ? 2 : cmd_companion(&cli, verb ? verb : "", arg1);
		tool_creds_wipe(&cli.creds);
		return rc;
	}

	/* `sync now` is the daemon's job whoever asks. */
	if (!strcmp(group, "sync") && verb && !strcmp(verb, "now")) {
		rc = too_many(&cli, 3) ? 2 : cmd_sync_now(&cli, arg1);
		tool_creds_wipe(&cli.creds);
		return rc;
	}
	/* Not root and nothing asks for the direct path: let the running syncd do it. */
	if (geteuid() != 0 && !cli.direct && strcmp(group, "help") != 0) {
		rc = run_via_api(&cli, argc, argv);
		tool_creds_wipe(&cli.creds);
		return rc;
	}

	if (!strcmp(group, "help")) {
		usage(stdout);
		rc = 0;
	} else if (!strcmp(group, "status")) {
		rc = too_many(&cli, 1) ? 2 : cmd_status(&cli);
	} else if (!strcmp(group, "devices")) {
		rc = too_many(&cli, 1) ? 2 : cmd_devices(&cli);
	} else if (!strcmp(group, "device") && verb) {
		if (too_many(&cli, 3)) rc = 2;
		else if (!strcmp(verb, "info")) rc = cmd_device_info(&cli, arg1);
		else if (!strcmp(verb, "forget")) rc = cmd_device_forget(&cli, arg1);
		else goto unknown;
	} else if (!strcmp(group, "password") && verb) {
		if (too_many(&cli, 3)) rc = 2;
		else if (!strcmp(verb, "provide")) rc = cmd_password_provide(&cli, arg1);
		else if (!strcmp(verb, "forget")) rc = cmd_password_forget(&cli, arg1);
		else if (!strcmp(verb, "status")) rc = cmd_password_status(&cli);
		else goto unknown;
	} else if ((!strcmp(group, "partnership") || !strcmp(group, "partnerships")) && verb) {
		bool slot_verb = !strcmp(verb, "use") || !strcmp(verb, "delete");
		if (too_many(&cli, slot_verb ? 4 : 3)) rc = 2;
		else if (!strcmp(verb, "list")) rc = cmd_partnership_show(&cli, arg1, false);
		else if (!strcmp(verb, "show")) rc = cmd_partnership_show(&cli, arg1, true);
		else if (!strcmp(verb, "create")) rc = cmd_partnership_create(&cli, arg1);
		else if (!strcmp(verb, "use")) rc = cmd_partnership_use(&cli, arg1, arg2);
		else if (!strcmp(verb, "delete")) rc = cmd_partnership_delete(&cli, arg1, arg2);
		else if (!strcmp(verb, "clean")) rc = cmd_partnership_clean(&cli, arg1);
		else if (!strcmp(verb, "prune")) rc = cmd_partnership_prune(&cli, arg1);
		else goto unknown;
	} else if (!strcmp(group, "sync") && verb) {
		bool set_verb = !strcmp(verb, "enable") || !strcmp(verb, "disable") || !strcmp(verb, "default");
		if (too_many(&cli, set_verb ? 4 : 3)) rc = 2;
		else if (!strcmp(verb, "status")) rc = cmd_sync_status(&cli, arg1);
		else if (!strcmp(verb, "streams")) rc = cmd_sync_streams(&cli, arg1);
		else if (!strcmp(verb, "types")) rc = cmd_sync_types(&cli, arg1);
		else if (!strcmp(verb, "enable")) rc = cmd_sync_set(&cli, SYNC_PREF_ON, arg1, arg2);
		else if (!strcmp(verb, "disable")) rc = cmd_sync_set(&cli, SYNC_PREF_OFF, arg1, arg2);
		else if (!strcmp(verb, "default")) rc = cmd_sync_set(&cli, SYNC_PREF_DEFAULT, arg1, arg2);
		else goto unknown;
	} else {
unknown:
		fprintf(stderr, "unknown command: syncd %s%s%s\n\n", group, verb ? " " : "", verb ? verb : "");
		usage(stderr);
		rc = 2;
	}

	tool_creds_wipe(&cli.creds);
	return rc;
}
