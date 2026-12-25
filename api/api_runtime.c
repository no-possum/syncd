/* SPDX-License-Identifier: MIT */
/* api_runtime.c -- see api_runtime.h. */
#include "api_runtime.h"
#include "syncd_version.h"

#include "../support/log.h"
#include "../sync/sync_prefs.h"
#include "api_server.h"
#include "sjson.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static syncd_store_t *g_store;
static syncd_api_t *g_api;
static syncd_api_server_t *g_server;
static syncd_api_config_t g_config;

bool syncd_api_runtime_start(const char *config_path, const char *profile_dir)
{
	char err[300] = "";
	if (!config_path)
		config_path = SYNC_PREFS_DEFAULT_CONFIG_PATH;
	pthread_mutex_lock(&g_lock);
	if (g_server) {
		pthread_mutex_unlock(&g_lock);
		return true;
	}
	syncd_api_config_defaults(&g_config);
	if (syncd_api_config_load_file(&g_config, config_path, err, sizeof(err)) < 0) {
		sr_error("api: %s; the public API is not started", err);
		pthread_mutex_unlock(&g_lock);
		return false;
	}
	if (!g_config.enabled) {
		sr_info("api: disabled by [api] enabled = false");
		pthread_mutex_unlock(&g_lock);
		return false;
	}
	store_status_t s = syncd_store_open(g_config.store_path, &g_store);
	if (s != STORE_OK) {
		/* the API still serves status, devices and events without a store */
		sr_error("store: cannot open %s (%s: %s); store methods will be unavailable", g_config.store_path,
			store_status_str(s), syncd_store_last_error(NULL));
		g_store = NULL;
	} else {
		sr_info("store: %s", g_config.store_path);
	}
	syncd_api_options_t options = {.store = g_store, .profile_dir = profile_dir, .config_path = config_path,
		.daemon_version = SYNCD_VERSION, .config = &g_config};
	g_api = syncd_api_create(&options);
	if (g_api)
		g_server = syncd_api_server_start(g_api, &g_config, err, sizeof(err));
	if (!g_server) {
		sr_error("api: %s; the public API is not started", g_api ? err : "out of memory");
		syncd_api_destroy(g_api);
		g_api = NULL;
		syncd_store_close(g_store);
		g_store = NULL;
	}
	bool ok = g_server != NULL;
	pthread_mutex_unlock(&g_lock);
	return ok;
}

void syncd_api_runtime_stop(void)
{
	pthread_mutex_lock(&g_lock);
	syncd_api_server_t *server = g_server;
	syncd_api_t *api = g_api;
	syncd_store_t *store = g_store;
	g_server = NULL;
	g_api = NULL;
	g_store = NULL;
	pthread_mutex_unlock(&g_lock);
	syncd_api_server_stop(server);
	syncd_api_destroy(api);
	syncd_store_close(store);
}

syncd_api_t *syncd_api_runtime_api(void)
{
	pthread_mutex_lock(&g_lock);
	syncd_api_t *api = g_api;
	pthread_mutex_unlock(&g_lock);
	return api;
}

syncd_store_t *syncd_api_runtime_store(void)
{
	pthread_mutex_lock(&g_lock);
	syncd_store_t *store = g_store;
	pthread_mutex_unlock(&g_lock);
	return store;
}

store_conflict_policy_t syncd_api_runtime_conflict_policy(void)
{
	pthread_mutex_lock(&g_lock);
	store_conflict_policy_t p = g_api ? g_config.conflict : STORE_CONFLICT_DEVICE_WINS;
	pthread_mutex_unlock(&g_lock);
	return p;
}

bool syncd_api_runtime_device_writes(void)
{
	pthread_mutex_lock(&g_lock);
	bool on = g_api && g_config.device_writes;
	pthread_mutex_unlock(&g_lock);
	return on;
}

void syncd_api_runtime_socket_path(char *out, size_t out_size)
{
	pthread_mutex_lock(&g_lock);
	snprintf(out, out_size, "%s", g_server ? g_config.socket_path : "");
	pthread_mutex_unlock(&g_lock);
}

void syncd_api_runtime_device_state(const char *session_id, const char *state, const char *device_name,
	const char *host_address, const char *device_address)
{
	syncd_api_t *api = syncd_api_runtime_api();
	if (!api || !state)
		return;
	sjson_out_t o;
	sjson_out_init(&o);
	sjson_object_begin(&o);
	sjson_kv_string(&o, "session", session_id ? session_id : "");
	sjson_kv_string(&o, "state", state);
	if (host_address && *host_address)
		sjson_kv_string(&o, "host_address", host_address);
	if (device_address && *device_address)
		sjson_kv_string(&o, "device_address", device_address);
	sjson_object_end(&o);
	const char *data = sjson_out_text(&o);
	syncd_api_emit(api, "device.state", device_name, data);
	if (strcmp(state, "ready") == 0)
		syncd_api_emit(api, "device.connected", device_name, data);
	else if (strcmp(state, "closed") == 0)
		syncd_api_emit(api, "device.disconnected", device_name, data);
	sjson_out_free(&o);
}

void syncd_api_runtime_password_needed(const char *session_id, const char *device_name)
{
	syncd_api_t *api = syncd_api_runtime_api();
	if (!api)
		return;
	sjson_out_t o;
	sjson_out_init(&o);
	sjson_object_begin(&o);
	sjson_kv_string(&o, "session", session_id ? session_id : "");
	sjson_object_end(&o);
	syncd_api_emit(api, "device.password_needed", device_name, sjson_out_text(&o));
	sjson_out_free(&o);
}
