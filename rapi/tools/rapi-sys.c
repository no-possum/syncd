/* SPDX-License-Identifier: MIT */
/*
 * rapi-sys — the system/misc RAPI family from the command line (roadmap WP-S):
 * the ops of the original misc.c plus ports of pkillall / prun / pshortcut /
 * rapiconfig / psettime / synce-list-programs. Standalone: opens its own
 * port-990 session, like rapi-reg and rapi-cedb. Every wire shape here is
 * [SRC] until a hardware run is logged in docs/hardware-tests/PROTOCOL_FINDINGS.md.
 *
 * Usage:  rapi-sys <device_ip> <command> [args] [options]
 *
 *   READ (no flag needed)
 *     info                    version + system + store + power + memory + folders
 *     store | sysinfo | memory
 *     power [--refresh]       battery / AC (--refresh re-polls the battery)
 *     folder <name|0xCSIDL>   personal programs startup startmenu recent desktop fonts
 *                             favorites windows programfiles   [--folder-units N, default 260]
 *     folders                 survey: which CSIDL values 0x00..0x3f this device resolves
 *     programs [--details]    installed programs (port of synce-list-programs); --details also
 *                             prints each program's registry values (install dir etc.)
 *     config <xml-file>       CeProcessConfig WITHOUT processing (metadata query)
 *
 *   WRITE (needs --allow-write)
 *     clock                   device clock + skew vs this host (creates and deletes a
 *                             tiny probe file in "My Documents")
 *     exec <program> [args…]  CeCreateProcess (port of prun); args after "--" may start with '-'
 *     shortcut <lnk> <target> CeSHCreateShortcut (port of pshortcut; target is quoted
 *                             like the original unless --no-quote)
 *     reg-backup <devpath>    CeRegCopyFile: write a registry backup file on the device
 *
 *   DANGER (needs --allow-danger, each with its own confirmation)
 *     kill-all                CeKillAllApps (port of pkillall): unsaved work is lost
 *     sync-time               CeSyncTimeToPc: set the device clock from THIS host's UTC
 *                             clock. Refused unless the host clock is NTP-synchronised
 *                             (override: --force-unsynced-host). Reads the clock before
 *                             and after because the op's reply cannot confirm success.
 *     memory-set <pages|current>   CeSetSystemMemoryDivision. Needs
 *                             --confirm-memory-change. "current" re-sets the present
 *                             value: the safest way to check the wire shape.
 *     reg-restore <devpath>   CeRegRestoreFile. Needs --confirm-registry-restore
 *     config <xml-file> --process   CeProcessConfig WITH processing (changes settings)
 *
 *     repl-kick [--launch-repllog] [--wait N]
 *                             CeStartReplication: nudge the device's repllog.exe to start a sync
 *                             session (it then connects BACK to this host; run it only with an
 *                             RRA listener bound, or the device's attempt just fails). Without
 *                             --launch-repllog a missing agent is reported, not started.
 *
 *   Danger commands that can destabilise the device (memory-set, reg-restore,
 *   config --process) also refuse on a low battery off AC unless --ignore-battery.
 *
 * CeStartReplication is deliberately NOT here: it only makes sense with an RRA
 * listener ready (WP-E) and lives in system_ops for the RRA session owner.
 *
 * Credentials: --password-fd N / -W / $SYNCD_PASSWORD, -k KEY
 * (see tool_creds.h). Never on argv.
 */
#define _DEFAULT_SOURCE
#include "../ops/registry_ops.h"
#include "../ops/system_ops.h"
#include "../ops/version_ops.h"
#include "tool_creds.h"
#include "../../support/version_flag.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/timex.h>
#include <time.h>
#include <unistd.h>

#define MAX_POSITIONAL 64
#define LOW_BATTERY_PERCENT 25

static bool g_allow_write, g_allow_danger, g_refresh, g_no_quote, g_ignore_battery;
static bool g_confirm_memory, g_confirm_restore, g_force_unsynced, g_process, g_details, g_launch_repllog;
static int g_wait_seconds = 5;
static uint32_t g_folder_units = 260;

/* ------------------------------------------------------------ helpers */

static void report(const char *what, sys_status_t st, uint32_t last_error)
{
	fprintf(stderr, "%s failed: %s", what, sys_status_str(st));
	if (st == SYS_ERR_DEVICE || st == SYS_ERR_PROTOCOL)
		fprintf(stderr, " (0x%08x)", last_error);
	fputc('\n', stderr);
}

static bool need_write(const char *cmd)
{
	if (g_allow_write || g_allow_danger)
		return true;
	fprintf(stderr, "%s changes the device; re-run with --allow-write\n", cmd);
	return false;
}

static bool need_danger(const char *cmd)
{
	if (g_allow_danger)
		return true;
	fprintf(stderr, "%s is a DANGER-class command; re-run with --allow-danger (and read the usage text first)\n", cmd);
	return false;
}

