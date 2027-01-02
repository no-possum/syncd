/* SPDX-License-Identifier: MIT */
/* device.companion.install / .remove. Not behind [api] device_writes: they
 * touch only the companion's own files, need the admin role, and
 * [services.companion] enabled = true is the opt-in for installing. */
#include "companion_server.h"
#include "device_app.h"
#include "device_api_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef SYNCD_COMPANION_DIR
#define SYNCD_COMPANION_DIR "/usr/share/syncd/companion"
#endif
#define EXE_MAX (4u << 20)

static void quit(void *ctx)
{
	companion_server_quit(ctx);
}

static bool report(const device_app_result_t *r, syncd_api_error_t *err)
{
	if (r->busy)
		return dev_fail(err, "device_error", "the companion is running and did not exit: "
			"choose Exit in it on the device, then try again");
	return dev_fail_win32(err, r->failed, r->code);
}

static bool run_install(dev_call_t *c, sjson_out_t *out, syncd_api_error_t *err)
{
	char host[64], token[72], cfg[160];
	int port = 0;
	if (!companion_server_endpoint(c->device, host, sizeof(host), &port, token, sizeof(token)))
		return dev_fail(err, "disabled", "the companion service is off: set enabled = true in "
			"[services.companion] of syncd.conf and restart syncd");
	snprintf(cfg, sizeof(cfg), "%s %d %s\n", host, port, token);

	sys_system_info_t info;
	uint32_t code = 0;
	sys_status_t st = rapi_op_get_system_info(c->rapi, &info, &code);
	if (st != SYS_OK)
		return dev_fail_sys(err, "reading the device's processor", st, code);
	const char *arch = device_app_arch(info.processor_architecture, info.processor_level,
		info.processor_type);
	if (!arch)
		return dev_fail(err, "device_error", "the companion does not know this device's processor");

	char path[600], missing[700];
	snprintf(path, sizeof(path), "%s/%s/synccomp.exe", SYNCD_COMPANION_DIR, arch);
	FILE *f = fopen(path, "rb");
	if (!f) {
		snprintf(missing, sizeof(missing), "no companion program for %s devices in this "
			"installation (%s); see docs/SYNCD_COMPANION.md", arch, path);
		return dev_fail(err, "device_error", "%s", missing);
	}
	uint8_t *exe = malloc(EXE_MAX);
	size_t length = exe ? fread(exe, 1, EXE_MAX, f) : 0;
	fclose(f);

	device_app_result_t r;
	bool ok = length > 2 && length < EXE_MAX && !memcmp(exe, "MZ", 2);
	if (!ok)
		dev_fail(err, "internal_error", "the companion program on this computer is not usable");
	else if ((ok = dev_commit(c, err)) &&
		 !(ok = device_app_install(c->rapi, &DEVICE_APP_COMPANION, exe, length, cfg, quit,
			c->device, &r)))
		report(&r, err);
	free(exe);
	if (!ok)
		return false;
	sjson_object_begin(out);
	sjson_kv_string(out, "path", DEVICE_APPS_DIR "\\synccomp.exe");
	sjson_kv_bool(out, "started", r.started);
	sjson_object_end(out);
	return true;
}

static bool run_remove(dev_call_t *c, sjson_out_t *out, syncd_api_error_t *err)
{
	device_app_result_t r;
	if (!dev_commit(c, err))
		return false;
	if (!device_app_remove(c->rapi, &DEVICE_APP_COMPANION, quit, c->device, &r))
		return report(&r, err);
	sjson_object_begin(out);
	sjson_kv_bool(out, "removed", true);
	sjson_object_end(out);
	return true;
}

const dev_method_t dev_companion_methods[] = {
	{"device.companion.install", API_ROLE_ADMIN, false, false, NULL, run_install,
		"Install or update the taskbar companion on the device"},
	{"device.companion.remove", API_ROLE_ADMIN, false, false, NULL, run_remove,
		"Remove the taskbar companion from the device"},
	{NULL, API_ROLE_ADMIN, false, false, NULL, NULL, NULL},
};
