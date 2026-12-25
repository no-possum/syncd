/* SPDX-License-Identifier: MIT */
/*
 * network_config.c — defaults, key/value setter and the TOML-subset loader
 * for the [network...] configuration sections (see network_manager.h).
 */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "network_manager.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static void set_err(char *err, size_t err_size, const char *fmt, ...)
{
	if (!err || !err_size)
		return;
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(err, err_size, fmt, ap);
	va_end(ap);
}

void network_config_defaults(network_config_t *c)
{
	memset(c, 0, sizeof(*c));
	c->enabled = true;
	snprintf(c->address_pool, sizeof(c->address_pool), "%s", ADDRESS_ALLOCATOR_DEFAULT_POOL);
	c->legacy_addressing = true;
	c->forwarding = false;
	c->masquerade = false;
	c->dns_forwarding = false;
	c->restore_ip_forward = true;
	c->manage_rules = true;
	snprintf(c->bridge_chain, sizeof(c->bridge_chain), "auto");
	snprintf(c->table_name, sizeof(c->table_name), "%s", FIREWALL_DEFAULT_TABLE);
}

static bool parse_bool(const char *v, bool *out)
{
	if (!strcasecmp(v, "true") || !strcasecmp(v, "yes") || !strcasecmp(v, "on") || !strcmp(v, "1")) {
		*out = true;
		return true;
	}
	if (!strcasecmp(v, "false") || !strcasecmp(v, "no") || !strcasecmp(v, "off") || !strcmp(v, "0")) {
		*out = false;
		return true;
	}
	return false;
}

static bool name_ok(const char *v, size_t max)
{
	size_t n = strlen(v);
	if (n == 0 || n >= max)
		return false;
	for (size_t i = 0; i < n; i++)
		if (!isalnum((unsigned char)v[i]) && v[i] != '_' && v[i] != '.' && v[i] != '-')
			return false;
	return true;
}

static bool set_upstreams(network_config_t *c, const char *value)
{
	char buf[128];
	if (strlen(value) >= sizeof(buf))
		return false;
	snprintf(buf, sizeof(buf), "%s", value);
	int count = 0;
	char *save = NULL;
	for (char *tok = strtok_r(buf, ", \t", &save); tok; tok = strtok_r(NULL, ", \t", &save)) {
		struct in_addr a;
		if (count >= DNS_FORWARDER_MAX_UPSTREAMS || strlen(tok) >= 16 || inet_pton(AF_INET, tok, &a) != 1)
			return false;
		snprintf(c->dns_upstreams[count++], 16, "%s", tok);
	}
	c->dns_upstream_count = count;
	return true;
}

