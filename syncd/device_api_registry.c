/* SPDX-License-Identifier: MIT */
/* device_api_registry.c -- device.registry.* (see device_api.h). */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "../support/wstr.h"
#include "device_api_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define LIST_DEFAULT 500
#define LIST_MAX 2000
#define LIST_VALUE_MAX (16u * 1024)  /* larger data is left out of a listing */
#define GET_INLINE_MAX (256u * 1024) /* larger data goes to operation.read */
#define KEY_PATH_MAX_UNITS 1024u

static const struct {
	const char *shortname, *longname;
	rapi_hkey_t key;
} g_hives[] = {
	{"HKCR", "HKEY_CLASSES_ROOT", RAPI_HKEY_CLASSES_ROOT},
	{"HKCU", "HKEY_CURRENT_USER", RAPI_HKEY_CURRENT_USER},
	{"HKLM", "HKEY_LOCAL_MACHINE", RAPI_HKEY_LOCAL_MACHINE},
	{"HKU", "HKEY_USERS", RAPI_HKEY_USERS},
};
#define HIVES (sizeof(g_hives) / sizeof(g_hives[0]))

static const char *const g_types[] = {"none", "sz", "expand_sz", "binary", "dword", "dword_big_endian", "link", "multi_sz"};
#define TYPES (sizeof(g_types) / sizeof(g_types[0]))

/* ---------------- parameters ---------------- */

static bool has_control(const char *s)
{
	for (; *s; s++)
		if ((unsigned char)*s < 0x20)
			return true;
	return false;
}

static bool parse_key(const sjson_value_t *params, dev_args_t *a, syncd_api_error_t *err)
{
	const char *text = sjson_get_string(params, "path", NULL);
	if (!text || !*text)
		return dev_bad(err, "'path' is required: a key such as HKLM\\Software\\Microsoft");
	size_t n = strcspn(text, "\\");
	const char *hive = NULL;
	for (size_t i = 0; i < HIVES; i++)
		if ((strlen(g_hives[i].shortname) == n && strncasecmp(text, g_hives[i].shortname, n) == 0) ||
			(strlen(g_hives[i].longname) == n && strncasecmp(text, g_hives[i].longname, n) == 0)) {
			a->hive = g_hives[i].key;
			hive = g_hives[i].shortname;
		}
	if (!hive)
		return dev_bad(err, "'path' must start with HKCR, HKCU, HKLM or HKU (or the long name)");
	const char *sub = text + n;
	if (*sub == '\\')
		sub++;
	size_t len = strlen(sub);
	if (len && sub[len - 1] == '\\')
		len--;
	if (dev_utf16_units(sub) > KEY_PATH_MAX_UNITS || has_control(sub) || strstr(sub, "\\\\") || sub[0] == '\\')
		return dev_bad(err, "'path' has an empty component or a control character, or is too long");
	a->path = strndup(sub, len);
	if (!a->path)
		return dev_fail(err, "internal_error", "out of memory");
	snprintf(a->target, sizeof(a->target), "%s%s%.280s", hive, len ? "\\" : "", a->path);
	return true;
}

/* "name": the value; "" is the key's default value. */
static bool parse_name(const sjson_value_t *params, dev_args_t *a, bool required, syncd_api_error_t *err)
{
	const char *name = sjson_get_string(params, "name", NULL);
	if (!name)
		return !required || dev_bad(err, "'name' is required (\"\" is the key's default value)");
	if (dev_utf16_units(name) >= RAPI_REG_NAME_MAX_UNITS || has_control(name))
		return dev_bad(err, "'name' is too long or has a control character");
	a->name = strdup(name);
	return a->name || dev_fail(err, "internal_error", "out of memory");
}

