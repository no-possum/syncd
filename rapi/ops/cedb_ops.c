/* SPDX-License-Identifier: MIT */
/*
 * cedb_ops.c — see cedb_ops.h for the contract, the untrusted-input stance,
 * and docs/architecture/RAPI.md for the wire ledger. Reference: the original
 * database.c and misc.c's _CeOidGetInfo, with every hazard the roadmap
 * lists for them (unsigned underflow, unchecked offsets, switch without a
 * default, wrong-pointer free) deliberately not reproduced.
 */
#define _DEFAULT_SOURCE
#include "cedb_ops.h"
#include "../../support/byteorder.h"
#include "../../support/log.h"
#include "../../support/wstr.h"

#include <stdlib.h>
#include <string.h>

#define CEDB_OP_TIMEOUT_SECONDS RAPI_OP_DEFAULT_TIMEOUT_SECONDS

/* ---------------------------------------------------------------- strings */

const char *cedb_status_str(cedb_status_t status)
{
	switch (status) {
	case CEDB_OK:                   return "ok";
	case CEDB_END:                  return "end of data";
	case CEDB_ERR_BAD_ARGS:         return "bad arguments";
	case CEDB_ERR_UNSUPPORTED_SEEK: return "seek type not supported over RAPI";
	case CEDB_ERR_IO:               return "I/O error";
	case CEDB_ERR_PROTOCOL:         return "RAPI protocol failure";
	case CEDB_ERR_DEVICE:           return "device reported failure";
	case CEDB_ERR_MALFORMED:        return "malformed reply";
	case CEDB_ERR_NOMEM:            return "out of memory";
	case CEDB_ERR_DENIED:           return "destructive operation not allowed by policy";
	case CEDB_ERR_VERIFY:           return "write succeeded but read-back verification failed";
	}
	return "unknown status";
}

const char *cedb_value_type_str(cedb_value_type_t type)
{
	switch (type) {
	case CEDB_V_I2:       return "I2";
	case CEDB_V_I4:       return "I4";
	case CEDB_V_UI2:      return "UI2";
	case CEDB_V_UI4:      return "UI4";
	case CEDB_V_BOOL:     return "BOOL";
	case CEDB_V_R8:       return "R8";
	case CEDB_V_FILETIME: return "FILETIME";
	case CEDB_V_LPWSTR:   return "LPWSTR";
	case CEDB_V_BLOB:     return "BLOB";
	case CEDB_V_UNKNOWN:  return "UNKNOWN";
	}
	return "UNKNOWN";
}

/* ------------------------------------------------------------------ frees */

void cedb_record_free(cedb_record_t *record)
{
	if (!record)
		return;
	if (record->props) {
		for (uint16_t i = 0; i < record->count; i++) {
			free(record->props[i].str);
			free(record->props[i].blob);
		}
		free(record->props);
	}
	free(record->raw);
	memset(record, 0, sizeof(*record));
}

void cedb_dbinfo_free(cedb_dbinfo_t *info)
{
	if (!info)
		return;
	free(info->name);
	memset(info, 0, sizeof(*info));
}

void cedb_oidinfo_free(cedb_oidinfo_t *info)
{
	if (!info)
		return;
	cedb_dbinfo_free(&info->db);
	memset(info, 0, sizeof(*info));
}

void cedb_dbinfo_list_free(cedb_dbinfo_t *list, size_t count)
{
	if (!list)
		return;
	for (size_t i = 0; i < count; i++)
		free(list[i].name);
	free(list);
}

/* ------------------------------------------------------- byte-level reads */

/* Explicit little-endian loads from an arbitrary (possibly unaligned)
 * position — never a cast-and-dereference. */
static uint16_t le16_at(const uint8_t *p)
{
	return (uint16_t)(p[0] | (p[1] << 8));
}

