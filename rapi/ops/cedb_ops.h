/* SPDX-License-Identifier: MIT */
/*
 * cedb_ops.h — WP5: the CEDB (Windows CE object-store database) READ path
 * over RAPI. Enumerate databases, inspect their metadata, open one, step
 * through its records, and decode each record's properties into a portable,
 * owned representation. The read path is the first half of this header; the
 * WRITE FAMILY (create/delete database, write/delete record — WP9) is the
 * clearly-marked section at the end, and its destructive calls are gated by
 * an explicit policy, like the registry write family.
 *
 * Reference (Tier 1): the original SynCE database.c (_CeFindAllDatabases,
 * _CeFindFirstDatabase/_CeFindNextDatabase, _CeOpenDatabase,
 * _CeReadRecordProps, _CeSeekDatabase) and misc.c (_CeOidGetInfo). The wire
 * shapes below were taken from that source. As of the 2026-10-11/13 runs on
 * a real Jornada the core read path is hardware-confirmed (enumeration, both
 * ways; OidGetInfo for databases; open by OID and by name; sorted opens;
 * seeks; record decoding for LPWSTR/BLOB/UI4/I2/I4/FILETIME). What is still
 * only assumed — BOOL/UI2/R8 values, the exact end-of-data framing, and the
 * OidGetInfo RECORD/FILE branches — is listed in docs/architecture/RAPI.md,
 * which is the authoritative confirmed-vs-assumed ledger and also records
 * every place this deliberately differs from the original.
 *
 * Why this isn't a straight port: the original trusts the device. It
 * subtracts unsigned sizes without checking, follows string/blob offsets
 * without bounds checks, has no `default:` in its property-type switch (an
 * unknown or flagged type leaves the cursor un-advanced and desyncs every
 * following property), and frees the wrong pointer on one failure path. A
 * device's reply is untrusted input (roadmap ground rule 4): every length,
 * count and offset here is bounded against what is actually in the frame
 * before it can drive an allocation or an index, and a malformed record
 * yields CEDB_ERR_MALFORMED — never a crash, a wild read, or a desynced
 * stream.
 *
 * Conventions shared with file_ops.h: UTF-8 at this API (the module owns the
 * UTF-16LE conversion), explicit little-endian parsing (no struct blits),
 * `*out_last_error` set whenever the wire reply got far enough to carry one,
 * and handles are plain u32 (rapi_handle_t). Unlike file_ops.h these ops
 * return a status enum, because "end of data", "device said no", "reply was
 * garbage" and "you asked for something this wire can't do" are four
 * different situations for a caller and a bare bool conflates them.
 */
#ifndef SYNCD_CEDB_OPS_H
#define SYNCD_CEDB_OPS_H

#include "file_ops.h" /* rapi_handle_t, RAPI_INVALID_HANDLE, rapi_op_close_handle */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* --- opcodes (README opcode table) --- */
#define RAPI_OP_FIND_FIRST_DATABASE 0x0au
#define RAPI_OP_FIND_NEXT_DATABASE  0x0bu
#define RAPI_OP_OID_GET_INFO        0x0cu
#define RAPI_OP_OPEN_DATABASE       0x0eu
#define RAPI_OP_READ_RECORD_PROPS   0x10u
#define RAPI_OP_SEEK_DATABASE       0x13u
#define RAPI_OP_FIND_ALL_DATABASES  0x2cu

/* --- FindAllDatabases field-selection flags (rapitypes.h FAD_*) --- */
#define CEDB_FAD_OID            0x0001u
#define CEDB_FAD_FLAGS          0x0002u
#define CEDB_FAD_NAME           0x0004u
#define CEDB_FAD_TYPE           0x0008u
#define CEDB_FAD_NUM_RECORDS    0x0010u
#define CEDB_FAD_NUM_SORT_ORDER 0x0020u
#define CEDB_FAD_SIZE           0x0040u
#define CEDB_FAD_LAST_MODIFIED  0x0080u
#define CEDB_FAD_SORT_SPECS     0x0100u
#define CEDB_FAD_ALL            0x01ffu

