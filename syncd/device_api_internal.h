/* SPDX-License-Identifier: MIT */
/* device_api_internal.h -- shared by the device_api*.c files only. */
#ifndef SYNCD_DEVICE_API_INTERNAL_H
#define SYNCD_DEVICE_API_INTERNAL_H

#include "../api/api_core.h"
#include "../api/sjson.h"
#include "../rapi/ops/cedb_ops.h"
#include "../rapi/ops/registry_ops.h"
#include "../rapi/ops/system_ops.h"
#include "../rapi/session/rapi_session.h"
#include "operations.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

#define DEV_PATH_MAX_UNITS 259u /* MAX_PATH without the NUL */

/* The checked parameters of one call; each method fills in what it uses. */
typedef struct {
	char *path;            /* a device path, or the registry key below `hive` ("" = the hive itself) */
	char *name;            /* value name, database name, computer name */
	rapi_hkey_t hive;
	uint32_t database_oid; /* 0 = by name */
	uint32_t record_oid;
	uint32_t after;        /* record cursor */
	uint64_t offset;
	uint64_t length;
	bool have_length;
	uint32_t limit;
	bool overwrite, directory, create, key;
	uint32_t type;         /* registry value type */
	uint8_t *data;
	size_t data_length;
	cedb_write_prop_t *props;
	uint16_t prop_count;
	int slot;
	uint32_t partner_id;
	bool have_streams;
	bool stream[8];
	char target[300];      /* shown in the operation object */
} dev_args_t;

struct dev_method;
typedef struct {
	const struct dev_method *method;
	operation_t *op;
	rapi_session_t *rapi;
	char device[128];
	char session_id[128];
	dev_args_t a;
} dev_call_t;

typedef bool (*dev_parse_fn)(const sjson_value_t *params, dev_args_t *a, syncd_api_error_t *err);
typedef bool (*dev_run_fn)(dev_call_t *c, sjson_out_t *out, syncd_api_error_t *err);

typedef struct dev_method {
	const char *name;
	api_role_t role;
	bool write;       /* needs [api] device_writes */
	bool cancellable; /* polls operation_cancelled() */
	dev_parse_fn parse;
	dev_run_fn run;
	const char *summary;
} dev_method_t;

extern const dev_method_t dev_file_methods[], dev_registry_methods[], dev_database_methods[], dev_system_methods[],
	dev_partnership_methods[], dev_companion_methods[]; /* each ends with name NULL */

const char *dev_profile_dir(void);

/* ---- errors. All return false. ---- */
bool dev_fail(syncd_api_error_t *err, const char *name, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
bool dev_bad(syncd_api_error_t *err, const char *fmt, ...) __attribute__((format(printf, 2, 3))); /* invalid_params */
/* A Win32 error the device reported (0 = it gave none, or the connection failed). */
bool dev_fail_win32(syncd_api_error_t *err, const char *doing, uint32_t code);
bool dev_fail_reg(syncd_api_error_t *err, const char *doing, reg_status_t st, const reg_detail_t *d);
bool dev_fail_cedb(syncd_api_error_t *err, const char *doing, cedb_status_t st, uint32_t code);
bool dev_fail_sys(syncd_api_error_t *err, const char *doing, sys_status_t st, uint32_t code);
/* true (and err set) when a cancel request is waiting */
bool dev_cancelled(dev_call_t *c, syncd_api_error_t *err);
/* Point of no return; false (and err set) when a cancel request got in first. */
bool dev_commit(dev_call_t *c, syncd_api_error_t *err);

/* ---- parameters ---- */
/* Missing (or null) leaves *out alone and returns true; anything but an
 * integer in range fails. */
bool dev_param_uint(const sjson_value_t *params, const char *key, uint64_t min, uint64_t max, uint64_t *out,
	syncd_api_error_t *err);
bool dev_param_bool(const sjson_value_t *params, const char *key, bool *out, syncd_api_error_t *err);
/* "path": made absolute with backslashes. */
bool dev_param_path(const sjson_value_t *params, dev_args_t *a, syncd_api_error_t *err);
/* "data": base64. */
bool dev_param_data(const sjson_value_t *params, dev_args_t *a, syncd_api_error_t *err);
size_t dev_utf16_units(const char *utf8);

/* ---- output ---- */
/* FILETIME as "2026-12-24T18:00:00Z"; null for 0 and for values no calendar holds. */
void dev_filetime(sjson_out_t *o, const char *key, uint32_t lo, uint32_t hi);
void dev_text_or_null(sjson_out_t *o, const char *key, const char *text);
void dev_base64(sjson_out_t *o, const char *key, const uint8_t *data, size_t length);
/* "next": value, or null */
void dev_next(sjson_out_t *o, bool more, uint64_t value);

#endif