static uint32_t le32_at(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t le64_at(const uint8_t *p)
{
	return (uint64_t)le32_at(p) | ((uint64_t)le32_at(p + 4) << 32);
}

/*
 * Converts `units` UTF-16LE code units starting at `p` into a malloc'd UTF-8
 * string, requiring a NUL terminator among them (the string ends at the
 * first NUL). Returns NULL if none is found — a string that runs off the end
 * of its field is rejected, not silently truncated or read past.
 */
static char *utf16le_field_to_utf8(const uint8_t *p, size_t units)
{
	size_t len = 0;
	while (len < units && le16_at(p + len * 2) != 0)
		len++;
	if (len == units)
		return NULL; /* no terminator inside the field */

	wchar16_t *tmp = malloc((len ? len : 1) * sizeof(wchar16_t));
	if (!tmp)
		return NULL;
	for (size_t i = 0; i < len; i++)
		tmp[i] = le16_at(p + i * 2);
	char *utf8 = wstr_to_utf8(tmp, len);
	free(tmp);
	return utf8;
}

/* ---------------------------------------------- property buffer decoding */

static cedb_value_type_t decode_type(uint16_t base)
{
	switch (base) {
	case CEDB_VT_I2:       return CEDB_V_I2;
	case CEDB_VT_I4:       return CEDB_V_I4;
	case CEDB_VT_UI2:      return CEDB_V_UI2;
	case CEDB_VT_UI4:      return CEDB_V_UI4;
	case CEDB_VT_BOOL:     return CEDB_V_BOOL;
	case CEDB_VT_R8:       return CEDB_V_R8;
	case CEDB_VT_FILETIME: return CEDB_V_FILETIME;
	case CEDB_VT_LPWSTR:   return CEDB_V_LPWSTR;
	case CEDB_VT_BLOB:     return CEDB_V_BLOB;
	default:               return CEDB_V_UNKNOWN;
	}
}

cedb_status_t cedb_parse_property_buffer(const uint8_t *buf, size_t size, uint16_t count, cedb_record_t *out)
{
	memset(out, 0, sizeof(*out));

	if (!buf && size > 0)
		return CEDB_ERR_BAD_ARGS;

	/* count is 16 bits, so this can't overflow; the point of the check is
	 * the one the original skipped — recv_size - array_size would have
	 * wrapped to ~4 billion on a short reply. */
	const size_t array_size = (size_t)count * 16;
	if (array_size > size) {
		sr_error("property buffer of %zu bytes can't hold %u 16-byte entries", size, (unsigned)count);
		return CEDB_ERR_MALFORMED;
	}

	if (count > 0) {
		out->props = calloc(count, sizeof(cedb_prop_t));
		if (!out->props)
			return CEDB_ERR_NOMEM;
	}
	out->count = count;

	if (size > 0) {
		out->raw = malloc(size);
		if (!out->raw) {
			cedb_record_free(out);
			return CEDB_ERR_NOMEM;
		}
		memcpy(out->raw, buf, size);
		out->raw_len = (uint32_t)size;
	}

	for (uint16_t i = 0; i < count; i++) {
		const uint8_t *e = buf + (size_t)i * 16; /* ALWAYS 16 bytes per entry, whatever the type */
		cedb_prop_t *p = &out->props[i];

		p->propid = le32_at(e);
		p->len_data = le16_at(e + 4);
		p->flags = le16_at(e + 6);
		memcpy(p->raw_value, e + 8, 8);
		p->type_raw = (uint16_t)(p->propid & 0xffffu);
		p->empty = (p->type_raw & CEDB_VT_FLAG_EMPTY) != 0;
		p->type = decode_type((uint16_t)(p->type_raw & ~CEDB_VT_FLAG_EMPTY));

		if (p->empty)
			continue; /* no value to decode; raw bytes stay available */

		const uint8_t *v = p->raw_value;
		switch (p->type) {
		case CEDB_V_I2:
			p->i = (int16_t)le16_at(v);
			break;
		case CEDB_V_UI2:
		case CEDB_V_BOOL: /* 16-bit on this wire per the original reader (see docs/architecture/RAPI.md) */
			p->u = le16_at(v);
			break;
		case CEDB_V_I4:
			p->i = (int32_t)le32_at(v);
			break;
		case CEDB_V_UI4:
			p->u = le32_at(v);
			break;
		case CEDB_V_R8: {
			uint64_t bits = le64_at(v);
			memcpy(&p->r8, &bits, sizeof(p->r8));
			break;
		}
		case CEDB_V_FILETIME:
			p->filetime_lo = le32_at(v);
			p->filetime_hi = le32_at(v + 4);
			break;
		case CEDB_V_LPWSTR: {
			uint32_t off = le32_at(v);
			/* Offsets are from the start of the WHOLE buffer, so a valid one
			 * lands past the entry array and inside the buffer. */
			if (off < array_size || off >= size) {
				sr_error("prop %u (propid 0x%08x): string offset 0x%x outside data area [0x%zx, 0x%zx)",
					(unsigned)i, p->propid, off, array_size, size);
				cedb_record_free(out);
				return CEDB_ERR_MALFORMED;
			}
			p->str = utf16le_field_to_utf8(buf + off, (size - off) / sizeof(wchar16_t));
			if (!p->str) {
				sr_error("prop %u (propid 0x%08x): string at 0x%x is unterminated or unconvertible",
					(unsigned)i, p->propid, off);
				cedb_record_free(out);
				return CEDB_ERR_MALFORMED;
			}
			break;
		}
		case CEDB_V_BLOB: {
			uint32_t len = le32_at(v);
			uint32_t off = le32_at(v + 4);
			if (len == 0)
				break; /* empty blob: its offset carries no meaning */
			if (off < array_size || (uint64_t)off + len > size) {
				sr_error("prop %u (propid 0x%08x): blob [0x%x, +0x%x) outside data area (buffer is 0x%zx)",
					(unsigned)i, p->propid, off, len, size);
				cedb_record_free(out);
				return CEDB_ERR_MALFORMED;
			}
			p->blob = malloc(len);
			if (!p->blob) {
				cedb_record_free(out);
				return CEDB_ERR_NOMEM;
			}
			memcpy(p->blob, buf + off, len);
			p->blob_len = len;
			break;
		}
		case CEDB_V_UNKNOWN:
			break; /* raw_value is preserved; nothing to decode, nothing to desync */
		}
	}

	return CEDB_OK;
}

/* ------------------------------------------------------------- call glue */

/* Sends the already-built request and receives the reply, mapping the two
 * failure layers (I/O, RAPI-level) onto status codes. On CEDB_OK the reply is
 * in *out_recv, positioned just past the generic result header. */
static cedb_status_t do_call(rapi_session_t *session, uint32_t *out_last_error, rapi_buffer_t **out_recv)
{
	rapi_response_header_t header;
	if (!rapi_session_call(session, CEDB_OP_TIMEOUT_SECONDS, &header))
		return CEDB_ERR_IO;
	if (header.protocol_failed) {
		if (out_last_error)
			*out_last_error = (uint32_t)header.hresult;
		return CEDB_ERR_PROTOCOL;
	}
	*out_recv = rapi_session_recv_buffer(session);
	return CEDB_OK;
}

static void set_last_error(uint32_t *out_last_error, uint32_t value)
{
	if (out_last_error)
		*out_last_error = value;
}

/* -------------------------------------------------------- FindAll (0x2c) */

/* Smallest number of wire bytes one database entry can occupy under `f`; used
 * to refuse an absurd count BEFORE allocating for it. */
static size_t fad_min_entry_size(uint16_t f)
{
	size_t n = 0;
	if (f & CEDB_FAD_OID)            n += 4;
	if (f & CEDB_FAD_NAME)           n += 4 + 2; /* length word + at least a lone terminator */
	if (f & CEDB_FAD_FLAGS)          n += 4;
	if (f & CEDB_FAD_TYPE)           n += 4;
	if (f & CEDB_FAD_NUM_RECORDS)    n += 2;
	if (f & CEDB_FAD_NUM_SORT_ORDER) n += 2;
	if (f & CEDB_FAD_SIZE)           n += 4;
	if (f & CEDB_FAD_LAST_MODIFIED)  n += 8;
	if (f & CEDB_FAD_SORT_SPECS)     n += CEDB_MAX_SORT_ORDER * 8;
	return n;
}

static bool read_sort_specs(rapi_buffer_t *r, cedb_dbinfo_t *d)
{
	for (int j = 0; j < CEDB_MAX_SORT_ORDER; j++) {
		if (!rapi_buffer_read_u32(r, &d->sort[j].propid) || !rapi_buffer_read_u32(r, &d->sort[j].flags))
			return false;
	}
	return true;
}

/*
 * Hardware finding (2026-10-11): the device always sends all four sort-spec
 * slots, but only the first `num_sort_order` are meaningful — the rest are
 * uninitialized device memory (a one-sort database showed slots holding
 * 0x01ff25b4 / 0x8005d65c). Zero them so callers can't mistake leftovers for
 * real sort orders (or leak them into a dump). Needs both fields to know
 * which slots are real; if either wasn't requested, leave things as read.
 */
static void clear_unused_sort_slots(cedb_dbinfo_t *d)
{
	if (!(d->valid_fields & CEDB_FAD_SORT_SPECS) || !(d->valid_fields & CEDB_FAD_NUM_SORT_ORDER))
		return;
	for (unsigned j = d->num_sort_order; j < CEDB_MAX_SORT_ORDER; j++) {
		d->sort[j].propid = 0;
		d->sort[j].flags = 0;
	}
}

/* Reads `units` UTF-16LE units (already bounds-checked by the caller against
 * the buffer) into an owned UTF-8 name, requiring a terminator. */
static char *read_name(rapi_buffer_t *r, uint32_t units)
{
	uint8_t *raw = malloc((size_t)units * 2);
	if (!raw)
		return NULL;
	char *name = NULL;
	if (rapi_buffer_read_bytes(r, raw, (size_t)units * 2))
		name = utf16le_field_to_utf8(raw, units);
	free(raw);
	return name;
}

cedb_status_t rapi_op_find_all_databases(rapi_session_t *session, uint32_t dbtype, uint16_t fad_flags,
	cedb_dbinfo_t **out_list, uint16_t *out_count, uint32_t *out_last_error)
{
	if (!out_list || !out_count)
		return CEDB_ERR_BAD_ARGS;
	*out_list = NULL;
	*out_count = 0;
	set_last_error(out_last_error, 0);

	rapi_buffer_t *send = rapi_session_send_buffer(session);
	if (!rapi_session_begin_command(session, RAPI_OP_FIND_ALL_DATABASES) ||
	    !rapi_buffer_write_u32(send, dbtype) ||
	    !rapi_buffer_write_u16(send, fad_flags))
		return CEDB_ERR_NOMEM;

	rapi_buffer_t *r;
	cedb_status_t st = do_call(session, out_last_error, &r);
	if (st != CEDB_OK)
		return st;

	/* NOTE: no last_error/result prefix on this reply — it is the u16 count
	 * directly after the generic header (original _CeFindAllDatabases). */
	uint16_t count = 0;
	if (!rapi_buffer_read_u16(r, &count))
		return CEDB_ERR_MALFORMED;
	if (count == 0)
		return CEDB_OK;

	size_t min_entry = fad_min_entry_size(fad_flags);
	if (min_entry > 0 && (size_t)count > rapi_buffer_remaining(r) / min_entry) {
		sr_error("FindAllDatabases: count %u can't fit in the %zu bytes received (>= %zu per entry)",
			(unsigned)count, rapi_buffer_remaining(r), min_entry);
		return CEDB_ERR_MALFORMED;
	}

	cedb_dbinfo_t *list = calloc(count, sizeof(*list));
	if (!list)
		return CEDB_ERR_NOMEM;

	for (uint16_t parsed = 0; parsed < count; parsed++) {
		cedb_dbinfo_t *d = &list[parsed];
		d->valid_fields = fad_flags;
		uint32_t name_units = 0;

		if ((fad_flags & CEDB_FAD_OID) && !rapi_buffer_read_u32(r, &d->oid))
			goto fail;
		if ((fad_flags & CEDB_FAD_NAME) && !rapi_buffer_read_u32(r, &name_units))
			goto fail;
		if ((fad_flags & CEDB_FAD_FLAGS) && !rapi_buffer_read_u32(r, &d->flags))
			goto fail;

		if (fad_flags & CEDB_FAD_NAME) {
			/* The name DATA comes after the flags word (not next to its length). */
			if (name_units == 0) {
				sr_error("FindAllDatabases: entry %u has a zero-length name", (unsigned)(d - list));
				goto fail;
			}
			if (name_units > CEDB_NAME_MAX_UNITS || name_units > rapi_buffer_remaining(r) / 2) {
				sr_error("FindAllDatabases: entry %u name length %u is implausible or exceeds the reply",
					(unsigned)(d - list), name_units);
				goto fail;
			}
			d->name = read_name(r, name_units);
			if (!d->name) {
				sr_error("FindAllDatabases: entry %u name is unterminated or unreadable", (unsigned)(d - list));
				goto fail;
			}
		}

		if ((fad_flags & CEDB_FAD_TYPE) && !rapi_buffer_read_u32(r, &d->type))
			goto fail;
		if ((fad_flags & CEDB_FAD_NUM_RECORDS) && !rapi_buffer_read_u16(r, &d->num_records))
			goto fail;
		if ((fad_flags & CEDB_FAD_NUM_SORT_ORDER) && !rapi_buffer_read_u16(r, &d->num_sort_order))
			goto fail;
		if ((fad_flags & CEDB_FAD_SIZE) && !rapi_buffer_read_u32(r, &d->size))
			goto fail;
		if ((fad_flags & CEDB_FAD_LAST_MODIFIED) &&
		    (!rapi_buffer_read_u32(r, &d->last_mod_lo) || !rapi_buffer_read_u32(r, &d->last_mod_hi)))
			goto fail;
		if ((fad_flags & CEDB_FAD_SORT_SPECS) && !read_sort_specs(r, d))
			goto fail;
		clear_unused_sort_slots(d);
	}

	*out_list = list;
	*out_count = count;
	return CEDB_OK;

fail:
	/* calloc'd, so entries past the failing one hold no name: freeing all
	 * `count` is exact. (The original freed the pointer-to-the-caller's-
	 * pointer here instead of the array.) */
	cedb_dbinfo_list_free(list, count);
	return CEDB_ERR_MALFORMED;
}

/* ------------------------------------------- FindFirst/FindNext (0x0a/b) */

cedb_status_t rapi_op_find_first_database(rapi_session_t *session, uint32_t dbtype,
	rapi_handle_t *out_enum, uint32_t *out_last_error)
{
	if (!out_enum)
		return CEDB_ERR_BAD_ARGS;
	*out_enum = RAPI_INVALID_HANDLE;
	set_last_error(out_last_error, 0);

	if (!rapi_session_begin_command(session, RAPI_OP_FIND_FIRST_DATABASE) ||
	    !rapi_buffer_write_u32(rapi_session_send_buffer(session), dbtype))
		return CEDB_ERR_NOMEM;

	rapi_buffer_t *r;
	cedb_status_t st = do_call(session, out_last_error, &r);
	if (st != CEDB_OK)
		return st;

	uint32_t last_error = 0, handle = 0;
	if (!rapi_buffer_read_u32(r, &last_error) || !rapi_buffer_read_u32(r, &handle))
		return CEDB_ERR_MALFORMED;
	set_last_error(out_last_error, last_error);

	if (handle == RAPI_INVALID_HANDLE)
		return CEDB_ERR_DEVICE;
	*out_enum = handle;
	return CEDB_OK;
}

cedb_status_t rapi_op_find_next_database(rapi_session_t *session, rapi_handle_t enum_handle,
	uint32_t *out_oid, uint32_t *out_last_error)
{
	if (!out_oid)
		return CEDB_ERR_BAD_ARGS;
	*out_oid = 0;
	set_last_error(out_last_error, 0);

	if (!rapi_session_begin_command(session, RAPI_OP_FIND_NEXT_DATABASE) ||
	    !rapi_buffer_write_u32(rapi_session_send_buffer(session), enum_handle))
		return CEDB_ERR_NOMEM;

	rapi_buffer_t *r;
	cedb_status_t st = do_call(session, out_last_error, &r);
	if (st != CEDB_OK)
		return st;

	uint32_t last_error = 0, oid = 0;
	if (!rapi_buffer_read_u32(r, &last_error) || !rapi_buffer_read_u32(r, &oid))
		return CEDB_ERR_MALFORMED;
	set_last_error(out_last_error, last_error);

	if (oid == 0) {
		/* Hardware (2026-10-18, ls --enum): the device ends an enumeration
		 * with last_error == ERROR_NO_MORE_ITEMS (0x103), never 0. Accept
		 * exactly that, so a reply that merely returns oid 0 with no error
		 * (a truncated listing) is a device failure, not a clean end. */
		return last_error == CEDB_ERROR_NO_MORE_ITEMS ? CEDB_END : CEDB_ERR_DEVICE;
	}
	*out_oid = oid;
	return CEDB_OK;
}

/* ------------------------------------------------------ OidGetInfo (0x0c) */

cedb_status_t rapi_op_oid_get_info(rapi_session_t *session, uint32_t oid, cedb_oidinfo_t *out,
	uint32_t *out_last_error)
{
	if (!out)
		return CEDB_ERR_BAD_ARGS;
	memset(out, 0, sizeof(*out));
	set_last_error(out_last_error, 0);

	if (!rapi_session_begin_command(session, RAPI_OP_OID_GET_INFO) ||
	    !rapi_buffer_write_u32(rapi_session_send_buffer(session), oid))
		return CEDB_ERR_NOMEM;

	rapi_buffer_t *r;
	cedb_status_t st = do_call(session, out_last_error, &r);
	if (st != CEDB_OK)
		return st;

	uint32_t last_error = 0, result = 0;
	if (!rapi_buffer_read_u32(r, &last_error) || !rapi_buffer_read_u32(r, &result))
		return CEDB_ERR_MALFORMED;
	set_last_error(out_last_error, last_error);
	if (!result)
		return CEDB_ERR_DEVICE; /* nothing trustworthy follows a failed call */

	uint16_t obj_type = 0;
	if (!rapi_buffer_read_u16(r, &obj_type))
		return CEDB_ERR_MALFORMED;
	out->obj_type = obj_type;

	switch (obj_type) {
	case CEDB_OBJTYPE_INVALID:
	case CEDB_OBJTYPE_DELETED:
		return CEDB_OK;

	case CEDB_OBJTYPE_FILE:
	case CEDB_OBJTYPE_DIRECTORY: {
		/* Consumed, not decoded (file_ops owns files). Bounded skip — the
		 * original blitted `size` bytes into a fixed struct unchecked. */
		uint16_t size = 0;
		if (!rapi_buffer_read_u16(r, &size) || !rapi_buffer_skip(r, size))
			goto malformed;
		return CEDB_OK;
	}

	case CEDB_OBJTYPE_RECORD:
		if (!rapi_buffer_read_u32(r, &out->record_parent_oid))
			goto malformed;
		return CEDB_OK;

	case CEDB_OBJTYPE_DATABASE: {
		cedb_dbinfo_t *d = &out->db;
		uint16_t size = 0;
		if (!rapi_buffer_read_u16(r, &size))
			goto malformed;
		/* `size` covers the flags word plus the name bytes. */
		if (size < 4 || (size_t)size > rapi_buffer_remaining(r)) {
			sr_error("OidGetInfo: database block size %u is invalid or exceeds the %zu bytes left",
				(unsigned)size, rapi_buffer_remaining(r));
			goto malformed;
		}
		if (!rapi_buffer_read_u32(r, &d->flags))
			goto malformed;

		size_t name_bytes = (size_t)size - 4;
		size_t units = name_bytes / 2;
		if (units == 0 || units > CEDB_NAME_MAX_UNITS) {
			sr_error("OidGetInfo: database name of %zu units is empty or implausible", units);
			goto malformed;
		}
		d->name = read_name(r, (uint32_t)units);
		if (!d->name) {
			sr_error("OidGetInfo: database name is unterminated or unreadable");
			goto malformed;
		}
		if (name_bytes & 1 && !rapi_buffer_skip(r, 1)) /* a stray odd byte, if any */
			goto malformed;

		if (!rapi_buffer_read_u32(r, &d->type) ||
		    !rapi_buffer_read_u16(r, &d->num_records) ||
		    !rapi_buffer_read_u16(r, &d->num_sort_order) ||
		    !rapi_buffer_read_u32(r, &d->size) ||
		    !rapi_buffer_read_u32(r, &d->last_mod_lo) ||
		    !rapi_buffer_read_u32(r, &d->last_mod_hi) ||
		    !read_sort_specs(r, d))
			goto malformed;
		d->valid_fields = CEDB_FAD_ALL & ~CEDB_FAD_OID;
		clear_unused_sort_slots(d);
		return CEDB_OK;
	}

	default:
		sr_error("OidGetInfo: unknown object type %u", (unsigned)obj_type);
		goto malformed;
	}

malformed:
	cedb_oidinfo_free(out);
	return CEDB_ERR_MALFORMED;
}

/* ------------------------------------------------------ OpenDatabase (0x0e) */

cedb_status_t rapi_op_open_database(rapi_session_t *session, uint32_t oid, const char *name_utf8,
	uint32_t sort_propid, uint32_t open_flags, rapi_handle_t *out_handle, uint32_t *out_oid,
	uint32_t *out_last_error)
{
	if (!out_handle)
		return CEDB_ERR_BAD_ARGS;
	*out_handle = RAPI_INVALID_HANDLE;
	if (out_oid)
		*out_oid = oid;
	set_last_error(out_last_error, 0);

	if (oid == 0 && (!name_utf8 || name_utf8[0] == '\0'))
		return CEDB_ERR_BAD_ARGS;

	/* Convert the name BEFORE starting the command, so a bad name can't leave
	 * a half-built request in the send buffer. */
	wchar16_t *wname = NULL;
	if (oid == 0) {
		wname = wstr_from_utf8(name_utf8);
		if (!wname)
			return CEDB_ERR_BAD_ARGS;
	}

	rapi_buffer_t *send = rapi_session_send_buffer(session);
	bool ok = rapi_session_begin_command(session, RAPI_OP_OPEN_DATABASE) &&
		  rapi_buffer_write_u32(send, oid) &&
		  rapi_buffer_write_u32(send, sort_propid) &&
		  rapi_buffer_write_u32(send, open_flags);
	if (ok && wname)
		ok = rapi_buffer_write_string(send, wname);
	wstr_free(wname);
	if (!ok)
		return CEDB_ERR_NOMEM;

	rapi_buffer_t *r;
	cedb_status_t st = do_call(session, out_last_error, &r);
	if (st != CEDB_OK)
		return st;

	uint32_t last_error = 0, handle = 0;
	if (!rapi_buffer_read_u32(r, &last_error) || !rapi_buffer_read_u32(r, &handle))
		return CEDB_ERR_MALFORMED;
	set_last_error(out_last_error, last_error);

	if (handle == RAPI_INVALID_HANDLE)
		return CEDB_ERR_DEVICE;

	if (oid == 0 && rapi_buffer_remaining(r) >= 4) {
		uint32_t resolved = 0;
		if (!rapi_buffer_read_u32(r, &resolved))
			return CEDB_ERR_MALFORMED;
		if (out_oid)
			*out_oid = resolved;
	}

	*out_handle = handle;
	return CEDB_OK;
}

/* ------------------------------------------------ ReadRecordProps (0x10) */

cedb_status_t rapi_op_read_record_props(rapi_session_t *session, rapi_handle_t db_handle,
	uint32_t read_flags, cedb_record_t *out, uint32_t *out_last_error)
{
	if (!out)
		return CEDB_ERR_BAD_ARGS;
	memset(out, 0, sizeof(*out));
	set_last_error(out_last_error, 0);

	rapi_buffer_t *send = rapi_session_send_buffer(session);
	/* hdb, flags, three zero words, a zero u16 — sent exactly as the original
	 * does. The meaning of the zeros is unknown (the original never
	 * implemented property filtering); every property comes back. */
	if (!rapi_session_begin_command(session, RAPI_OP_READ_RECORD_PROPS) ||
	    !rapi_buffer_write_u32(send, db_handle) ||
	    !rapi_buffer_write_u32(send, read_flags) ||
	    !rapi_buffer_write_u32(send, 0) ||
	    !rapi_buffer_write_u32(send, 0) ||
	    !rapi_buffer_write_u32(send, 0) ||
	    !rapi_buffer_write_u16(send, 0))
		return CEDB_ERR_NOMEM;

	rapi_buffer_t *r;
	cedb_status_t st = do_call(session, out_last_error, &r);
	if (st != CEDB_OK)
		return st;

	uint32_t last_error = 0, oid = 0;
	if (!rapi_buffer_read_u32(r, &last_error) || !rapi_buffer_read_u32(r, &oid))
		return CEDB_ERR_MALFORMED;
	set_last_error(out_last_error, last_error);

	if (oid == 0) {
		/* End of data (or a failure). We don't insist on the size fields
		 * being present here — whether the device sends them on this path
		 * is unconfirmed (docs/architecture/RAPI.md) — and each reply is its
		 * own frame, so leftover bytes can't desync anything. */
		return last_error == CEDB_ERROR_NO_MORE_ITEMS ? CEDB_END : CEDB_ERR_DEVICE;
	}

	uint32_t recv_size = 0;
	uint16_t prop_count = 0;
	if (!rapi_buffer_read_u32(r, &recv_size) || !rapi_buffer_read_u16(r, &prop_count))
		return CEDB_ERR_MALFORMED;

	if (recv_size > CEDB_RECORD_MAX_BYTES || recv_size > rapi_buffer_remaining(r)) {
		sr_error("ReadRecordProps: declared buffer of %u bytes is implausible or exceeds the %zu received",
			recv_size, rapi_buffer_remaining(r));
		return CEDB_ERR_MALFORMED;
	}

	/* Parse straight out of the frame buffer into owned, exactly-sized
	 * allocations (no per-record multi-megabyte scratch buffer). */
	const uint8_t *data = rapi_buffer_data(r) + (rapi_buffer_size(r) - rapi_buffer_remaining(r));
	st = cedb_parse_property_buffer(data, recv_size, prop_count, out);
	if (st != CEDB_OK)
		return st;

	out->oid = oid;
	return CEDB_OK;
}

/* -------------------------------------------------------- Seek (0x13) */

cedb_status_t rapi_op_seek_database(rapi_session_t *session, rapi_handle_t db_handle, uint32_t seek_type,
	uint32_t value, uint32_t *out_oid, uint32_t *out_index, uint32_t *out_last_error)
{
	if (out_oid)
		*out_oid = 0;
	if (out_index)
		*out_index = 0;
	set_last_error(out_last_error, 0);

	switch (seek_type) {
	case CEDB_SEEK_CEOID:
	case CEDB_SEEK_BEGINNING:
	case CEDB_SEEK_END:
	case CEDB_SEEK_CURRENT:
		break;
	case CEDB_SEEK_VALUESMALLER:
	case CEDB_SEEK_VALUEFIRSTEQUAL:
	case CEDB_SEEK_VALUEGREATER:
	case CEDB_SEEK_VALUENEXTEQUAL:
		sr_error("SeekDatabase: value seek 0x%x can't be marshalled over RAPI (it needs a typed property value); "
			"use the on-device helper", seek_type);
		return CEDB_ERR_UNSUPPORTED_SEEK; /* nothing sent */
	default:
		return CEDB_ERR_BAD_ARGS;
	}

	rapi_buffer_t *send = rapi_session_send_buffer(session);
	if (!rapi_session_begin_command(session, RAPI_OP_SEEK_DATABASE) ||
	    !rapi_buffer_write_u32(send, db_handle) ||
	    !rapi_buffer_write_u32(send, seek_type) ||
	    !rapi_buffer_write_u32(send, value))
		return CEDB_ERR_NOMEM;

	rapi_buffer_t *r;
	cedb_status_t st = do_call(session, out_last_error, &r);
	if (st != CEDB_OK)
		return st;

	uint32_t last_error = 0, oid = 0, index = 0;
	if (!rapi_buffer_read_u32(r, &last_error) || !rapi_buffer_read_u32(r, &oid) ||
	    !rapi_buffer_read_u32(r, &index))
		return CEDB_ERR_MALFORMED;
	set_last_error(out_last_error, last_error);

	if (out_oid)
		*out_oid = oid;
	if (out_index)
		*out_index = index;
	return oid == 0 ? CEDB_ERR_DEVICE : CEDB_OK;
}

/* ================================================================== */
/* WRITE FAMILY (WP9) — see the section of the same name in cedb_ops.h. */
/* Reference: librapi2 0.15 backend_ops_1/database.c (_CeCreateDatabase, */
/* _CeDeleteDatabase, _CeWriteRecordProps + PreparePropValForWriting,   */
/* _CeDeleteRecord). Source-derived; not yet hardware-confirmed.        */
/* ================================================================== */

const char *cedb_verify_str(cedb_verify_result_t r)
{
	switch (r) {
	case CEDB_VERIFY_NOT_RUN:          return "not run";
	case CEDB_VERIFY_OK:               return "ok";
	case CEDB_VERIFY_READ_FAILED:      return "read-back failed";
	case CEDB_VERIFY_OID_MISMATCH:     return "read back a different record";
	case CEDB_VERIFY_PROP_MISSING:     return "a written property is missing";
	case CEDB_VERIFY_VALUE_MISMATCH:   return "a written property differs";
	case CEDB_VERIFY_PROP_NOT_DELETED: return "a deleted property is still present";
	}
	return "unknown";
}

/* ------------------------------------------------- property buffer encode */

static void put_le16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v & 0xff);
	p[1] = (uint8_t)(v >> 8);
}

