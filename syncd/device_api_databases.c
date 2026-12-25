/* SPDX-License-Identifier: MIT */
/* device_api_databases.c -- device.databases.*: the object store's CEDB
 * databases (see device_api.h). */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "device_api_internal.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define RECORDS_DEFAULT 100
#define RECORDS_MAX 1000
#define BLOB_MAX (128u * 1024)  /* CE's own record limit; anything larger is left out */
#define MALFORMED_MAX 100       /* in a row: the reply stream itself must be broken */
#define PROPS_MAX 256

/* ---------------- parameters ---------------- */

/* An object id: an integer, or text such as "0x01000321". */
static bool param_oid(const sjson_value_t *params, const char *key, bool required, uint32_t *out, syncd_api_error_t *err)
{
	const sjson_value_t *v = sjson_get(params, key);
	*out = 0;
	if (!v || v->type == SJSON_NULL)
		return !required || dev_bad(err, "'%s' is required", key);
	if (v->type == SJSON_NUMBER && v->is_integer && v->integer > 0 && v->integer <= UINT32_MAX) {
		*out = (uint32_t)v->integer;
		return true;
	}
	if (v->type == SJSON_STRING && strncasecmp(v->string, "0x", 2) == 0 && strlen(v->string) <= 10) {
		char *end;
		unsigned long n = strtoul(v->string + 2, &end, 16);
		if (*end == '\0' && end != v->string + 2 && n > 0) {
			*out = (uint32_t)n;
			return true;
		}
	}
	return dev_bad(err, "'%s' must be an object id: a positive integer, or text such as \"0x01000321\"", key);
}

/* "database": an object id, or a name. */
static bool param_database(const sjson_value_t *params, dev_args_t *a, syncd_api_error_t *err)
{
	const sjson_value_t *v = sjson_get(params, "database");
	if (v && v->type == SJSON_STRING && strncasecmp(v->string, "0x", 2) != 0) {
		if (!v->string[0] || dev_utf16_units(v->string) >= CEDB_NAME_MAX_UNITS)
			return dev_bad(err, "'database' is not a possible database name");
		a->name = strdup(v->string);
		snprintf(a->target, sizeof(a->target), "%s", v->string);
		return a->name || dev_fail(err, "internal_error", "out of memory");
	}
	if (!param_oid(params, "database", true, &a->database_oid, err))
		return false;
	snprintf(a->target, sizeof(a->target), "0x%08x", a->database_oid);
	return true;
}

static bool parse_records(const sjson_value_t *params, dev_args_t *a, syncd_api_error_t *err)
{
	uint64_t limit = RECORDS_DEFAULT;
	if (!param_database(params, a, err) || !dev_param_uint(params, "limit", 1, RECORDS_MAX, &limit, err) ||
		!param_oid(params, "after", false, &a->after, err))
		return false;
	a->limit = (uint32_t)limit;
	return true;
}

static void add_record_to_target(dev_args_t *a)
{
	size_t n = strlen(a->target);
	if (a->record_oid)
		snprintf(a->target + n, sizeof(a->target) - n, " record 0x%08x", a->record_oid);
}

static bool parse_record(const sjson_value_t *params, dev_args_t *a, syncd_api_error_t *err)
{
	if (!param_database(params, a, err) || !param_oid(params, "record", true, &a->record_oid, err))
		return false;
	add_record_to_target(a);
	return true;
}

