/* SPDX-License-Identifier: MIT */
/* The handheld's taskbar companion: a small line protocol, served on the PPP
 * address of each connected device, in front of the API core. Off unless
 * [services.companion] enabled = true; needs the API. */
#ifndef SYNCD_COMPANION_SERVER_H
#define SYNCD_COMPANION_SERVER_H

#include "../api/api_core.h"

#include <stdbool.h>
#include <stddef.h>

/* api NULL, or the service disabled: does nothing. config_path NULL = default. */
void companion_server_start(syncd_api_t *api, const char *config_path, const char *profile_dir);
void companion_server_stop(void); /* before the API is destroyed */
/* What a connected device's program needs to reach us, creating its token if
 * there is none. false: the service is off, or the device is not connected. */
bool companion_server_endpoint(const char *device, char *host, size_t host_size, int *port,
	char *token, size_t token_size);
/* Asks the program running on the device, if any, to exit. */
void companion_server_quit(const char *device);
/* A device session changed state. Safe when not started. */
void companion_server_device_state(const char *session_id, const char *state, const char *device_name,
	const char *host_address, const char *device_address);

#endif