/* --- OpenDatabase flags --- */
#define CEDB_OPEN_AUTOINCREMENT 0x00000001u /* each ReadRecordProps advances the cursor */

/* ReadRecordProps' own flags word. The original's sample tool passes
 * CEDB_ALLOWREALLOC (a host-side "buffer may be realloc'd" hint that is ALSO
 * sent on the wire unchanged). rapitypes.h defines CEDB_ALLOWREALLOC and
 * CEDB_AUTOINCREMENT both as 1, so passing the open constant happened to
 * work — but they are different parameters of different calls, so the read
 * path gets its own name. What the device does with other values here is
 * untested (rapi-cedb --read-flags). */
#define CEDB_READ_ALLOWREALLOC 0x00000001u

/* --- SeekDatabase types (rapitypes.h CEDB_SEEK_*) --- */
#define CEDB_SEEK_CEOID          0x01u
#define CEDB_SEEK_BEGINNING      0x02u
#define CEDB_SEEK_END            0x04u
#define CEDB_SEEK_CURRENT        0x08u
#define CEDB_SEEK_VALUESMALLER   0x10u /* value seeks: NOT marshalled by RAPI — see rapi_op_seek_database */
#define CEDB_SEEK_VALUEFIRSTEQUAL 0x20u
#define CEDB_SEEK_VALUEGREATER   0x40u
#define CEDB_SEEK_VALUENEXTEQUAL 0x80u

/* --- property type codes (propid & 0xffff) --- */
#define CEDB_VT_I2        2u
#define CEDB_VT_I4        3u
#define CEDB_VT_R8        5u
#define CEDB_VT_BOOL      11u
#define CEDB_VT_UI2       18u
#define CEDB_VT_UI4       19u
#define CEDB_VT_LPWSTR    31u
#define CEDB_VT_FILETIME  64u
#define CEDB_VT_BLOB      65u
/* Undocumented flag ORed into the type word by sync to mark an empty field
 * (rapitypes.h CEVT_FLAG_EMPTY). Masked off when decoding the type but kept
 * in cedb_prop_t.type_raw so it is never lost. */
#define CEDB_VT_FLAG_EMPTY 0x0400u

/* --- cedb_prop_t.flags (wFlags) bits --- */
#define CEDB_PROPNOTFOUND 0x0100u
#define CEDB_PROPDELETE   0x0200u

/* --- OidGetInfo object types (rapitypes.h OBJTYPE_*) --- */
#define CEDB_OBJTYPE_INVALID   0u
#define CEDB_OBJTYPE_FILE      1u
#define CEDB_OBJTYPE_DIRECTORY 2u
#define CEDB_OBJTYPE_DATABASE  3u
#define CEDB_OBJTYPE_RECORD    4u
#define CEDB_OBJTYPE_DELETED   8u

#define CEDB_MAX_SORT_ORDER 4
#define CEDB_ERROR_NO_MORE_ITEMS 0x103u /* Win32 ERROR_NO_MORE_ITEMS, seen as the end-of-data last_error */

/* Sanity ceilings on device-supplied sizes (the frame cap in rapi_buffer.h
 * is the outer bound; these are the inner ones). CE's own CEDBASEINFO name
 * is 32 units and CEDB_MAXRECORDSIZE is 128 KiB — these are deliberately
 * looser, so a legitimate-but-odd device isn't rejected, while still ruling
 * out absurd values. */
#define CEDB_NAME_MAX_UNITS   256u
#define CEDB_RECORD_MAX_BYTES (4u * 1024u * 1024u)

