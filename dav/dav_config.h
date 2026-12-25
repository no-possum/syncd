/* SPDX-License-Identifier: MIT */
/*
 * dav_config.h -- the [services.dav] section of syncd.conf.
 *
 *     [services.dav]
 *     enabled = false                 # off unless you turn it on
 *     bind = "127.0.0.1"              # this machine only; "0.0.0.0" or a LAN address exposes it
 *     port = 8008
 *     base_path = "/dav"
 *     auth = "basic"                  # "basic" (user list) | "none" (loopback binds only)
 *     users_file = "/etc/syncd/dav-users"
 *     realm = "Syncd"
 *     read_only = false               # true: nobody can change anything over DAV
 *
 * Other sections belong to other owners and are ignored here. An unknown key
 * inside [services.dav] is an error, so a typo cannot silently leave the
 * server more open than intended.
 */
#ifndef SYNCD_DAV_CONFIG_H
#define SYNCD_DAV_CONFIG_H

#include <stdbool.h>
#include <stddef.h>

#define DAV_BIND_DEFAULT "127.0.0.1"
#define DAV_PORT_DEFAULT 8008
#define DAV_BASE_PATH_DEFAULT "/dav"
#define DAV_USERS_FILE_DEFAULT "/etc/syncd/dav-users"
#define DAV_REALM_DEFAULT "Syncd"

typedef enum { DAV_AUTH_BASIC = 0, DAV_AUTH_NONE } dav_auth_mode_t;

typedef struct {
	bool enabled;
	char bind[128];
	int port;
	char base_path[64]; /* normalised: starts with '/', no trailing '/'; "" = the server root */
	dav_auth_mode_t auth;
	char users_file[256];
	char realm[64];
	bool read_only;
} dav_config_t;

void dav_config_defaults(dav_config_t *cfg);

/* 0 = loaded, 1 = the file does not exist (cfg untouched), -1 = error (message in err). */
int dav_config_load_file(dav_config_t *cfg, const char *path, char *err, size_t err_size);

/* Checks a combination that must not run: no authentication on a non-loopback
 * address. Returns false with the reason in err. */
bool dav_config_check(const dav_config_t *cfg, char *err, size_t err_size);

#endif /* SYNCD_DAV_CONFIG_H */
