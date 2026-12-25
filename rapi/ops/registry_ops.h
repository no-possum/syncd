/* SPDX-License-Identifier: MIT */
/*
 * registry_ops.h — WP4a: the READ half of the registry family over RAPI
 * (Open 0x1e, Close 0x21, QueryValueEx 0x26, EnumValue 0x23, EnumKeyEx 0x1f,
 * QueryInfoKey 0x25). Strictly read-only: nothing here creates, sets or
 * deletes a key or value (that is WP4b, flag-gated).
 *
 * Reference (Tier 1): the original SynCE registry.c. Wire shapes were taken
 * from it and are marked NOT YET CONFIRMED on hardware until a run is logged
 * in docs/hardware-tests/PROTOCOL_FINDINGS.md. The first useful hardware command is
 *
 *     rapi-reg <ip> get HKLM 'Explorer\Database' TasksDatabase
 *
 * because the PIM apps resolve their database names through that key
 * (roadmap Appendix C.2), and it confirms Open + QueryValueEx at once.
 *
 * Deliberate departures from the original (documented, not accidental):
 *
 *   1. SIZES ARE BYTES, EVERYWHERE FOR DATA. The original's QueryValueEx
 *      reply reader bounded lpData with `*lpcbData * sizeof(WCHAR)` even
 *      though lpcbData is already in bytes: a device could make it write
 *      twice the caller's buffer. Here every data bound is the byte capacity
 *      we sent, and a reply claiming more is rejected. (Names are the
 *      exception, as in Win32: their counts are in characters.)
 *   2. The type pointer is ALWAYS requested. The original only sent it if the
 *      caller supplied one, but the REG_DWORD special case needs it.
 *   3. The wire writers never mutate the caller's values (the original's
 *      write_optional_uint32 did htole32 in place).
 *   4. Every count, size and string from the reply is bounded against the
 *      buffer we offered; a reply that doesn't fit is CEDB-style MALFORMED,
 *      never a wild write.
 *   5. ERROR_MORE_DATA is handled here (retry with a larger buffer, bounded),
 *      not left to every caller.
 *
 * Conventions shared with cedb_ops.h: UTF-8 at this API, explicit
 * little-endian parsing, a status enum (end-of-enumeration, device refusal,
 * garbage and I/O failure are different outcomes), `*detail` filled whenever
 * the reply got far enough to carry a status.
 *
 * Unconfirmed wire assumptions (HW-needed): what the device sends in the
 * reply of a MORE_DATA failure (we don't parse it; we just grow and retry);
 * whether a NULL value name means the key's default value; the exact bytes
 * following a REG_NONE value.
 */
#ifndef SYNCD_REGISTRY_OPS_H
#define SYNCD_REGISTRY_OPS_H

#include "../session/rapi_session.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* --- opcodes (README opcode table) --- */
#define RAPI_OP_REG_OPEN_KEY      0x1eu
#define RAPI_OP_REG_ENUM_KEY      0x1fu
#define RAPI_OP_REG_CREATE_KEY    0x20u
#define RAPI_OP_REG_DELETE_KEY    0x22u
#define RAPI_OP_REG_DELETE_VALUE  0x24u
#define RAPI_OP_REG_SET_VALUE     0x27u
#define RAPI_OP_REG_CLOSE_KEY     0x21u
#define RAPI_OP_REG_ENUM_VALUE    0x23u
#define RAPI_OP_REG_QUERY_INFO    0x25u
#define RAPI_OP_REG_QUERY_VALUE   0x26u

/* Predefined hives (rapitypes.h) and the handle type: a raw u32 on the wire. */
typedef uint32_t rapi_hkey_t;
#define RAPI_HKEY_CLASSES_ROOT   ((rapi_hkey_t)0x80000000u)
#define RAPI_HKEY_CURRENT_USER   ((rapi_hkey_t)0x80000001u)
#define RAPI_HKEY_LOCAL_MACHINE  ((rapi_hkey_t)0x80000002u)
#define RAPI_HKEY_USERS          ((rapi_hkey_t)0x80000003u)

