/* SPDX-License-Identifier: MIT */
/* device_api_files.c -- device.files.* (see device_api.h). */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "device_api_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LIST_DEFAULT 1000
#define LIST_MAX 5000
#define GET_MAX (16u * 1024 * 1024) /* one operation's output; ask again with 'offset' for more */
#define CHUNK (32u * 1024)
#define PART_SUFFIX ".syncd-part"
#define ERR_NO_MORE_FILES 0x12u

static bool is_root(const char *path)
{
	return strcmp(path, "\\") == 0;
}

static const char *base_name(const char *path)
{
	const char *s = strrchr(path, '\\');
	return s ? s + 1 : path;
}

static uint64_t file_size(const rapi_find_data_t *f)
{
	return ((uint64_t)f->file_size_high << 32) | f->file_size_low;
}

static void write_entry(sjson_out_t *o, const char *name, const rapi_find_data_t *f)
{
	bool dir = (f->attributes & RAPI_FILE_ATTRIBUTE_DIRECTORY) != 0;
	sjson_object_begin(o);
	sjson_kv_string(o, "name", name);
	sjson_kv_string(o, "type", dir ? "directory" : "file");
	sjson_key(o, "size");
	if (dir)
		sjson_null(o);
	else
		sjson_uint(o, file_size(f));
	dev_filetime(o, "modified", f->last_write_time_low, f->last_write_time_high);
	dev_filetime(o, "created", f->creation_time_low, f->creation_time_high);
	sjson_kv_bool(o, "read_only", (f->attributes & RAPI_FILE_ATTRIBUTE_READONLY) != 0);
	sjson_kv_bool(o, "hidden", (f->attributes & 0x2u) != 0);
	sjson_kv_bool(o, "system", (f->attributes & 0x4u) != 0);
	sjson_kv_uint(o, "attributes", f->attributes); /* the CE attribute word as sent */
	sjson_object_end(o);
}

/* Looks one path up. false = not found or failed, *code says which. The caller frees `out`. */
static bool stat_path(rapi_session_t *s, const char *path, rapi_find_data_t *out, uint32_t *code)
{
	memset(out, 0, sizeof(*out));
	*code = 0;
	rapi_handle_t h = rapi_op_find_first_file(s, path, out, code);
	if (h == RAPI_INVALID_HANDLE) {
		if (*code == ERR_NO_MORE_FILES)
			*code = 2;
		return false;
	}
	rapi_op_find_close(s, h, NULL);
	return true;
}

static bool parse_path(const sjson_value_t *params, dev_args_t *a, syncd_api_error_t *err)
{
	return dev_param_path(params, a, err);
}

/* ---------------- list, info ---------------- */

static bool parse_list(const sjson_value_t *params, dev_args_t *a, syncd_api_error_t *err)
{
	uint64_t limit = LIST_DEFAULT;
	if (!dev_param_path(params, a, err) || !dev_param_uint(params, "limit", 1, LIST_MAX, &limit, err) ||
		!dev_param_uint(params, "offset", 0, UINT32_MAX, &a->offset, err))
		return false;
	a->limit = (uint32_t)limit;
	return true;
}

static bool run_list(dev_call_t *c, sjson_out_t *out, syncd_api_error_t *err)
{
	uint32_t code = 0;
	if (!is_root(c->a.path)) {
		uint32_t attributes = rapi_op_get_file_attributes(c->rapi, c->a.path, &code);
		if (attributes == RAPI_INVALID_FILE_SIZE)
			return dev_fail_win32(err, "listing the directory", code);
		if (!(attributes & RAPI_FILE_ATTRIBUTE_DIRECTORY))
			return dev_fail(err, "wrong_type", "'%s' is a file, not a directory", c->a.path);
	}
	char pattern[DEV_PATH_MAX_UNITS * 4 + 8];
	snprintf(pattern, sizeof(pattern), "%s\\*", is_root(c->a.path) ? "" : c->a.path);

	sjson_object_begin(out);
	sjson_kv_string(out, "path", c->a.path);
	sjson_key(out, "entries");
	sjson_array_begin(out);
	rapi_find_data_t f;
	memset(&f, 0, sizeof(f));
	uint64_t seen = 0, written = 0;
	bool more = false, ok = true;
	rapi_handle_t h = rapi_op_find_first_file(c->rapi, pattern, &f, &code);
	if (h == RAPI_INVALID_HANDLE && code != ERR_NO_MORE_FILES && code != 2) /* those two = empty */
		return dev_fail_win32(err, "listing the directory", code);
	bool have = h != RAPI_INVALID_HANDLE;
	while (have) {
		const char *name = f.file_name ? f.file_name : "";
		if (strcmp(name, ".") != 0 && strcmp(name, "..") != 0) {
			if (seen >= c->a.offset) {
				if (written == c->a.limit || out->len >= OPERATION_RESULT_SOFT_MAX) {
					more = true;
					break;
				}
				write_entry(out, name, &f);
				written++;
				operation_progress(c->op, "list", written, 0);
			}
			seen++;
		}
		rapi_find_data_free(&f);
		if (dev_cancelled(c, err)) {
			ok = false;
			break;
		}
		code = 0;
		have = rapi_op_find_next_file(c->rapi, h, &f, &code);
		if (!have && code != ERR_NO_MORE_FILES) {
			ok = dev_fail_win32(err, "listing the directory", code);
			break;
		}
	}
	rapi_find_data_free(&f);
	if (h != RAPI_INVALID_HANDLE)
		rapi_op_find_close(c->rapi, h, NULL);
	sjson_array_end(out);
	dev_next(out, more, c->a.offset + written);
	sjson_object_end(out);
	return ok;
}

