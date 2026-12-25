/* SPDX-License-Identifier: MIT */
/*
 * system_ops.c — see system_ops.h for the contract, the departures from the
 * original misc.c, and the evidence status of every wire shape (all [SRC]).
 */
#define _DEFAULT_SOURCE
#include "system_ops.h"
#include "../../support/byteorder.h"
#include "../../support/log.h"
#include "../../support/wstr.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define SYS_PROBE_FILE_NAME "zz-syncd-clock.tmp"
#define SYS_PROCESS_INFO_WIRE_SIZE 16u

const char *sys_status_str(sys_status_t status)
{
	switch (status) {
	case SYS_OK:            return "ok";
	case SYS_ERR_BAD_ARGS:  return "bad arguments";
	case SYS_ERR_IO:        return "I/O error";
	case SYS_ERR_PROTOCOL:  return "RAPI protocol failure";
	case SYS_ERR_DEVICE:    return "device reported failure";
	case SYS_ERR_MALFORMED: return "malformed reply";
	case SYS_ERR_NOMEM:     return "out of memory";
	}
	return "unknown status";
}

void sys_clock_probe_free(sys_clock_probe_t *probe)
{
	if (!probe)
		return;
	free(probe->probe_folder);
	memset(probe, 0, sizeof(*probe));
}

uint64_t sys_filetime_from_unix(int64_t unix_seconds)
{
	if (unix_seconds < 0 && (uint64_t)(-unix_seconds) > SYS_FILETIME_UNIX_EPOCH_100NS / 10000000ULL)
		return 0;
	int64_t ticks = unix_seconds * 10000000LL + (int64_t)SYS_FILETIME_UNIX_EPOCH_100NS;
	return ticks < 0 ? 0 : (uint64_t)ticks;
}

/* ------------------------------------------------------------ byte reads */

static uint16_t le16_at(const uint8_t *p)
{
	return (uint16_t)(p[0] | (p[1] << 8));
}