static void filetime_iso(uint64_t ticks, char *out, size_t out_size)
{
	out[0] = '\0';
	if (ticks < SYS_FILETIME_UNIX_EPOCH_100NS)
		return;
	time_t secs = (time_t)((ticks - SYS_FILETIME_UNIX_EPOCH_100NS) / 10000000ULL);
	struct tm tmv;
	if (gmtime_r(&secs, &tmv))
		strftime(out, out_size, "%Y-%m-%dT%H:%M:%SZ", &tmv);
}

static void unix_ms_iso(int64_t ms, char *out, size_t out_size)
{
	time_t secs = (time_t)(ms / 1000);
	struct tm tmv;
	out[0] = '\0';
	if (gmtime_r(&secs, &tmv))
		strftime(out, out_size, "%Y-%m-%dT%H:%M:%SZ", &tmv);
}

static void to_backslashes(char *s)
{
	for (; *s; s++)
		if (*s == '/')
			*s = '\\';
}

static bool parse_u32(const char *s, uint32_t *out)
{
	char *end = NULL;
	errno = 0;
	unsigned long v = strtoul(s, &end, 0);
	if (errno || !end || *end != '\0' || end == s || v > 0xFFFFFFFFul)
		return false;
	*out = (uint32_t)v;
	return true;
}

static bool parse_folder(const char *s, int32_t *csidl)
{
	/* Compare ignoring case, spaces and slashes: "My Documents", \\My Documents and mydocuments all match. */
	char norm[64];
	size_t n = 0;
	for (; *s && n + 1 < sizeof(norm); s++)
		if (*s != ' ' && *s != '\\' && *s != '/')
			norm[n++] = (char)((*s >= 'A' && *s <= 'Z') ? *s + 32 : *s);
	norm[n] = '\0';

	static const struct { const char *name; int32_t id; } table[] = {
		{ "personal", RAPI_CSIDL_PERSONAL }, { "mydocuments", RAPI_CSIDL_PERSONAL }, { "documents", RAPI_CSIDL_PERSONAL },
		{ "programs", RAPI_CSIDL_PROGRAMS }, { "startup", RAPI_CSIDL_STARTUP },
		{ "startmenu", RAPI_CSIDL_STARTMENU }, { "recent", RAPI_CSIDL_RECENT },
		{ "desktop", RAPI_CSIDL_DESKTOPDIRECTORY }, { "fonts", RAPI_CSIDL_FONTS },
		{ "favorites", RAPI_CSIDL_FAVORITES },
		/* Desktop-Windows CSIDLs, best effort: whether CE 3.0 honours them is what `folders` is for. */
		{ "windows", 0x24 }, { "programfiles", 0x26 },
	};
	for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); i++) {
		if (strcmp(norm, table[i].name) == 0) {
			*csidl = table[i].id;
			return true;
		}
	}
	uint32_t v;
	if (parse_u32(norm, &v)) {
		*csidl = (int32_t)v;
		return true;
	}
	return false;
}

static char *slurp_file(const char *path)
{
	FILE *f = fopen(path, "rb");
	if (!f) {
		fprintf(stderr, "cannot open %s: %s\n", path, strerror(errno));
		return NULL;
	}
	fseek(f, 0, SEEK_END);
	long n = ftell(f);
	fseek(f, 0, SEEK_SET);
	if (n < 0 || n > 1024 * 1024) {
		fprintf(stderr, "%s is empty, unreadable or larger than 1 MiB\n", path);
		fclose(f);
		return NULL;
	}
	char *buf = calloc(1, (size_t)n + 1);
	if (buf && fread(buf, 1, (size_t)n, f) != (size_t)n) {
		free(buf);
		buf = NULL;
	}
	fclose(f);
	return buf;
}

/* Refuses a risky command on a low battery off AC. Returns true if it is fine to go on. */
static bool battery_gate(rapi_session_t *s, const char *cmd)
{
	if (g_ignore_battery)
		return true;
	sys_power_status_t p;
	uint32_t le = 0;
	if (rapi_op_get_power_status(s, true, &p, &le) != SYS_OK) {
		fprintf(stderr, "note: could not read the battery before %s; continuing\n", cmd);
		return true;
	}
	if (p.ac_line_status != RAPI_AC_LINE_ONLINE && p.battery_life_percent != RAPI_BATTERY_PERCENT_UNKNOWN &&
	    p.battery_life_percent < LOW_BATTERY_PERCENT) {
		fprintf(stderr, "refusing %s: battery at %u%% and not on AC (put it in the cradle, or --ignore-battery)\n",
			cmd, p.battery_life_percent);
		return false;
	}
	return true;
}

/* ------------------------------------------------------------ printers */

static void print_store(const sys_store_info_t *s)
{
	printf("store:   total %u bytes, free %u bytes (wire %u bytes)\n", s->store_size, s->free_size, s->wire_size);
}