bool network_config_set(network_config_t *c, const char *key, const char *value, char *err, size_t err_size)
{
	if (!c || !key || !value) {
		set_err(err, err_size, "null argument");
		return false;
	}
	if (strncmp(key, "network.", 8) != 0)
		return true; /* some other subsystem's key */
	const char *k = key + 8;
	bool ok = true;

	if (!strcmp(k, "enabled")) {
		ok = parse_bool(value, &c->enabled);
	} else if (!strcmp(k, "ppp.enabled")) {
		bool ignored; /* accepted for compatibility with the guide's sketch; PPP itself is not optional here */
		ok = parse_bool(value, &ignored);
	} else if (!strcmp(k, "ppp.address_pool")) {
		address_allocator_t *probe = address_allocator_create(value, ADDRESS_PROFILE_LEGACY);
		ok = probe != NULL && strlen(value) < sizeof(c->address_pool);
		address_allocator_destroy(probe);
		if (ok)
			snprintf(c->address_pool, sizeof(c->address_pool), "%s", value);
	} else if (!strcmp(k, "ppp.addressing")) {
		if (!strcmp(value, "legacy"))
			c->legacy_addressing = true;
		else if (!strcmp(value, "pool"))
			c->legacy_addressing = false;
		else
			ok = false;
	} else if (!strcmp(k, "forwarding.enabled")) {
		ok = parse_bool(value, &c->forwarding);
	} else if (!strcmp(k, "forwarding.masquerade")) {
		ok = parse_bool(value, &c->masquerade);
	} else if (!strcmp(k, "forwarding.dns_forwarding")) {
		ok = parse_bool(value, &c->dns_forwarding);
	} else if (!strcmp(k, "forwarding.upstream_interface")) {
		if (!strcmp(value, "auto") || !value[0])
			c->upstream_interface[0] = '\0';
		else if (name_ok(value, sizeof(c->upstream_interface)))
			snprintf(c->upstream_interface, sizeof(c->upstream_interface), "%s", value);
		else
			ok = false;
	} else if (!strcmp(k, "forwarding.dns_upstreams")) {
		ok = set_upstreams(c, value);
	} else if (!strcmp(k, "forwarding.dns_port")) {
		char *end = NULL;
		long port = strtol(value, &end, 10);
		ok = end != value && *end == '\0' && port >= 1024 && port <= 65535;
		if (ok)
			c->dns_port = (uint16_t)port;
	} else if (!strcmp(k, "forwarding.restore_ip_forward")) {
		ok = parse_bool(value, &c->restore_ip_forward);
	} else if (!strcmp(k, "firewall.manage_rules")) {
		ok = parse_bool(value, &c->manage_rules);
	} else if (!strcmp(k, "firewall.bridge_chain")) {
		ok = name_ok(value, 29);
		if (ok)
			snprintf(c->bridge_chain, sizeof(c->bridge_chain), "%s", value);
	} else if (!strcmp(k, "firewall.table")) {
		ok = name_ok(value, sizeof(c->table_name));
		if (ok)
			snprintf(c->table_name, sizeof(c->table_name), "%s", value);
	} else {
		set_err(err, err_size, "unknown setting '%s'", key);
		return false;
	}

	if (!ok)
		set_err(err, err_size, "invalid value '%s' for '%s'", value, key);
	return ok;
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

int network_config_load_file(network_config_t *c, const char *path, char *err, size_t err_size)
{
	FILE *fp = fopen(path, "r");
	if (!fp) {
		if (errno == ENOENT)
			return 1;
		set_err(err, err_size, "%s: %s", path, strerror(errno));
		return -1;
	}

	char section[64] = "";
	char line[512];
	int lineno = 0, rc = 0;
	while (rc == 0 && fgets(line, sizeof(line), fp)) {
		lineno++;
		/* Strip a comment that is not inside a quoted string. */
		bool quoted = false;
		for (char *p = line; *p; p++) {
			if (*p == '"')
				quoted = !quoted;
			else if (*p == '#' && !quoted) {
				*p = '\0';
				break;
			}
		}
		char *s = trim(line);
		if (!*s)
			continue;

		if (*s == '[') {
			char *close = strchr(s, ']');
			if (!close || close[1] != '\0') {
				set_err(err, err_size, "%s:%d: malformed section header", path, lineno);
				rc = -1;
				break;
			}
			*close = '\0';
			snprintf(section, sizeof(section), "%s", trim(s + 1));
			continue;
		}

		char *eq = strchr(s, '=');
		if (!eq) {
			set_err(err, err_size, "%s:%d: expected key = value", path, lineno);
			rc = -1;
			break;
		}
		*eq = '\0';
		char *key = trim(s);
		char *value = trim(eq + 1);
		size_t vlen = strlen(value);
		if (vlen >= 2 && value[0] == '"' && value[vlen - 1] == '"') {
			value[vlen - 1] = '\0';
			value++;
		}

		char full[128];
		snprintf(full, sizeof(full), "%s%s%s", section, section[0] ? "." : "", key);
		char why[160];
		if (!network_config_set(c, full, value, why, sizeof(why))) {
			set_err(err, err_size, "%s:%d: %s", path, lineno, why);
			rc = -1;
		}
	}
	fclose(fp);
	return rc;
}
