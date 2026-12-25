/* SPDX-License-Identifier: MIT */
/* device_api_system.c -- device.info and device.system.* (see device_api.h). */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "../rapi/ops/version_ops.h"
#include "device_api_internal.h"

#include <string.h>
#include <sys/timex.h>
#include <time.h>

/* One part of a report that could not be read: {"part": ..., "error": ...}. */
static void unavailable(sjson_out_t *list, const char *part, const char *why, uint32_t code)
{
	sjson_object_begin(list);
	sjson_kv_string(list, "part", part);
	sjson_kv_string(list, "error", why);
	sjson_kv_uint(list, "device_error", code);
	sjson_object_end(list);
}

static void finish_unavailable(sjson_out_t *out, sjson_out_t *list)
{
	sjson_array_end(list);
	sjson_key(out, "unavailable");
	const char *text = sjson_out_text(list);
	sjson_raw(out, text ? text : "[]");
	sjson_out_free(list);
}

static const char *architecture(uint16_t a)
{
	switch (a) {
	case 0: return "x86";
	case 1: return "MIPS";
	case 4: return "SH";
	case 5: return "ARM";
	default: return NULL;
	}
}

static bool run_info(dev_call_t *c, sjson_out_t *out, syncd_api_error_t *err)
{
	rapi_version_info_t v;
	memset(&v, 0, sizeof(v));
	uint32_t code = 0;
	if (!rapi_op_get_version_ex(c->rapi, &v, &code))
		return dev_fail_win32(err, "reading the operating system version", code);
	sjson_out_t list;
	sjson_out_init(&list);
	sjson_array_begin(&list);
	sjson_object_begin(out);
	sjson_kv_string(out, "device", c->device);
	sjson_key(out, "os");
	sjson_object_begin(out);
	sjson_kv_string(out, "platform", v.platform_id == RAPI_VER_PLATFORM_WIN32_CE ? "Windows CE" : NULL);
	sjson_kv_uint(out, "major", v.major_version);
	sjson_kv_uint(out, "minor", v.minor_version);
	sjson_kv_uint(out, "build", v.build_number);
	dev_text_or_null(out, "description", v.csd_version);
	sjson_object_end(out);
	rapi_version_info_free(&v);

	sjson_key(out, "processor");
	sys_system_info_t s;
	sys_status_t st = rapi_op_get_system_info(c->rapi, &s, &code);
	if (st == SYS_OK) {
		sjson_object_begin(out);
		sjson_kv_string(out, "architecture", architecture(s.processor_architecture));
		sjson_kv_uint(out, "architecture_code", s.processor_architecture);
		sjson_kv_uint(out, "type", s.processor_type);
		sjson_kv_uint(out, "level", s.processor_level);
		sjson_kv_uint(out, "revision", s.processor_revision);
		sjson_kv_uint(out, "count", s.num_processors);
		sjson_kv_uint(out, "page_size", s.page_size);
		sjson_object_end(out);
	} else {
		sjson_null(out);
		unavailable(&list, "processor", sys_status_str(st), code);
	}
	finish_unavailable(out, &list);
	sjson_object_end(out);
	return st != SYS_ERR_IO || dev_fail(err, "connection_lost", "the connection to the device was lost");
}

static void percent(sjson_out_t *o, const char *key, uint8_t v)
{
	sjson_key(o, key);
	if (v <= 100)
		sjson_uint(o, v);
	else
		sjson_null(o);
}

static void seconds(sjson_out_t *o, const char *key, uint32_t v)
{
	sjson_key(o, key);
	if (v != RAPI_BATTERY_LIFE_UNKNOWN)
		sjson_uint(o, v);
	else
		sjson_null(o);
}

static const char *battery_state(uint8_t flag)
{
	if (flag == RAPI_BATTERY_FLAG_UNKNOWN)
		return "unknown";
	return flag & RAPI_BATTERY_FLAG_NO_BATTERY ? "none" : flag & RAPI_BATTERY_FLAG_CHARGING ? "charging" :
		flag & RAPI_BATTERY_FLAG_CRITICAL ? "critical" : flag & RAPI_BATTERY_FLAG_LOW ? "low" :
		flag & RAPI_BATTERY_FLAG_HIGH ? "high" : "unknown";
}

