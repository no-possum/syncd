/* SPDX-License-Identifier: MIT */
/* dav_config.c -- see dav_config.h. */
#include "dav_config.h"

#include "dav_http.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void dav_config_defaults(dav_config_t *cfg)
{
	memset(cfg, 0, sizeof(*cfg));
	cfg->enabled = false;
	snprintf(cfg->bind, sizeof(cfg->bind), "%s", DAV_BIND_DEFAULT);
	cfg->port = DAV_PORT_DEFAULT;
	snprintf(cfg->base_path, sizeof(cfg->base_path), "%s", DAV_BASE_PATH_DEFAULT);
	cfg->auth = DAV_AUTH_BASIC;
	snprintf(cfg->users_file, sizeof(cfg->users_file), "%s", DAV_USERS_FILE_DEFAULT);
	snprintf(cfg->realm, sizeof(cfg->realm), "%s", DAV_REALM_DEFAULT);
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

static bool set_base_path(dav_config_t *cfg, const char *v)
{
	char tmp[sizeof(cfg->base_path)];
	if (v[0] != '/' || strlen(v) >= sizeof(tmp))
		return false;
	snprintf(tmp, sizeof(tmp), "%s", v);
	size_t len = strlen(tmp);
	while (len && tmp[len - 1] == '/')
		tmp[--len] = '\0';
	for (const char *p = tmp; *p; p++) {
		bool ok = isalnum((unsigned char)*p) || *p == '/' || *p == '-' || *p == '_' || *p == '.';
		if (!ok || (p[0] == '/' && p[1] == '/'))
			return false;
	}
	if (strstr(tmp, "/.") != NULL)
		return false; /* no "." or ".." segments, and nothing that could shadow /.well-known */
	snprintf(cfg->base_path, sizeof(cfg->base_path), "%s", tmp);
	return true;
}

int dav_config_load_file(dav_config_t *cfg, const char *path, char *err, size_t err_size)
{
	FILE *f = fopen(path, "r");
	if (!f) {
		if (errno == ENOENT)
			return 1;
		snprintf(err, err_size, "cannot read %s: %s", path, strerror(errno));
		return -1;
	}
	dav_config_t work = *cfg;
	char line[1024];
	bool mine = false;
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
				snprintf(err, err_size, "%s:%d: malformed section header", path, lineno);
				rc = -1;
				break;
			}
			*close = '\0';
			mine = !strcmp(trim(s + 1), "services.dav");
			continue;
		}
		if (!mine)
			continue;
		char *eq = strchr(s, '=');
		if (!eq) {
			snprintf(err, err_size, "%s:%d: expected key = value", path, lineno);
			rc = -1;
			break;
		}
		*eq = '\0';
		char *key = trim(s);
		char *val = unquote(trim(eq + 1));
		bool ok = true;
		if (!strcmp(key, "enabled")) {
			ok = parse_bool(val, &work.enabled);
		} else if (!strcmp(key, "bind")) {
			ok = *val && set_text(work.bind, sizeof(work.bind), val);
		} else if (!strcmp(key, "port")) {
			char *stop = NULL;
			long p = strtol(val, &stop, 10);
			ok = stop != val && !*stop && p >= 1 && p <= 65535;
			if (ok)
				work.port = (int)p;
		} else if (!strcmp(key, "base_path")) {
			ok = set_base_path(&work, val);
		} else if (!strcmp(key, "auth")) {
			if (!strcmp(val, "basic"))
				work.auth = DAV_AUTH_BASIC;
			else if (!strcmp(val, "none"))
				work.auth = DAV_AUTH_NONE;
			else
				ok = false;
		} else if (!strcmp(key, "users_file")) {
			ok = *val && set_text(work.users_file, sizeof(work.users_file), val);
		} else if (!strcmp(key, "realm")) {
			ok = *val && !strchr(val, '"') && !strchr(val, '\\') && set_text(work.realm, sizeof(work.realm), val);
		} else if (!strcmp(key, "read_only")) {
			ok = parse_bool(val, &work.read_only);
		} else {
			snprintf(err, err_size, "%s:%d: unknown key '%s' in [services.dav] (known: enabled, bind, port, "
				"base_path, auth, users_file, realm, read_only)", path, lineno, key);
			rc = -1;
			break;
		}
		if (!ok) {
			snprintf(err, err_size, "%s:%d: bad value for %s in [services.dav]", path, lineno, key);
			rc = -1;
		}
	}
	fclose(f);
	if (rc == 0)
		*cfg = work;
	return rc;
}

bool dav_config_check(const dav_config_t *cfg, char *err, size_t err_size)
{
	if (cfg->auth == DAV_AUTH_NONE && !dav_http_is_loopback(cfg->bind)) {
		snprintf(err, err_size, "[services.dav] auth = \"none\" is only allowed with a loopback bind address "
			"(bind is \"%s\"); use auth = \"basic\" to serve the network", cfg->bind);
		return false;
	}
	return true;
}