/* Value types (winnt.h / rapitypes.h REG_*). */
#define RAPI_REG_NONE               0u
#define RAPI_REG_SZ                 1u
#define RAPI_REG_EXPAND_SZ          2u
#define RAPI_REG_BINARY             3u
#define RAPI_REG_DWORD              4u
#define RAPI_REG_DWORD_BIG_ENDIAN   5u
#define RAPI_REG_LINK               6u
#define RAPI_REG_MULTI_SZ           7u

/* Win32 status codes this module interprets. */
#define RAPI_WIN32_ERROR_SUCCESS        0
#define RAPI_WIN32_ERROR_FILE_NOT_FOUND 2
#define RAPI_WIN32_ERROR_MORE_DATA      234
#define RAPI_WIN32_ERROR_NO_MORE_ITEMS  259

/* Bounds on device-supplied sizes. CE's own limits are far smaller; these
 * are loose enough not to reject a legitimate-but-odd device and tight
 * enough to rule out absurd values. */
#define RAPI_REG_NAME_MAX_UNITS   512u              /* key/value name, in characters incl. NUL */
#define RAPI_REG_DATA_INITIAL     1024u             /* first data buffer offered, in bytes */
#define RAPI_REG_DATA_MAX         (1024u * 1024u)   /* retry ceiling on ERROR_MORE_DATA */

typedef enum {
	REG_OK = 0,
	REG_END,            /* ERROR_NO_MORE_ITEMS — a normal terminator, not a failure */
	REG_ERR_BAD_ARGS,   /* caller error; nothing was sent */
	REG_ERR_IO,         /* send/recv failed at the I/O level */
	REG_ERR_PROTOCOL,   /* RAPI-level failure (result_1 == 1); detail->status = the HRESULT */
	REG_ERR_DEVICE,     /* the device ran the call and returned a nonzero Win32 status */
	REG_ERR_MALFORMED,  /* the reply didn't parse or failed a bounds check; session still usable */
	REG_ERR_NOMEM,
	REG_ERR_DENIED,     /* a destructive op was refused by the caller's reg_policy_t; nothing was sent */
	REG_ERR_VERIFY,     /* the write succeeded but read-back did not match (see reg_verify_result_t) */
} reg_status_t;

const char *reg_status_str(reg_status_t status);

/* Filled whenever the reply carried a status: `status` is the Win32 LONG
 * (or the HRESULT for REG_ERR_PROTOCOL), `last_error` the device's
 * GetLastError. May be NULL at every call site. */
typedef struct {
	int32_t status;
	uint32_t last_error;
} reg_detail_t;

/* A decoded value. Raw bytes are ALWAYS kept (including for strings and
 * DWORDs) so nothing the device sent is lost. Zero the struct, or call
 * reg_value_free(), before reuse. */
typedef struct {
	uint32_t type;       /* RAPI_REG_*; unknown numbers are preserved */
	uint8_t *bytes;      /* owned; NULL when byte_len == 0 */
	uint32_t byte_len;   /* exactly what the device reported */
	uint32_t dword;      /* RAPI_REG_DWORD / _BIG_ENDIAN, when byte_len >= 4 */
	char *str;           /* RAPI_REG_SZ / _EXPAND_SZ: UTF-8, owned (up to the first NUL) */
} reg_value_t;

void reg_value_free(reg_value_t *value);

typedef struct {
	uint32_t subkey_count;
	uint32_t max_subkey_len;      /* characters */
	uint32_t max_class_len;
	uint32_t value_count;
	uint32_t max_value_name_len;  /* characters */
	uint32_t max_value_len;       /* bytes */
	uint32_t security_desc_len;
	uint32_t last_write_lo, last_write_hi; /* FILETIME; 0/0 if the device sent none */
} reg_keyinfo_t;

/* ===================== pure decoder (exposed for tests and tools) ===================== */

/* Builds a reg_value_t from a type and its raw bytes (copied). Never fails
 * on content: a REG_DWORD of the wrong length simply has dword == 0 and the
 * bytes preserved. Returns REG_OK or REG_ERR_NOMEM. */