static bool run_system_info(dev_call_t *c, sjson_out_t *out, syncd_api_error_t *err)
{
	sjson_out_t list;
	sjson_out_init(&list);
	sjson_array_begin(&list);
	uint32_t code = 0;
	int got = 0;
	sjson_object_begin(out);
	sjson_kv_string(out, "device", c->device);

	sys_store_info_t store;
	sys_status_t st = rapi_op_get_store_information(c->rapi, &store, &code);
	sjson_key(out, "storage"); /* the object store: bytes */
	if (st == SYS_OK) {
		got++;
		sjson_object_begin(out);
		sjson_kv_uint(out, "total", store.store_size);
		sjson_kv_uint(out, "free", store.free_size);
		sjson_object_end(out);
	} else {
		sjson_null(out);
		unavailable(&list, "storage", sys_status_str(st), code);
	}

	sys_memory_division_t mem;
	code = 0;
	if (st != SYS_ERR_IO)
		st = rapi_op_get_memory_division(c->rapi, &mem, &code);
	sjson_key(out, "memory"); /* how RAM is divided between storage and programs: bytes */
	if (st == SYS_OK) {
		got++;
		sjson_object_begin(out);
		sjson_kv_uint(out, "storage", (uint64_t)mem.storage_pages * mem.page_size);
		sjson_kv_uint(out, "programs", (uint64_t)mem.ram_pages * mem.page_size);
		sjson_kv_uint(out, "page_size", mem.page_size);
		sjson_object_end(out);
	} else {
		sjson_null(out);
		unavailable(&list, "memory", sys_status_str(st), code);
	}

	sys_power_status_t p;
	code = 0;
	if (st != SYS_ERR_IO)
		st = rapi_op_get_power_status(c->rapi, true, &p, &code);
	sjson_key(out, "power");
	if (st == SYS_OK) {
		got++;
		sjson_object_begin(out);
		sjson_kv_string(out, "ac_line", p.ac_line_status == RAPI_AC_LINE_ONLINE ? "online" :
			p.ac_line_status == RAPI_AC_LINE_OFFLINE ? "offline" :
			p.ac_line_status == RAPI_AC_LINE_BACKUP_POWER ? "backup" : "unknown");
		sjson_key(out, "battery");
		sjson_object_begin(out);
		sjson_kv_string(out, "state", battery_state(p.battery_flag));
		percent(out, "percent", p.battery_life_percent);
		seconds(out, "seconds_left", p.battery_life_time);
		sjson_object_end(out);
		sjson_key(out, "backup_battery");
		sjson_object_begin(out);
		sjson_kv_string(out, "state", battery_state(p.backup_battery_flag));
		percent(out, "percent", p.backup_battery_life_percent);
		sjson_object_end(out);
		sjson_object_end(out);
	} else {
		sjson_null(out);
		unavailable(&list, "power", sys_status_str(st), code);
	}
	finish_unavailable(out, &list);
	sjson_object_end(out);
	if (st == SYS_ERR_IO)
		return dev_fail(err, "connection_lost", "the connection to the device was lost");
	return got > 0 || dev_fail(err, "device_error", "the device answered none of the system information calls");
}

/* ---------------- clock ---------------- */

static void write_ms(sjson_out_t *o, const char *key, int64_t ms)
{
	uint64_t ticks = (uint64_t)(ms * 10000 + (int64_t)SYS_FILETIME_UNIX_EPOCH_100NS);
	dev_filetime(o, key, (uint32_t)ticks, (uint32_t)(ticks >> 32));
}

