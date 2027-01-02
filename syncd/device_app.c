/* SPDX-License-Identifier: MIT */
#include "device_app.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define QUIT_WAIT_SECONDS 10
#define CHUNK 16384u
#define PATH_SIZE 600

const device_app_t DEVICE_APP_COMPANION = {"synccomp.exe", "synccomp.cfg", "Syncd"};

/* The app's files on the device. */
static void app_path(char *out, const char *name)
{
	snprintf(out, PATH_SIZE, "%s\\%s", DEVICE_APPS_DIR, name);
}

const char *device_app_arch(uint16_t architecture, uint16_t level, uint32_t processor_type)
{
	switch (architecture) {
	case 0: return "x86";
	case 1: return "mips";
	case 4: /* Hitachi SH: SH3 and SH4 programs are not interchangeable */
		if (level == 4 || processor_type == 10005)
			return "sh4";
		return level == 3 || processor_type == 10003 || processor_type == 10004 ? "sh3" : NULL;
	case 5: return "arm"; /* one ARMv4 build covers StrongARM and later */
	default: return NULL;
	}
}

static bool failed(device_app_result_t *r, const char *step, uint32_t code)
{
	r->failed = step;
	r->code = code;
	return false;
}

static bool exists(rapi_session_t *s, const char *path)
{
	uint32_t code = 0;
	return rapi_op_get_file_attributes(s, path, &code) != RAPI_INVALID_FILE_SIZE;
}

static bool write_file(rapi_session_t *s, const char *path, const uint8_t *data, size_t length,
	device_app_result_t *r)
{
	uint32_t code = 0;
	rapi_handle_t h = rapi_op_create_file(s, path, RAPI_GENERIC_WRITE, 0, RAPI_CREATE_ALWAYS,
		RAPI_FILE_ATTRIBUTE_NORMAL, 0, &code);
	if (h == RAPI_INVALID_HANDLE)
		return failed(r, "creating a file on the device", code);
	size_t done = 0;
	bool ok = true;
	while (ok && done < length) {
		uint32_t n = length - done < CHUNK ? (uint32_t)(length - done) : CHUNK, put = 0;
		ok = rapi_op_write_file(s, h, data + done, n, &put, &code) && put > 0 && put <= n;
		if (ok)
			done += put;
		else
			failed(r, "writing a file on the device", code);
	}
	if (!rapi_op_close_handle(s, h, &code) && ok)
		ok = failed(r, "closing a file on the device", code);
	return ok;
}

/* The StartUp folder's shortcut to an app. Asks the device where StartUp is; the
 * unit of the buffer size it wants is not known, so both readings are tried. */
static void shortcut_path(rapi_session_t *s, const char *name, char *out)
{
	char *dir = NULL;
	uint32_t code = 0;
	for (uint32_t units = 260; units <= 520; units += 260) {
		if (rapi_op_get_special_folder_path(s, RAPI_CSIDL_STARTUP, units, &dir, &code) == SYS_OK &&
		    dir && dir[0] == '\\')
			break;
		free(dir);
		dir = NULL;
	}
	snprintf(out, PATH_SIZE, "%s\\%s.lnk", dir ? dir : "\\Windows\\StartUp", name);
	free(dir);
}

/* Deletes the program if it is there. CE refuses while it runs, so ask it to
 * exit and keep trying for a while. */
static bool delete_exe(rapi_session_t *s, const char *exe_path, void (*quit)(void *), void *ctx,
	device_app_result_t *r)
{
	uint32_t code = 0;
	if (!exists(s, exe_path) || rapi_op_delete_file(s, exe_path, &code))
		return true;
	if (quit) {
		quit(ctx);
		for (int i = 0; i < QUIT_WAIT_SECONDS; i++) {
			sleep(1);
			if (rapi_op_delete_file(s, exe_path, &code))
				return true;
		}
	}
	r->busy = true;
	return failed(r, "replacing the running program", code);
}

bool device_app_install(rapi_session_t *s, const device_app_t *app, const uint8_t *exe,
	size_t exe_length, const char *cfg, void (*quit)(void *), void *ctx,
	device_app_result_t *r)
{
	memset(r, 0, sizeof(*r));
	uint32_t code = 0;
	char exe_path[PATH_SIZE], part[PATH_SIZE + 8], cfg_path[PATH_SIZE], quoted[PATH_SIZE + 2];
	app_path(exe_path, app->exe);
	snprintf(part, sizeof(part), "%s.new", exe_path);

	if (!exists(s, DEVICE_APPS_DIR) && !rapi_op_create_directory(s, DEVICE_APPS_DIR, &code))
		return failed(r, "creating the program folder", code);

	/* the whole program arrives before the old one is touched */
	bool ok = write_file(s, part, exe, exe_length, r);
	if (ok && app->cfg) {
		app_path(cfg_path, app->cfg);
		ok = write_file(s, cfg_path, (const uint8_t *)cfg, strlen(cfg), r);
	}
	if (!ok || !delete_exe(s, exe_path, quit, ctx, r)) {
		rapi_op_delete_file(s, part, &code);
		return false;
	}
	if (!rapi_op_move_file(s, part, exe_path, &code))
		return failed(r, "renaming the new program", code);

	if (app->startup) {
		char link[PATH_SIZE];
		shortcut_path(s, app->startup, link);
		if (exists(s, link))
			rapi_op_delete_file(s, link, &code);
		snprintf(quoted, sizeof(quoted), "\"%s\"", exe_path);
		if (rapi_op_create_shortcut(s, link, quoted, &code) != SYS_OK)
			return failed(r, "creating the StartUp shortcut", code);
	}

	sys_process_info_t process;
	memset(&process, 0, sizeof(process));
	r->started = rapi_op_create_process(s, exe_path, NULL, &process, &code) == SYS_OK;
	if (r->started)
		sys_process_release(s, &process);
	return true;
}

bool device_app_remove(rapi_session_t *s, const device_app_t *app, void (*quit)(void *),
	void *ctx, device_app_result_t *r)
{
	memset(r, 0, sizeof(*r));
	uint32_t code = 0;
	char path[PATH_SIZE];
	if (app->startup) {
		shortcut_path(s, app->startup, path);
		if (exists(s, path) && !rapi_op_delete_file(s, path, &code))
			return failed(r, "deleting the StartUp shortcut", code);
	}
	app_path(path, app->exe);
	if (!delete_exe(s, path, quit, ctx, r))
		return false;
	if (app->cfg) {
		app_path(path, app->cfg);
		if (exists(s, path) && !rapi_op_delete_file(s, path, &code))
			return failed(r, "deleting the settings file", code);
	}
	/* stays while other apps' files are in it */
	rapi_op_remove_directory(s, DEVICE_APPS_DIR, &code);
	return true;
}