reg_status_t reg_value_from_bytes(uint32_t type, const uint8_t *data, uint32_t len, reg_value_t *out);

/* ===================== ops ===================== */

/* CeRegOpenKeyEx (0x1e). `subkey_utf8` may be "" or NULL to reopen `parent`
 * itself (device behaviour for that is HW-needed). On REG_OK *out_key holds
 * a handle to release with rapi_op_reg_close_key(); it is left 0 otherwise.
 * A missing key is REG_ERR_DEVICE with detail->status == ERROR_FILE_NOT_FOUND. */
reg_status_t rapi_op_reg_open_key(rapi_session_t *session, rapi_hkey_t parent, const char *subkey_utf8,
	rapi_hkey_t *out_key, reg_detail_t *detail);

/* CeRegCloseKey (0x21). */
reg_status_t rapi_op_reg_close_key(rapi_session_t *session, rapi_hkey_t key, reg_detail_t *detail);

/* CeRegQueryValueEx (0x26). Starts with a RAPI_REG_DATA_INITIAL-byte buffer
 * and grows (doubling, up to RAPI_REG_DATA_MAX) on ERROR_MORE_DATA. */
reg_status_t rapi_op_reg_query_value(rapi_session_t *session, rapi_hkey_t key, const char *value_name_utf8,
	reg_value_t *out, reg_detail_t *detail);

/* CeRegEnumValue (0x23): the `index`th value of `key`. REG_END when the
 * index is past the last value. On REG_OK *out_name is an owned UTF-8 string
 * (free()) and *out the decoded value. */
reg_status_t rapi_op_reg_enum_value(rapi_session_t *session, rapi_hkey_t key, uint32_t index,
	char **out_name, reg_value_t *out, reg_detail_t *detail);

/* CeRegEnumKeyEx (0x1f): the `index`th subkey of `key`. REG_END past the
 * last. The subkey's class is not requested. last_write_* (may be NULL) are
 * only meaningful when the device sent a time (0/0 otherwise). */
reg_status_t rapi_op_reg_enum_key(rapi_session_t *session, rapi_hkey_t key, uint32_t index,
	char **out_name, uint32_t *last_write_lo, uint32_t *last_write_hi, reg_detail_t *detail);

/* CeRegQueryInfoKey (0x25). The class string is not requested. */
reg_status_t rapi_op_reg_query_info(rapi_session_t *session, rapi_hkey_t key, reg_keyinfo_t *out,
	reg_detail_t *detail);

/* ===================== WRITE FAMILY (Track B) =====================
 *
 * Wire shapes are from the original registry.c (rev 3807): _CeRegCreateKeyEx
 * (0x20), _CeRegSetValueEx (0x27), _CeRegDeleteValue (0x24), _CeRegDeleteKey
 * (0x22). SOURCE-DERIVED and Syncd-mock-tested only; NONE is hardware-confirmed.
 *
 * Departures from the original: the caller's data is never mutated (the
 * original's write_optional_uint32 byte-swapped it in place); strings are
 * converted to explicit little-endian bytes here; cbData is always BYTES.
 *
 * REG_DWORD note: the original special-cases REG_DWORD as an "optional
 * uint32" -> [1][4][1][value LE]. Sending the same four little-endian bytes
 * through the generic optional-bytes path is byte-for-byte identical, so
 * REG_DWORD (and REG_DWORD_BIG_ENDIAN, whose four bytes are sent exactly as
 * supplied) share the raw path and differ only in their length checks.
 *
 * Success from the device does NOT prove the value is present and correct:
 * use rapi_op_reg_set_value_verified() (or read back yourself).
 */

#define RAPI_REG_CREATED_NEW_KEY     1u  /* disposition from CeRegCreateKeyEx */
#define RAPI_REG_OPENED_EXISTING_KEY 2u
#define REG_SET_DATA_MAX             RAPI_REG_DATA_MAX

/* Destructive operations are refused unless the caller passes a policy that
 * explicitly allows them. The partnership layer never grants these. */