static void print_sysinfo(const sys_system_info_t *i)
{
	printf("system:  architecture %u, processor type %u, level %u, revision 0x%04x, processors %u\n",
		i->processor_architecture, i->processor_type, i->processor_level, i->processor_revision, i->num_processors);
	printf("         page size %u, allocation granularity %u, app address 0x%08x..0x%08x (wire %u bytes)\n",
		i->page_size, i->alloc_granularity, i->min_app_address, i->max_app_address, i->wire_size);
}

static void print_power(const sys_power_status_t *p)
{
	const char *ac = p->ac_line_status == RAPI_AC_LINE_ONLINE ? "online" :
			 p->ac_line_status == RAPI_AC_LINE_OFFLINE ? "offline" :
			 p->ac_line_status == RAPI_AC_LINE_BACKUP_POWER ? "backup power" : "unknown";
	printf("power:   AC %s, battery flag 0x%02x%s%s%s, ", ac, p->battery_flag,
		(p->battery_flag & RAPI_BATTERY_FLAG_CHARGING) ? " charging" : "",
		(p->battery_flag & RAPI_BATTERY_FLAG_LOW) ? " LOW" : "",
		(p->battery_flag & RAPI_BATTERY_FLAG_CRITICAL) ? " CRITICAL" : "");
	if (p->battery_life_percent == RAPI_BATTERY_PERCENT_UNKNOWN)
		printf("charge unknown");
	else
		printf("charge %u%%", p->battery_life_percent);
	if (p->battery_life_time != RAPI_BATTERY_LIFE_UNKNOWN)
		printf(", %u s remaining", p->battery_life_time);
	printf("\n         backup battery flag 0x%02x, ", p->backup_battery_flag);
	if (p->backup_battery_life_percent == RAPI_BATTERY_PERCENT_UNKNOWN)
		printf("charge unknown");
	else if (p->backup_battery_life_percent == 0 && (p->backup_battery_flag & RAPI_BATTERY_FLAG_HIGH))
		printf("charge reported as 0%% although the flag says HIGH (this device does not report it)");
	else
		printf("charge %u%%", p->backup_battery_life_percent);
	printf(" (wire %u bytes)\n", p->wire_size);
}

static void print_memory(const sys_memory_division_t *m)
{
	printf("memory:  storage %u pages, program %u pages, page size %u bytes", m->storage_pages, m->ram_pages, m->page_size);
	if (m->page_size)
		printf("  (storage %.1f MiB, program %.1f MiB)", (double)m->storage_pages * m->page_size / 1048576.0,
			(double)m->ram_pages * m->page_size / 1048576.0);
	printf("\n");
}

static void print_clock(const sys_clock_probe_t *c, const char *label)
{
	char dev[32], host[32];
	filetime_iso(c->device_filetime, dev, sizeof(dev));
	unix_ms_iso((c->host_before_ms + c->host_after_ms) / 2, host, sizeof(host));
	printf("%s device %s   host %s   skew %+.3f s (device - host, +/- %.0f ms)\n", label, dev, host,
		c->skew_ms / 1000.0, (double)(c->host_after_ms - c->host_before_ms) / 2);
}

/* ------------------------------------------------------------ commands */

static int cmd_info(rapi_session_t *s)
{
	rapi_version_info_t v;
	if (rapi_op_get_version_ex(s, &v, NULL)) {
		printf("version: CE %u.%u build %u platform %u%s%s\n", v.major_version, v.minor_version, v.build_number,
			v.platform_id, v.csd_version && v.csd_version[0] ? " " : "", v.csd_version ? v.csd_version : "");
		rapi_version_info_free(&v);
	} else {
		fprintf(stderr, "CeGetVersionEx failed\n");
	}

	int failures = 0;
	uint32_t le = 0;
	sys_system_info_t si;
	sys_store_info_t st;
	sys_power_status_t pw;
	sys_memory_division_t md;
	sys_status_t r;

	if ((r = rapi_op_get_system_info(s, &si, &le)) == SYS_OK) print_sysinfo(&si); else { report("CeGetSystemInfo", r, le); failures++; }
	if ((r = rapi_op_get_store_information(s, &st, &le)) == SYS_OK) print_store(&st); else { report("CeGetStoreInformation", r, le); failures++; }
	if ((r = rapi_op_get_power_status(s, g_refresh, &pw, &le)) == SYS_OK) print_power(&pw); else { report("CeGetSystemPowerStatusEx", r, le); failures++; }
	if ((r = rapi_op_get_memory_division(s, &md, &le)) == SYS_OK) print_memory(&md); else { report("CeGetSystemMemoryDivision", r, le); failures++; }

	static const struct { const char *name; int32_t id; } folders[] = {
		{ "personal", RAPI_CSIDL_PERSONAL }, { "programs", RAPI_CSIDL_PROGRAMS },
		{ "startup", RAPI_CSIDL_STARTUP }, { "startmenu", RAPI_CSIDL_STARTMENU },
	};
	for (size_t i = 0; i < sizeof(folders) / sizeof(folders[0]); i++) {
		char *path = NULL;
		r = rapi_op_get_special_folder_path(s, folders[i].id, g_folder_units, &path, &le);
		if (r == SYS_OK)
			printf("folder:  %-9s %s\n", folders[i].name, path);
		else if (r == SYS_ERR_DEVICE && le == 0)
			printf("folder:  %-9s (not available on this device)\n", folders[i].name);
		else {
			report(folders[i].name, r, le);
			failures++;
		}
		free(path);
	}
	return failures ? 1 : 0;
}