typedef enum {
	CEDB_OK = 0,
	CEDB_END,                  /* no more items / records — a normal terminator, not a failure */
	CEDB_ERR_BAD_ARGS,         /* caller error; nothing was sent */
	CEDB_ERR_UNSUPPORTED_SEEK, /* a value seek: RAPI cannot marshal it; nothing was sent */
	CEDB_ERR_IO,               /* send/recv failed at the I/O level */
	CEDB_ERR_PROTOCOL,         /* RAPI-level failure (result_1 == 1); *out_last_error = the HRESULT */
	CEDB_ERR_DEVICE,           /* the device ran the call and reported failure; see *out_last_error */
	CEDB_ERR_MALFORMED,        /* the reply didn't parse or failed a bounds check; the session is
	                             * still usable (each reply is its own frame) */
	CEDB_ERR_NOMEM,
	CEDB_ERR_DENIED,           /* a destructive write-family call without a policy allowing it;
	                             * nothing was sent */
	CEDB_ERR_VERIFY,           /* the write succeeded but read-back failed or differed
	                             * (see cedb_verify_result_t) */
} cedb_status_t;

const char *cedb_status_str(cedb_status_t status);

/* ===================== portable types ===================== */

typedef enum {
	CEDB_V_I2,
	CEDB_V_I4,
	CEDB_V_UI2,
	CEDB_V_UI4,
	CEDB_V_BOOL,
	CEDB_V_R8,
	CEDB_V_FILETIME,
	CEDB_V_LPWSTR,
	CEDB_V_BLOB,
	CEDB_V_UNKNOWN,
} cedb_value_type_t;

const char *cedb_value_type_str(cedb_value_type_t type);

typedef struct {
	uint32_t propid;          /* full CEPROPID: (id << 16) | type_raw */
	uint16_t type_raw;        /* propid & 0xffff, INCLUDING any flag bits such as CEDB_VT_FLAG_EMPTY */
	uint16_t flags;           /* wFlags from the wire (CEDB_PROPNOTFOUND/CEDB_PROPDELETE/...) */
	uint16_t len_data;        /* wLenData from the wire, as sent */
	cedb_value_type_t type;   /* decoded from (type_raw & ~CEDB_VT_FLAG_EMPTY) */
	bool empty;               /* CEDB_VT_FLAG_EMPTY was set: no value was decoded */
	uint8_t raw_value[8];     /* the 8 value bytes exactly as sent — always preserved */
	/* Decoded value — only the member(s) matching `type` are meaningful, and
	 * none at all when `empty` or CEDB_V_UNKNOWN. */
	int32_t i;                /* CEDB_V_I2, CEDB_V_I4 (sign-extended) */
	uint32_t u;               /* CEDB_V_UI2, CEDB_V_UI4, CEDB_V_BOOL */
	double r8;                /* CEDB_V_R8 */
	uint32_t filetime_lo, filetime_hi; /* CEDB_V_FILETIME */
	char *str;                /* CEDB_V_LPWSTR: UTF-8, owned */
	uint8_t *blob;            /* CEDB_V_BLOB: owned (NULL when blob_len == 0) */
	uint32_t blob_len;
} cedb_prop_t;

typedef struct {
	uint32_t oid;             /* the record's OID */
	uint16_t count;           /* number of entries in props[] */
	cedb_prop_t *props;       /* owned */
	/* The undecoded property buffer exactly as received (16*count entry array
	 * plus variable data), kept so the database microscope can show what the
	 * device actually sent — including anything the decoder doesn't
	 * understand. Owned. */
	uint8_t *raw;
	uint32_t raw_len;
} cedb_record_t;

typedef struct {
	uint32_t oid;
	uint32_t flags;
	char *name;               /* UTF-8, owned; NULL if the name wasn't requested/present */
	uint32_t type;
	uint16_t num_records;
	uint16_t num_sort_order;
	uint32_t size;
	uint32_t last_mod_lo, last_mod_hi;
	/* Only the first num_sort_order entries are real; the rest are zeroed
	 * (the device sends uninitialized memory in them). */
	struct { uint32_t propid, flags; } sort[CEDB_MAX_SORT_ORDER];
	uint16_t valid_fields;    /* which CEDB_FAD_* fields the wire actually carried (the rest are zero) */
} cedb_dbinfo_t;

/* OidGetInfo result. Only DATABASE and RECORD carry decoded detail; FILE and
 * DIRECTORY replies are consumed but not decoded (file_ops covers those). */