#define REG_ALLOW_DELETE_VALUE 0x1u
#define REG_ALLOW_DELETE_KEY   0x2u
typedef struct {
	uint32_t allow;
} reg_policy_t;

typedef enum {
	REG_VERIFY_NOT_RUN = 0,
	REG_VERIFY_OK,
	REG_VERIFY_READ_FAILED,
	REG_VERIFY_TYPE_MISMATCH,
	REG_VERIFY_LENGTH_MISMATCH,
	REG_VERIFY_BYTES_MISMATCH,
} reg_verify_result_t;

const char *reg_verify_str(reg_verify_result_t r);

/* Pure encoders (exposed for tests and callers): UTF-8 -> explicit UTF-16LE
 * bytes. *out is malloc'd; *len is in BYTES. */
reg_status_t reg_encode_sz(const char *utf8, uint8_t **out, uint32_t *len);        /* string + NUL */
reg_status_t reg_encode_multi_sz(const char *const *strings, size_t count, uint8_t **out, uint32_t *len);
/* ^ each string NUL-terminated, then one extra NUL; empty strings are rejected (they would end the list) */

/* CeRegCreateKeyEx (0x20): create OR open. *out_disposition (may be NULL) is
 * RAPI_REG_CREATED_NEW_KEY / RAPI_REG_OPENED_EXISTING_KEY as the device
 * reported it, unvalidated: callers must check it before initialising values.
 * Close *out_key with rapi_op_reg_close_key(). class_utf8 may be NULL. */
reg_status_t rapi_op_reg_create_key(rapi_session_t *session, rapi_hkey_t parent, const char *subkey_utf8,
	const char *class_utf8, rapi_hkey_t *out_key, uint32_t *out_disposition, reg_detail_t *detail);

/* CeRegSetValueEx (0x27). `data`/`data_len` are the exact bytes to store.
 * data may be NULL only with data_len 0 (sends an absent block); a non-NULL
 * pointer with length 0 sends a present, empty block. SZ/EXPAND_SZ/MULTI_SZ
 * need an even length; DWORD and DWORD_BIG_ENDIAN need exactly 4. value_name
 * NULL = the key's default value. */
reg_status_t rapi_op_reg_set_value(rapi_session_t *session, rapi_hkey_t key, const char *value_name_utf8,
	uint32_t type, const uint8_t *data, uint32_t data_len, reg_detail_t *detail);
reg_status_t rapi_op_reg_set_dword(rapi_session_t *session, rapi_hkey_t key, const char *value_name_utf8,
	uint32_t value, reg_detail_t *detail);
reg_status_t rapi_op_reg_set_string(rapi_session_t *session, rapi_hkey_t key, const char *value_name_utf8,
	const char *value_utf8, reg_detail_t *detail);

/* Write, then query the same value and compare type, byte length and raw
 * bytes (strings are compared as UTF-16LE bytes, not decoded text). Returns
 * the write's own failure status if the write failed (*verify = NOT_RUN),
 * REG_ERR_VERIFY if the write succeeded but read-back failed or differed
 * (*verify says how), REG_OK otherwise. *verify and *detail may be NULL;
 * *detail describes the last call made. */
reg_status_t rapi_op_reg_set_value_verified(rapi_session_t *session, rapi_hkey_t key, const char *value_name_utf8,
	uint32_t type, const uint8_t *data, uint32_t data_len, reg_verify_result_t *verify, reg_detail_t *detail);

/* CeRegDeleteValue (0x24) / CeRegDeleteKey (0x22). DESTRUCTIVE: REG_ERR_DENIED
 * (nothing sent) unless policy->allow has the matching flag. */
reg_status_t rapi_op_reg_delete_value(rapi_session_t *session, const reg_policy_t *policy, rapi_hkey_t key,
	const char *value_name_utf8, reg_detail_t *detail);
reg_status_t rapi_op_reg_delete_key(rapi_session_t *session, const reg_policy_t *policy, rapi_hkey_t parent,
	const char *subkey_utf8, reg_detail_t *detail);

#endif /* SYNCD_REGISTRY_OPS_H */