static bool parse_prop(const sjson_value_t *v, cedb_write_prop_t *p, syncd_api_error_t *err)
{
	static const struct {
		const char *name;
		cedb_value_type_t type;
	} types[] = {{"i2", CEDB_V_I2}, {"i4", CEDB_V_I4}, {"ui2", CEDB_V_UI2}, {"ui4", CEDB_V_UI4}, {"bool", CEDB_V_BOOL},
		{"r8", CEDB_V_R8}, {"filetime", CEDB_V_FILETIME}, {"string", CEDB_V_LPWSTR}, {"blob", CEDB_V_BLOB}};
	uint64_t id = UINT64_MAX;
	bool del = false;
	if (v->type != SJSON_OBJECT)
		return dev_bad(err, "'properties' must be an array of objects");
	if (!dev_param_uint(v, "id", 0, UINT16_MAX, &id, err) || !dev_param_bool(v, "delete", &del, err))
		return false;
	if (id == UINT64_MAX)
		return dev_bad(err, "every property needs an 'id'");
	const char *type = sjson_get_string(v, "type", "");
	p->id = (uint16_t)id;
	p->type = CEDB_V_UNKNOWN;
	for (size_t i = 0; i < sizeof(types) / sizeof(types[0]); i++)
		if (strcasecmp(types[i].name, type) == 0)
			p->type = types[i].type;
	if (p->type == CEDB_V_UNKNOWN)
		return dev_bad(err, "property %u: 'type' must be i2, i4, ui2, ui4, bool, r8, filetime, string or blob", p->id);
	if (del) {
		p->flags = CEDB_PROPDELETE;
		return true;
	}
	const sjson_value_t *x = sjson_get(v, "value");
	bool integer = x && x->type == SJSON_NUMBER && x->is_integer;
	bool ok = false;
	switch (p->type) {
	case CEDB_V_I2:
	case CEDB_V_I4: {
		int64_t top = p->type == CEDB_V_I2 ? INT16_MAX : INT32_MAX;
		ok = integer && x->integer <= top && x->integer >= -top - 1;
		p->i = ok ? (int32_t)x->integer : 0;
		break;
	}
	case CEDB_V_UI2:
	case CEDB_V_UI4:
		ok = integer && x->integer >= 0 && x->integer <= (p->type == CEDB_V_UI2 ? UINT16_MAX : UINT32_MAX);
		p->u = ok ? (uint32_t)x->integer : 0;
		break;
	case CEDB_V_BOOL:
		ok = x && x->type == SJSON_BOOL;
		p->u = ok && x->boolean;
		break;
	case CEDB_V_R8:
		ok = x && x->type == SJSON_NUMBER;
		p->r8 = ok ? x->number : 0;
		break;
	case CEDB_V_FILETIME: { /* the 100 ns ticks since 1601 as decimal text: too large for a JSON number */
		char *end = NULL;
		unsigned long long ticks = 0;
		if (x && x->type == SJSON_STRING && x->string[0] >= '0' && x->string[0] <= '9' && strlen(x->string) < 20)
			ticks = strtoull(x->string, &end, 10);
		ok = end && *end == '\0';
		p->filetime_lo = (uint32_t)ticks;
		p->filetime_hi = (uint32_t)(ticks >> 32);
		break;
	}
	case CEDB_V_LPWSTR:
		if (x && x->type == SJSON_STRING)
			p->str = strdup(x->string);
		ok = p->str != NULL;
		break;
	default: { /* blob */
		const char *data = sjson_get_string(v, "data", NULL);
		size_t len = 0;
		if (data)
			p->blob = sjson_base64_decode(data, &len);
		p->blob_len = (uint32_t)len;
		ok = p->blob != NULL;
		break;
	}
	}
	return ok || dev_bad(err, "property %u: the value does not fit type %s", p->id, type);
}

static bool parse_put(const sjson_value_t *params, dev_args_t *a, syncd_api_error_t *err)
{
	if (!param_database(params, a, err) || !param_oid(params, "record", false, &a->record_oid, err))
		return false;
	const sjson_value_t *list = sjson_get(params, "properties");
	size_t n = list && list->type == SJSON_ARRAY ? sjson_array_length(list) : 0;
	if (n < 1 || n > PROPS_MAX)
		return dev_bad(err, "'properties' must be an array of 1 to %d properties", PROPS_MAX);
	a->props = calloc(n, sizeof(*a->props));
	if (!a->props)
		return dev_fail(err, "internal_error", "out of memory");
	a->prop_count = (uint16_t)n;
	size_t i = 0;
	for (const sjson_value_t *v = list->first_child; v; v = v->next)
		if (!parse_prop(v, &a->props[i++], err))
			return false;
	uint8_t *encoded = NULL;
	uint32_t len = 0;
	cedb_status_t st = cedb_encode_property_buffer(a->props, a->prop_count, &encoded, &len);
	free(encoded);
	if (st != CEDB_OK)
		return dev_bad(err, "the properties cannot be stored in one record (%s)", cedb_status_str(st));
	add_record_to_target(a);
	return true;
}

