/* SPDX-License-Identifier: MIT */
/*
 * syncd-dav-serve -- TEST TOOL: runs the DAV server on a store directory
 * without the daemon and without a device.
 *
 *     syncd-dav-serve --store DIR [--port N] [--bind ADDR] [--users FILE | --no-auth]
 *                     [--seed DEVICE] [--base-path /dav] [--read-only]
 *
 * --seed DEVICE creates the calendar, task and contact collections for a
 * device name, so a client has something to find before any sync happened.
 * Use a scratch directory: do not point it at /var/lib/syncd while syncd runs.
 * It serves until interrupted (Ctrl-C).
 */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "../dav_server.h"
#include "../../support/version_flag.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static volatile sig_atomic_t g_stop;

static void on_signal(int sig)
{
	(void)sig;
	g_stop = 1;
}

static void on_changed(void *ctx, int64_t collection)
{
	(void)ctx;
	printf("changed: collection %lld\n", (long long)collection);
	fflush(stdout);
}

int main(int argc, char **argv)
{
	if (version_flag(argc, argv, "syncd-dav-serve"))
		return 0;
	const char *store_dir = NULL, *seed = NULL;
	dav_config_t config;
	dav_config_defaults(&config);
	config.enabled = true;
	for (int i = 1; i < argc; i++) {
		const char *arg = argv[i];
		const char *val = i + 1 < argc ? argv[i + 1] : NULL;
		if (!strcmp(arg, "--store") && val) {
			store_dir = val;
			i++;
		} else if (!strcmp(arg, "--port") && val) {
			config.port = atoi(val);
			i++;
		} else if (!strcmp(arg, "--bind") && val) {
			snprintf(config.bind, sizeof(config.bind), "%s", val);
			i++;
		} else if (!strcmp(arg, "--users") && val) {
			snprintf(config.users_file, sizeof(config.users_file), "%s", val);
			i++;
		} else if (!strcmp(arg, "--base-path") && val) {
			snprintf(config.base_path, sizeof(config.base_path), "%s", !strcmp(val, "/") ? "" : val);
			i++;
		} else if (!strcmp(arg, "--seed") && val) {
			seed = val;
			i++;
		} else if (!strcmp(arg, "--no-auth")) {
			config.auth = DAV_AUTH_NONE;
		} else if (!strcmp(arg, "--read-only")) {
			config.read_only = true;
		} else {
			fprintf(stderr, "usage: syncd-dav-serve --store DIR [--port N] [--bind ADDR] [--users FILE | --no-auth]\n"
							"                       [--seed DEVICE] [--base-path /dav] [--read-only]\n");
			return 2;
		}
	}
	if (!store_dir) {
		fprintf(stderr, "syncd-dav-serve: --store DIR is required\n");
		return 2;
	}
	syncd_store_t *store = NULL;
	store_status_t s = syncd_store_open(store_dir, &store);
	if (s != STORE_OK) {
		fprintf(stderr, "syncd-dav-serve: cannot open store %s: %s: %s\n", store_dir, store_status_str(s),
			syncd_store_last_error(NULL));
		return 1;
	}
	if (seed) {
		static const store_kind_t kinds[] = {STORE_KIND_CALENDAR, STORE_KIND_TASKS, STORE_KIND_CONTACTS};
		for (size_t i = 0; i < 3; i++) {
			int64_t id = 0;
			s = syncd_store_collection_ensure(store, seed, seed, kinds[i], NULL, &id);
			if (s != STORE_OK) {
				fprintf(stderr, "syncd-dav-serve: cannot create the %s collection: %s\n", store_kind_str(kinds[i]),
					syncd_store_last_error(store));
				syncd_store_close(store);
				return 1;
			}
		}
	}
	char err[400] = "";
	dav_server_options_t options = {.store = store, .config = &config, .changed = on_changed, .auth_fail_delay_ms = -1};
	dav_server_t *server = dav_server_start(&options, err, sizeof(err));
	if (!server) {
		fprintf(stderr, "syncd-dav-serve: %s\n", err);
		syncd_store_close(store);
		return 1;
	}
	printf("serving http://%s:%d%s/ from %s (%s)\n", config.bind, dav_server_port(server), config.base_path, store_dir,
		config.auth == DAV_AUTH_NONE ? "no login" : config.users_file);
	fflush(stdout);
	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);
	while (!g_stop)
		pause();
	dav_server_stop(server);
	syncd_store_close(store);
	return 0;
}
