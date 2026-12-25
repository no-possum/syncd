/* SPDX-License-Identifier: MIT */
/*
 * registry_ops.c — see registry_ops.h for the contract and the departures
 * from the original registry.c. Every wire shape here is from that file
 * (read-only subset); none is hardware-confirmed yet.
 */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "registry_ops.h"
#include "../../support/byteorder.h"
#include "../../support/log.h"
#include "../../support/wstr.h"

#include <stdlib.h>
#include <string.h>

#define REG_OP_TIMEOUT_SECONDS 30

const char *reg_status_str(reg_status_t status)
{
	switch (status) {
	case REG_OK:            return "ok";
	case REG_END:           return "no more items";
	case REG_ERR_BAD_ARGS:  return "bad arguments";
	case REG_ERR_IO:        return "I/O error";
	case REG_ERR_PROTOCOL:  return "RAPI protocol failure";
	case REG_ERR_DEVICE:    return "device reported failure";
	case REG_ERR_MALFORMED: return "malformed reply";
	case REG_ERR_NOMEM:     return "out of memory";
	case REG_ERR_DENIED:    return "refused by policy";
	case REG_ERR_VERIFY:    return "write succeeded but read-back did not match";
	}
	return "unknown status";
}

void reg_value_free(reg_value_t *value)
{
	if (!value)
		return;
	free(value->bytes);
	free(value->str);
	memset(value, 0, sizeof(*value));
}

/* ------------------------------------------------------------- decoding */

static uint16_t le16_at(const uint8_t *p)
{
	return (uint16_t)(p[0] | (p[1] << 8));
}