static uint32_t le32_at(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* ------------------------------------------------------------ call glue */

static void set_le(uint32_t *out_last_error, uint32_t value)
{
	if (out_last_error)
		*out_last_error = value;
}

/* Sends the already-built request and receives the reply, positioned just
 * past the generic result header. */
static sys_status_t do_call(rapi_session_t *session, uint32_t *out_last_error, rapi_buffer_t **out_recv)
{
	rapi_response_header_t header;
	if (!rapi_session_call(session, RAPI_OP_DEFAULT_TIMEOUT_SECONDS, &header))
		return SYS_ERR_IO;
	if (header.protocol_failed) {
		set_le(out_last_error, (uint32_t)header.hresult);
		return SYS_ERR_PROTOCOL;
	}
	*out_recv = rapi_session_recv_buffer(session);
	return SYS_OK;
}

/* Reads the [last_error][BOOL] pair that begins most replies. */
static sys_status_t read_last_error_and_bool(rapi_buffer_t *r, uint32_t *out_last_error, bool *out_ok)
{
	uint32_t last_error = 0, result = 0;
	if (!rapi_buffer_read_u32(r, &last_error) || !rapi_buffer_read_u32(r, &result))
		return SYS_ERR_MALFORMED;
	set_le(out_last_error, last_error);
	*out_ok = result != 0;
	return SYS_OK;
}

/*
 * Reads one optional-parameter reply block [have_parameter][size][have_value]
 * [size bytes]. Copies up to `cap` bytes into `out`; *out_wire_size is what
 * the device claimed (0 when the block or its value is absent). The claimed
 * size is checked against the bytes actually left in the frame BEFORE
 * anything is copied or skipped.
 */
static sys_status_t read_optional_blob(rapi_buffer_t *r, uint8_t *out, size_t cap, uint32_t *out_wire_size)
{
	uint32_t have_parameter = 0, size = 0, have_value = 0;
	*out_wire_size = 0;

	if (!rapi_buffer_read_u32(r, &have_parameter))
		return SYS_ERR_MALFORMED;
	if (have_parameter != 1)
		return SYS_OK;
	if (!rapi_buffer_read_u32(r, &size) || !rapi_buffer_read_u32(r, &have_value))
		return SYS_ERR_MALFORMED;
	if (have_value != 1)
		return SYS_OK;

	if (size > rapi_buffer_remaining(r)) {
		sr_error("optional block claims %u bytes but only %zu remain", size, rapi_buffer_remaining(r));
		return SYS_ERR_MALFORMED;
	}
	size_t copy = size < cap ? size : cap;
	if (!rapi_buffer_read_bytes(r, out, copy) || !rapi_buffer_skip(r, size - copy))
		return SYS_ERR_MALFORMED;
	*out_wire_size = size;
	return SYS_OK;
}

/* UTF-8 -> owned UTF-16LE; *out stays NULL for a NULL input. false on conversion failure. */
static bool to_wide(const char *utf8, wchar16_t **out)
{
	*out = NULL;
	if (!utf8)
		return true;
	*out = wstr_from_utf8(utf8);
	return *out != NULL;
}

/* UTF-16LE bytes -> owned UTF-8, up to the first NUL or `units`, never past it. */
static char *wide_bytes_to_utf8(const uint8_t *p, size_t units)
{
	size_t n = 0;
	while (n < units && le16_at(p + n * 2) != 0)
		n++;
	wchar16_t *tmp = malloc((n ? n : 1) * sizeof(wchar16_t));
	if (!tmp)
		return NULL;
	for (size_t i = 0; i < n; i++)
		tmp[i] = le16_at(p + i * 2);
	char *out = wstr_to_utf8(tmp, n);
	free(tmp);
	return out;
}

/* ============================================================ read ops */

sys_status_t rapi_op_get_store_information(rapi_session_t *session, sys_store_info_t *out, uint32_t *out_last_error)
{
	if (!out)
		return SYS_ERR_BAD_ARGS;
	memset(out, 0, sizeof(*out));
	set_le(out_last_error, 0);

	if (!rapi_session_begin_command(session, RAPI_OP_GET_STORE_INFORMATION) ||
	    !rapi_buffer_write_optional_out(rapi_session_send_buffer(session), true, 8))
		return SYS_ERR_NOMEM;

	rapi_buffer_t *r;
	sys_status_t st = do_call(session, out_last_error, &r);
	if (st != SYS_OK)
		return st;

	bool ok;
	if ((st = read_last_error_and_bool(r, out_last_error, &ok)) != SYS_OK)
		return st;
	if (!ok)
		return SYS_ERR_DEVICE;

	uint8_t raw[8];
	uint32_t wire = 0;
	if ((st = read_optional_blob(r, raw, sizeof(raw), &wire)) != SYS_OK)
		return st;
	if (wire < sizeof(raw)) {
		sr_error("CeGetStoreInformation: %u-byte block, need 8", wire);
		return SYS_ERR_MALFORMED;
	}
	out->store_size = le32_at(raw);
	out->free_size = le32_at(raw + 4);
	out->wire_size = wire;
	return SYS_OK;
}

sys_status_t rapi_op_get_system_info(rapi_session_t *session, sys_system_info_t *out, uint32_t *out_last_error)
{
	if (!out)
		return SYS_ERR_BAD_ARGS;
	memset(out, 0, sizeof(*out));
	set_le(out_last_error, 0);

	if (!rapi_session_begin_command(session, RAPI_OP_GET_SYSTEM_INFO) ||
	    !rapi_buffer_write_optional_out(rapi_session_send_buffer(session), true, 36))
		return SYS_ERR_NOMEM;

	rapi_buffer_t *r;
	sys_status_t st = do_call(session, out_last_error, &r);
	if (st != SYS_OK)
		return st;

	/* No BOOL on this reply: last_error, then the block. */
	uint32_t last_error = 0;
	if (!rapi_buffer_read_u32(r, &last_error))
		return SYS_ERR_MALFORMED;
	set_le(out_last_error, last_error);

	uint8_t raw[36];
	uint32_t wire = 0;
	if ((st = read_optional_blob(r, raw, sizeof(raw), &wire)) != SYS_OK)
		return st;
	if (wire < sizeof(raw)) {
		sr_error("CeGetSystemInfo: %u-byte block, need at least 36 (absent block means the call failed)", wire);
		return SYS_ERR_MALFORMED;
	}
	out->processor_architecture = le16_at(raw + 0);
	out->reserved = le16_at(raw + 2);
	out->page_size = le32_at(raw + 4);
	out->min_app_address = le32_at(raw + 8);
	out->max_app_address = le32_at(raw + 12);
	out->active_processor_mask = le32_at(raw + 16);
	out->num_processors = le32_at(raw + 20);
	out->processor_type = le32_at(raw + 24);
	out->alloc_granularity = le32_at(raw + 28);
	out->processor_level = le16_at(raw + 32);
	out->processor_revision = le16_at(raw + 34);
	out->wire_size = wire;
	return SYS_OK;
}

sys_status_t rapi_op_get_power_status(rapi_session_t *session, bool refresh, sys_power_status_t *out,
	uint32_t *out_last_error)
{
	if (!out)
		return SYS_ERR_BAD_ARGS;
	memset(out, 0, sizeof(*out));
	set_le(out_last_error, 0);

	rapi_buffer_t *send = rapi_session_send_buffer(session);
	if (!rapi_session_begin_command(session, RAPI_OP_GET_POWER_STATUS_EX) ||
	    !rapi_buffer_write_optional_out(send, true, 24) ||
	    !rapi_buffer_write_u32(send, refresh ? 1u : 0u))
		return SYS_ERR_NOMEM;

	rapi_buffer_t *r;
	sys_status_t st = do_call(session, out_last_error, &r);
	if (st != SYS_OK)
		return st;

	bool ok;
	if ((st = read_last_error_and_bool(r, out_last_error, &ok)) != SYS_OK)
		return st;
	if (!ok)
		return SYS_ERR_DEVICE;

	uint8_t raw[24];
	uint32_t wire = 0;
	if ((st = read_optional_blob(r, raw, sizeof(raw), &wire)) != SYS_OK)
		return st;
	if (wire < sizeof(raw)) {
		sr_error("CeGetSystemPowerStatusEx: %u-byte block, need 24", wire);
		return SYS_ERR_MALFORMED;
	}
	out->ac_line_status = raw[0];
	out->battery_flag = raw[1];
	out->battery_life_percent = raw[2];
	out->reserved1 = raw[3];
	out->battery_life_time = le32_at(raw + 4);
	out->battery_full_life_time = le32_at(raw + 8);
	out->reserved2 = raw[12];
	out->backup_battery_flag = raw[13];
	out->backup_battery_life_percent = raw[14];
	out->reserved3 = raw[15];
	out->backup_battery_life_time = le32_at(raw + 16);
	out->backup_battery_full_life_time = le32_at(raw + 20);
	out->wire_size = wire;
	return SYS_OK;
}

sys_status_t rapi_op_get_memory_division(rapi_session_t *session, sys_memory_division_t *out, uint32_t *out_last_error)
{
	if (!out)
		return SYS_ERR_BAD_ARGS;
	memset(out, 0, sizeof(*out));
	set_le(out_last_error, 0);

	rapi_buffer_t *send = rapi_session_send_buffer(session);
	if (!rapi_session_begin_command(session, RAPI_OP_GET_MEMORY_DIVISION) ||
	    !rapi_buffer_write_optional_out(send, true, 4) ||
	    !rapi_buffer_write_optional_out(send, true, 4) ||
	    !rapi_buffer_write_optional_out(send, true, 4))
		return SYS_ERR_NOMEM;

	rapi_buffer_t *r;
	sys_status_t st = do_call(session, out_last_error, &r);
	if (st != SYS_OK)
		return st;

	bool ok;
	if ((st = read_last_error_and_bool(r, out_last_error, &ok)) != SYS_OK)
		return st;
	if (!ok)
		return SYS_ERR_DEVICE;

	uint32_t *dst[3] = { &out->storage_pages, &out->ram_pages, &out->page_size };
	for (int i = 0; i < 3; i++) {
		bool present = false;
		uint32_t v = 0;
		if (!rapi_buffer_read_optional_u32(r, &present, &v))
			return SYS_ERR_MALFORMED;
		if (!present) {
			sr_error("CeGetSystemMemoryDivision: value %d absent from the reply", i);
			memset(out, 0, sizeof(*out));
			return SYS_ERR_MALFORMED;
		}
		*dst[i] = v;
	}
	return SYS_OK;
}

sys_status_t rapi_op_get_special_folder_path(rapi_session_t *session, int32_t csidl, uint32_t buffer_units,
	char **out_path_utf8, uint32_t *out_last_error)
{
	if (!out_path_utf8 || buffer_units == 0 || buffer_units > SYS_PATH_MAX_UNITS)
		return SYS_ERR_BAD_ARGS;
	*out_path_utf8 = NULL;
	set_le(out_last_error, 0);

	rapi_buffer_t *send = rapi_session_send_buffer(session);
	if (!rapi_session_begin_command(session, RAPI_OP_GET_SPECIAL_FOLDER_PATH) ||
	    !rapi_buffer_write_u32(send, (uint32_t)csidl) ||
	    !rapi_buffer_write_u32(send, buffer_units))
		return SYS_ERR_NOMEM;

	rapi_buffer_t *r;
	sys_status_t st = do_call(session, out_last_error, &r);
	if (st != SYS_OK)
		return st;

	uint32_t last_error = 0;
	if (!rapi_buffer_read_u32(r, &last_error))
		return SYS_ERR_MALFORMED;
	set_le(out_last_error, last_error);

	/* Counted string, no presence flag. Capacity includes room for the NUL the reader appends. */
	wchar16_t wide[SYS_PATH_MAX_UNITS + 1];
	uint32_t count = SYS_PATH_MAX_UNITS + 1;
	if (!rapi_buffer_read_counted_string(r, wide, &count)) {
		sr_error("CeGetSpecialFolderPath: string of %u units is implausible or exceeds the reply", count);
		return SYS_ERR_MALFORMED;
	}

	size_t len = 0;
	while (len < count && wide[len] != 0)
		len++;
	if (len == 0)
		return SYS_ERR_DEVICE; /* empty path == the call failed */

	char *utf8 = wstr_to_utf8(wide, len);
	if (!utf8)
		return SYS_ERR_NOMEM;
	*out_path_utf8 = utf8;
	return SYS_OK;
}

/* ============================================================ write ops */

sys_status_t rapi_op_create_process(rapi_session_t *session, const char *app_utf8, const char *command_line_utf8,
	sys_process_info_t *out, uint32_t *out_last_error)
{
	if (!app_utf8 || app_utf8[0] == '\0' || !out)
		return SYS_ERR_BAD_ARGS;
	memset(out, 0, sizeof(*out));
	set_le(out_last_error, 0);

	wchar16_t *wapp = NULL, *wcmd = NULL;
	if (!to_wide(app_utf8, &wapp) || !to_wide(command_line_utf8, &wcmd)) {
		wstr_free(wapp);
		wstr_free(wcmd);
		return SYS_ERR_BAD_ARGS;
	}

	rapi_buffer_t *send = rapi_session_send_buffer(session);
	bool ok = rapi_session_begin_command(session, RAPI_OP_CREATE_PROCESS) &&
		  rapi_buffer_write_optional_string(send, wapp) &&
		  rapi_buffer_write_optional_string(send, wcmd);
	for (int i = 0; ok && i < 7; i++) /* attrs x2, inherit, flags, environment, current dir, startup info */
		ok = rapi_buffer_write_u32(send, 0);
	ok = ok && rapi_buffer_write_optional_out(send, true, SYS_PROCESS_INFO_WIRE_SIZE);
	wstr_free(wapp);
	wstr_free(wcmd);
	if (!ok)
		return SYS_ERR_NOMEM;

	rapi_buffer_t *r;
	sys_status_t st = do_call(session, out_last_error, &r);
	if (st != SYS_OK)
		return st;

	bool launched;
	if ((st = read_last_error_and_bool(r, out_last_error, &launched)) != SYS_OK)
		return st;
	if (!launched)
		return SYS_ERR_DEVICE;

	uint8_t raw[SYS_PROCESS_INFO_WIRE_SIZE];
	uint32_t wire = 0;
	if ((st = read_optional_blob(r, raw, sizeof(raw), &wire)) != SYS_OK)
		return st;
	if (wire >= sizeof(raw)) {
		out->info_present = true;
		out->process_handle = le32_at(raw);
		out->thread_handle = le32_at(raw + 4);
		out->process_id = le32_at(raw + 8);
		out->thread_id = le32_at(raw + 12);
	}
	return SYS_OK;
}

int sys_process_release(rapi_session_t *session, sys_process_info_t *info)
{
	int failed = 0;
	if (!info)
		return 0;
	uint32_t handles[2] = { info->process_handle, info->thread_handle };
	for (int i = 0; i < 2; i++) {
		if (handles[i] != 0 && handles[i] != RAPI_INVALID_HANDLE && !rapi_op_close_handle(session, handles[i], NULL))
			failed++;
	}
	info->process_handle = 0;
	info->thread_handle = 0;
	return failed;
}

/* Shared body for the "request = some optional strings, reply = [last_error][BOOL]" ops. */
static sys_status_t finish_bool_call(rapi_session_t *session, uint32_t *out_last_error)
{
	rapi_buffer_t *r;
	sys_status_t st = do_call(session, out_last_error, &r);
	if (st != SYS_OK)
		return st;
	bool ok;
	if ((st = read_last_error_and_bool(r, out_last_error, &ok)) != SYS_OK)
		return st;
	return ok ? SYS_OK : SYS_ERR_DEVICE;
}

sys_status_t rapi_op_create_shortcut(rapi_session_t *session, const char *shortcut_utf8, const char *target_utf8,
	uint32_t *out_last_error)
{
	if (!shortcut_utf8 || !target_utf8 || !shortcut_utf8[0] || !target_utf8[0])
		return SYS_ERR_BAD_ARGS;
	set_le(out_last_error, 0);

	wchar16_t *wlink = NULL, *wtarget = NULL;
	if (!to_wide(shortcut_utf8, &wlink) || !to_wide(target_utf8, &wtarget)) {
		wstr_free(wlink);
		wstr_free(wtarget);
		return SYS_ERR_BAD_ARGS;
	}
	rapi_buffer_t *send = rapi_session_send_buffer(session);
	bool ok = rapi_session_begin_command(session, RAPI_OP_CREATE_SHORTCUT) &&
		  rapi_buffer_write_optional_string(send, wlink) &&
		  rapi_buffer_write_optional_string(send, wtarget);
	wstr_free(wlink);
	wstr_free(wtarget);
	if (!ok)
		return SYS_ERR_NOMEM;
	return finish_bool_call(session, out_last_error);
}

static sys_status_t path_op(rapi_session_t *session, uint32_t opcode, const char *path_utf8, uint32_t *out_last_error)
{
	if (!path_utf8 || !path_utf8[0])
		return SYS_ERR_BAD_ARGS;
	set_le(out_last_error, 0);

	wchar16_t *wpath = NULL;
	if (!to_wide(path_utf8, &wpath))
		return SYS_ERR_BAD_ARGS;
	bool ok = rapi_session_begin_command(session, opcode) &&
		  rapi_buffer_write_optional_string(rapi_session_send_buffer(session), wpath);
	wstr_free(wpath);
	if (!ok)
		return SYS_ERR_NOMEM;
	return finish_bool_call(session, out_last_error);
}

sys_status_t rapi_op_reg_copy_file(rapi_session_t *session, const char *device_path_utf8, uint32_t *out_last_error)
{
	return path_op(session, RAPI_OP_REG_COPY_FILE, device_path_utf8, out_last_error);
}

sys_status_t rapi_op_reg_restore_file(rapi_session_t *session, const char *device_path_utf8, uint32_t *out_last_error)
{
	return path_op(session, RAPI_OP_REG_RESTORE_FILE, device_path_utf8, out_last_error);
}

/* ---------------------------------------------------- clock probe (composite) */

static int64_t host_now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_REALTIME, &ts);
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