static void put_le32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v & 0xff);
	p[1] = (uint8_t)((v >> 8) & 0xff);
	p[2] = (uint8_t)((v >> 16) & 0xff);
	p[3] = (uint8_t)(v >> 24);
}

/* The wire type word for a writable type, or 0. */
static uint16_t wire_type(cedb_value_type_t type)
{
	switch (type) {
	case CEDB_V_I2:       return CEDB_VT_I2;
	case CEDB_V_I4:       return CEDB_VT_I4;
	case CEDB_V_UI2:      return CEDB_VT_UI2;
	case CEDB_V_UI4:      return CEDB_VT_UI4;
	case CEDB_V_BOOL:     return CEDB_VT_BOOL;
	case CEDB_V_R8:       return CEDB_VT_R8;
	case CEDB_V_FILETIME: return CEDB_VT_FILETIME;
	case CEDB_V_LPWSTR:   return CEDB_VT_LPWSTR;
	case CEDB_V_BLOB:     return CEDB_VT_BLOB;
	case CEDB_V_UNKNOWN:  return 0;
	}
	return 0;
}

uint32_t cedb_write_prop_propid(const cedb_write_prop_t *prop)
{
	uint16_t t = prop ? wire_type(prop->type) : 0;
	return t ? ((uint32_t)prop->id << 16) | t : 0;
}

