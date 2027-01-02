/* SPDX-License-Identifier: MIT */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "sync_prefs.h"
#include "../identity/device_registry.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

static const char *const k_names[SYNC_STREAM_COUNT] = { "files", "contacts", "calendar", "tasks" };
static const char *const k_rra[SYNC_STREAM_COUNT] = { "File", "Contact", "Appointment", "Task" };

const char *sync_stream_name(sync_stream_t s)
{
	return (s >= 0 && s < SYNC_STREAM_COUNT) ? k_names[s] : "?";
}

const char *sync_stream_rra_type(sync_stream_t s)
{
	return (s >= 0 && s < SYNC_STREAM_COUNT) ? k_rra[s] : "?";
}

bool sync_stream_parse(const char *text, sync_stream_t *out)
{
	static const struct { const char *alias; sync_stream_t s; } aliases[] = {
		{ "files", SYNC_STREAM_FILES }, { "file", SYNC_STREAM_FILES },
		{ "contacts", SYNC_STREAM_CONTACTS }, { "contact", SYNC_STREAM_CONTACTS },
		{ "calendar", SYNC_STREAM_CALENDAR }, { "appointment", SYNC_STREAM_CALENDAR },
		{ "appointments", SYNC_STREAM_CALENDAR },
		{ "tasks", SYNC_STREAM_TASKS }, { "task", SYNC_STREAM_TASKS },
	};
	if (!text)
		return false;
	for (size_t i = 0; i < sizeof(aliases) / sizeof(aliases[0]); i++)
		if (strcasecmp(text, aliases[i].alias) == 0) {
			*out = aliases[i].s;
			return true;
		}
	return false;
}

const char *sync_pref_str(sync_pref_t p)
{
	return p == SYNC_PREF_ON ? "on" : p == SYNC_PREF_OFF ? "off" : "default";
}

static bool parse_pref(const char *v, sync_pref_t *out)
{
	if (!strcasecmp(v, "on")) *out = SYNC_PREF_ON;
	else if (!strcasecmp(v, "off")) *out = SYNC_PREF_OFF;
	else if (!strcasecmp(v, "default")) *out = SYNC_PREF_DEFAULT;
	else return false;
	return true;
}

void sync_global_defaults(sync_global_config_t *cfg)
{
	cfg->rra_enabled = true;
	cfg->automatic = false;
	for (int i = 0; i < SYNC_STREAM_COUNT; i++)
		cfg->stream[i] = true;
	cfg->files_dir[0] = cfg->files_user[0] = '\0';
}

static char *trim(char *s)
{
	while (isspace((unsigned char)*s))
		s++;
	char *end = s + strlen(s);
	while (end > s && isspace((unsigned char)end[-1]))
		*--end = '\0';
	return s;
}

/* Cuts a trailing "# comment" that is outside double quotes. */
static void strip_comment(char *s)
{
	bool quoted = false;
	for (; *s; s++) {
		if (*s == '"')
			quoted = !quoted;
		else if (*s == '#' && !quoted) {
			*s = '\0';
			return;
		}
	}
}

static bool parse_bool(const char *v, bool *out)
{
	if (!strcmp(v, "true")) *out = true;
	else if (!strcmp(v, "false")) *out = false;
	else return false;
	return true;
}