static bool run_info(dev_call_t *c, sjson_out_t *out, syncd_api_error_t *err)
{
	rapi_find_data_t f;
	uint32_t code = 0;
	memset(&f, 0, sizeof(f));
	if (is_root(c->a.path))
		f.attributes = RAPI_FILE_ATTRIBUTE_DIRECTORY; /* no entry describes the root */
	else if (!stat_path(c->rapi, c->a.path, &f, &code))
		return dev_fail_win32(err, "looking the file up", code);
	sjson_object_begin(out);
	sjson_kv_string(out, "path", c->a.path);
	sjson_key(out, "entry");
	write_entry(out, f.file_name ? f.file_name : base_name(c->a.path), &f);
	sjson_object_end(out);
	rapi_find_data_free(&f);
	return true;
}

/* ---------------- get ---------------- */

static bool parse_get(const sjson_value_t *params, dev_args_t *a, syncd_api_error_t *err)
{
	a->length = GET_MAX;
	/* RAPI seeks with a signed 32-bit offset */
	return dev_param_path(params, a, err) && dev_param_uint(params, "offset", 0, INT32_MAX, &a->offset, err) &&
		dev_param_uint(params, "length", 1, GET_MAX, &a->length, err);
}

static bool run_get(dev_call_t *c, sjson_out_t *out, syncd_api_error_t *err)
{
	rapi_find_data_t f;
	uint32_t code = 0;
	if (is_root(c->a.path))
		return dev_fail(err, "wrong_type", "'\\' is a directory");
	if (!stat_path(c->rapi, c->a.path, &f, &code))
		return dev_fail_win32(err, "opening the file", code);
	uint64_t size = file_size(&f);
	bool dir = (f.attributes & RAPI_FILE_ATTRIBUTE_DIRECTORY) != 0;
	uint32_t lo = f.last_write_time_low, hi = f.last_write_time_high;
	rapi_find_data_free(&f);
	if (dir)
		return dev_fail(err, "wrong_type", "'%s' is a directory", c->a.path);
	if (c->a.offset > size)
		return dev_fail(err, "out_of_range", "'offset' is past the end of the file (%llu bytes)", (unsigned long long)size);
	uint64_t want = size - c->a.offset < c->a.length ? size - c->a.offset : c->a.length;

	rapi_handle_t h = rapi_op_create_file(c->rapi, c->a.path, RAPI_GENERIC_READ, RAPI_FILE_SHARE_READ,
		RAPI_OPEN_EXISTING, RAPI_FILE_ATTRIBUTE_NORMAL, 0, &code);
	if (h == RAPI_INVALID_HANDLE)
		return dev_fail_win32(err, "opening the file", code);
	uint8_t *data = malloc(want ? want : 1);
	bool ok = data != NULL || dev_fail(err, "internal_error", "out of memory");
	if (ok && c->a.offset &&
		rapi_op_set_file_pointer(c->rapi, h, (int32_t)c->a.offset, RAPI_FILE_BEGIN, &code) != (uint32_t)c->a.offset)
		ok = dev_fail_win32(err, "seeking in the file", code);
	uint64_t have = 0;
	operation_progress(c->op, "read", 0, want);
	while (ok && have < want) {
		if (dev_cancelled(c, err)) {
			ok = false;
			break;
		}
		uint32_t n = want - have < CHUNK ? (uint32_t)(want - have) : CHUNK, got = 0;
		if (!rapi_op_read_file(c->rapi, h, data + have, n, &got, &code))
			ok = dev_fail_win32(err, "reading the file", code);
		else if (got == 0 || got > n)
			break; /* the file became shorter while we read it */
		else
			operation_progress(c->op, "read", have += got, want);
	}
	rapi_op_close_handle(c->rapi, h, NULL);
	if (!ok) {
		free(data);
		return false;
	}
	operation_set_output(c->op, data, have);
	uint64_t end = c->a.offset + have;
	sjson_object_begin(out);
	sjson_kv_string(out, "path", c->a.path);
	sjson_kv_uint(out, "size", size);
	dev_filetime(out, "modified", lo, hi);
	sjson_kv_uint(out, "offset", c->a.offset);
	sjson_kv_uint(out, "length", have); /* fetch the bytes with operation.read */
	sjson_kv_bool(out, "changed_while_reading", have < want);
	dev_next(out, end < size && have == want, end);
	sjson_object_end(out);
	return true;
}