static uint32_t le32_at(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* UTF-16LE bytes -> owned UTF-8, up to the first NUL or `units`, whichever
 * comes first. Never reads past `units`. NULL only on allocation failure. */
static char *utf16le_to_utf8_lenient(const uint8_t *p, size_t units)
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

reg_status_t reg_value_from_bytes(uint32_t type, const uint8_t *data, uint32_t len, reg_value_t *out)
{
	memset(out, 0, sizeof(*out));
	if (!data && len > 0)
		return REG_ERR_BAD_ARGS;

	out->type = type;
	out->byte_len = len;
	if (len > 0) {
		out->bytes = malloc(len);
		if (!out->bytes) {
			memset(out, 0, sizeof(*out));
			return REG_ERR_NOMEM;
		}
		memcpy(out->bytes, data, len);
	}

	if ((type == RAPI_REG_SZ || type == RAPI_REG_EXPAND_SZ)) {
		out->str = len >= 2 ? utf16le_to_utf8_lenient(data, len / 2) : strdup("");
		if (!out->str) {
			reg_value_free(out);
			return REG_ERR_NOMEM;
		}
	} else if (type == RAPI_REG_DWORD && len >= 4) {
		out->dword = le32_at(data);
	} else if (type == RAPI_REG_DWORD_BIG_ENDIAN && len >= 4) {
		out->dword = ((uint32_t)data[0] << 24) | ((uint32_t)data[1] << 16) | ((uint32_t)data[2] << 8) | data[3];
	}
	return REG_OK;
}

/* ------------------------------------------------------------ wire glue */

/* Optional in/out u32 whose CURRENT value is sent (send_data = 1). Written
 * through write_u32 so byte order is handled and the caller's value is never
 * mutated (departure #3). */
static bool write_optional_inout_u32(rapi_buffer_t *b, uint32_t v)
{
	return rapi_buffer_write_u32(b, 1) && rapi_buffer_write_u32(b, 4) &&
	       rapi_buffer_write_u32(b, 1) && rapi_buffer_write_u32(b, v);
}

static void set_detail(reg_detail_t *d, int32_t status, uint32_t last_error)
{
	if (d) {
		d->status = status;
		d->last_error = last_error;
	}
}

/* Sends the already-built request and reads the generic header. On REG_OK
 * *out_recv is positioned just past it. */
static reg_status_t do_call(rapi_session_t *session, reg_detail_t *detail, rapi_buffer_t **out_recv)
{
	set_detail(detail, 0, 0);
	rapi_response_header_t header;
	if (!rapi_session_call(session, REG_OP_TIMEOUT_SECONDS, &header))
		return REG_ERR_IO;
	if (header.protocol_failed) {
		set_detail(detail, header.hresult, 0);
		return REG_ERR_PROTOCOL;
	}
	*out_recv = rapi_session_recv_buffer(session);
	return REG_OK;
}

/* Reads `last_error` and the LONG status that begin every registry reply.
 * REG_OK for ERROR_SUCCESS; REG_END for ERROR_NO_MORE_ITEMS when
 * `end_is_normal`; REG_ERR_DEVICE otherwise. Payload fields exist only after
 * REG_OK, matching registry.c. */
static reg_status_t read_status(rapi_buffer_t *r, bool end_is_normal, reg_detail_t *detail)
{
	uint32_t last_error = 0, status = 0;
	if (!rapi_buffer_read_u32(r, &last_error) || !rapi_buffer_read_u32(r, &status))
		return REG_ERR_MALFORMED;
	set_detail(detail, (int32_t)status, last_error);
	if ((int32_t)status == RAPI_WIN32_ERROR_SUCCESS)
		return REG_OK;
	if (end_is_normal && (int32_t)status == RAPI_WIN32_ERROR_NO_MORE_ITEMS)
		return REG_END;
	return REG_ERR_DEVICE;
}

/* A name buffer of `units` characters, as read back from the wire:
 * `raw` is zero-filled to units*2 bytes, `count` is what the device reported
 * (characters, excluding the NUL). Returns an owned UTF-8 string or NULL if
 * the report is out of bounds or no terminator exists inside the buffer. */
static char *decode_name(const uint8_t *raw, uint32_t units, uint32_t count)
{
	if (count > units) {
		sr_error("registry name length %u exceeds the %u-character buffer offered", count, units);
		return NULL;
	}
	size_t n = 0;
	while (n < units && le16_at(raw + n * 2) != 0)
		n++;
	if (n == units) {
		sr_error("registry name has no terminator inside the %u-character buffer", units);
		return NULL;
	}
	return utf16le_to_utf8_lenient(raw, n);
}

/* Reads the (type, data, cbData) triple shared by QueryValueEx and
 * EnumValue replies into a reg_value_t. `data` is a zero-filled buffer of
 * `cap` bytes. Departure #1: cbData is bounded by `cap` bytes, full stop. */
static reg_status_t read_value_triple(rapi_buffer_t *r, uint8_t *data, uint32_t cap, reg_value_t *out)
{
	/* QueryValueEx replies type -> data -> cbData; EnumValue replies the same
	 * three in the same relative order (the name fields come before them). */
	bool type_present = false, cb_present = false;
	uint32_t type = 0, cb = 0;

	if (!rapi_buffer_read_optional_u32(r, &type_present, &type))
		return REG_ERR_MALFORMED;
	if (!rapi_buffer_read_optional_bytes(r, data, cap))
		return REG_ERR_MALFORMED;
	if (!rapi_buffer_read_optional_u32(r, &cb_present, &cb))
		return REG_ERR_MALFORMED;

	if (!type_present || !cb_present) {
		sr_error("registry value reply lacks the type or size we asked for");
		return REG_ERR_MALFORMED;
	}
	if (cb > cap) {
		sr_error("registry value reports %u bytes but only %u were offered", cb, cap);
		return REG_ERR_MALFORMED;
	}
	return reg_value_from_bytes(type, data, cb, out);
}

/* --------------------------------------------------------- Open / Close */

reg_status_t rapi_op_reg_open_key(rapi_session_t *session, rapi_hkey_t parent, const char *subkey_utf8,
	rapi_hkey_t *out_key, reg_detail_t *detail)
{
	if (!out_key)
		return REG_ERR_BAD_ARGS;
	*out_key = 0;
	set_detail(detail, 0, 0);

	wchar16_t *wsub = NULL;
	if (subkey_utf8) {
		wsub = wstr_from_utf8(subkey_utf8);
		if (!wsub)
			return REG_ERR_BAD_ARGS;
	}

	rapi_buffer_t *send = rapi_session_send_buffer(session);
	bool ok = rapi_session_begin_command(session, RAPI_OP_REG_OPEN_KEY) &&
		  rapi_buffer_write_u32(send, parent) &&
		  rapi_buffer_write_string(send, wsub); /* plain write_string, per registry.c */
	wstr_free(wsub);
	if (!ok)
		return REG_ERR_NOMEM;

	rapi_buffer_t *r;
	reg_status_t st = do_call(session, detail, &r);
	if (st != REG_OK)
		return st;
	st = read_status(r, false, detail);
	if (st != REG_OK)
		return st;

	uint32_t handle = 0;
	if (!rapi_buffer_read_u32(r, &handle))
		return REG_ERR_MALFORMED;
	*out_key = handle;
	return REG_OK;
}

reg_status_t rapi_op_reg_close_key(rapi_session_t *session, rapi_hkey_t key, reg_detail_t *detail)
{
	set_detail(detail, 0, 0);
	if (!rapi_session_begin_command(session, RAPI_OP_REG_CLOSE_KEY) ||
	    !rapi_buffer_write_u32(rapi_session_send_buffer(session), key))
		return REG_ERR_NOMEM;

	rapi_buffer_t *r;
	reg_status_t st = do_call(session, detail, &r);
	if (st != REG_OK)
		return st;
	return read_status(r, false, detail);
}

/* ------------------------------------------------------- QueryValueEx */

static reg_status_t query_value_once(rapi_session_t *session, rapi_hkey_t key, const wchar16_t *wname,
	uint32_t cap, reg_value_t *out, reg_detail_t *detail)
{
	rapi_buffer_t *send = rapi_session_send_buffer(session);
	/* Order per registry.c: hKey, value name (optional string), reserved,
	 * type, data, cbData. Reserved is absent; type and data are out
	 * parameters (send_data 0); cbData is in/out carrying OUR capacity. */
	bool ok = rapi_session_begin_command(session, RAPI_OP_REG_QUERY_VALUE) &&
		  rapi_buffer_write_u32(send, key) &&
		  rapi_buffer_write_optional_string(send, wname) &&
		  rapi_buffer_write_u32(send, 0) &&
		  rapi_buffer_write_optional_out(send, true, sizeof(uint32_t)) &&
		  rapi_buffer_write_optional_out(send, true, cap) &&
		  write_optional_inout_u32(send, cap);
	if (!ok)
		return REG_ERR_NOMEM;

	rapi_buffer_t *r;
	reg_status_t st = do_call(session, detail, &r);
	if (st != REG_OK)
		return st;
	st = read_status(r, false, detail);
	if (st != REG_OK)
		return st;

	uint8_t *data = calloc(1, cap ? cap : 1);
	if (!data)
		return REG_ERR_NOMEM;
	st = read_value_triple(r, data, cap, out);
	free(data);
	return st;
}

reg_status_t rapi_op_reg_query_value(rapi_session_t *session, rapi_hkey_t key, const char *value_name_utf8,
	reg_value_t *out, reg_detail_t *detail)
{
	if (!out)
		return REG_ERR_BAD_ARGS;
	memset(out, 0, sizeof(*out));

	wchar16_t *wname = NULL;
	if (value_name_utf8) {
		wname = wstr_from_utf8(value_name_utf8);
		if (!wname)
			return REG_ERR_BAD_ARGS;
	}

	reg_status_t st;
	uint32_t cap = RAPI_REG_DATA_INITIAL;
	for (;;) {
		st = query_value_once(session, key, wname, cap, out, detail);
		/* What the device sends after a MORE_DATA failure isn't known, so we
		 * don't parse it: just grow and ask again, bounded. */
		if (st == REG_ERR_DEVICE && detail && detail->status == RAPI_WIN32_ERROR_MORE_DATA &&
		    cap < RAPI_REG_DATA_MAX) {
			cap = cap * 2 > RAPI_REG_DATA_MAX ? RAPI_REG_DATA_MAX : cap * 2;
			continue;
		}
		break;
	}
	wstr_free(wname);
	return st;
}

/* ---------------------------------------------------------- EnumValue */

static reg_status_t enum_value_once(rapi_session_t *session, rapi_hkey_t key, uint32_t index, uint32_t data_cap,
	char **out_name, reg_value_t *out, reg_detail_t *detail)
{
	const uint32_t name_units = RAPI_REG_NAME_MAX_UNITS;
	rapi_buffer_t *send = rapi_session_send_buffer(session);
	/* hKey, index, name (out, capacity in BYTES), cbName (in/out, in
	 * CHARACTERS), reserved (absent), type, data, cbData (bytes). */
	bool ok = rapi_session_begin_command(session, RAPI_OP_REG_ENUM_VALUE) &&
		  rapi_buffer_write_u32(send, key) &&
		  rapi_buffer_write_u32(send, index) &&
		  rapi_buffer_write_optional_out(send, true, (size_t)name_units * sizeof(wchar16_t)) &&
		  write_optional_inout_u32(send, name_units) &&
		  rapi_buffer_write_u32(send, 0) &&
		  rapi_buffer_write_optional_out(send, true, sizeof(uint32_t)) &&
		  rapi_buffer_write_optional_out(send, true, data_cap) &&
		  write_optional_inout_u32(send, data_cap);
	if (!ok)
		return REG_ERR_NOMEM;

	rapi_buffer_t *r;
	reg_status_t st = do_call(session, detail, &r);
	if (st != REG_OK)
		return st;
	st = read_status(r, true, detail);
	if (st != REG_OK)
		return st;

	uint8_t *name_raw = calloc(name_units, sizeof(wchar16_t));
	uint8_t *data = calloc(1, data_cap ? data_cap : 1);
	if (!name_raw || !data) {
		free(name_raw);
		free(data);
		return REG_ERR_NOMEM;
	}

	bool cbn_present = false;
	uint32_t cb_name = 0;
	st = REG_ERR_MALFORMED;
	if (rapi_buffer_read_optional_bytes(r, name_raw, (size_t)name_units * sizeof(wchar16_t)) &&
	    rapi_buffer_read_optional_u32(r, &cbn_present, &cb_name) && cbn_present) {
		/* registry.c reads nothing for `reserved` here; next come type/data/cbData. */
		reg_value_t value;
		memset(&value, 0, sizeof(value));
		st = read_value_triple(r, data, data_cap, &value);
		if (st == REG_OK) {
			char *name = decode_name(name_raw, name_units, cb_name);
			if (!name) {
				reg_value_free(&value);
				st = REG_ERR_MALFORMED;
			} else {
				*out_name = name;
				*out = value;
			}
		}
	}
	free(name_raw);
	free(data);
	return st;
}

reg_status_t rapi_op_reg_enum_value(rapi_session_t *session, rapi_hkey_t key, uint32_t index,
	char **out_name, reg_value_t *out, reg_detail_t *detail)
{
	if (!out_name || !out)
		return REG_ERR_BAD_ARGS;
	*out_name = NULL;
	memset(out, 0, sizeof(*out));

	uint32_t cap = RAPI_REG_DATA_INITIAL;
	for (;;) {
		reg_status_t st = enum_value_once(session, key, index, cap, out_name, out, detail);
		if (st == REG_ERR_DEVICE && detail && detail->status == RAPI_WIN32_ERROR_MORE_DATA &&
		    cap < RAPI_REG_DATA_MAX) {
			cap = cap * 2 > RAPI_REG_DATA_MAX ? RAPI_REG_DATA_MAX : cap * 2;
			continue;
		}
		return st;
	}
}

/* ----------------------------------------------------------- EnumKeyEx */

reg_status_t rapi_op_reg_enum_key(rapi_session_t *session, rapi_hkey_t key, uint32_t index,
	char **out_name, uint32_t *last_write_lo, uint32_t *last_write_hi, reg_detail_t *detail)
{
	if (!out_name)
		return REG_ERR_BAD_ARGS;
	*out_name = NULL;
	if (last_write_lo)
		*last_write_lo = 0;
	if (last_write_hi)
		*last_write_hi = 0;

	const uint32_t name_units = RAPI_REG_NAME_MAX_UNITS;
	rapi_buffer_t *send = rapi_session_send_buffer(session);
	/* hKey, index, name (out), cbName (in/out), reserved (absent), class
	 * (absent), cbClass (absent), last-write time (out, 8 bytes). */
	bool ok = rapi_session_begin_command(session, RAPI_OP_REG_ENUM_KEY) &&
		  rapi_buffer_write_u32(send, key) &&
		  rapi_buffer_write_u32(send, index) &&
		  rapi_buffer_write_optional_out(send, true, (size_t)name_units * sizeof(wchar16_t)) &&
		  write_optional_inout_u32(send, name_units) &&
		  rapi_buffer_write_u32(send, 0) &&
		  rapi_buffer_write_u32(send, 0) &&
		  rapi_buffer_write_u32(send, 0) &&
		  rapi_buffer_write_optional_out(send, true, 8);
	if (!ok)
		return REG_ERR_NOMEM;

	rapi_buffer_t *r;
	reg_status_t st = do_call(session, detail, &r);
	if (st != REG_OK)
		return st;
	st = read_status(r, true, detail);
	if (st != REG_OK)
		return st;

	uint8_t *name_raw = calloc(name_units, sizeof(wchar16_t));
	if (!name_raw)
		return REG_ERR_NOMEM;

	bool cbn_present = false, cbc_present = false;
	uint32_t cb_name = 0, cb_class = 0;
	uint8_t ft[8] = { 0 };
	st = REG_ERR_MALFORMED;
	if (rapi_buffer_read_optional_bytes(r, name_raw, (size_t)name_units * sizeof(wchar16_t)) &&
	    rapi_buffer_read_optional_u32(r, &cbn_present, &cb_name) && cbn_present &&
	    rapi_buffer_read_optional_bytes(r, NULL, 0) &&      /* class: not requested */
	    rapi_buffer_read_optional_u32(r, &cbc_present, &cb_class) &&
	    rapi_buffer_read_optional_bytes(r, ft, sizeof(ft))) {
		char *name = decode_name(name_raw, name_units, cb_name);
		if (name) {
			*out_name = name;
			if (last_write_lo)
				*last_write_lo = le32_at(ft);
			if (last_write_hi)
				*last_write_hi = le32_at(ft + 4);
			st = REG_OK;
		}
	}
	free(name_raw);
	return st;
}

/* --------------------------------------------------------- QueryInfoKey */

reg_status_t rapi_op_reg_query_info(rapi_session_t *session, rapi_hkey_t key, reg_keyinfo_t *out,
	reg_detail_t *detail)
{
	if (!out)
		return REG_ERR_BAD_ARGS;
	memset(out, 0, sizeof(*out));

	rapi_buffer_t *send = rapi_session_send_buffer(session);
	/* hKey, class (absent), cbClass (absent), reserved (absent), then seven
	 * out u32s, then the last-write time. Order per registry.c. */
	bool ok = rapi_session_begin_command(session, RAPI_OP_REG_QUERY_INFO) &&
		  rapi_buffer_write_u32(send, key) &&
		  rapi_buffer_write_u32(send, 0) &&
		  rapi_buffer_write_u32(send, 0) &&
		  rapi_buffer_write_u32(send, 0);
	for (int i = 0; ok && i < 7; i++)
		ok = rapi_buffer_write_optional_out(send, true, sizeof(uint32_t));
	ok = ok && rapi_buffer_write_optional_out(send, true, 8);
	if (!ok)
		return REG_ERR_NOMEM;

	rapi_buffer_t *r;
	reg_status_t st = do_call(session, detail, &r);
	if (st != REG_OK)
		return st;
	st = read_status(r, false, detail);
	if (st != REG_OK)
		return st;

	uint32_t *fields[7] = { &out->subkey_count, &out->max_subkey_len, &out->max_class_len, &out->value_count,
				&out->max_value_name_len, &out->max_value_len, &out->security_desc_len };
	bool present = false;
	uint32_t cb_class = 0;
	uint8_t ft[8] = { 0 };

	if (!rapi_buffer_read_optional_bytes(r, NULL, 0) ||       /* class: not requested */
	    !rapi_buffer_read_optional_u32(r, &present, &cb_class))
		goto malformed;
	for (int i = 0; i < 7; i++) {
		if (!rapi_buffer_read_optional_u32(r, &present, fields[i]) || !present)
			goto malformed;
	}
	if (!rapi_buffer_read_optional_bytes(r, ft, sizeof(ft)))
		goto malformed;
	out->last_write_lo = le32_at(ft);
	out->last_write_hi = le32_at(ft + 4);
	return REG_OK;

malformed:
	memset(out, 0, sizeof(*out));
	return REG_ERR_MALFORMED;
}


/* ======================================================================
 * WRITE FAMILY — see registry_ops.h for the contract and evidence status.
 * ====================================================================== */

const char *reg_verify_str(reg_verify_result_t r)
{
	switch (r) {
	case REG_VERIFY_NOT_RUN:         return "not run";
	case REG_VERIFY_OK:              return "ok";
	case REG_VERIFY_READ_FAILED:     return "read-back failed";
	case REG_VERIFY_TYPE_MISMATCH:   return "type mismatch";
	case REG_VERIFY_LENGTH_MISMATCH: return "length mismatch";
	case REG_VERIFY_BYTES_MISMATCH:  return "bytes mismatch";
	}
	return "unknown";
}

/* Appends `units` host UTF-16 units to out as explicit little-endian bytes. */
static void put_le_units(uint8_t *out, const wchar16_t *w, size_t units)
{
	for (size_t i = 0; i < units; i++) {
		out[i * 2] = (uint8_t)(w[i] & 0xff);
		out[i * 2 + 1] = (uint8_t)(w[i] >> 8);
	}
}

reg_status_t reg_encode_sz(const char *utf8, uint8_t **out, uint32_t *len)
{
	if (!utf8 || !out || !len)
		return REG_ERR_BAD_ARGS;
	*out = NULL;
	*len = 0;
	wchar16_t *w = wstr_from_utf8(utf8);
	if (!w)
		return REG_ERR_BAD_ARGS; /* invalid UTF-8 (or allocation); indistinguishable here */
	size_t units = wstr_strlen(w) + 1;
	if (units * 2 > REG_SET_DATA_MAX) {
		wstr_free(w);
		return REG_ERR_BAD_ARGS;
	}
	uint8_t *b = malloc(units * 2);
	if (!b) {
		wstr_free(w);
		return REG_ERR_NOMEM;
	}
	put_le_units(b, w, units); /* includes the NUL unit */
	wstr_free(w);
	*out = b;
	*len = (uint32_t)(units * 2);
	return REG_OK;
}

reg_status_t reg_encode_multi_sz(const char *const *strings, size_t count, uint8_t **out, uint32_t *len)
{
	if (!out || !len || (count > 0 && !strings))
		return REG_ERR_BAD_ARGS;
	*out = NULL;
	*len = 0;

	wchar16_t **wide = calloc(count ? count : 1, sizeof(*wide));
	if (!wide)
		return REG_ERR_NOMEM;
	reg_status_t st = REG_OK;
	size_t total_units = 1; /* the list's final extra NUL */
	for (size_t i = 0; i < count && st == REG_OK; i++) {
		if (!strings[i] || strings[i][0] == '\0') {
			st = REG_ERR_BAD_ARGS;
			break;
		}
		wide[i] = wstr_from_utf8(strings[i]);
		if (!wide[i]) {
			st = REG_ERR_BAD_ARGS;
			break;
		}
		total_units += wstr_strlen(wide[i]) + 1;
		if (total_units * 2 > REG_SET_DATA_MAX)
			st = REG_ERR_BAD_ARGS;
	}
	uint8_t *b = NULL;
	if (st == REG_OK) {
		b = calloc(total_units, 2);
		if (!b)
			st = REG_ERR_NOMEM;
	}
	if (st == REG_OK) {
		size_t pos = 0;
		for (size_t i = 0; i < count; i++) {
			size_t n = wstr_strlen(wide[i]) + 1;
			put_le_units(b + pos * 2, wide[i], n);
			pos += n;
		}
		/* final NUL unit is already zero from calloc */
		*out = b;
		*len = (uint32_t)(total_units * 2);
	}
	for (size_t i = 0; i < count; i++)
		wstr_free(wide[i]);
	free(wide);
	return st;
}

reg_status_t rapi_op_reg_create_key(rapi_session_t *session, rapi_hkey_t parent, const char *subkey_utf8,
	const char *class_utf8, rapi_hkey_t *out_key, uint32_t *out_disposition, reg_detail_t *detail)
{
	if (out_disposition)
		*out_disposition = 0;
	if (!out_key)
		return REG_ERR_BAD_ARGS;
	*out_key = 0;
	set_detail(detail, 0, 0);
	if (!subkey_utf8 || subkey_utf8[0] == '\0')
		return REG_ERR_BAD_ARGS;

	wchar16_t *wsub = wstr_from_utf8(subkey_utf8);
	wchar16_t *wcls = NULL;
	if (!wsub || (class_utf8 && !(wcls = wstr_from_utf8(class_utf8)))) {
		wstr_free(wsub);
		wstr_free(wcls);
		return REG_ERR_BAD_ARGS;
	}
	/* hKey, subkey, class — plain write_string for both, per _CeRegCreateKeyEx;
	 * the remaining Win32 parameters are not sent. */
	rapi_buffer_t *send = rapi_session_send_buffer(session);
	bool ok = rapi_session_begin_command(session, RAPI_OP_REG_CREATE_KEY) &&
		  rapi_buffer_write_u32(send, parent) &&
		  rapi_buffer_write_string(send, wsub) &&
		  rapi_buffer_write_string(send, wcls);
	wstr_free(wsub);
	wstr_free(wcls);
	if (!ok)
		return REG_ERR_NOMEM;

	rapi_buffer_t *r;
	reg_status_t st = do_call(session, detail, &r);
	if (st != REG_OK)
		return st;
	st = read_status(r, false, detail);
	if (st != REG_OK)
		return st;

	uint32_t handle = 0, disposition = 0;
	if (!rapi_buffer_read_u32(r, &handle) || handle == 0)
		return REG_ERR_MALFORMED;
	if (!rapi_buffer_read_u32(r, &disposition)) {
		/* The device opened the key but we can't tell how: don't leak its handle. */
		(void)rapi_op_reg_close_key(session, handle, NULL);
		return REG_ERR_MALFORMED;
	}
	*out_key = handle;
	if (out_disposition)
		*out_disposition = disposition;
	return REG_OK;
}

reg_status_t rapi_op_reg_set_value(rapi_session_t *session, rapi_hkey_t key, const char *value_name_utf8,
	uint32_t type, const uint8_t *data, uint32_t data_len, reg_detail_t *detail)
{
	set_detail(detail, 0, 0);
	if ((data_len > 0 && !data) || (!data && data_len != 0) || data_len > REG_SET_DATA_MAX)
		return REG_ERR_BAD_ARGS;
	if ((type == RAPI_REG_DWORD || type == RAPI_REG_DWORD_BIG_ENDIAN) && data_len != 4)
		return REG_ERR_BAD_ARGS;
	if ((type == RAPI_REG_SZ || type == RAPI_REG_EXPAND_SZ || type == RAPI_REG_MULTI_SZ) && (data_len % 2) != 0)
		return REG_ERR_BAD_ARGS;

	wchar16_t *wname = NULL;
	if (value_name_utf8 && !(wname = wstr_from_utf8(value_name_utf8)))
		return REG_ERR_BAD_ARGS;

	/* hKey, name (optional string), type, data (optional block, send_data 1),
	 * cbData in BYTES — per _CeRegSetValueEx. */
	rapi_buffer_t *send = rapi_session_send_buffer(session);
	bool ok = rapi_session_begin_command(session, RAPI_OP_REG_SET_VALUE) &&
		  rapi_buffer_write_u32(send, key) &&
		  rapi_buffer_write_optional_string(send, wname) &&
		  rapi_buffer_write_u32(send, type) &&
		  rapi_buffer_write_optional_inout(send, data, data_len) &&
		  rapi_buffer_write_u32(send, data_len);
	wstr_free(wname);
	if (!ok)
		return REG_ERR_NOMEM;

	rapi_buffer_t *r;
	reg_status_t st = do_call(session, detail, &r);
	if (st != REG_OK)
		return st;
	return read_status(r, false, detail);
}

reg_status_t rapi_op_reg_set_dword(rapi_session_t *session, rapi_hkey_t key, const char *value_name_utf8,
	uint32_t value, reg_detail_t *detail)
{
	uint8_t le[4] = { (uint8_t)value, (uint8_t)(value >> 8), (uint8_t)(value >> 16), (uint8_t)(value >> 24) };
	return rapi_op_reg_set_value(session, key, value_name_utf8, RAPI_REG_DWORD, le, 4, detail);
}

reg_status_t rapi_op_reg_set_string(rapi_session_t *session, rapi_hkey_t key, const char *value_name_utf8,
	const char *value_utf8, reg_detail_t *detail)
{
	uint8_t *bytes = NULL;
	uint32_t len = 0;
	reg_status_t st = reg_encode_sz(value_utf8, &bytes, &len);
	if (st != REG_OK) {
		set_detail(detail, 0, 0);
		return st;
	}
	st = rapi_op_reg_set_value(session, key, value_name_utf8, RAPI_REG_SZ, bytes, len, detail);
	free(bytes);
	return st;
}

reg_status_t rapi_op_reg_set_value_verified(rapi_session_t *session, rapi_hkey_t key, const char *value_name_utf8,
	uint32_t type, const uint8_t *data, uint32_t data_len, reg_verify_result_t *verify, reg_detail_t *detail)
{
	if (verify)
		*verify = REG_VERIFY_NOT_RUN;
	reg_status_t st = rapi_op_reg_set_value(session, key, value_name_utf8, type, data, data_len, detail);
	if (st != REG_OK)
		return st;

	reg_value_t v;
	reg_status_t qs = rapi_op_reg_query_value(session, key, value_name_utf8, &v, detail);
	reg_verify_result_t res;
	if (qs != REG_OK) {
		res = REG_VERIFY_READ_FAILED;
	} else {
		if (v.type != type)
			res = REG_VERIFY_TYPE_MISMATCH;
		else if (v.byte_len != data_len)
			res = REG_VERIFY_LENGTH_MISMATCH;
		else if (data_len > 0 && memcmp(v.bytes, data, data_len) != 0)
			res = REG_VERIFY_BYTES_MISMATCH;
		else
			res = REG_VERIFY_OK;
		reg_value_free(&v);
	}
	if (verify)
		*verify = res;
	return res == REG_VERIFY_OK ? REG_OK : REG_ERR_VERIFY;
}

static reg_status_t delete_common(rapi_session_t *session, uint32_t opcode, rapi_hkey_t key, const char *name_utf8,
	bool name_required, reg_detail_t *detail)
{
	set_detail(detail, 0, 0);
	if (name_required && (!name_utf8 || name_utf8[0] == '\0'))
		return REG_ERR_BAD_ARGS;
	wchar16_t *wname = NULL;
	if (name_utf8 && !(wname = wstr_from_utf8(name_utf8)))
		return REG_ERR_BAD_ARGS;
	/* hKey, optional string — per _CeRegDeleteValue / _CeRegDeleteKey. */
	bool ok = rapi_session_begin_command(session, opcode) &&
		  rapi_buffer_write_u32(rapi_session_send_buffer(session), key) &&
		  rapi_buffer_write_optional_string(rapi_session_send_buffer(session), wname);
	wstr_free(wname);
	if (!ok)
		return REG_ERR_NOMEM;
	rapi_buffer_t *r;
	reg_status_t st = do_call(session, detail, &r);
	if (st != REG_OK)
		return st;
	return read_status(r, false, detail);
}

reg_status_t rapi_op_reg_delete_value(rapi_session_t *session, const reg_policy_t *policy, rapi_hkey_t key,
	const char *value_name_utf8, reg_detail_t *detail)
{
	set_detail(detail, 0, 0);
	if (!policy || !(policy->allow & REG_ALLOW_DELETE_VALUE))
		return REG_ERR_DENIED;
	return delete_common(session, RAPI_OP_REG_DELETE_VALUE, key, value_name_utf8, false, detail);
}

reg_status_t rapi_op_reg_delete_key(rapi_session_t *session, const reg_policy_t *policy, rapi_hkey_t parent,
	const char *subkey_utf8, reg_detail_t *detail)
{
	set_detail(detail, 0, 0);
	if (!policy || !(policy->allow & REG_ALLOW_DELETE_KEY))
		return REG_ERR_DENIED;
	return delete_common(session, RAPI_OP_REG_DELETE_KEY, parent, subkey_utf8, true, detail);
}