sys_status_t sys_probe_device_clock(rapi_session_t *session, sys_clock_probe_t *out, uint32_t *out_last_error)
{
	if (!out)
		return SYS_ERR_BAD_ARGS;
	memset(out, 0, sizeof(*out));
	set_le(out_last_error, 0);

	char *folder = NULL;
	sys_status_t st = rapi_op_get_special_folder_path(session, RAPI_CSIDL_PERSONAL, 260, &folder, out_last_error);
	if (st != SYS_OK)
		return st;

	size_t flen = strlen(folder);
	size_t plen = flen + sizeof(SYS_PROBE_FILE_NAME) + 2;
	char *path = malloc(plen);
	if (!path) {
		free(folder);
		return SYS_ERR_NOMEM;
	}
	snprintf(path, plen, "%s%s%s", folder, (flen > 0 && folder[flen - 1] == '\\') ? "" : "\\", SYS_PROBE_FILE_NAME);

	uint32_t le = 0;
	int64_t before = host_now_ms();
	rapi_handle_t h = rapi_op_create_file(session, path, RAPI_GENERIC_WRITE, RAPI_FILE_SHARE_READ, RAPI_CREATE_ALWAYS,
		RAPI_FILE_ATTRIBUTE_NORMAL, RAPI_INVALID_HANDLE, &le);
	if (h == RAPI_INVALID_HANDLE) {
		set_le(out_last_error, le);
		sr_error("clock probe: cannot create %s (last_error 0x%08x)", path, le);
		st = SYS_ERR_DEVICE;
		goto done;
	}
	rapi_op_close_handle(session, h, NULL);

	rapi_find_data_t fd;
	rapi_handle_t fh = rapi_op_find_first_file(session, path, &fd, &le);
	int64_t after = host_now_ms();
	if (fh == RAPI_INVALID_HANDLE) {
		set_le(out_last_error, le);
		st = SYS_ERR_DEVICE;
	} else {
		uint64_t ticks = ((uint64_t)fd.last_write_time_high << 32) | fd.last_write_time_low;
		rapi_find_data_free(&fd);
		rapi_op_find_close(session, fh, NULL);
		if (ticks < SYS_FILETIME_UNIX_EPOCH_100NS) {
			sr_error("clock probe: implausible last-write time 0x%016llx", (unsigned long long)ticks);
			st = SYS_ERR_MALFORMED;
		} else {
			out->device_filetime = ticks;
			out->device_unix_ms = (int64_t)((ticks - SYS_FILETIME_UNIX_EPOCH_100NS) / 10000ULL);
			out->host_before_ms = before;
			out->host_after_ms = after;
			out->skew_ms = out->device_unix_ms - (before + (after - before) / 2);
			out->probe_folder = folder;
			folder = NULL;
			st = SYS_OK;
		}
	}

	/* Always remove the probe file we created. */
	if (!rapi_op_delete_file(session, path, &le))
		sr_warning("clock probe: could not delete %s (last_error 0x%08x) — remove it by hand", path, le);

done:
	free(path);
	free(folder);
	return st;
}