static bool parse_list(const sjson_value_t *params, dev_args_t *a, syncd_api_error_t *err)
{
	uint64_t limit = LIST_DEFAULT;
	if (!parse_key(params, a, err) || !dev_param_uint(params, "limit", 1, LIST_MAX, &limit, err) ||
		!dev_param_uint(params, "offset", 0, UINT32_MAX, &a->offset, err))
		return false;
	a->limit = (uint32_t)limit;
	return true;
}

static bool parse_get(const sjson_value_t *params, dev_args_t *a, syncd_api_error_t *err)
{
	return parse_key(params, a, err) && parse_name(params, a, true, err);
}

/* `len` by pointer: the encoder that sets it is called in the same argument list. */
static bool take(reg_status_t st, dev_args_t *a, const uint32_t *len, syncd_api_error_t *err)
{
	a->data_length = *len;
	return st == REG_OK || dev_bad(err, "'value' cannot be stored: %s", reg_status_str(st));
}

static bool parse_set(const sjson_value_t *params, dev_args_t *a, syncd_api_error_t *err)
{
	if (!parse_get(params, a, err) || !dev_param_bool(params, "create", &a->create, err))
		return false;
	if (!a->path[0])
		return dev_bad(err, "'path' must name a key below the hive");
	const char *type = sjson_get_string(params, "type", NULL);
	size_t t = 0;
	while (type && t < TYPES && strcasecmp(type, g_types[t]) != 0)
		t++;
	if (!type || t == TYPES || t == RAPI_REG_NONE || t == RAPI_REG_LINK)
		return dev_bad(err, "'type' must be sz, expand_sz, multi_sz, dword, dword_big_endian or binary");
	a->type = (uint32_t)t;
	const sjson_value_t *v = sjson_get(params, "value");
	uint32_t len = 0;
	switch (a->type) {
	case RAPI_REG_BINARY:
		return dev_param_data(params, a, err);
	case RAPI_REG_SZ:
	case RAPI_REG_EXPAND_SZ:
		if (!v || v->type != SJSON_STRING)
			return dev_bad(err, "'value' must be a string for type %s", type);
		return take(reg_encode_sz(v->string, &a->data, &len), a, &len, err);
	case RAPI_REG_MULTI_SZ: {
		size_t n = v && v->type == SJSON_ARRAY ? sjson_array_length(v) : 0, i = 0;
		if (!v || v->type != SJSON_ARRAY)
			return dev_bad(err, "'value' must be an array of strings for type multi_sz");
		const char **list = calloc(n + 1, sizeof(*list));
		if (!list)
			return dev_fail(err, "internal_error", "out of memory");
		bool strings = true;
		for (const sjson_value_t *e = v->first_child; e; e = e->next) {
			strings = strings && e->type == SJSON_STRING;
			list[i++] = e->string;
		}
		bool ok = strings ? take(reg_encode_multi_sz(list, n, &a->data, &len), a, &len, err) :
			dev_bad(err, "'value' must be an array of strings for type multi_sz");
		free(list);
		return ok;
	}
	default: { /* the two dwords */
		if (!v || v->type != SJSON_NUMBER || !v->is_integer || v->integer < 0 || v->integer > UINT32_MAX)
			return dev_bad(err, "'value' must be an integer from 0 to 4294967295 for type %s", type);
		uint32_t d = (uint32_t)v->integer;
		a->data = malloc(4);
		if (!a->data)
			return dev_fail(err, "internal_error", "out of memory");
		for (int i = 0; i < 4; i++)
			a->data[a->type == RAPI_REG_DWORD ? i : 3 - i] = (uint8_t)(d >> (8 * i));
		a->data_length = 4;
		return true;
	}
	}
}

static bool parse_delete(const sjson_value_t *params, dev_args_t *a, syncd_api_error_t *err)
{
	if (!parse_key(params, a, err) || !parse_name(params, a, false, err) || !dev_param_bool(params, "key", &a->key, err))
		return false;
	if (!a->path[0])
		return dev_bad(err, "'path' must name a key below the hive");
	if (!a->name == !a->key)
		return dev_bad(err, "pass either 'name' to delete one value, or 'key': true to delete the whole key");
	return true;
}