static size_t align4(size_t v)
{
	return (v + 3u) & ~(size_t)3u; /* the original's ALIGN() */
}

static void free_wstrs(wchar16_t **wstrs, uint16_t count)
{
	if (!wstrs)
		return;
	for (uint16_t i = 0; i < count; i++)
		wstr_free(wstrs[i]);
	free(wstrs);
}

cedb_status_t cedb_encode_property_buffer(const cedb_write_prop_t *props, uint16_t count,
	uint8_t **out, uint32_t *out_len)
{
	if (!out || !out_len)
		return CEDB_ERR_BAD_ARGS;
	*out = NULL;
	*out_len = 0;
	if (!props || count == 0)
		return CEDB_ERR_BAD_ARGS;

	/* Converted strings, kept between the sizing pass and the writing pass. */
	wchar16_t **wstrs = calloc(count, sizeof(*wstrs));
	if (!wstrs)
		return CEDB_ERR_NOMEM;

	/* Pass 1: validate everything and size the data area. Nothing is
	 * allocated for the wire until every property has been accepted. */
	const size_t array_size = (size_t)count * 16;
	size_t data_size = 0;
	for (uint16_t i = 0; i < count; i++) {
		const cedb_write_prop_t *p = &props[i];
		const bool del = (p->flags & CEDB_PROPDELETE) != 0;
		size_t n = 0;

		if (p->flags & ~CEDB_PROPDELETE) {
			sr_error("write prop %u: wFlags 0x%04x — only CEDB_PROPDELETE may be set", (unsigned)i, (unsigned)p->flags);
			goto bad;
		}

		switch (p->type) {
		case CEDB_V_I2:
			if (!del && (p->i < -32768 || p->i > 32767))
				goto range;
			break;
		case CEDB_V_UI2:
			if (!del && p->u > 0xffffu)
				goto range;
			break;
		case CEDB_V_I4:
		case CEDB_V_UI4:
		case CEDB_V_BOOL:
		case CEDB_V_R8:
		case CEDB_V_FILETIME:
			break;
		case CEDB_V_LPWSTR: {
			const char *s = del ? "" : p->str;
			if (!s) {
				sr_error("write prop %u: string value is NULL", (unsigned)i);
				goto bad;
			}
			wstrs[i] = wstr_from_utf8(s);
			if (!wstrs[i]) {
				sr_error("write prop %u: string isn't valid UTF-8 (or out of memory)", (unsigned)i);
				goto bad;
			}
			size_t units = wstr_strlen(wstrs[i]) + 1;
			if (units > CEDB_WRITE_MAX_PROP_DATA / sizeof(wchar16_t)) {
				sr_error("write prop %u: string of %zu units exceeds CEDB_MAXPROPDATASIZE", (unsigned)i, units);
				goto bad;
			}
			n = units * sizeof(wchar16_t);
			break;
		}
		case CEDB_V_BLOB:
			n = del ? 0 : p->blob_len;
			if (n > 0 && !p->blob) {
				sr_error("write prop %u: blob_len %zu with a NULL blob", (unsigned)i, n);
				goto bad;
			}
			if (n > CEDB_WRITE_MAX_PROP_DATA) {
				sr_error("write prop %u: blob of %zu bytes exceeds CEDB_MAXPROPDATASIZE", (unsigned)i, n);
				goto bad;
			}
			break;
		case CEDB_V_UNKNOWN:
		default:
			sr_error("write prop %u: type %d can't be written", (unsigned)i, (int)p->type);
			goto bad;
		}

		data_size = align4(data_size + n);
		if (array_size + data_size > CEDB_WRITE_MAX_RECORD) {
			sr_error("write: property buffer would exceed CEDB_MAXRECORDSIZE (%u bytes)", CEDB_WRITE_MAX_RECORD);
			goto bad;
		}
		continue;
range:
		sr_error("write prop %u: value out of range for %s", (unsigned)i, cedb_value_type_str(p->type));
		goto bad;
	}

	const size_t total = array_size + data_size;
	uint8_t *buf = calloc(1, total); /* zero-filled: unused value bytes and padding go out as 0, as the original's do */
	if (!buf) {
		free_wstrs(wstrs, count);
		return CEDB_ERR_NOMEM;
	}

	/* Pass 2: entries, with string/blob data appended after the array.
	 * Offsets are from the start of the WHOLE buffer. */
	size_t data_offset = array_size;
	for (uint16_t i = 0; i < count; i++) {
		const cedb_write_prop_t *p = &props[i];
		const bool del = (p->flags & CEDB_PROPDELETE) != 0;
		uint8_t *e = buf + (size_t)i * 16;
		uint8_t *v = e + 8;

		put_le32(e, cedb_write_prop_propid(p));
		put_le16(e + 4, p->len_data);
		put_le16(e + 6, p->flags);

		switch (p->type) {
		case CEDB_V_I2:
			put_le16(v, del ? 0 : (uint16_t)(int16_t)p->i);
			break;
		case CEDB_V_UI2:
			put_le16(v, del ? 0 : (uint16_t)p->u);
			break;
		case CEDB_V_I4:
			put_le32(v, del ? 0 : (uint32_t)p->i);
			break;
		case CEDB_V_UI4:
			put_le32(v, del ? 0 : p->u);
			break;
		case CEDB_V_BOOL:
			/* The original WRITES a 32-bit BOOL but READS 16 bits; 0/1 in a
			 * little-endian u32 satisfies both, so normalise to that. */
			put_le32(v, (!del && p->u) ? 1u : 0u);
			break;
		case CEDB_V_R8: {
			uint64_t bits = 0;
			if (!del)
				memcpy(&bits, &p->r8, sizeof(bits));
			put_le32(v, (uint32_t)(bits & 0xffffffffu));
			put_le32(v + 4, (uint32_t)(bits >> 32));
			break;
		}
		case CEDB_V_FILETIME:
			put_le32(v, del ? 0 : p->filetime_lo);
			put_le32(v + 4, del ? 0 : p->filetime_hi);
			break;
		case CEDB_V_LPWSTR: {
			size_t units = wstr_strlen(wstrs[i]) + 1;
			put_le32(v, (uint32_t)data_offset);
			for (size_t k = 0; k < units; k++)
				put_le16(buf + data_offset + k * 2, wstrs[i][k]);
			data_offset += units * 2;
			break;
		}
		case CEDB_V_BLOB: {
			uint32_t n = del ? 0 : p->blob_len;
			put_le32(v, n);
			put_le32(v + 4, (uint32_t)data_offset); /* sent even for an empty blob, as the original does */
			if (n)
				memcpy(buf + data_offset, p->blob, n);
			data_offset += n;
			break;
		}
		case CEDB_V_UNKNOWN:
			break; /* unreachable: rejected in pass 1 */
		}
		data_offset = align4(data_offset);
	}

	free_wstrs(wstrs, count);
	if (data_offset != total) { /* the original's own consistency check */
		sr_error("write: internal size mismatch (0x%zx vs 0x%zx)", data_offset, total);
		free(buf);
		return CEDB_ERR_BAD_ARGS;
	}

	*out = buf;
	*out_len = (uint32_t)total;
	return CEDB_OK;

bad:
	free_wstrs(wstrs, count);
	return CEDB_ERR_BAD_ARGS;
}