/* ============================================================ danger ops */

sys_status_t rapi_op_kill_all_apps(rapi_session_t *session, uint32_t *out_last_error)
{
	set_le(out_last_error, 0);
	if (!rapi_session_begin_command(session, RAPI_OP_KILL_ALL_APPS))
		return SYS_ERR_NOMEM;
	return finish_bool_call(session, out_last_error);
}

sys_status_t rapi_op_sync_time_to_pc(rapi_session_t *session, uint64_t filetime_utc, uint32_t *out_last_error)
{
	set_le(out_last_error, 0);
	if (filetime_utc < SYS_FILETIME_UNIX_EPOCH_100NS)
		return SYS_ERR_BAD_ARGS;

	rapi_buffer_t *send = rapi_session_send_buffer(session);
	if (!rapi_session_begin_command(session, RAPI_OP_SYNC_TIME_TO_PC) ||
	    !rapi_buffer_write_filetime(send, (uint32_t)(filetime_utc & 0xffffffffu), (uint32_t)(filetime_utc >> 32)) ||
	    !rapi_buffer_write_u32(send, 0) ||
	    !rapi_buffer_write_u32(send, 10000))
		return SYS_ERR_NOMEM;

	rapi_buffer_t *r;
	sys_status_t st = do_call(session, out_last_error, &r);
	if (st != SYS_OK)
		return st;

	uint32_t last_error = 0;
	if (!rapi_buffer_read_u32(r, &last_error))
		return SYS_ERR_MALFORMED;
	set_le(out_last_error, last_error);
	return SYS_OK; /* the original forces its BOOL true: verify by reading the clock back */
}