typedef struct {
	uint16_t obj_type;        /* CEDB_OBJTYPE_* */
	cedb_dbinfo_t db;         /* valid when obj_type == CEDB_OBJTYPE_DATABASE (oid field left 0) */
	uint32_t record_parent_oid; /* valid when obj_type == CEDB_OBJTYPE_RECORD */
} cedb_oidinfo_t;

/* Each _free() releases owned memory and zeroes the struct; safe on an
 * already-zeroed or already-freed value, and on NULL. */
void cedb_record_free(cedb_record_t *record);
void cedb_dbinfo_free(cedb_dbinfo_t *info);
void cedb_oidinfo_free(cedb_oidinfo_t *info);
void cedb_dbinfo_list_free(cedb_dbinfo_t *list, size_t count);

/* ===================== pure decoders (exposed for tests and tools) ===================== */

/*
 * Decodes a property buffer: `count` 16-byte entries followed by variable
 * data. Entry: u32 propid, u16 wLenData, u16 wFlags, 8 value bytes. String
 * and blob offsets are relative to the start of the WHOLE buffer (they
 * already include the 16*count entry array) and must point at or past the
 * end of that array. Every entry advances exactly 16 bytes regardless of
 * type. `out` is zeroed first and, on any failure, freed again — never left
 * half-populated. Returns CEDB_OK or CEDB_ERR_MALFORMED/CEDB_ERR_NOMEM.
 */
cedb_status_t cedb_parse_property_buffer(const uint8_t *buf, size_t size, uint16_t count, cedb_record_t *out);

/* ===================== ops ===================== */

/*
 * CeFindAllDatabases (0x2c). `fad_flags` (CEDB_FAD_*) selects which fields
 * the device returns; CEDB_FAD_ALL asks for everything. `dbtype` 0 matches
 * all types. On CEDB_OK, *out_list is a malloc'd array of *out_count entries
 * (NULL when the count is 0) to be released with cedb_dbinfo_list_free().
 */
cedb_status_t rapi_op_find_all_databases(rapi_session_t *session, uint32_t dbtype, uint16_t fad_flags,
	cedb_dbinfo_t **out_list, uint16_t *out_count, uint32_t *out_last_error);

/* CeFindFirstDatabase (0x0a): starts an enumeration, returning an
 * enumeration handle (close it with rapi_op_close_handle). */
cedb_status_t rapi_op_find_first_database(rapi_session_t *session, uint32_t dbtype,
	rapi_handle_t *out_enum, uint32_t *out_last_error);

/* CeFindNextDatabase (0x0b): CEDB_OK with *out_oid set, or CEDB_END when the
 * enumeration is exhausted. */
cedb_status_t rapi_op_find_next_database(rapi_session_t *session, rapi_handle_t enum_handle,
	uint32_t *out_oid, uint32_t *out_last_error);

/* CeOidGetInfo (0x0c). Releases nothing on failure — `out` is left zeroed. */
cedb_status_t rapi_op_oid_get_info(rapi_session_t *session, uint32_t oid, cedb_oidinfo_t *out,
	uint32_t *out_last_error);

/*
 * CeOpenDatabase (0x0e). Open by OID (`oid != 0`, `name_utf8` ignored) or,
 * EXPERIMENTALLY, by name (`oid == 0`; `name_utf8` required) — the original
 * SynCE tooling recorded by-name as not working over RAPI although the
 * device's own apps open by name natively, so treat a by-name failure as a
 * finding to record, not proof it can't work. On a by-name success
 * *out_oid (may be NULL) receives the database's OID.
 *
 * `sort_propid` selects a sort index and must match a sort order the
 * database was created with (0 = physical order); a mismatch makes the open
 * fail. `open_flags` is passed through unmodified (CEDB_OPEN_AUTOINCREMENT
 * or 0) — deliberately not hardcoded, the device's apps use both. The RAPI
 * request carries no hwndNotify, so a handle opened here can never receive
 * change notifications.
 */