int sync_global_load_file(sync_global_config_t *cfg, const char *path, char *err, size_t err_size)
{
	FILE *f = fopen(path, "r");
	if (!f) {
		if (errno == ENOENT)
			return 1;
		snprintf(err, err_size, "%s: %s", path, strerror(errno));
		return -1;
	}

	sync_global_config_t work = *cfg;
	enum { OTHER, SERVICES, SERVICES_SYNC } section = OTHER;
	char line[512];
	int lineno = 0, rc = 0;
	while (fgets(line, sizeof(line), f)) {
		lineno++;
		strip_comment(line);
		char *s = trim(line);
		if (*s == '\0')
			continue;
		if (*s == '[') {
			char *close = strchr(s, ']');
			if (!close) {
				snprintf(err, err_size, "%s:%d: unterminated section header", path, lineno);
				rc = -1;
				break;
			}
			*close = '\0';
			const char *name = trim(s + 1);
			section = !strcmp(name, "services") ? SERVICES : !strcmp(name, "services.sync") ? SERVICES_SYNC : OTHER;
			continue;
		}
		if (section == OTHER)
			continue;

		char *eq = strchr(s, '=');
		if (!eq) {
			snprintf(err, err_size, "%s:%d: expected key = value", path, lineno);
			rc = -1;
			break;
		}
		*eq = '\0';
		const char *key = trim(s);
		const char *value = trim(eq + 1);
		bool b, *target = NULL;
		sync_stream_t stream;

		if (section == SERVICES) {
			if (!strcmp(key, "rra_enabled"))
				target = &work.rra_enabled;
			else
				continue; /* rapi_enabled, filesystem_enabled, obex_enabled...: other owners */
		} else if (!strcmp(key, "files_dir") || !strcmp(key, "files_user")) {
			bool dir = key[6] == 'd';
			char *to = dir ? work.files_dir : work.files_user;
			size_t size = dir ? sizeof(work.files_dir) : sizeof(work.files_user);
			size_t n = strlen(value);
			const char *from = value;
			if (n >= 2 && value[0] == '"' && value[n - 1] == '"') {
				from = value + 1;
				n -= 2;
			}
			if (n >= size) {
				snprintf(err, err_size, "%s:%d: '%s' is too long", path, lineno, key);
				rc = -1;
				break;
			}
			memcpy(to, from, n);
			to[n] = '\0';
			continue;
		} else {
			if (!strcmp(key, "automatic"))
				target = &work.automatic;
			else if (sync_stream_parse(key, &stream) && !strcmp(key, sync_stream_name(stream)))
				target = &work.stream[stream];
			else {
				snprintf(err, err_size, "%s:%d: unknown key '%s' in [services.sync] "
					"(known: automatic, files, contacts, calendar, tasks, files_dir, files_user)", path, lineno, key);
				rc = -1;
				break;
			}
		}
		if (!parse_bool(value, &b)) {
			snprintf(err, err_size, "%s:%d: '%s' must be true or false", path, lineno, key);
			rc = -1;
			break;
		}
		*target = b;
	}
	fclose(f);
	if (rc == 0)
		*cfg = work;
	return rc;
}

/* ===================== per-device sidecar ===================== */

static void sidecar_path(const char *profile_dir, const char *device_name, char *out, size_t out_size)
{
	device_registry_sidecar_path(profile_dir, device_name, SYNC_PREFS_SIDECAR_EXTENSION, out, out_size);
}

bool sync_device_prefs_load(const char *profile_dir, const char *device_name, sync_device_prefs_t *out)
{
	memset(out, 0, sizeof(*out));
	char path[640];
	sidecar_path(profile_dir, device_name, path, sizeof(path));
	FILE *f = fopen(path, "r");
	if (!f)
		return errno == ENOENT;

	char line[512];
	while (fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\r\n")] = '\0';
		char *eq = strchr(line, '=');
		if (!eq)
			continue;
		*eq = '\0';
		const char *key = line, *value = eq + 1;
		sync_stream_t s;
		sync_pref_t p;

		if (!strncmp(key, "stream.", 7)) {
			if (sync_stream_parse(key + 7, &s) && parse_pref(value, &p))
				out->stream[s] = p;
		} else if (!strcmp(key, "automatic")) {
			if (parse_pref(value, &p))
				out->automatic = p;
		} else if (!strncmp(key, "partner_user.", 13) || !strncmp(key, "partner_dir.", 12)) {
			/* written after the partner lines */
			bool user = key[8] == 'u';
			uint32_t id = (uint32_t)strtoul(key + (user ? 13 : 12), NULL, 16);
			for (int i = 0; i < out->partner_count; i++) {
				sync_partner_record_t *r = &out->partners[i];
				if (r->id == id)
					snprintf(user ? r->user : r->files_dir, user ? sizeof(r->user) : sizeof(r->files_dir), "%s",
						value);
			}
		} else if (!strncmp(key, "partner.", 8)) {
			/* partner.<hex id>=<slot>|<created>|<name> */
			char *end = NULL;
			unsigned long id = strtoul(key + 8, &end, 16);
			char copy[200];
			snprintf(copy, sizeof(copy), "%s", value);
			char *bar1 = strchr(copy, '|');
			char *bar2 = bar1 ? strchr(bar1 + 1, '|') : NULL;
			if (!end || *end != '\0' || id == 0 || id > 0xfffffffful || !bar2)
				continue;
			*bar1 = *bar2 = '\0';
			sync_device_prefs_put_partner(out, (uint32_t)id, atoi(copy), bar2 + 1,
				(time_t)strtol(bar1 + 1, NULL, 10));
		}
		/* unknown keys ignored: forward compatibility */
	}
	fclose(f);
	return true;
}