sys_status_t rapi_op_set_memory_division(rapi_session_t *session, uint32_t storage_pages, uint32_t *out_code,
	uint32_t *out_last_error)
{
	if (out_code)
		*out_code = RAPI_SYSMEM_FAILED;
	set_le(out_last_error, 0);

	if (!rapi_session_begin_command(session, RAPI_OP_SET_MEMORY_DIVISION) ||
	    !rapi_buffer_write_u32(rapi_session_send_buffer(session), storage_pages))
		return SYS_ERR_NOMEM;

	rapi_buffer_t *r;
	sys_status_t st = do_call(session, out_last_error, &r);
	if (st != SYS_OK)
		return st;

	uint32_t last_error = 0, code = 0;
	if (!rapi_buffer_read_u32(r, &last_error) || !rapi_buffer_read_u32(r, &code))
		return SYS_ERR_MALFORMED;
	set_le(out_last_error, last_error);
	if (out_code)
		*out_code = code;
	return code <= RAPI_SYSMEM_REBOOTPENDING ? SYS_OK : SYS_ERR_DEVICE;
}

sys_status_t rapi_op_process_config(rapi_session_t *session, const char *xml_utf8, uint32_t flags,
	int32_t *out_hresult, char **out_reply_utf8)
{
	if (!xml_utf8)
		return SYS_ERR_BAD_ARGS;
	if (out_hresult)
		*out_hresult = 0;
	if (out_reply_utf8)
		*out_reply_utf8 = NULL;

	wchar16_t *wxml = NULL;
	if (!to_wide(xml_utf8, &wxml))
		return SYS_ERR_BAD_ARGS;
	rapi_buffer_t *send = rapi_session_send_buffer(session);
	bool ok = rapi_session_begin_command(session, RAPI_OP_PROCESS_CONFIG) &&
		  rapi_buffer_write_optional_string(send, wxml) &&
		  rapi_buffer_write_u32(send, flags);
	wstr_free(wxml);
	if (!ok)
		return SYS_ERR_NOMEM;

	uint32_t proto_err = 0;
	rapi_buffer_t *r;
	sys_status_t st = do_call(session, &proto_err, &r);
	if (st == SYS_ERR_PROTOCOL && out_hresult)
		*out_hresult = (int32_t)proto_err;
	if (st != SYS_OK)
		return st;

	uint32_t hresult = 0;
	if (!rapi_buffer_read_u32(r, &hresult)) /* the HRESULT comes first: no last_error on this reply */
		return SYS_ERR_MALFORMED;
	if (out_hresult)
		*out_hresult = (int32_t)hresult;

	/* The reply block is parsed best-effort even after a FAILED HRESULT (it may carry error metadata). */
	uint32_t has_reply = 0;
	if (rapi_buffer_remaining(r) >= 4 && rapi_buffer_read_u32(r, &has_reply) && has_reply) {
		uint32_t size = 0, dummy = 0;
		if (!rapi_buffer_read_u32(r, &size) || !rapi_buffer_read_u32(r, &dummy))
			return SYS_ERR_MALFORMED;
		if (size > SYS_CONFIG_REPLY_MAX_BYTES || size > rapi_buffer_remaining(r)) {
			sr_error("CeProcessConfig: reply of %u bytes is implausible or exceeds the %zu received", size,
				rapi_buffer_remaining(r));
			return SYS_ERR_MALFORMED;
		}
		if (size > 0) {
			uint8_t *raw = malloc(size);
			if (!raw)
				return SYS_ERR_NOMEM;
			if (!rapi_buffer_read_bytes(r, raw, size)) {
				free(raw);
				return SYS_ERR_MALFORMED;
			}
			char *text = wide_bytes_to_utf8(raw, size / 2);
			free(raw);
			if (!text)
				return SYS_ERR_NOMEM;
			if (out_reply_utf8)
				*out_reply_utf8 = text;
			else
				free(text);
		}
	}
	return ((int32_t)hresult < 0) ? SYS_ERR_DEVICE : SYS_OK;
}