/* ------------------------------------------------- CreateDatabase (0x0d) */

cedb_status_t rapi_op_create_database(rapi_session_t *session, const char *name_utf8, uint32_t dbtype,
	const cedb_sortspec_t *sort, uint16_t num_sort, uint32_t *out_oid, uint32_t *out_last_error)
{
	if (out_oid)
		*out_oid = 0;
	set_last_error(out_last_error, 0);

	if (!name_utf8 || name_utf8[0] == '\0' || num_sort > CEDB_MAX_SORT_ORDER || (num_sort > 0 && !sort))
		return CEDB_ERR_BAD_ARGS;

	wchar16_t *wname = wstr_from_utf8(name_utf8);
	if (!wname)
		return CEDB_ERR_BAD_ARGS;
	if (wstr_strlen(wname) + 1 > CEDB_DBNAME_MAX_UNITS) {
		sr_error("CreateDatabase: name is longer than %u characters", CEDB_DBNAME_MAX_UNITS - 1);
		wstr_free(wname);
		return CEDB_ERR_BAD_ARGS;
	}

	/* The original's "strange marshalling order": type, sort count, the
	 * sort specs, and the name LAST. */
	rapi_buffer_t *send = rapi_session_send_buffer(session);
	bool ok = rapi_session_begin_command(session, RAPI_OP_CREATE_DATABASE) &&
		  rapi_buffer_write_u32(send, dbtype) &&
		  rapi_buffer_write_u16(send, num_sort);
	for (uint16_t i = 0; ok && i < num_sort; i++)
		ok = rapi_buffer_write_u32(send, sort[i].propid) && rapi_buffer_write_u32(send, sort[i].flags);
	ok = ok && rapi_buffer_write_string(send, wname);
	wstr_free(wname);
	if (!ok)
		return CEDB_ERR_NOMEM;

	rapi_buffer_t *r;
	cedb_status_t st = do_call(session, out_last_error, &r);
	if (st != CEDB_OK)
		return st;

	uint32_t last_error = 0, oid = 0;
	if (!rapi_buffer_read_u32(r, &last_error) || !rapi_buffer_read_u32(r, &oid))
		return CEDB_ERR_MALFORMED;
	set_last_error(out_last_error, last_error);

	if (oid == 0)
		return CEDB_ERR_DEVICE;
	if (out_oid)
		*out_oid = oid;
	return CEDB_OK;
}