/* ---------------- output ---------------- */

/* Writes "value" (decoded) or "data" (base64); false = the bytes do not decode as the type says. */
static bool write_decoded(sjson_out_t *o, const reg_value_t *v)
{
	switch (v->type) {
	case RAPI_REG_SZ:
	case RAPI_REG_EXPAND_SZ:
		if (v->byte_len && !v->str)
			return false;
		sjson_kv_string(o, "value", v->str ? v->str : "");
		return true;
	case RAPI_REG_DWORD:
	case RAPI_REG_DWORD_BIG_ENDIAN:
		if (v->byte_len != 4)
			return false;
		sjson_kv_uint(o, "value", v->dword);
		return true;
	case RAPI_REG_MULTI_SZ: {
		if (v->byte_len % 2)
			return false;
		size_t units = v->byte_len / 2;
		wchar16_t *w = calloc(units + 1, sizeof(*w)); /* wstr_to_utf8 takes little-endian units, as sent */
		if (!w)
			return false;
		if (units)
			memcpy(w, v->bytes, units * 2);
		sjson_key(o, "value");
		sjson_array_begin(o);
		for (size_t i = 0; i < units && w[i];) {
			size_t n = 0;
			while (i + n < units && w[i + n])
				n++;
			char *s = wstr_to_utf8(w + i, n);
			sjson_string(o, s);
			free(s);
			i += n + 1;
		}
		sjson_array_end(o);
		free(w);
		return true;
	}
	default:
		return false;
	}
}

static void write_value(sjson_out_t *o, const char *name, const reg_value_t *v, uint32_t max)
{
	sjson_object_begin(o);
	sjson_kv_string(o, "name", name ? name : "");
	sjson_kv_string(o, "type", v->type < TYPES ? g_types[v->type] : "unknown");
	sjson_kv_uint(o, "type_code", v->type);
	sjson_kv_uint(o, "size", v->byte_len);
	if (v->byte_len > max)
		sjson_kv_bool(o, "omitted", true);
	else if (!write_decoded(o, v))
		dev_base64(o, "data", v->bytes, v->byte_len);
	sjson_object_end(o);
}

/* ---------------- device side ---------------- */

/*
 * CE 3.0 on the Jornada 720 answers 87 (invalid parameter), not 2, for a value that is not there
 * (seen 2026-12-18) and for opening a key that is not there (seen 2026-12-24). Deleting a missing
 * value is assumed to do the same. Paths and names are checked before they are sent, so here 87
 * means "missing".
 */
static bool missing_as_87(reg_status_t st, const reg_detail_t *d)
{
	return st == REG_ERR_DEVICE && d->status == 87;
}

static bool open_key(dev_call_t *c, rapi_hkey_t *key, syncd_api_error_t *err)
{
	reg_detail_t d = {0};
	if (!c->a.path[0]) {
		*key = c->a.hive;
		return true;
	}
	reg_status_t st = rapi_op_reg_open_key(c->rapi, c->a.hive, c->a.path, key, &d);
	if (missing_as_87(st, &d))
		return dev_fail(err, "not_found", "there is no such key (device error 87)");
	return st == REG_OK || dev_fail_reg(err, "opening the key", st, &d);
}

static void close_key(dev_call_t *c, rapi_hkey_t key)
{
	if (key != c->a.hive)
		rapi_op_reg_close_key(c->rapi, key, NULL);
}

static const char *value_name(const dev_args_t *a)
{
	return a->name && a->name[0] ? a->name : NULL; /* NULL = the default value */
}