sys_status_t rapi_op_start_replication(rapi_session_t *session, uint32_t *out_result)
{
	if (out_result)
		*out_result = 0;
	if (!rapi_session_begin_command(session, RAPI_OP_START_REPLICATION))
		return SYS_ERR_NOMEM;

	rapi_buffer_t *r;
	sys_status_t st = do_call(session, out_result, &r); /* a protocol failure reports its HRESULT here */
	if (st != SYS_OK)
		return st;

	uint32_t result = 0;
	if (!rapi_buffer_read_u32(r, &result)) /* no last_error on this reply */
		return SYS_ERR_MALFORMED;
	if (out_result)
		*out_result = result;
	if ((int32_t)result >= 0)
		return SYS_OK;
	if (result == SYS_E_FAIL)
		sr_warning("CeStartReplication: no \"ReplLog\" window on the device (repllog.exe is not running)");
	return SYS_ERR_DEVICE;
}

sys_status_t sys_request_replication(rapi_session_t *session, bool launch_repllog_if_missing, int wait_seconds,
	uint32_t *out_result, uint32_t *out_last_error)
{
	uint32_t result = 0;
	set_le(out_last_error, 0);
	sys_status_t st = rapi_op_start_replication(session, &result);
	if (out_result)
		*out_result = result;
	if (st == SYS_OK || st != SYS_ERR_DEVICE || result != SYS_E_FAIL || !launch_repllog_if_missing)
		return st;

	sys_process_info_t info;
	uint32_t le = 0;
	st = rapi_op_create_process(session, "\\Windows\\repllog.exe", "/remote", &info, &le);
	if (st != SYS_OK) {
		set_le(out_last_error, le);
		return st;
	}
	sys_process_release(session, &info);

	for (int i = 0; i < wait_seconds * 2; i++) {
		struct timespec pause = { .tv_sec = 0, .tv_nsec = 500 * 1000 * 1000 };
		nanosleep(&pause, NULL);
		st = rapi_op_start_replication(session, &result);
		if (out_result)
			*out_result = result;
		if (st == SYS_OK)
			return SYS_OK;
		if (st != SYS_ERR_DEVICE || result != SYS_E_FAIL)
			return st;
	}
	return SYS_ERR_DEVICE;
}