/* ---------------------------------- [last_error][BOOL] replies (0x0f/0x12) */

static cedb_status_t read_bool_reply(rapi_buffer_t *r, uint32_t *out_last_error)
{
	uint32_t last_error = 0, result = 0;
	if (!rapi_buffer_read_u32(r, &last_error) || !rapi_buffer_read_u32(r, &result))
		return CEDB_ERR_MALFORMED;
	set_last_error(out_last_error, last_error);
	return result ? CEDB_OK : CEDB_ERR_DEVICE;
}

/* ------------------------------------------------- DeleteDatabase (0x0f) */

cedb_status_t rapi_op_delete_database(rapi_session_t *session, const cedb_policy_t *policy, uint32_t oid,
	uint32_t *out_last_error)
{
	set_last_error(out_last_error, 0);
	if (!policy || !(policy->allow & CEDB_ALLOW_DELETE_DATABASE))
		return CEDB_ERR_DENIED; /* nothing sent */
	if (oid == 0)
		return CEDB_ERR_BAD_ARGS;

	if (!rapi_session_begin_command(session, RAPI_OP_DELETE_DATABASE) ||
	    !rapi_buffer_write_u32(rapi_session_send_buffer(session), oid))
		return CEDB_ERR_NOMEM;

	rapi_buffer_t *r;
	cedb_status_t st = do_call(session, out_last_error, &r);
	if (st != CEDB_OK)
		return st;
	return read_bool_reply(r, out_last_error);
}