static int cmd_folder(rapi_session_t *s, char **args, int nargs)
{
	char name[128] = "";
	for (int i = 0; i < nargs; i++) {
		if (i)
			strncat(name, " ", sizeof(name) - strlen(name) - 1);
		strncat(name, args[i], sizeof(name) - strlen(name) - 1);
	}
	int32_t csidl;
	if (!parse_folder(name, &csidl)) {
		fprintf(stderr, "unknown folder '%s' (names: personal programs startup startmenu recent desktop fonts "
			"favorites windows programfiles, or a numeric CSIDL; `folders` scans for what this device supports)\n", name);
		return 2;
	}
	char *path = NULL;
	uint32_t le = 0;
	sys_status_t r = rapi_op_get_special_folder_path(s, csidl, g_folder_units, &path, &le);
	if (r == SYS_ERR_DEVICE && le == 0) {
		fprintf(stderr, "CSIDL 0x%02x is not available on this device (it returned an empty path, last_error 0)\n", csidl);
		return 1;
	}
	if (r != SYS_OK) {
		report("CeGetSpecialFolderPath", r, le);
		return 1;
	}
	printf("%s\n", path);
	free(path);
	return 0;
}

/* Survey: which CSIDL values does this device resolve? Read-only, one small call each. */
static int cmd_folders(rapi_session_t *s)
{
	int found = 0;
	for (int32_t id = 0; id < 0x40; id++) {
		char *path = NULL;
		uint32_t le = 0;
		sys_status_t r = rapi_op_get_special_folder_path(s, id, g_folder_units, &path, &le);
		if (r == SYS_OK) {
			printf("0x%02x  %s\n", id, path);
			found++;
		} else if (!(r == SYS_ERR_DEVICE && le == 0)) {
			report("CeGetSpecialFolderPath", r, le);
			if (r == SYS_ERR_IO || r == SYS_ERR_PROTOCOL)
				return 1;
		}
		free(path);
	}
	fprintf(stderr, "(%d of 64 CSIDL values resolved)\n", found);
	return 0;
}

static int cmd_clock(rapi_session_t *s)
{
	sys_clock_probe_t c;
	uint32_t le = 0;
	sys_status_t r = sys_probe_device_clock(s, &c, &le);
	if (r != SYS_OK) {
		report("clock probe", r, le);
		return 1;
	}
	print_clock(&c, "clock:");
	sys_clock_probe_free(&c);
	return 0;
}

static bool host_clock_synchronised(void)
{
	struct timex tx;
	memset(&tx, 0, sizeof(tx));
	int rc = adjtimex(&tx);
	return rc >= 0 && rc != TIME_ERROR && !(tx.status & STA_UNSYNC);
}

static int cmd_sync_time(rapi_session_t *s)
{
	if (!host_clock_synchronised() && !g_force_unsynced) {
		fprintf(stderr, "refusing: this host's clock is not NTP-synchronised (a Pi has no battery RTC, so its time may be\n"
			"badly wrong right after boot). Fix that, or pass --force-unsynced-host.\n");
		return 2;
	}
	sys_clock_probe_t before, after;
	uint32_t le = 0;
	sys_status_t r = sys_probe_device_clock(s, &before, &le);
	if (r != SYS_OK) {
		report("clock probe (before)", r, le);
		return 1;
	}
	print_clock(&before, "before:");

	uint64_t ft = sys_filetime_from_unix((int64_t)time(NULL));
	r = rapi_op_sync_time_to_pc(s, ft, &le);
	if (r != SYS_OK) {
		report("CeSyncTimeToPc", r, le);
		sys_clock_probe_free(&before);
		return 1;
	}
	printf("CeSyncTimeToPc sent (last_error 0x%08x). Its reply cannot confirm the change — reading the clock back:\n", le);

	r = sys_probe_device_clock(s, &after, &le);
	sys_clock_probe_free(&before);
	if (r != SYS_OK) {
		report("clock probe (after)", r, le);
		return 1;
	}
	print_clock(&after, "after: ");
	int64_t skew = after.skew_ms < 0 ? -after.skew_ms : after.skew_ms;
	int rc = skew <= 2500 ? 0 : 1;
	if (rc)
		fprintf(stderr, "the device clock still differs from the host by more than 2.5 s — the op may not have applied\n");
	sys_clock_probe_free(&after);
	return rc;
}

/* Nudges the device agent to start a replication session (CeStartReplication, plus an optional
 * repllog.exe launch). Only useful with an RRA listener already bound on <PPP local IP>:5678. */