cedb_status_t rapi_op_open_database(rapi_session_t *session, uint32_t oid, const char *name_utf8,
	uint32_t sort_propid, uint32_t open_flags, rapi_handle_t *out_handle, uint32_t *out_oid,
	uint32_t *out_last_error);

/*
 * CeReadRecordProps (0x10). Reads the record at the handle's cursor; with
 * CEDB_OPEN_AUTOINCREMENT each call advances it. `read_flags` is passed
 * through to the wire unmodified (use CEDB_READ_ALLOWREALLOC, as the original
 * does). The original never implemented property filtering — it sends three
 * zero words and a zero u16 after the flags and its source carries a "need
 * to do something with rgPropID" note — so what those fields mean is
 * unknown, and we send them zeroed exactly as it does; every property comes
 * back. Returns CEDB_OK with *out populated (free it with
 * cedb_record_free), CEDB_END at end of data (oid 0 with
 * ERROR_NO_MORE_ITEMS), CEDB_ERR_MALFORMED if THIS record's buffer failed
 * validation (the handle has still advanced, so a caller may carry on with
 * the next record), or another error. *out is zeroed unless CEDB_OK.
 */
cedb_status_t rapi_op_read_record_props(rapi_session_t *session, rapi_handle_t db_handle,
	uint32_t read_flags, cedb_record_t *out, uint32_t *out_last_error);

/*
 * CeSeekDatabase (0x13). Only the non-value seeks are supported over RAPI:
 * CEOID, BEGINNING, END, CURRENT (`value` is the OID or the signed offset).
 * The original never marshalled value seeks (they need a typed property
 * value on the wire that this protocol doesn't carry), and neither do we:
 * those return CEDB_ERR_UNSUPPORTED_SEEK WITHOUT sending anything. They are
 * in scope for the on-device helper (WP7), not here.
 */
cedb_status_t rapi_op_seek_database(rapi_session_t *session, rapi_handle_t db_handle, uint32_t seek_type,
	uint32_t value, uint32_t *out_oid, uint32_t *out_index, uint32_t *out_last_error);

/* ===================== WRITE FAMILY (WP9) =====================
 *
 * Wire shapes are from the original librapi2 0.15 backend_ops_1/database.c
 * (rev 3807): _CeCreateDatabase (0x0d), _CeDeleteDatabase (0x0f),
 * _CeWriteRecordProps (0x11), _CeDeleteRecord (0x12). SOURCE-DERIVED and
 * Syncd-mock-tested only; NONE is hardware-confirmed yet (run
 * `rapi-cedb <ip> selftest` and record the result in the ledger).
 *
 * One piece of independent evidence: the property buffer this module
 * produces for the decoded values of a REAL Jornada record
 * (DB_notify_events #9) has the same size and the same string offsets as
 * the buffer the device itself sent for that record — i.e. the write layout
 * (16-byte entries, offsets from the start of the whole buffer, data aligned
 * to 4) is the layout the device uses natively on the read side.
 *
 * Departures from the original:
 *   - explicit little-endian byte encoding (the original stores through
 *     cast pointers into a calloc'd buffer and memcpy's a host-order double);
 *   - every size is checked BEFORE anything is sent (the original computes
 *     sizes in `unsigned` with no ceiling and dereferences a NULL lpwstr in
 *     its sizing pass before its marshalling pass can reject it);
 *   - strings come in as UTF-8 and are converted here;
 *   - destructive calls need a policy; nothing is sent without it.
 * Byte-for-byte equality with the original's output for the same values is
 * pinned by golden buffers in rapi/tests/test_cedb_write_ops.c.
 *
 * NOT implemented: CeSetDatabaseInfo (0x14). The original sends a raw
 * 0x78-byte host struct; it is not needed for RRA and is left for later.
 */

#define RAPI_OP_CREATE_DATABASE    0x0du
#define RAPI_OP_DELETE_DATABASE    0x0fu
#define RAPI_OP_WRITE_RECORD_PROPS 0x11u
#define RAPI_OP_DELETE_RECORD      0x12u