/* ---------------- put, delete ---------------- */

static bool parse_put(const sjson_value_t *params, dev_args_t *a, syncd_api_error_t *err)
{
	if (!dev_param_path(params, a, err) || !dev_param_bool(params, "overwrite", &a->overwrite, err) ||
		!dev_param_data(params, a, err))
		return false;
	if (is_root(a->path))
		return dev_bad(err, "'path' must name a file");
	if (dev_utf16_units(a->path) + strlen(PART_SUFFIX) > DEV_PATH_MAX_UNITS)
		return dev_bad(err, "'path' is too long to write safely");
	return true;
}

static bool run_put(dev_call_t *c, sjson_out_t *out, syncd_api_error_t *err)
{
	const char *path = c->a.path;
	rapi_find_data_t f;
	uint32_t code = 0;
	bool exists = stat_path(c->rapi, path, &f, &code);
	uint32_t attributes = f.attributes;
	rapi_find_data_free(&f);
	if (!exists && code != 2 && code != 3)
		return dev_fail_win32(err, "checking the destination", code);
	if (exists && (attributes & RAPI_FILE_ATTRIBUTE_DIRECTORY))
		return dev_fail(err, "wrong_type", "'%s' is a directory", path);
	if (exists && !c->a.overwrite)
		return dev_fail(err, "exists", "'%s' exists; pass 'overwrite' to replace it", path);
	if (exists && (attributes & RAPI_FILE_ATTRIBUTE_READONLY))
		return dev_fail(err, "access_denied", "'%s' is read-only on the device", path);

	/* The whole file goes to a new name first, so a lost connection never
	 * leaves half a file under the real one. */
	char part[DEV_PATH_MAX_UNITS * 4 + 32];
	snprintf(part, sizeof(part), "%s%s", path, PART_SUFFIX);
	rapi_handle_t h = rapi_op_create_file(c->rapi, part, RAPI_GENERIC_WRITE, 0, RAPI_CREATE_ALWAYS,
		RAPI_FILE_ATTRIBUTE_NORMAL, 0, &code);
	if (h == RAPI_INVALID_HANDLE)
		return dev_fail_win32(err, "creating the file", code);
	bool ok = true;
	size_t done = 0;
	operation_progress(c->op, "write", 0, c->a.data_length);
	while (ok && done < c->a.data_length) {
		if (dev_cancelled(c, err)) {
			ok = false;
			break;
		}
		size_t left = c->a.data_length - done;
		uint32_t n = left < CHUNK ? (uint32_t)left : CHUNK, put = 0;
		code = 0;
		if (!rapi_op_write_file(c->rapi, h, c->a.data + done, n, &put, &code) || put == 0 || put > n)
			ok = dev_fail_win32(err, "writing the file", code);
		else
			operation_progress(c->op, "write", done += put, c->a.data_length);
	}
	if (!rapi_op_close_handle(c->rapi, h, &code) && ok)
		ok = dev_fail_win32(err, "closing the file", code);
	if (ok) {
		ok = stat_path(c->rapi, part, &f, &code);
		if (!ok)
			dev_fail_win32(err, "checking the written file", code);
		else if (file_size(&f) != c->a.data_length)
			ok = dev_fail(err, "verify_failed", "the device stored %llu of %zu bytes",
				(unsigned long long)file_size(&f), c->a.data_length);
		rapi_find_data_free(&f);
	}
	ok = ok && dev_commit(c, err);
	if (ok && exists && !rapi_op_delete_file(c->rapi, path, &code))
		ok = dev_fail_win32(err, "replacing the old file", code);
	else if (ok && !rapi_op_move_file(c->rapi, part, path, &code)) {
		dev_fail_win32(err, "renaming the new file", code);
		if (!exists) {
			ok = false;
		} else {
			/* the old file is gone: keep the new content where it can be found */
			return dev_fail(err, "device_error", "the old file was removed but the new one could not be renamed "
				"(device error %u); its content is in '%.160s'", code, part);
		}
	}
	if (!ok) {
		rapi_op_delete_file(c->rapi, part, NULL);
		return false;
	}
	sjson_object_begin(out);
	sjson_kv_string(out, "path", path);
	sjson_kv_uint(out, "size", c->a.data_length);
	sjson_kv_bool(out, "replaced", exists);
	sjson_object_end(out);
	return true;
}