static int cmd_repl_kick(rapi_session_t *s)
{
	uint32_t result = 0, le = 0;
	sys_status_t r = sys_request_replication(s, g_launch_repllog, g_wait_seconds, &result, &le);
	if (r == SYS_OK) {
		printf("CeStartReplication: repllog.exe accepted the request (result 0 = S_OK). It should now connect back to this host.\n");
		return 0;
	}
	if (r == SYS_ERR_DEVICE && result == SYS_E_FAIL)
		fprintf(stderr, "no \"ReplLog\" window on the device: repllog.exe is not running%s\n",
			g_launch_repllog ? " (and launching it did not produce one within the wait)" : " (add --launch-repllog to start it)");
	else if (r == SYS_ERR_DEVICE)
		fprintf(stderr, "repllog.exe has a window but failed to start a session (HRESULT 0x%08x)\n", result);
	else
		report("replication kick", r, r == SYS_ERR_PROTOCOL ? result : le);
	return 1;
}

static int cmd_exec(rapi_session_t *s, char **pos, int npos)
{
	char *program = strdup(pos[0]);
	to_backslashes(program);
	size_t len = 1;
	for (int i = 1; i < npos; i++)
		len += strlen(pos[i]) + 1;
	char *cmdline = NULL;
	if (npos > 1) {
		cmdline = calloc(1, len);
		for (int i = 1; i < npos; i++) {
			if (i > 1)
				strcat(cmdline, " ");
			strcat(cmdline, pos[i]);
		}
	}

	sys_process_info_t info;
	uint32_t le = 0;
	sys_status_t r = rapi_op_create_process(s, program, cmdline, &info, &le);
	int rc = 0;
	if (r != SYS_OK) {
		report("CeCreateProcess", r, le);
		if (r == SYS_ERR_DEVICE && (le == 2 || le == 3))
			fprintf(stderr, "(not found: CE resolves a bare name such as `pword` through \\Windows and adds .exe itself; "
				"anything else needs a full path, single-quoted in the shell, e.g. '\\Storage Card\\EXECUTS\\winmd.exe'. "
				"Names printed by `programs` are install names, not program names; try `programs --details`.)\n");
		rc = 1;
	} else {
		if (info.info_present)
			printf("launched %s (process 0x%08x, thread 0x%08x)\n", program, info.process_id, info.thread_id);
		else
			printf("launched %s (the device sent no process information)\n", program);
		/* prun.c closes both handles; leaving them open leaks device handles. */
		int bad = sys_process_release(s, &info);
		if (bad)
			fprintf(stderr, "warning: %d of 2 CeCloseHandle calls on the process/thread handles failed\n", bad);
	}
	free(program);
	free(cmdline);
	return rc;
}

/* Makes a device path absolute by prefixing "My Documents" when it has no leading backslash (pshortcut's behaviour). */
static char *absolutize(rapi_session_t *s, const char *in)
{
	char *copy = strdup(in);
	to_backslashes(copy);
	if (copy[0] == '\\')
		return copy;
	char *folder = NULL;
	uint32_t le = 0;
	if (rapi_op_get_special_folder_path(s, RAPI_CSIDL_PERSONAL, g_folder_units, &folder, &le) != SYS_OK) {
		fprintf(stderr, "could not resolve \"My Documents\" for the relative path '%s'\n", in);
		free(copy);
		return NULL;
	}
	size_t n = strlen(folder) + strlen(copy) + 2;
	char *out = malloc(n);
	snprintf(out, n, "%s\\%s", folder, copy);
	free(folder);
	free(copy);
	return out;
}

static int cmd_shortcut(rapi_session_t *s, const char *lnk, const char *target)
{
	char *wlnk = absolutize(s, lnk), *wtarget = absolutize(s, target);
	if (!wlnk || !wtarget) {
		free(wlnk);
		free(wtarget);
		return 1;
	}
	char *quoted = wtarget;
	if (!g_no_quote) {
		quoted = malloc(strlen(wtarget) + 3);
		sprintf(quoted, "\"%s\"", wtarget);
	}
	uint32_t le = 0;
	sys_status_t r = rapi_op_create_shortcut(s, wlnk, quoted, &le);
	if (r != SYS_OK)
		report("CeSHCreateShortcut", r, le);
	else
		printf("shortcut %s -> %s\n", wlnk, quoted);
	if (quoted != wtarget)
		free(quoted);
	free(wlnk);
	free(wtarget);
	return r == SYS_OK ? 0 : 1;
}

