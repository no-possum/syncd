/* SPDX-License-Identifier: MIT */
/*
 * api_config.h -- the [api] and [store] sections of syncd.conf.
 *
 *     [api]
 *     enabled = true
 *     socket = "/run/syncd/api.sock"
 *     socket_group = "syncd"     # members get user-level access without sudo
 *     socket_mode = "0660"
 *     # admin_group = "sudo"     # members get admin access (root always has it)
 *     # read_group = ""          # members get read-only access
 *     device_writes = false      # let clients change files, registry, databases and the clock
 *
 *     [store]
 *     path = "/var/lib/syncd"
 *     conflict = "device"        # device | host | duplicate
 *
 * Other sections belong to other owners and are ignored here. An unknown key
 * inside these two sections is an error, so a typo cannot silently leave the
 * socket wider or narrower than intended.
 */
#ifndef SYNCD_API_CONFIG_H
#define SYNCD_API_CONFIG_H

#include "../store/syncd_store.h"

#include <stdbool.h>
#include <stddef.h>

#define SYNCD_API_SOCKET_DEFAULT "/run/syncd/api.sock"
#define SYNCD_STORE_PATH_DEFAULT "/var/lib/syncd"
#define SYNCD_API_GROUP_DEFAULT "syncd"

typedef struct {
	bool enabled;
	char socket_path[256];
	char socket_group[64];
	unsigned socket_mode;
	char admin_group[64];
	char read_group[64];
	bool device_writes; /* device.* methods that change the device; off by default */
	char store_path[512];
	store_conflict_policy_t conflict;
	int test_force_role; /* tests only: >= 0 gives every caller that role */
} syncd_api_config_t;

void syncd_api_config_defaults(syncd_api_config_t *cfg);

/* 0 = loaded, 1 = the file does not exist (cfg untouched), -1 = error (message in err). */
int syncd_api_config_load_file(syncd_api_config_t *cfg, const char *path, char *err, size_t err_size);

#endif /* SYNCD_API_CONFIG_H */