/* --- sort-order flags for CeCreateDatabase (rapitypes.h CEDB_SORT_*) --- */
#define CEDB_SORT_DESCENDING      0x00000001u
#define CEDB_SORT_CASEINSENSITIVE 0x00000002u
#define CEDB_SORT_UNKNOWNFIRST    0x00000004u
#define CEDB_SORT_GENERICORDER    0x00000008u

/* --- CE's own limits (rapitypes.h), enforced host-side before sending --- */
#define CEDB_DBNAME_MAX_UNITS    32u            /* CEDB_MAXDBASENAMELEN, INCLUDING the NUL */
#define CEDB_WRITE_MAX_PROP_DATA (4092u * 16u)  /* CEDB_MAXPROPDATASIZE: one string/blob */
#define CEDB_WRITE_MAX_RECORD    (128u * 1024u) /* CEDB_MAXRECORDSIZE: the whole property buffer */

/* Destructive operations are refused unless the caller passes a policy that
 * explicitly allows them (same idea as reg_policy_t). */
#define CEDB_ALLOW_DELETE_RECORD   0x1u
#define CEDB_ALLOW_DELETE_DATABASE 0x2u
typedef struct {
	uint32_t allow;
} cedb_policy_t;

typedef struct {
	uint32_t propid; /* full CEPROPID of the property to sort on: (id << 16) | type */
	uint32_t flags;  /* CEDB_SORT_* */
} cedb_sortspec_t;

/*
 * One property to write. Zero-initialise, then set `id`, `type` and the value
 * member(s) matching `type` — the same member names as cedb_prop_t:
 *   I2/I4 -> i;  UI2/UI4/BOOL -> u;  R8 -> r8;  FILETIME -> filetime_lo/hi;
 *   LPWSTR -> str (UTF-8, not owned);  BLOB -> blob/blob_len (not owned).
 * Out-of-range values (an I2 that doesn't fit 16 bits, ...) are rejected, not
 * truncated. CEDB_V_UNKNOWN can't be written.
 *
 * To DELETE a property from an existing record set flags = CEDB_PROPDELETE:
 * the value members are ignored and the type's zero value is marshalled
 * (0 / an empty string / an empty blob) — exactly what the original would
 * send for a caller passing a zeroed value. Whether the device honours
 * PROPDELETE over RAPI is UNVERIFIED (the selftest checks it).
 */
typedef struct {
	uint16_t id;            /* property id: the HIGH word of the CEPROPID */
	cedb_value_type_t type;
	uint16_t flags;         /* wFlags: 0, or CEDB_PROPDELETE */
	uint16_t len_data;      /* wLenData: sent as given, like the original; leave 0 */
	int32_t i;
	uint32_t u;
	double r8;
	uint32_t filetime_lo, filetime_hi;
	const char *str;
	const uint8_t *blob;
	uint32_t blob_len;
} cedb_write_prop_t;

typedef enum {
	CEDB_VERIFY_NOT_RUN = 0,
	CEDB_VERIFY_OK,
	CEDB_VERIFY_READ_FAILED,      /* the seek or the read-back itself failed */
	CEDB_VERIFY_OID_MISMATCH,     /* read back a different record than was written */
	CEDB_VERIFY_PROP_MISSING,     /* a written property isn't in the record */
	CEDB_VERIFY_VALUE_MISMATCH,   /* a written property came back with a different value */
	CEDB_VERIFY_PROP_NOT_DELETED, /* a CEDB_PROPDELETE'd property is still there */
} cedb_verify_result_t;

const char *cedb_verify_str(cedb_verify_result_t r);

/* The CEPROPID a cedb_write_prop_t goes out as, or 0 for CEDB_V_UNKNOWN. */
uint32_t cedb_write_prop_propid(const cedb_write_prop_t *prop);