static int cmd_memory_set(rapi_session_t *s, const char *arg)
{
	if (!g_confirm_memory) {
		fprintf(stderr, "memory-set can force a reboot and lose RAM data; add --confirm-memory-change\n");
		return 2;
	}
	sys_memory_division_t cur;
	uint32_t le = 0;
	sys_status_t r = rapi_op_get_memory_division(s, &cur, &le);
	if (r != SYS_OK) {
		report("CeGetSystemMemoryDivision (required first)", r, le);
		return 1;
	}
	print_memory(&cur);
	uint32_t want;
	if (strcmp(arg, "current") == 0)
		want = cur.storage_pages;
	else if (!parse_u32(arg, &want) || want == 0) {
		fprintf(stderr, "bad page count '%s'\n", arg);
		return 2;
	}
	if (!battery_gate(s, "memory-set"))
		return 2;
	uint32_t code = 0;
	r = rapi_op_set_memory_division(s, want, &code, &le);
	printf("CeSetSystemMemoryDivision(%u): code %u (%s)\n", want, code,
		code == RAPI_SYSMEM_CHANGED ? "changed" : code == RAPI_SYSMEM_MUSTREBOOT ? "MUST REBOOT" :
		code == RAPI_SYSMEM_REBOOTPENDING ? "reboot pending" : code == RAPI_SYSMEM_FAILED ? "failed" : "unknown");
	if (r != SYS_OK) {
		report("CeSetSystemMemoryDivision", r, le);
		return 1;
	}
	return 0;
}

static int cmd_reg_file(rapi_session_t *s, bool restore, const char *path)
{
	char *devpath = strdup(path);
	to_backslashes(devpath);
	uint32_t le = 0;
	sys_status_t r;
	if (restore) {
		if (!g_confirm_restore) {
			fprintf(stderr, "reg-restore REPLACES the device registry; add --confirm-registry-restore\n");
			free(devpath);
			return 2;
		}
		if (!battery_gate(s, "reg-restore")) {
			free(devpath);
			return 2;
		}
		r = rapi_op_reg_restore_file(s, devpath, &le);
	} else {
		r = rapi_op_reg_copy_file(s, devpath, &le);
	}
	if (r != SYS_OK)
		report(restore ? "CeRegRestoreFile" : "CeRegCopyFile", r, le);
	else
		printf("%s %s: ok\n", restore ? "restored registry from" : "registry backed up to", devpath);
	free(devpath);
	return r == SYS_OK ? 0 : 1;
}

static int cmd_config(rapi_session_t *s, const char *file)
{
	if (g_process) {
		if (!need_danger("config --process") || !battery_gate(s, "config --process"))
			return 2;
	}
	char *xml = slurp_file(file);
	if (!xml)
		return 1;
	uint32_t flags = g_process ? RAPI_CONFIG_PROCESS_DOCUMENT : 0;
	flags |= RAPI_CONFIG_RETURN_METADATA;
	int32_t hr = 0;
	char *reply = NULL;
	sys_status_t r = rapi_op_process_config(s, xml, flags, &hr, &reply);
	printf("CeProcessConfig HRESULT 0x%08x\n", (uint32_t)hr);
	if (reply)
		printf("%s\n", reply);
	if (r != SYS_OK)
		report("CeProcessConfig", r, (uint32_t)hr);
	free(xml);
	free(reply);
	return r == SYS_OK ? 0 : 1;
}

/* Port of synce-list-programs: SmartPhone keeps installed programs under Security\AppInstall,
 * Pocket PC under Software\Apps with an "Instl" DWORD per program. Neither is confirmed for CE 3.0. */
/* Prints every value of an open key, one per line (for `programs --details`). */
static void print_key_values(rapi_session_t *s, rapi_hkey_t key)
{
	reg_detail_t d;
	for (uint32_t i = 0; i < 64; i++) {
		char *name = NULL;
		reg_value_t v;
		if (rapi_op_reg_enum_value(s, key, i, &name, &v, &d) != REG_OK)
			break;
		printf("    %s = ", name[0] ? name : "(default)");
		if ((v.type == RAPI_REG_SZ || v.type == RAPI_REG_EXPAND_SZ) && v.str)
			printf("\"%s\"\n", v.str);
		else if (v.type == RAPI_REG_DWORD && v.byte_len >= 4)
			printf("0x%08x\n", v.dword);
		else
			printf("(%u bytes, type %u)\n", v.byte_len, v.type);
		free(name);
		reg_value_free(&v);
	}
}

static int cmd_programs(rapi_session_t *s)
{
	reg_detail_t d;
	rapi_hkey_t parent = 0;
	bool smartphone = true;
	reg_status_t st = rapi_op_reg_open_key(s, RAPI_HKEY_LOCAL_MACHINE, "Security\\AppInstall", &parent, &d);
	if (st != REG_OK) {
		smartphone = false;
		st = rapi_op_reg_open_key(s, RAPI_HKEY_LOCAL_MACHINE, "Software\\Apps", &parent, &d);
	}
	if (st != REG_OK) {
		fprintf(stderr, "neither HKLM\\Security\\AppInstall nor HKLM\\Software\\Apps exists on this device "
			"(status %d). Try: rapi-reg <ip> ls HKLM 'Software'\n", d.status);
		return 1;
	}
	int count = 0;
	for (uint32_t i = 0; i < 100000; i++) {
		char *name = NULL;
		st = rapi_op_reg_enum_key(s, parent, i, &name, NULL, NULL, &d);
		if (st == REG_END)
			break;
		if (st != REG_OK) {
			report("enum key", (sys_status_t)SYS_ERR_DEVICE, (uint32_t)d.status);
			break;
		}
		if (smartphone) {
			printf("%s\n", name);
			count++;
		} else {
			rapi_hkey_t k;
			if (rapi_op_reg_open_key(s, parent, name, &k, &d) == REG_OK) {
				reg_value_t v;
				if (rapi_op_reg_query_value(s, k, "Instl", &v, &d) == REG_OK) {
					if (v.type == RAPI_REG_DWORD && v.dword) {
						printf("%s\n", name);
						if (g_details)
							print_key_values(s, k);
						count++;
					}
					reg_value_free(&v);
				}
				rapi_op_reg_close_key(s, k, NULL);
			}
		}
		free(name);
	}
	rapi_op_reg_close_key(s, parent, NULL);
	fprintf(stderr, "(%d program%s, via %s)\n", count, count == 1 ? "" : "s",
		smartphone ? "Security\\AppInstall" : "Software\\Apps");
	return 0;
}