/* ---------------- output ---------------- */

static void kv_oid(sjson_out_t *o, const char *key, uint32_t oid)
{
	sjson_key(o, key);
	if (oid)
		sjson_hex32(o, oid);
	else
		sjson_null(o);
}

static void write_database(sjson_out_t *o, uint32_t oid, const cedb_dbinfo_t *d)
{
	sjson_object_begin(o);
	kv_oid(o, "oid", oid);
	sjson_kv_string(o, "name", d->name);
	sjson_kv_uint(o, "type", d->type);
	sjson_kv_uint(o, "records", d->num_records);
	sjson_kv_uint(o, "size", d->size);
	sjson_kv_uint(o, "flags", d->flags);
	dev_filetime(o, "modified", d->last_mod_lo, d->last_mod_hi);
	sjson_key(o, "sort_orders");
	sjson_array_begin(o);
	for (int i = 0; i < d->num_sort_order && i < CEDB_MAX_SORT_ORDER; i++) {
		sjson_object_begin(o);
		sjson_kv_uint(o, "id", d->sort[i].propid >> 16);
		sjson_kv_uint(o, "type_code", d->sort[i].propid & 0xffff);
		sjson_kv_uint(o, "flags", d->sort[i].flags);
		sjson_object_end(o);
	}
	sjson_array_end(o);
	sjson_object_end(o);
}

static const char *type_name(cedb_value_type_t t)
{
	switch (t) {
	case CEDB_V_I2: return "i2";
	case CEDB_V_I4: return "i4";
	case CEDB_V_UI2: return "ui2";
	case CEDB_V_UI4: return "ui4";
	case CEDB_V_BOOL: return "bool";
	case CEDB_V_R8: return "r8";
	case CEDB_V_FILETIME: return "filetime";
	case CEDB_V_LPWSTR: return "string";
	case CEDB_V_BLOB: return "blob";
	default: return "unknown";
	}
}

static void write_prop(sjson_out_t *o, const cedb_prop_t *p)
{
	char text[40];
	sjson_object_begin(o);
	sjson_kv_uint(o, "id", p->propid >> 16);
	sjson_kv_string(o, "type", type_name(p->type));
	sjson_kv_uint(o, "type_code", p->type_raw);
	if (p->empty || p->type == CEDB_V_UNKNOWN) {
		sjson_kv_string(o, "value", NULL);
		if (!p->empty)
			dev_base64(o, "data", p->raw_value, sizeof(p->raw_value)); /* the eight bytes as sent */
		sjson_object_end(o);
		return;
	}
	switch (p->type) {
	case CEDB_V_I2:
	case CEDB_V_I4:
		sjson_kv_int(o, "value", p->i);
		break;
	case CEDB_V_UI2:
	case CEDB_V_UI4:
		sjson_kv_uint(o, "value", p->u);
		break;
	case CEDB_V_BOOL:
		sjson_kv_bool(o, "value", p->u != 0);
		break;
	case CEDB_V_R8:
		snprintf(text, sizeof(text), "%.17g", p->r8);
		sjson_key(o, "value");
		if (isfinite(p->r8))
			sjson_raw(o, text);
		else
			sjson_null(o);
		break;
	case CEDB_V_FILETIME:
		snprintf(text, sizeof(text), "%llu", (unsigned long long)(((uint64_t)p->filetime_hi << 32) | p->filetime_lo));
		sjson_kv_string(o, "value", text);
		dev_filetime(o, "time", p->filetime_lo, p->filetime_hi);
		break;
	case CEDB_V_LPWSTR:
		sjson_kv_string(o, "value", p->str ? p->str : "");
		break;
	default:
		sjson_kv_uint(o, "size", p->blob_len);
		if (p->blob_len <= BLOB_MAX)
			dev_base64(o, "data", p->blob, p->blob_len);
		else
			sjson_kv_bool(o, "omitted", true);
	}
	sjson_object_end(o);
}