bool sync_device_prefs_save(const char *profile_dir, const char *device_name, const sync_device_prefs_t *prefs)
{
	char path[640], tmp[660];
	sidecar_path(profile_dir, device_name, path, sizeof(path));
	snprintf(tmp, sizeof(tmp), "%s.tmp", path);

	int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (fd < 0)
		return false;
	fchmod(fd, 0600);
	FILE *f = fdopen(fd, "w");
	if (!f) {
		close(fd);
		unlink(tmp);
		return false;
	}
	fprintf(f, "# Syncd per-device sync preferences. Edit with: syncd sync enable|disable <stream> <device>\n");
	for (int i = 0; i < SYNC_STREAM_COUNT; i++)
		fprintf(f, "stream.%s=%s\n", k_names[i], sync_pref_str(prefs->stream[i]));
	fprintf(f, "automatic=%s\n", sync_pref_str(prefs->automatic));
	for (int i = 0; i < prefs->partner_count; i++) {
		const sync_partner_record_t *r = &prefs->partners[i];
		fprintf(f, "partner.%08x=%d|%ld|", r->id, r->slot, (long)r->created);
		for (const char *p = r->name; *p; p++)
			fputc((*p == '\n' || *p == '\r') ? ' ' : *p, f);
		fputc('\n', f);
		if (r->user[0])
			fprintf(f, "partner_user.%08x=%s\n", r->id, r->user);
		if (r->files_dir[0])
			fprintf(f, "partner_dir.%08x=%s\n", r->id, r->files_dir);
	}
	bool ok = fflush(f) == 0 && fsync(fileno(f)) == 0;
	ok = (fclose(f) == 0) && ok;
	if (ok)
		ok = rename(tmp, path) == 0;
	if (!ok)
		unlink(tmp);
	return ok;
}

bool sync_device_prefs_remove(const char *profile_dir, const char *device_name)
{
	char path[640];
	sidecar_path(profile_dir, device_name, path, sizeof(path));
	return unlink(path) == 0 || errno == ENOENT;
}

const sync_partner_record_t *sync_device_prefs_find_partner(const sync_device_prefs_t *prefs, uint32_t id)
{
	for (int i = 0; i < prefs->partner_count; i++)
		if (prefs->partners[i].id == id)
			return &prefs->partners[i];
	return NULL;
}

bool sync_device_prefs_put_partner(sync_device_prefs_t *prefs, uint32_t id, int slot, const char *name, time_t created)
{
	sync_partner_record_t *r = NULL;
	for (int i = 0; i < prefs->partner_count; i++)
		if (prefs->partners[i].id == id)
			r = &prefs->partners[i];
	if (!r) {
		if (prefs->partner_count >= SYNC_PREFS_MAX_PARTNERS)
			return false;
		r = &prefs->partners[prefs->partner_count++];
		memset(r, 0, sizeof(*r)); /* the place may have held a dropped record */
	}
	r->id = id;
	r->slot = slot;
	r->created = created;
	snprintf(r->name, sizeof(r->name), "%s", name ? name : "");
	return true;
}