/* Entries are numbered subkeys first, then values. */
static bool run_list(dev_call_t *c, sjson_out_t *out, syncd_api_error_t *err)
{
	rapi_hkey_t key;
	if (!open_key(c, &key, err))
		return false;
	reg_keyinfo_t info;
	reg_detail_t d = {0};
	reg_status_t st = rapi_op_reg_query_info(c->rapi, key, &info, &d);
	if (st != REG_OK) {
		close_key(c, key);
		return dev_fail_reg(err, "reading the key", st, &d);
	}
	uint64_t total = (uint64_t)info.subkey_count + info.value_count, i = c->a.offset;
	sjson_out_t keys, values;
	sjson_out_init(&keys);
	sjson_out_init(&values);
	sjson_array_begin(&keys);
	sjson_array_begin(&values);
	bool ok = true;
	for (uint32_t n = 0; ok && i < total && n < c->a.limit && keys.len + values.len < OPERATION_RESULT_SOFT_MAX; n++, i++) {
		if (dev_cancelled(c, err)) {
			ok = false;
			break;
		}
		char *name = NULL;
		if (i < info.subkey_count) {
			st = rapi_op_reg_enum_key(c->rapi, key, (uint32_t)i, &name, NULL, NULL, &d);
			if (st == REG_OK) {
				sjson_object_begin(&keys);
				sjson_kv_string(&keys, "name", name);
				/* CE keeps no last-write time for keys: what comes back in that field is not a date. */
				sjson_key(&keys, "modified");
				sjson_null(&keys);
				sjson_object_end(&keys);
			}
		} else {
			reg_value_t v;
			memset(&v, 0, sizeof(v));
			st = rapi_op_reg_enum_value(c->rapi, key, (uint32_t)(i - info.subkey_count), &name, &v, &d);
			if (st == REG_OK)
				write_value(&values, name, &v, LIST_VALUE_MAX);
			reg_value_free(&v);
		}
		free(name);
		if (st == REG_END) /* something was deleted meanwhile */
			continue;
		if (st != REG_OK)
			ok = dev_fail_reg(err, "listing the key", st, &d);
		operation_progress(c->op, "list", i + 1, total);
	}
	close_key(c, key);
	sjson_array_end(&keys);
	sjson_array_end(&values);
	const char *k = sjson_out_text(&keys), *v = sjson_out_text(&values);
	if (ok && (!k || !v))
		ok = dev_fail(err, "internal_error", "out of memory");
	if (ok) {
		sjson_object_begin(out);
		sjson_kv_string(out, "path", c->a.target);
		sjson_kv_uint(out, "subkey_count", info.subkey_count);
		sjson_kv_uint(out, "value_count", info.value_count);
		sjson_key(out, "subkeys");
		sjson_raw(out, k);
		sjson_key(out, "values");
		sjson_raw(out, v);
		dev_next(out, i < total, i);
		sjson_object_end(out);
	}
	sjson_out_free(&keys);
	sjson_out_free(&values);
	return ok;
}

static bool run_get(dev_call_t *c, sjson_out_t *out, syncd_api_error_t *err)
{
	rapi_hkey_t key;
	if (!open_key(c, &key, err))
		return false;
	reg_value_t v;
	reg_detail_t d = {0};
	memset(&v, 0, sizeof(v));
	reg_status_t st = rapi_op_reg_query_value(c->rapi, key, value_name(&c->a), &v, &d);
	close_key(c, key);
	if (missing_as_87(st, &d))
		return dev_fail(err, "not_found", "the key has no such value (device error 87)");
	if (st != REG_OK)
		return dev_fail_reg(err, "reading the value", st, &d);
	sjson_object_begin(out);
	sjson_kv_string(out, "path", c->a.target);
	sjson_key(out, "value");
	write_value(out, c->a.name, &v, GET_INLINE_MAX);
	sjson_object_end(out);
	if (v.byte_len > GET_INLINE_MAX) { /* the raw bytes, through operation.read */
		operation_set_output(c->op, v.bytes, v.byte_len);
		v.bytes = NULL;
		v.byte_len = 0;
	}
	reg_value_free(&v);
	return true;
}