static void write_record(sjson_out_t *o, const cedb_record_t *r)
{
	sjson_object_begin(o);
	kv_oid(o, "oid", r->oid);
	sjson_key(o, "properties");
	sjson_array_begin(o);
	for (uint16_t i = 0; i < r->count; i++)
		write_prop(o, &r->props[i]);
	sjson_array_end(o);
	sjson_object_end(o);
}

/* ---------------- device side ---------------- */

static bool run_list(dev_call_t *c, sjson_out_t *out, syncd_api_error_t *err)
{
	cedb_dbinfo_t *list = NULL;
	uint16_t n = 0;
	uint32_t code = 0;
	cedb_status_t st = rapi_op_find_all_databases(c->rapi, 0, CEDB_FAD_ALL, &list, &n, &code);
	if (st != CEDB_OK)
		return dev_fail_cedb(err, "listing the databases", st, code);
	sjson_object_begin(out);
	sjson_key(out, "databases");
	sjson_array_begin(out);
	for (uint16_t i = 0; i < n; i++)
		write_database(out, list[i].oid, &list[i]);
	sjson_array_end(out);
	sjson_object_end(out);
	cedb_dbinfo_list_free(list, n);
	return true;
}

/* Fills in database_oid when the caller gave a name. Opening by name over RAPI
 * is not known to work, so the name is looked up in the listing instead. */
static bool resolve(dev_call_t *c, syncd_api_error_t *err)
{
	if (c->a.database_oid)
		return true;
	cedb_dbinfo_t *list = NULL;
	uint16_t n = 0;
	uint32_t code = 0;
	cedb_status_t st = rapi_op_find_all_databases(c->rapi, 0, CEDB_FAD_ALL, &list, &n, &code);
	if (st != CEDB_OK)
		return dev_fail_cedb(err, "looking the database up", st, code);
	for (uint16_t i = 0; i < n; i++)
		if (list[i].name && strcasecmp(list[i].name, c->a.name) == 0)
			c->a.database_oid = list[i].oid;
	cedb_dbinfo_list_free(list, n);
	return c->a.database_oid || dev_fail(err, "not_found", "the device has no database named '%.200s'", c->a.name);
}

static bool run_info(dev_call_t *c, sjson_out_t *out, syncd_api_error_t *err)
{
	if (!resolve(c, err))
		return false;
	cedb_oidinfo_t info;
	uint32_t code = 0;
	cedb_status_t st = rapi_op_oid_get_info(c->rapi, c->a.database_oid, &info, &code);
	if (st != CEDB_OK)
		return dev_fail_cedb(err, "reading the database's description", st, code);
	bool ok = info.obj_type == CEDB_OBJTYPE_DATABASE;
	if (ok) {
		sjson_object_begin(out);
		sjson_key(out, "database");
		write_database(out, c->a.database_oid, &info.db);
		sjson_object_end(out);
	} else {
		dev_fail(err, "not_found", "0x%08x is not a database", c->a.database_oid);
	}
	cedb_oidinfo_free(&info);
	return ok;
}

static bool open_database(dev_call_t *c, uint32_t flags, rapi_handle_t *h, syncd_api_error_t *err)
{
	uint32_t code = 0;
	if (!resolve(c, err))
		return false;
	cedb_status_t st = rapi_op_open_database(c->rapi, c->a.database_oid, NULL, 0, flags, h, NULL, &code);
	return st == CEDB_OK || dev_fail_cedb(err, "opening the database", st, code);
}

/* true = the cursor is on that record */
static bool seek_record(dev_call_t *c, rapi_handle_t h, uint32_t oid, cedb_status_t *st, uint32_t *code)
{
	uint32_t found = 0;
	*code = 0;
	*st = rapi_op_seek_database(c->rapi, h, CEDB_SEEK_CEOID, oid, &found, NULL, code);
	return *st == CEDB_OK && found == oid;
}