/*
 * Pure encoder (exposed for tests and tools): builds the property buffer
 * CeWriteRecordProps sends — `count` 16-byte entries, then string/blob data,
 * each property's data padded to a 4-byte boundary, offsets relative to the
 * start of the whole buffer. The result parses with
 * cedb_parse_property_buffer(). *out is malloc'd (free() it); *out_len is in
 * bytes. CEDB_ERR_BAD_ARGS for count 0, an unwritable type, an out-of-range
 * value, a NULL string/blob that isn't a delete, invalid UTF-8, or anything
 * over the CEDB_WRITE_MAX_* limits.
 */
cedb_status_t cedb_encode_property_buffer(const cedb_write_prop_t *props, uint16_t count,
	uint8_t **out, uint32_t *out_len);

/*
 * CeCreateDatabase (0x0d). `name_utf8` must be 1..31 UTF-16 units. `dbtype`
 * is the application-defined type word. `sort`/`num_sort` (0..4) declare the
 * sort orders the database can later be opened with. On CEDB_OK *out_oid is
 * the new database's OID; CEDB_ERR_DEVICE (with *out_last_error, e.g. 0xb7
 * ERROR_ALREADY_EXISTS for a duplicate name) if the device returned OID 0.
 */
cedb_status_t rapi_op_create_database(rapi_session_t *session, const char *name_utf8, uint32_t dbtype,
	const cedb_sortspec_t *sort, uint16_t num_sort, uint32_t *out_oid, uint32_t *out_last_error);

/* CeDeleteDatabase (0x0f). DESTRUCTIVE: CEDB_ERR_DENIED (nothing sent) unless
 * policy->allow has CEDB_ALLOW_DELETE_DATABASE. Deletes the database and
 * every record in it; expect the device to refuse while a handle to it is
 * open (UNVERIFIED). */
cedb_status_t rapi_op_delete_database(rapi_session_t *session, const cedb_policy_t *policy, uint32_t oid,
	uint32_t *out_last_error);

/*
 * CeWriteRecordProps (0x11). `record_oid` 0 creates a new record; otherwise
 * the given properties are added to / replaced in / (CEDB_PROPDELETE)
 * removed from that record, and its other properties are left alone. On
 * CEDB_OK *out_oid (may be NULL) is the record's OID as the device reported
 * it. Success from the device does NOT prove the data is present and
 * correct: use rapi_op_write_record_props_verified() or read back yourself.
 */
cedb_status_t rapi_op_write_record_props(rapi_session_t *session, rapi_handle_t db_handle, uint32_t record_oid,
	const cedb_write_prop_t *props, uint16_t count, uint32_t *out_oid, uint32_t *out_last_error);

/*
 * Write, then seek the SAME handle to the written record (CEDB_SEEK_CEOID),
 * read it back and compare every written property: type and value must
 * match (BOOL compares as true/false; strings as UTF-8 text; R8 bit-exact),
 * and CEDB_PROPDELETE'd properties must be gone. Properties you didn't write
 * are ignored. NOTE this moves the handle's cursor to (with
 * CEDB_OPEN_AUTOINCREMENT: just past) the written record.
 * Returns the write's own failure status if the write failed (*verify =
 * NOT_RUN), CEDB_ERR_VERIFY if it succeeded but read-back failed or differed
 * (*verify says how; *out_oid is still set), CEDB_OK otherwise. *verify may
 * be NULL; *out_last_error describes the last call made.
 */
cedb_status_t rapi_op_write_record_props_verified(rapi_session_t *session, rapi_handle_t db_handle,
	uint32_t record_oid, const cedb_write_prop_t *props, uint16_t count, uint32_t *out_oid,
	cedb_verify_result_t *verify, uint32_t *out_last_error);

/* CeDeleteRecord (0x12). DESTRUCTIVE: CEDB_ERR_DENIED (nothing sent) unless
 * policy->allow has CEDB_ALLOW_DELETE_RECORD. */
cedb_status_t rapi_op_delete_record(rapi_session_t *session, const cedb_policy_t *policy, rapi_handle_t db_handle,
	uint32_t record_oid, uint32_t *out_last_error);

#endif /* SYNCD_CEDB_OPS_H */
