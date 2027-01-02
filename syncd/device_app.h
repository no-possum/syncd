/* SPDX-License-Identifier: MIT */
/* Puts a program of ours on a device over RAPI, and takes it off again. A new
 * device app needs a device_app_t, its built .exe under <app>/prebuilt/<arch>/,
 * and a method that calls these. The companion is the first. */
#ifndef SYNCD_DEVICE_APP_H
#define SYNCD_DEVICE_APP_H

#include "../rapi/ops/file_ops.h"
#include "../rapi/ops/system_ops.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define DEVICE_APPS_DIR "\\Program Files\\Syncd" /* every app installs here */

typedef struct {
	const char *exe;     /* file name on the device and in the build */
	const char *cfg;     /* settings file beside it; NULL = none */
	const char *startup; /* StartUp shortcut name; NULL = not started at boot */
} device_app_t;

extern const device_app_t DEVICE_APP_COMPANION;

typedef struct {
	const char *failed; /* the step that failed */
	uint32_t code;      /* its device error; 0 = none given */
	bool busy;          /* the old program is running and would not exit */
	bool started;       /* launched now; false = it starts after a soft reset */
} device_app_result_t;

/* The prebuilt/ directory name for a device's CPU, from CeGetSystemInfo; NULL
 * if it is one we do not know. */
const char *device_app_arch(uint16_t architecture, uint16_t level, uint32_t processor_type);

/* quit(ctx) asks a running copy to exit; may be NULL. cfg is the settings
 * file's text, ignored if the app has none. */
bool device_app_install(rapi_session_t *s, const device_app_t *app, const uint8_t *exe,
	size_t exe_length, const char *cfg, void (*quit)(void *), void *ctx,
	device_app_result_t *r);
bool device_app_remove(rapi_session_t *s, const device_app_t *app, void (*quit)(void *),
	void *ctx, device_app_result_t *r);

#endif