static void write_clock(sjson_out_t *o, const sys_clock_probe_t *p)
{
	sjson_object_begin(o);
	write_ms(o, "device_time", p->device_unix_ms);
	write_ms(o, "host_time", (p->host_before_ms + p->host_after_ms) / 2);
	sjson_kv_int(o, "skew_ms", p->skew_ms); /* device minus host */
	sjson_kv_int(o, "accuracy_ms", p->host_after_ms - p->host_before_ms);
	sjson_object_end(o);
}

static bool run_clock(dev_call_t *c, sjson_out_t *out, syncd_api_error_t *err)
{
	sys_clock_probe_t p;
	uint32_t code = 0;
	if (!dev_commit(c, err))
		return false;
	sys_status_t st = sys_probe_device_clock(c->rapi, &p, &code);
	if (st != SYS_OK)
		return dev_fail_sys(err, "reading the device clock", st, code);
	sjson_object_begin(out);
	sjson_key(out, "clock");
	write_clock(out, &p);
	sjson_object_end(out);
	sys_clock_probe_free(&p);
	return true;
}

static bool host_clock_synchronised(void)
{
	struct timex tx;
	memset(&tx, 0, sizeof(tx));
	int rc = adjtimex(&tx);
	return rc >= 0 && rc != TIME_ERROR && !(tx.status & STA_UNSYNC);
}

static bool parse_set_clock(const sjson_value_t *params, dev_args_t *a, syncd_api_error_t *err)
{
	/* "force": set it even though this host's own clock is not synchronized */
	return dev_param_bool(params, "force", &a->overwrite, err);
}

static bool run_set_clock(dev_call_t *c, sjson_out_t *out, syncd_api_error_t *err)
{
	if (!c->a.overwrite && !host_clock_synchronised())
		return dev_fail(err, "host_clock_unsynchronized", "this host's clock is not synchronized (NTP), so it is no "
			"better than the device's; pass 'force' to set the device clock from it anyway");
	if (!dev_commit(c, err))
		return false;
	sys_clock_probe_t before, after;
	uint32_t code = 0;
	sys_status_t st = sys_probe_device_clock(c->rapi, &before, &code);
	if (st != SYS_OK)
		return dev_fail_sys(err, "reading the device clock", st, code);
	struct timespec now;
	clock_gettime(CLOCK_REALTIME, &now);
	st = rapi_op_sync_time_to_pc(c->rapi, sys_filetime_from_unix(now.tv_sec) + (uint64_t)now.tv_nsec / 100, &code);
	if (st == SYS_OK)
		st = sys_probe_device_clock(c->rapi, &after, &code);
	if (st != SYS_OK) {
		sys_clock_probe_free(&before);
		return dev_fail_sys(err, "setting the device clock", st, code);
	}
	/* the call itself reports nothing useful: only the read-back counts */
	int64_t slack = 5000 + (after.host_after_ms - after.host_before_ms);
	bool ok = after.skew_ms <= slack && after.skew_ms >= -slack;
	if (ok) {
		sjson_object_begin(out);
		sjson_key(out, "before");
		write_clock(out, &before);
		sjson_key(out, "after");
		write_clock(out, &after);
		sjson_object_end(out);
	} else {
		dev_fail(err, "verify_failed", "the device clock is still %lld ms away from this host's after setting it",
			(long long)after.skew_ms);
	}
	sys_clock_probe_free(&before);
	sys_clock_probe_free(&after);
	return ok;
}

const dev_method_t dev_system_methods[] = {
	{"device.info", API_ROLE_READER, false, false, NULL, run_info, "Operating system version and processor, from the device"},
	{"device.system.info", API_ROLE_READER, false, false, NULL, run_system_info, "Storage, memory division and battery"},
	{"device.system.clock", API_ROLE_USER, true, false, NULL, run_clock,
		"Device time and its difference from the host (creates and deletes a probe file)"},
	{"device.system.set_clock", API_ROLE_ADMIN, true, false, parse_set_clock, run_set_clock,
		"Set the device clock from this host's and check it"},
	{NULL, API_ROLE_ADMIN, false, false, NULL, NULL, NULL},
};