static bool run_set(dev_call_t *c, sjson_out_t *out, syncd_api_error_t *err)
{
	rapi_hkey_t key;
	reg_detail_t d = {0};
	uint32_t disposition = RAPI_REG_OPENED_EXISTING_KEY;
	if (!dev_commit(c, err))
		return false;
	if (c->a.create) {
		reg_status_t st = rapi_op_reg_create_key(c->rapi, c->a.hive, c->a.path, NULL, &key, &disposition, &d);
		if (st != REG_OK)
			return dev_fail_reg(err, "creating the key", st, &d);
	} else if (!open_key(c, &key, err)) {
		return false;
	}
	reg_verify_result_t verify = REG_VERIFY_NOT_RUN;
	reg_status_t st = rapi_op_reg_set_value_verified(c->rapi, key, value_name(&c->a), c->a.type, c->a.data,
		(uint32_t)c->a.data_length, &verify, &d);
	rapi_op_reg_close_key(c->rapi, key, NULL);
	if (st == REG_ERR_VERIFY)
		return dev_fail(err, "verify_failed", "the value was written but reads back differently: %s", reg_verify_str(verify));
	if (st != REG_OK)
		return dev_fail_reg(err, "writing the value", st, &d);
	sjson_object_begin(out);
	sjson_kv_string(out, "path", c->a.target);
	sjson_kv_string(out, "name", c->a.name);
	sjson_kv_bool(out, "key_created", disposition == RAPI_REG_CREATED_NEW_KEY);
	sjson_kv_bool(out, "verified", true);
	sjson_object_end(out);
	return true;
}

static bool run_delete(dev_call_t *c, sjson_out_t *out, syncd_api_error_t *err)
{
	rapi_hkey_t key;
	if (!open_key(c, &key, err))
		return false;
	reg_detail_t d = {0};
	reg_status_t st;
	reg_policy_t policy = {c->a.key ? REG_ALLOW_DELETE_KEY : REG_ALLOW_DELETE_VALUE};
	if (c->a.key) {
		reg_keyinfo_t info;
		st = rapi_op_reg_query_info(c->rapi, key, &info, &d);
		close_key(c, key);
		if (st != REG_OK)
			return dev_fail_reg(err, "reading the key", st, &d);
		if (info.subkey_count)
			return dev_fail(err, "not_empty", "the key has %u subkeys; delete those first", info.subkey_count);
		if (!dev_commit(c, err))
			return false;
		st = rapi_op_reg_delete_key(c->rapi, &policy, c->a.hive, c->a.path, &d);
	} else {
		if (!dev_commit(c, err)) {
			close_key(c, key);
			return false;
		}
		st = rapi_op_reg_delete_value(c->rapi, &policy, key, value_name(&c->a), &d);
		close_key(c, key);
		if (missing_as_87(st, &d))
			return dev_fail(err, "not_found", "the key has no such value (device error 87)");
	}
	if (st != REG_OK)
		return dev_fail_reg(err, "deleting", st, &d);
	sjson_object_begin(out);
	sjson_kv_string(out, "path", c->a.target);
	sjson_kv_string(out, "name", c->a.name);
	sjson_kv_bool(out, "deleted", true);
	sjson_object_end(out);
	return true;
}

const dev_method_t dev_registry_methods[] = {
	{"device.registry.list", API_ROLE_READER, false, true, parse_list, run_list, "Subkeys and values of a registry key"},
	{"device.registry.get", API_ROLE_READER, false, false, parse_get, run_get, "One registry value"},
	{"device.registry.set", API_ROLE_ADMIN, true, false, parse_set, run_set, "Write a registry value and check it"},
	{"device.registry.delete", API_ROLE_ADMIN, true, false, parse_delete, run_delete,
		"Delete a registry value, or a key without subkeys"},
	{NULL, API_ROLE_ADMIN, false, false, NULL, NULL, NULL},
};