static bool fail_record(syncd_api_error_t *err, uint32_t oid, cedb_status_t st, uint32_t code)
{
	if (st == CEDB_OK || st == CEDB_ERR_DEVICE || st == CEDB_END)
		return dev_fail(err, "not_found", "the database has no record 0x%08x", oid);
	return dev_fail_cedb(err, "finding the record", st, code);
}

/* Pages by record id, not by position, so a page is right even when records
 * before it are deleted between two calls. */
static bool run_records(dev_call_t *c, sjson_out_t *out, syncd_api_error_t *err)
{
	rapi_handle_t h;
	if (!open_database(c, CEDB_OPEN_AUTOINCREMENT, &h, err))
		return false;
	uint32_t code = 0, last = c->a.after, written = 0, malformed = 0, in_a_row = 0;
	cedb_status_t st = CEDB_OK;
	cedb_record_t r;
	bool ok = true, more = false;
	if (c->a.after) {
		ok = seek_record(c, h, c->a.after, &st, &code) || fail_record(err, c->a.after, st, code);
		if (ok) { /* step over it */
			st = rapi_op_read_record_props(c->rapi, h, CEDB_READ_ALLOWREALLOC, &r, &code);
			if (st == CEDB_OK)
				cedb_record_free(&r);
			else if (st != CEDB_END && st != CEDB_ERR_MALFORMED)
				ok = dev_fail_cedb(err, "reading a record", st, code);
		}
	}
	sjson_object_begin(out);
	sjson_kv_string(out, "database", c->a.name);
	kv_oid(out, "oid", c->a.database_oid);
	sjson_key(out, "records");
	sjson_array_begin(out);
	while (ok && st != CEDB_END) {
		if (dev_cancelled(c, err)) {
			ok = false;
			break;
		}
		st = rapi_op_read_record_props(c->rapi, h, CEDB_READ_ALLOWREALLOC, &r, &code);
		if (st == CEDB_END)
			break;
		if (st == CEDB_ERR_MALFORMED && ++in_a_row < MALFORMED_MAX) {
			malformed++;
			continue;
		}
		if (st != CEDB_OK) {
			ok = dev_fail_cedb(err, "reading a record", st, code);
			break;
		}
		in_a_row = 0;
		sjson_out_t one;
		sjson_out_init(&one);
		write_record(&one, &r);
		const char *text = sjson_out_text(&one);
		if (written == c->a.limit || (written && out->len + one.len > OPERATION_RESULT_SOFT_MAX)) {
			more = true; /* one exists beyond this page */
		} else if (!text || one.len > OPERATION_RESULT_SOFT_MAX) {
			sjson_object_begin(out);
			kv_oid(out, "oid", r.oid);
			sjson_kv_bool(out, "omitted", true); /* too large for a listing */
			sjson_object_end(out);
		} else {
			sjson_raw(out, text);
		}
		sjson_out_free(&one);
		if (!more) {
			last = r.oid;
			written++;
			operation_progress(c->op, "read", written, 0);
		}
		cedb_record_free(&r);
		if (more)
			break;
	}
	rapi_op_close_handle(c->rapi, h, NULL);
	sjson_array_end(out);
	sjson_kv_uint(out, "malformed", malformed); /* records whose content could not be decoded, left out */
	kv_oid(out, "next", more ? last : 0); /* pass as "after" */
	sjson_object_end(out);
	return ok;
}

static bool run_record_get(dev_call_t *c, sjson_out_t *out, syncd_api_error_t *err)
{
	rapi_handle_t h;
	if (!open_database(c, 0, &h, err))
		return false;
	uint32_t code = 0;
	cedb_status_t st;
	cedb_record_t r;
	bool ok = seek_record(c, h, c->a.record_oid, &st, &code) || fail_record(err, c->a.record_oid, st, code);
	if (ok) {
		st = rapi_op_read_record_props(c->rapi, h, CEDB_READ_ALLOWREALLOC, &r, &code);
		if (st != CEDB_OK) {
			ok = dev_fail_cedb(err, "reading the record", st, code);
		} else {
			sjson_object_begin(out);
			sjson_kv_string(out, "database", c->a.name);
			kv_oid(out, "database_oid", c->a.database_oid);
			sjson_key(out, "record");
			write_record(out, &r);
			sjson_object_end(out);
			cedb_record_free(&r);
		}
	}
	rapi_op_close_handle(c->rapi, h, NULL);
	return ok;
}