bool sync_device_prefs_drop_partner(sync_device_prefs_t *prefs, uint32_t id)
{
	for (int i = 0; i < prefs->partner_count; i++) {
		if (prefs->partners[i].id != id)
			continue;
		memmove(&prefs->partners[i], &prefs->partners[i + 1],
			(size_t)(prefs->partner_count - i - 1) * sizeof(prefs->partners[0]));
		prefs->partner_count--;
		return true;
	}
	return false;
}

bool sync_device_prefs_claim_user(sync_device_prefs_t *prefs, uint32_t id, const char *user)
{
	for (int i = 0; i < prefs->partner_count; i++) {
		sync_partner_record_t *r = &prefs->partners[i];
		if (r->id == id && !r->user[0] && user && *user) {
			snprintf(r->user, sizeof(r->user), "%s", user);
			return true;
		}
	}
	return false;
}

bool sync_user_name(uid_t uid, char *out, size_t out_size)
{
	struct passwd pw, *found = NULL;
	char buf[4096];
	out[0] = '\0';
	if (uid == 0 || getpwuid_r(uid, &pw, buf, sizeof(buf), &found) != 0 || !found)
		return false;
	int n = snprintf(out, out_size, "%s", pw.pw_name);
	return n > 0 && (size_t)n < out_size;
}

/* ===================== effective values ===================== */

sync_effective_t sync_prefs_effective_stream(const sync_global_config_t *global, const sync_device_prefs_t *device,
	sync_stream_t s)
{
	sync_effective_t e = { false, "" };
	if (s < 0 || s >= SYNC_STREAM_COUNT) {
		e.reason = "unknown stream";
	} else if (!global->rra_enabled) {
		e.reason = "off: [services] rra_enabled = false";
	} else if (!global->stream[s]) {
		e.reason = device->stream[s] == SYNC_PREF_ON
			? "off: disabled in [services.sync] (global wins over the device preference)"
			: "off: disabled in [services.sync]";
	} else if (device->stream[s] == SYNC_PREF_OFF) {
		e.reason = "off: disabled for this device";
	} else {
		e.enabled = true;
		e.reason = device->stream[s] == SYNC_PREF_ON ? "on: enabled for this device" : "on: global default";
	}
	return e;
}

sync_effective_t sync_prefs_effective_automatic(const sync_global_config_t *global, const sync_device_prefs_t *device)
{
	sync_effective_t e = { false, "" };
	if (!global->rra_enabled)
		e.reason = "off: [services] rra_enabled = false";
	else if (!global->automatic)
		e.reason = device->automatic == SYNC_PREF_ON
			? "off: [services.sync] automatic = false (global wins over the device preference)"
			: "off: [services.sync] automatic = false";
	else if (device->automatic == SYNC_PREF_OFF)
		e.reason = "off: disabled for this device";
	else {
		e.enabled = true;
		e.reason = "on";
	}
	return e;
}

bool sync_prefs_stream_enabled(const char *profile_dir, const char *config_path, const char *device_name,
	sync_stream_t s)
{
	sync_global_config_t global;
	sync_global_defaults(&global);
	char err[200];
	if (sync_global_load_file(&global, config_path ? config_path : SYNC_PREFS_DEFAULT_CONFIG_PATH, err,
			sizeof(err)) < 0)
		return false;
	sync_device_prefs_t device;
	if (!sync_device_prefs_load(profile_dir, device_name, &device))
		return false;
	return sync_prefs_effective_stream(&global, &device, s).enabled;
}

bool sync_prefs_rra_type_enabled(const char *profile_dir, const char *config_path, const char *device_name,
	const char *rra_type_name)
{
	if (!rra_type_name)
		return false;
	for (int i = 0; i < SYNC_STREAM_COUNT; i++)
		if (strcasecmp(rra_type_name, k_rra[i]) == 0)
			return sync_prefs_stream_enabled(profile_dir, config_path, device_name, (sync_stream_t)i);
	return false;
}
