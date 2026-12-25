/* SPDX-License-Identifier: MIT */
/* api_config.c -- see api_config.h. */
#include "api_config.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void syncd_api_config_defaults(syncd_api_config_t *cfg)
{
	memset(cfg, 0, sizeof(*cfg));
	cfg->enabled = true;
	snprintf(cfg->socket_path, sizeof(cfg->socket_path), "%s", SYNCD_API_SOCKET_DEFAULT);
	snprintf(cfg->socket_group, sizeof(cfg->socket_group), "%s", SYNCD_API_GROUP_DEFAULT);
	cfg->socket_mode = 0660;
	snprintf(cfg->store_path, sizeof(cfg->store_path), "%s", SYNCD_STORE_PATH_DEFAULT);
	cfg->conflict = STORE_CONFLICT_DEVICE_WINS;
	cfg->test_force_role = -1;
}

static char *trim(char *s)
{
	while (*s && isspace((unsigned char)*s))
		s++;
	char *end = s + strlen(s);
	while (end > s && isspace((unsigned char)end[-1]))
		*--end = '\0';
	return s;
}

/* Cuts a '#' comment that is not inside double quotes. */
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

static char *unquote(char *v)
{
	size_t len = strlen(v);
	if (len >= 2 && v[0] == '"' && v[len - 1] == '"') {
		v[len - 1] = '\0';
		return v + 1;
	}
	return v;
}

static bool parse_bool(const char *v, bool *out)
{
	if (!strcmp(v, "true") || !strcmp(v, "yes") || !strcmp(v, "on"))
		*out = true;
	else if (!strcmp(v, "false") || !strcmp(v, "no") || !strcmp(v, "off"))
		*out = false;
	else
		return false;
	return true;
}

static bool set_text(char *dst, size_t size, const char *v)
{
	if (strlen(v) >= size)
		return false;
	snprintf(dst, size, "%s", v);
	return true;
}

int syncd_api_config_load_file(syncd_api_config_t *cfg, const char *path, char *err, size_t err_size)
{
	FILE *f = fopen(path, "r");
	if (!f) {
		if (errno == ENOENT)
			return 1;
		snprintf(err, err_size, "%s: %s", path, strerror(errno));
		return -1;
	}
	syncd_api_config_t work = *cfg;
	enum { OTHER, API, STORE } section = OTHER;
	char line[1024];
	int lineno = 0, rc = 0;
	while (rc == 0 && fgets(line, sizeof(line), f)) {
		lineno++;
		strip_comment(line);
		char *s = trim(line);
		if (!*s)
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
			section = !strcmp(name, "api") ? API : !strcmp(name, "store") ? STORE : OTHER;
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
		const char *value = unquote(trim(eq + 1));
		bool ok = true, known = true;
		if (section == API) {
			if (!strcmp(key, "enabled"))
				ok = parse_bool(value, &work.enabled);
			else if (!strcmp(key, "socket"))
				ok = value[0] == '/' && set_text(work.socket_path, sizeof(work.socket_path), value);
			else if (!strcmp(key, "socket_group"))
				ok = set_text(work.socket_group, sizeof(work.socket_group), value);
			else if (!strcmp(key, "admin_group"))
				ok = set_text(work.admin_group, sizeof(work.admin_group), value);
			else if (!strcmp(key, "device_writes"))
				ok = parse_bool(value, &work.device_writes);
			else if (!strcmp(key, "read_group"))
				ok = set_text(work.read_group, sizeof(work.read_group), value);
			else if (!strcmp(key, "socket_mode")) {
				char *end = NULL;
				unsigned long mode = strtoul(value, &end, 8);
				/* never world-accessible: the group is the access list */
				ok = *value && end && !*end && mode <= 0770 && (mode & 07) == 0;
				if (ok)
					work.socket_mode = (unsigned)mode;
			} else
				known = false;
		} else {
			if (!strcmp(key, "path"))
				ok = value[0] == '/' && set_text(work.store_path, sizeof(work.store_path), value);
			else if (!strcmp(key, "conflict"))
				ok = store_conflict_policy_parse(value, &work.conflict);
			else
				known = false;
		}
		if (!known) {
			snprintf(err, err_size, "%s:%d: unknown key '%s' in [%s]", path, lineno, key, section == API ? "api" : "store");
			rc = -1;
		} else if (!ok) {
			snprintf(err, err_size, "%s:%d: bad value for '%s'", path, lineno, key);
			rc = -1;
		}
	}
	fclose(f);
	if (rc == 0)
		*cfg = work;
	return rc;
}