static bool parse_delete(const sjson_value_t *params, dev_args_t *a, syncd_api_error_t *err)
{
	if (!dev_param_path(params, a, err) || !dev_param_bool(params, "directory", &a->directory, err))
		return false;
	return !is_root(a->path) || dev_bad(err, "the root directory cannot be deleted");
}

static bool run_delete(dev_call_t *c, sjson_out_t *out, syncd_api_error_t *err)
{
	const char *path = c->a.path;
	uint32_t code = 0;
	uint32_t attributes = rapi_op_get_file_attributes(c->rapi, path, &code);
	if (attributes == RAPI_INVALID_FILE_SIZE)
		return dev_fail_win32(err, "looking the file up", code);
	bool dir = (attributes & RAPI_FILE_ATTRIBUTE_DIRECTORY) != 0;
	if (dir != c->a.directory)
		return dev_fail(err, "wrong_type", dir ? "'%s' is a directory; pass 'directory': true to remove it if it is empty" :
			"'%s' is a file, not a directory", path);
	if (dir) {
		/* What CE does with a directory that is not empty is not known: look first. */
		char pattern[DEV_PATH_MAX_UNITS * 4 + 8];
		snprintf(pattern, sizeof(pattern), "%s\\*", path);
		rapi_find_data_t f;
		memset(&f, 0, sizeof(f));
		rapi_handle_t h = rapi_op_find_first_file(c->rapi, pattern, &f, &code);
		bool empty = true;
		while (h != RAPI_INVALID_HANDLE && empty) {
			empty = f.file_name && (!strcmp(f.file_name, ".") || !strcmp(f.file_name, ".."));
			rapi_find_data_free(&f);
			if (empty && !rapi_op_find_next_file(c->rapi, h, &f, &code))
				break;
		}
		rapi_find_data_free(&f);
		if (h != RAPI_INVALID_HANDLE)
			rapi_op_find_close(c->rapi, h, NULL);
		if (!empty)
			return dev_fail(err, "not_empty", "'%s' is not empty", path);
		if (code != ERR_NO_MORE_FILES && code != 2)
			return dev_fail_win32(err, "checking that the directory is empty", code);
	}
	if (!dev_commit(c, err))
		return false;
	if (!(dir ? rapi_op_remove_directory(c->rapi, path, &code) : rapi_op_delete_file(c->rapi, path, &code)))
		return dev_fail_win32(err, "deleting", code);
	sjson_object_begin(out);
	sjson_kv_string(out, "path", path);
	sjson_kv_bool(out, "deleted", true);
	sjson_object_end(out);
	return true;
}

const dev_method_t dev_file_methods[] = {
	{"device.files.list", API_ROLE_READER, false, true, parse_list, run_list, "List a directory on the device"},
	{"device.files.info", API_ROLE_READER, false, false, parse_path, run_info, "One file or directory: size, times, attributes"},
	{"device.files.get", API_ROLE_READER, false, true, parse_get, run_get,
		"Read a file (or part of one); fetch the bytes with operation.read"},
	{"device.files.put", API_ROLE_USER, true, true, parse_put, run_put, "Write a file, replacing it only when complete"},
	{"device.files.delete", API_ROLE_USER, true, false, parse_delete, run_delete, "Delete a file or an empty directory"},
	{NULL, API_ROLE_ADMIN, false, false, NULL, NULL, NULL},
};