/* ----------------------------------------------- WriteRecordProps (0x11) */

cedb_status_t rapi_op_write_record_props(rapi_session_t *session, rapi_handle_t db_handle, uint32_t record_oid,
	const cedb_write_prop_t *props, uint16_t count, uint32_t *out_oid, uint32_t *out_last_error)
{
	if (out_oid)
		*out_oid = 0;
	set_last_error(out_last_error, 0);

	/* Build (and thereby validate) the buffer BEFORE starting the command,
	 * so a bad property can't leave a half-built request behind. */
	uint8_t *buf = NULL;
	uint32_t buf_len = 0;
	cedb_status_t st = cedb_encode_property_buffer(props, count, &buf, &buf_len);
	if (st != CEDB_OK)
		return st;

	/* hDbase u32, oidRecord u32, cPropID u16 (the original's comment says
	 * "long" but its code writes a u16 — the code is what worked), the
	 * buffer's byte length u32, then the buffer. */
	rapi_buffer_t *send = rapi_session_send_buffer(session);
	bool ok = rapi_session_begin_command(session, RAPI_OP_WRITE_RECORD_PROPS) &&
		  rapi_buffer_write_u32(send, db_handle) &&
		  rapi_buffer_write_u32(send, record_oid) &&
		  rapi_buffer_write_u16(send, count) &&
		  rapi_buffer_write_u32(send, buf_len) &&
		  rapi_buffer_write_bytes(send, buf, buf_len);
	free(buf);
	if (!ok)
		return CEDB_ERR_NOMEM;

	rapi_buffer_t *r;
	st = do_call(session, out_last_error, &r);
	if (st != CEDB_OK)
		return st;

	uint32_t last_error = 0, oid = 0;
	if (!rapi_buffer_read_u32(r, &last_error) || !rapi_buffer_read_u32(r, &oid))
		return CEDB_ERR_MALFORMED;
	set_last_error(out_last_error, last_error);

	if (oid == 0)
		return CEDB_ERR_DEVICE;
	if (out_oid)
		*out_oid = oid;
	return CEDB_OK;
}