static bool run_record_put(dev_call_t *c, sjson_out_t *out, syncd_api_error_t *err)
{
	rapi_handle_t h;
	if (!open_database(c, 0, &h, err))
		return false;
	uint32_t code = 0, oid = 0;
	cedb_status_t st = CEDB_OK;
	bool ok = !c->a.record_oid || seek_record(c, h, c->a.record_oid, &st, &code) ||
		fail_record(err, c->a.record_oid, st, code);
	if (ok && dev_commit(c, err)) {
		cedb_verify_result_t verify = CEDB_VERIFY_NOT_RUN;
		st = rapi_op_write_record_props_verified(c->rapi, h, c->a.record_oid, c->a.props, c->a.prop_count, &oid,
			&verify, &code);
		if (st == CEDB_ERR_VERIFY)
			ok = dev_fail(err, "verify_failed", "record 0x%08x was written but reads back differently: %s", oid,
				cedb_verify_str(verify));
		else if (st != CEDB_OK)
			ok = dev_fail_cedb(err, "writing the record", st, code);
	} else {
		ok = false;
	}
	rapi_op_close_handle(c->rapi, h, NULL);
	if (!ok)
		return false;
	sjson_object_begin(out);
	kv_oid(out, "database_oid", c->a.database_oid);
	kv_oid(out, "record", oid);
	sjson_kv_bool(out, "created", c->a.record_oid == 0);
	sjson_kv_bool(out, "verified", true);
	sjson_object_end(out);
	return true;
}

static bool run_record_delete(dev_call_t *c, sjson_out_t *out, syncd_api_error_t *err)
{
	rapi_handle_t h;
	if (!open_database(c, 0, &h, err))
		return false;
	uint32_t code = 0;
	cedb_status_t st;
	bool ok = seek_record(c, h, c->a.record_oid, &st, &code) || fail_record(err, c->a.record_oid, st, code);
	if (ok && dev_commit(c, err)) {
		cedb_policy_t policy = {CEDB_ALLOW_DELETE_RECORD};
		st = rapi_op_delete_record(c->rapi, &policy, h, c->a.record_oid, &code);
		if (st != CEDB_OK)
			ok = dev_fail_cedb(err, "deleting the record", st, code);
		else if (seek_record(c, h, c->a.record_oid, &st, &code))
			ok = dev_fail(err, "verify_failed", "the device accepted the delete but record 0x%08x is still there",
				c->a.record_oid);
	} else {
		ok = false;
	}
	rapi_op_close_handle(c->rapi, h, NULL);
	if (!ok)
		return false;
	sjson_object_begin(out);
	kv_oid(out, "database_oid", c->a.database_oid);
	kv_oid(out, "record", c->a.record_oid);
	sjson_kv_bool(out, "deleted", true);
	sjson_object_end(out);
	return true;
}

const dev_method_t dev_database_methods[] = {
	{"device.databases.list", API_ROLE_READER, false, false, NULL, run_list, "The databases in the device's object store"},
	{"device.databases.info", API_ROLE_READER, false, false, param_database, run_info, "One database, by object id or name"},
	{"device.databases.records", API_ROLE_READER, false, true, parse_records, run_records, "Read a database's records, in pages"},
	{"device.databases.record.get", API_ROLE_READER, false, false, parse_record, run_record_get, "One database record"},
	{"device.databases.record.put", API_ROLE_ADMIN, true, false, parse_put, run_record_put,
		"Create a record, or change properties of one, and check it"},
	{"device.databases.record.delete", API_ROLE_ADMIN, true, false, parse_record, run_record_delete, "Delete a database record"},
	{NULL, API_ROLE_ADMIN, false, false, NULL, NULL, NULL},
};