/* ------------------------------------------------------------------ main */

static void usage(const char *argv0)
{
	fprintf(stderr,
		"usage: %s <device_ip> <command> [args] [options]\n"
		"  read:   info | store | sysinfo | memory | power [--refresh] | folder <name> | folders | programs [--details] | config <xml>\n"
		"  write:  clock | exec <prog> [-- args...] | shortcut <lnk> <target> | reg-backup <devpath>   (--allow-write)\n"
		"  danger: kill-all | repl-kick [--launch-repllog] [--wait N] | sync-time | memory-set <pages|current> | reg-restore <devpath> | config <xml> --process\n"
		"          (--allow-danger; memory-set needs --confirm-memory-change, reg-restore --confirm-registry-restore)\n"
		"  other:  --folder-units N   --no-quote   --ignore-battery   --force-unsynced-host\n"
		"credentials: %s\n"
		"See the comment at the top of rapi-sys.c for what each command does and its evidence status.\n",
		argv0, tool_creds_usage());
}

int main(int argc, char **argv)
{
	if (version_flag(argc, argv, "rapi-sys"))
		return 0;
	tool_creds_t creds;
	tool_creds_init(&creds);
	char *pos[MAX_POSITIONAL];
	int npos = 0;
	bool literal = false;

	for (int i = 1; i < argc; i++) {
		if (!literal) {
			int r = tool_creds_parse_option(&creds, argc, argv, &i);
			if (r < 0)
				return 2;
			if (r > 0)
				continue;
			const char *a = argv[i];
			if (!strcmp(a, "--")) { literal = true; continue; }
			if (!strcmp(a, "--allow-write")) { g_allow_write = true; continue; }
			if (!strcmp(a, "--allow-danger")) { g_allow_danger = true; continue; }
			if (!strcmp(a, "--refresh")) { g_refresh = true; continue; }
			if (!strcmp(a, "--no-quote")) { g_no_quote = true; continue; }
			if (!strcmp(a, "--ignore-battery")) { g_ignore_battery = true; continue; }
			if (!strcmp(a, "--force-unsynced-host")) { g_force_unsynced = true; continue; }
			if (!strcmp(a, "--confirm-memory-change")) { g_confirm_memory = true; continue; }
			if (!strcmp(a, "--confirm-registry-restore")) { g_confirm_restore = true; continue; }
			if (!strcmp(a, "--process")) { g_process = true; continue; }
			if (!strcmp(a, "--details")) { g_details = true; continue; }
			if (!strcmp(a, "--launch-repllog")) { g_launch_repllog = true; continue; }
			if (!strcmp(a, "--wait") && i + 1 < argc) { g_wait_seconds = atoi(argv[++i]); if (g_wait_seconds < 0) g_wait_seconds = 0; continue; }
			if (!strcmp(a, "--folder-units") && i + 1 < argc) {
				if (!parse_u32(argv[++i], &g_folder_units) || g_folder_units == 0 || g_folder_units > SYS_PATH_MAX_UNITS) {
					fprintf(stderr, "bad --folder-units\n");
					return 2;
				}
				continue;
			}
			if (a[0] == '-' && a[1] != '\0') {
				fprintf(stderr, "unknown option '%s'\n", a);
				usage(argv[0]);
				return 2;
			}
		}
		if (npos >= MAX_POSITIONAL) {
			fprintf(stderr, "too many arguments\n");
			return 2;
		}
		pos[npos++] = argv[i];
	}
	if (npos < 2) {
		usage(argv[0]);
		return 2;
	}
	const char *device_ip = pos[0], *cmd = pos[1];
	char **args = pos + 2;
	int nargs = npos - 2;

	struct { const char *name; int min_args; int max_args; int cls; } spec[] = {
		{ "info", 0, 0, 0 }, { "store", 0, 0, 0 }, { "sysinfo", 0, 0, 0 }, { "memory", 0, 0, 0 },
		{ "power", 0, 0, 0 }, { "folder", 1, 4, 0 }, { "folders", 0, 0, 0 }, { "programs", 0, 0, 0 }, { "config", 1, 1, 0 },
		{ "clock", 0, 0, 1 }, { "exec", 1, MAX_POSITIONAL, 1 }, { "shortcut", 2, 2, 1 }, { "reg-backup", 1, 1, 1 },
		{ "kill-all", 0, 0, 2 }, { "repl-kick", 0, 0, 2 }, { "sync-time", 0, 0, 2 }, { "memory-set", 1, 1, 2 }, { "reg-restore", 1, 1, 2 },
	};
	int cls = -1;
	for (size_t i = 0; i < sizeof(spec) / sizeof(spec[0]); i++) {
		if (!strcmp(cmd, spec[i].name)) {
			if (nargs < spec[i].min_args || nargs > spec[i].max_args) {
				fprintf(stderr, "'%s' takes %d to %d argument(s), got %d\n", cmd, spec[i].min_args,
					spec[i].max_args > 9 ? 9 : spec[i].max_args, nargs);
				usage(argv[0]);
				return 2;
			}
			cls = spec[i].cls;
		}
	}
	if (cls < 0) {
		fprintf(stderr, "unknown command '%s'\n", cmd);
		usage(argv[0]);
		return 2;
	}
	if (cls == 1 && !need_write(cmd))
		return 2;
	if (cls == 2 && !need_danger(cmd))
		return 2;

	if (!tool_creds_resolve(&creds))
		return 1;
	rapi_session_t *s = NULL;
	rapi_session_open_result_t r = rapi_session_open(device_ip, tool_creds_password(&creds), creds.key, &s);
	tool_creds_wipe(&creds);
	if (r == RAPI_SESSION_ACCESS_DENIED) {
		fprintf(stderr, "device rejected the password (or requires one: see --password-fd / -W)\n");
		return 1;
	}
	if (r != RAPI_SESSION_OK) {
		fprintf(stderr, "failed to open RAPI session to %s:%d (result=%d) — is the PPP link up and is "
			"something else already holding a RAPI connection open?\n", device_ip, RAPI_PORT, r);
		return 1;
	}

	int rc = 0;
	uint32_t le = 0;
	if (!strcmp(cmd, "info")) rc = cmd_info(s);
	else if (!strcmp(cmd, "store")) {
		sys_store_info_t v;
		sys_status_t st = rapi_op_get_store_information(s, &v, &le);
		if (st == SYS_OK) print_store(&v); else { report("CeGetStoreInformation", st, le); rc = 1; }
	} else if (!strcmp(cmd, "sysinfo")) {
		sys_system_info_t v;
		sys_status_t st = rapi_op_get_system_info(s, &v, &le);
		if (st == SYS_OK) print_sysinfo(&v); else { report("CeGetSystemInfo", st, le); rc = 1; }
	} else if (!strcmp(cmd, "memory")) {
		sys_memory_division_t v;
		sys_status_t st = rapi_op_get_memory_division(s, &v, &le);
		if (st == SYS_OK) print_memory(&v); else { report("CeGetSystemMemoryDivision", st, le); rc = 1; }
	} else if (!strcmp(cmd, "power")) {
		sys_power_status_t v;
		sys_status_t st = rapi_op_get_power_status(s, g_refresh, &v, &le);
		if (st == SYS_OK) print_power(&v); else { report("CeGetSystemPowerStatusEx", st, le); rc = 1; }
	} else if (!strcmp(cmd, "folder")) rc = cmd_folder(s, args, nargs);
	else if (!strcmp(cmd, "folders")) rc = cmd_folders(s);
	else if (!strcmp(cmd, "programs")) rc = cmd_programs(s);
	else if (!strcmp(cmd, "config")) rc = cmd_config(s, args[0]);
	else if (!strcmp(cmd, "clock")) rc = cmd_clock(s);
	else if (!strcmp(cmd, "exec")) rc = cmd_exec(s, args, nargs);
	else if (!strcmp(cmd, "shortcut")) rc = cmd_shortcut(s, args[0], args[1]);
	else if (!strcmp(cmd, "reg-backup")) rc = cmd_reg_file(s, false, args[0]);
	else if (!strcmp(cmd, "kill-all")) {
		sys_status_t st = rapi_op_kill_all_apps(s, &le);
		if (st == SYS_OK) printf("CeKillAllApps: ok\n");
		else {
			report("CeKillAllApps", st, le);
			if (st == SYS_ERR_DEVICE && le == 0)
				fprintf(stderr, "(the device answered FALSE with last_error 0: on this firmware that usually means the call is "
					"not implemented. Check whether anything was actually closed.)\n");
			rc = 1;
		}
	} else if (!strcmp(cmd, "sync-time")) rc = cmd_sync_time(s);
	else if (!strcmp(cmd, "repl-kick")) rc = cmd_repl_kick(s);
	else if (!strcmp(cmd, "memory-set")) rc = cmd_memory_set(s, args[0]);
	else if (!strcmp(cmd, "reg-restore")) rc = cmd_reg_file(s, true, args[0]);

	rapi_session_close(s);
	return rc;
}