/* Compares one written property with what was read back. */
static cedb_verify_result_t verify_one(const cedb_write_prop_t *w, const cedb_record_t *rec)
{
	const uint32_t propid = cedb_write_prop_propid(w);
	const cedb_prop_t *got = NULL;
	for (uint16_t i = 0; i < rec->count; i++) {
		if (rec->props[i].propid == propid && !(rec->props[i].flags & CEDB_PROPNOTFOUND)) {
			got = &rec->props[i];
			break;
		}
	}

	if (w->flags & CEDB_PROPDELETE)
		return got ? CEDB_VERIFY_PROP_NOT_DELETED : CEDB_VERIFY_OK;
	if (!got)
		return CEDB_VERIFY_PROP_MISSING;

	bool same = false;
	switch (w->type) {
	case CEDB_V_I2:
	case CEDB_V_I4:
		same = got->i == w->i;
		break;
	case CEDB_V_UI2:
	case CEDB_V_UI4:
		same = got->u == w->u;
		break;
	case CEDB_V_BOOL:
		same = (got->u != 0) == (w->u != 0);
		break;
	case CEDB_V_R8:
		same = memcmp(&got->r8, &w->r8, sizeof(double)) == 0;
		break;
	case CEDB_V_FILETIME:
		same = got->filetime_lo == w->filetime_lo && got->filetime_hi == w->filetime_hi;
		break;
	case CEDB_V_LPWSTR:
		same = got->str && w->str && strcmp(got->str, w->str) == 0;
		break;
	case CEDB_V_BLOB:
		same = got->blob_len == w->blob_len &&
		       (w->blob_len == 0 || memcmp(got->blob, w->blob, w->blob_len) == 0);
		break;
	case CEDB_V_UNKNOWN:
		break;
	}
	return same ? CEDB_VERIFY_OK : CEDB_VERIFY_VALUE_MISMATCH;
}

cedb_status_t rapi_op_write_record_props_verified(rapi_session_t *session, rapi_handle_t db_handle,
	uint32_t record_oid, const cedb_write_prop_t *props, uint16_t count, uint32_t *out_oid,
	cedb_verify_result_t *verify, uint32_t *out_last_error)
{
	cedb_verify_result_t vr = CEDB_VERIFY_NOT_RUN;
	uint32_t oid = 0;
	if (verify)
		*verify = vr;

	cedb_status_t st = rapi_op_write_record_props(session, db_handle, record_oid, props, count, &oid, out_last_error);
	if (out_oid)
		*out_oid = oid;
	if (st != CEDB_OK)
		return st;

	uint32_t seek_oid = 0;
	cedb_record_t rec;
	if (rapi_op_seek_database(session, db_handle, CEDB_SEEK_CEOID, oid, &seek_oid, NULL, out_last_error) != CEDB_OK ||
	    rapi_op_read_record_props(session, db_handle, CEDB_READ_ALLOWREALLOC, &rec, out_last_error) != CEDB_OK) {
		vr = CEDB_VERIFY_READ_FAILED;
	} else {
		if (rec.oid != oid) {
			vr = CEDB_VERIFY_OID_MISMATCH;
		} else {
			vr = CEDB_VERIFY_OK;
			for (uint16_t i = 0; i < count && vr == CEDB_VERIFY_OK; i++) {
				vr = verify_one(&props[i], &rec);
				if (vr != CEDB_VERIFY_OK)
					sr_error("write verify: prop %u (propid 0x%08x): %s", (unsigned)i,
						cedb_write_prop_propid(&props[i]), cedb_verify_str(vr));
			}
		}
		cedb_record_free(&rec);
	}

	if (verify)
		*verify = vr;
	return vr == CEDB_VERIFY_OK ? CEDB_OK : CEDB_ERR_VERIFY;
}

/* --------------------------------------------------- DeleteRecord (0x12) */

cedb_status_t rapi_op_delete_record(rapi_session_t *session, const cedb_policy_t *policy, rapi_handle_t db_handle,
	uint32_t record_oid, uint32_t *out_last_error)
{
	set_last_error(out_last_error, 0);
	if (!policy || !(policy->allow & CEDB_ALLOW_DELETE_RECORD))
		return CEDB_ERR_DENIED; /* nothing sent */
	if (record_oid == 0)
		return CEDB_ERR_BAD_ARGS;

	rapi_buffer_t *send = rapi_session_send_buffer(session);
	if (!rapi_session_begin_command(session, RAPI_OP_DELETE_RECORD) ||
	    !rapi_buffer_write_u32(send, db_handle) ||
	    !rapi_buffer_write_u32(send, record_oid))
		return CEDB_ERR_NOMEM;

	rapi_buffer_t *r;
	cedb_status_t st = do_call(session, out_last_error, &r);
	if (st != CEDB_OK)
		return st;
	return read_bool_reply(r, out_last_error);
}
