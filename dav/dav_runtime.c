/* SPDX-License-Identifier: MIT */
/* dav_runtime.c -- see dav_runtime.h. */
#include "dav_runtime.h"

#include "../api/api_runtime.h"
#include "../support/log.h"
#include "../sync/sync_prefs.h"
#include "dav_auth.h"
#include "dav_server.h"

#include <pthread.h>
#include <stdio.h>

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static dav_server_t *g_server;

/* A DAV client changed a collection: API clients hear about it as store.changed. */
static void on_changed(void *ctx, int64_t collection)
{
	(void)ctx;
	syncd_api_t *api = syncd_api_runtime_api();
	if (api)
		syncd_api_notify_store_changed(api, collection);
}

bool syncd_dav_runtime_start(const char *config_path)
{
	char err[400] = "";
	if (!config_path)
		config_path = SYNC_PREFS_DEFAULT_CONFIG_PATH;
	pthread_mutex_lock(&g_lock);
	if (g_server) {
		pthread_mutex_unlock(&g_lock);
		return true;
	}
	dav_config_t config;
	dav_config_defaults(&config);
	if (dav_config_load_file(&config, config_path, err, sizeof(err)) < 0) {
		sr_error("dav: %s; the DAV server is not started", err);
		pthread_mutex_unlock(&g_lock);
		return false;
	}
	if (!config.enabled) {
		pthread_mutex_unlock(&g_lock);
		return false; /* the default: say nothing */
	}
	syncd_store_t *store = syncd_api_runtime_store();
	if (!store) {
		sr_error("dav: the canonical store is not open (is [api] enabled, and did the store open?); "
			"the DAV server is not started");
		pthread_mutex_unlock(&g_lock);
		return false;
	}
	dav_server_options_t options = {.store = store, .config = &config, .changed = on_changed, .auth_fail_delay_ms = -1};
	g_server = dav_server_start(&options, err, sizeof(err));
	if (!g_server) {
		sr_error("dav: %s; the DAV server is not started", err);
		pthread_mutex_unlock(&g_lock);
		return false;
	}
	syncd_api_t *api = syncd_api_runtime_api();
	if (api)
		syncd_api_add_capability(api, "dav"); /* syncd.hello / syncd.status list it while DAV serves */
	bool loopback = dav_http_is_loopback(config.bind);
	sr_info("dav: CalDAV/CardDAV on http://%s:%d%s/ (%s%s)", config.bind, dav_server_port(g_server), config.base_path,
		config.auth == DAV_AUTH_NONE ? "no login" : "login required", config.read_only ? ", read-only" : "");
	if (!loopback)
		sr_warning("dav: serving the network on %s without encryption: passwords and data cross the LAN in clear "
			"text. Use it on a network you trust, or put a TLS reverse proxy in front (docs/SYNCD_DAV.md).",
			config.bind);
	if (config.auth == DAV_AUTH_BASIC) {
		dav_users_t *users = dav_users_open(config.users_file);
		if (dav_users_count(users) == 0)
			sr_warning("dav: no users in %s yet, so nobody can log in. Add one: sudo syncd-dav-passwd add NAME",
				config.users_file);
		dav_users_close(users);
	}
	pthread_mutex_unlock(&g_lock);
	return true;
}

void syncd_dav_runtime_stop(void)
{
	pthread_mutex_lock(&g_lock);
	dav_server_t *server = g_server;
	g_server = NULL;
	pthread_mutex_unlock(&g_lock);
	dav_server_stop(server);
}

int syncd_dav_runtime_port(void)
{
	pthread_mutex_lock(&g_lock);
	int port = dav_server_port(g_server);
	pthread_mutex_unlock(&g_lock);
	return port;
}
