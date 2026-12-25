/* SPDX-License-Identifier: MIT */
/*
 * file_ops.h — Milestone 1 ("RAPI filesystem vocabulary") per API_ROADMAP.md
 * §1-2: the verbs needed for a read-only mount (getattr/readdir/open/
 * read/release), built directly on rapi_session_t the same way the
 * original's file_access.c/file_management.c were built on RapiContext.
 *
 * Porting convention (see API_ROADMAP.md §1): every op here is the
 * original's `_CeXxx(RapiContext *context, ...)` body with
 * `context->send_buffer` -> `rapi_session_send_buffer(session)`,
 * `rapi_context_call(context)` -> `rapi_session_call(session, timeout,
 * &header)` + a `header.protocol_failed` check, and `rapi_buffer_write_*`/
 * `read_*` renamed to this rewrite's `rapi_buffer_*` equivalents. Wire
 * opcodes and field order are unchanged from the original (confirmed
 * against file_access.c, file_management.c and rapi_buffer.c's
 * rapi_buffer_read_find_data — Tier 1, not RE-reconstructed).
 *
 * Deliberate interface deviations from the original, both documented here
 * rather than silently introduced:
 *
 *   1. Paths and names cross this API as UTF-8 `char*`, not `LPCWSTR`.
 *      This module owns the UTF-8<->UTF-16LE conversion internally (via
 *      support/wstr.h) so callers built on top of it (a CLI, a FUSE
 *      backend) never need to touch CE's wide-string convention directly.
 *
 *   2. CE_FIND_DATA's wire form is parsed field-by-field with explicit
 *      byte-order conversion (via rapi_buffer_read_u32, which already
 *      converts), rather than the original's raw
 *      rapi_buffer_read_data(buffer, lpFindFileData, size) blit directly
 *      into a packed C struct followed by a handful of letoh32() fixups.
 *      The blit approach is not portable across struct-padding differences
 *      and only happened to work because the original always ran on
 *      same-endian, compatible-layout hosts. rapi_find_data_t below is
 *      this rewrite's portable equivalent — same fields, explicit layout.
 *      The wire bytes themselves are unchanged: a u32 total size, then the
 *      10 fixed u32 fields (40 bytes), then a NUL-terminated UTF-16LE name
 *      of (size - 40) bytes. This matches rapi_buffer_read_find_data()'s
 *      known-good behavior on real hardware (rapi_buffer.c), just parsed
 *      more carefully.
 *
 *   3. CeSetFilePointer (opcode 0x15) is included here even though
 *      API_ROADMAP_V2.md's milestone table lists it under M5 ("write
 *      ops"). It's pulled forward because M4's FUSE read() callback is
 *      offset-based (pread semantics) — without a way to seek, read()
 *      can only ever be correct for strictly sequential access, which
 *      breaks ordinary tools (anything that seeks at all). The verb
 *      itself is Tier 1 (file_access.c's _CeSetFilePointer, unchanged
 *      wire shape), so pulling it forward doesn't introduce any
 *      RE-reconstructed material — it's scope, not risk.
 *
 * Every op takes an already-open rapi_session_t (rapi/session/rapi_session.h)
 * and returns failure the same way rapi-get-version.c does: false/sentinel
 * on any I/O failure OR protocol failure (header.protocol_failed) OR a
 * CE-side false return value, with *out_last_error set whenever the wire
 * reply got far enough to carry one (mirroring the original's
 * `context->last_error` field, which every rapi_api.c wrapper reads via
 * CeGetLastError() after a false-y result).
 */
#ifndef SYNCD_FILE_OPS_H
#define SYNCD_FILE_OPS_H

#include "../session/rapi_session.h"

#include <stdbool.h>
#include <stdint.h>

/* A RAPI-side handle (CE's HANDLE) — always a plain wire uint32_t here,
 * never a real local pointer/fd. */
typedef uint32_t rapi_handle_t;

#define RAPI_INVALID_HANDLE     ((rapi_handle_t)0xFFFFFFFFu)
#define RAPI_INVALID_FILE_SIZE  ((uint32_t)0xFFFFFFFFu)

/* Matches rapitypes.h's CeCreateFile/CeGetFileAttributes flag values
 * exactly (same wire meaning) — only the handful this milestone's callers
 * actually need are reproduced here, to keep this module free of a
 * dependency on the original rapitypes.h. Extend as later ops need more. */
#define RAPI_GENERIC_READ            0x80000000u
#define RAPI_GENERIC_WRITE           0x40000000u
#define RAPI_FILE_SHARE_READ         0x00000001u
#define RAPI_CREATE_NEW              1u
#define RAPI_CREATE_ALWAYS           2u
#define RAPI_OPEN_EXISTING           3u
#define RAPI_OPEN_ALWAYS             4u
#define RAPI_TRUNCATE_EXISTING       5u
#define RAPI_FILE_ATTRIBUTE_READONLY  0x00000001u
#define RAPI_FILE_ATTRIBUTE_DIRECTORY 0x00000010u
#define RAPI_FILE_ATTRIBUTE_ARCHIVE   0x00000020u
#define RAPI_FILE_ATTRIBUTE_NORMAL    0x00000080u

/* dwMoveMethod values for rapi_op_set_file_pointer(), matching
 * rapitypes.h's FILE_BEGIN/FILE_CURRENT/FILE_END exactly. */
#define RAPI_FILE_BEGIN    0u
#define RAPI_FILE_CURRENT  1u
#define RAPI_FILE_END      2u

/* Default per-call wait, in the same spirit as rapi-get-version.c's 120s
 * (this rewrite's rapi_session_call() timeout) — these are small,
 * synchronous requests over an already-open session, so 30s is generous
 * rather than matching that call's much larger CeGetVersionEx wait. */
#define RAPI_OP_DEFAULT_TIMEOUT_SECONDS 30

/* Portable equivalent of CE_FIND_DATA — see deviation §2 above. String
 * fields are heap-allocated UTF-8, owned by the struct; zero the struct
 * (or call rapi_find_data_free() first) before reuse. */
typedef struct {
	uint32_t attributes;
	uint32_t creation_time_low, creation_time_high;
	uint32_t last_access_time_low, last_access_time_high;
	uint32_t last_write_time_low, last_write_time_high;
	uint32_t file_size_high;
	uint32_t file_size_low;
	uint32_t oid;
	char *file_name; /* UTF-8, owned; NULL if the wire sent no name bytes */
} rapi_find_data_t;

/* Frees file_name and zeroes the struct. Safe to call on an
 * already-zeroed or already-freed rapi_find_data_t. */
void rapi_find_data_free(rapi_find_data_t *find_data);

/* --- Tier 1 verbs (API_ROADMAP.md's read-only-mount table) --- */

/* CeGetFileAttributes (opcode 0x03). Returns the attribute bitmask, or
 * RAPI_INVALID_FILE_SIZE (0xFFFFFFFF) on failure — DWORD has no dedicated
 * sentinel of its own here, so this reuses the same bit pattern the
 * original's DWORD return does. *out_last_error is set on failure (may be
 * NULL). */
uint32_t rapi_op_get_file_attributes(rapi_session_t *session, const char *path_utf8, uint32_t *out_last_error);

/* CeFindFirstFile (opcode 0x00). *out_find_data is populated on success
 * (caller must rapi_find_data_free() it); left zeroed on failure. Returns
 * RAPI_INVALID_HANDLE on failure.
 *
 * Confirmed against real hardware (HP Jornada 720, CE 3.0): matches real
 * Win32 FindFirstFile semantics exactly, not just in the abstract — a bare
 * directory path (e.g. "\Windows") matches that single name and returns
 * just it, the same way it would on desktop Win32. To enumerate a
 * directory's contents, suffix the path with a wildcard, e.g.
 * "\Windows\*.*" or "\Windows\*". This tripped up the first real-hardware
 * test session before the pattern was recognized as expected behavior,
 * not a bug — worth remembering before assuming a listing is empty or
 * wrong. */
rapi_handle_t rapi_op_find_first_file(rapi_session_t *session, const char *path_utf8,
	rapi_find_data_t *out_find_data, uint32_t *out_last_error);

/* CeFindNextFile (opcode 0x01). Same *out_find_data contract as
 * find_first_file. Returns false when there are no more entries (CE's own
 * BOOL semantics) or on any I/O/protocol failure — indistinguishable here,
 * same as the original; check *out_last_error (ERROR_NO_MORE_ITEMS) to
 * tell them apart, matching how synce-database.c's list_databases_by_enum()
 * already has to. */
bool rapi_op_find_next_file(rapi_session_t *session, rapi_handle_t find_handle,
	rapi_find_data_t *out_find_data, uint32_t *out_last_error);

/* CeFindClose (opcode 0x02). */
bool rapi_op_find_close(rapi_session_t *session, rapi_handle_t find_handle, uint32_t *out_last_error);

/* CeCreateFile (opcode 0x05). lpSecurityAttributes/hTemplateFile have no
 * meaningful use over RAPI (the original always sends NULL/0 for the
 * former via write_uint32 of the handle only — no separate blob), so this
 * signature drops the unused lpSecurityAttributes parameter entirely
 * rather than carrying a dead void* through the API. Returns
 * RAPI_INVALID_HANDLE on failure. */
rapi_handle_t rapi_op_create_file(rapi_session_t *session, const char *path_utf8,
	uint32_t desired_access, uint32_t share_mode, uint32_t creation_disposition,
	uint32_t flags_and_attributes, rapi_handle_t template_file, uint32_t *out_last_error);

/* CeReadFile (opcode 0x06). `buffer` must have room for `bytes_to_read`
 * bytes; pass buffer == NULL to discard the requested data if it should
 * ever come back for a fewer-than-requested short read that's already
 * given up on being read into anything. *out_bytes_read is set whenever
 * the wire reply got far enough to carry it (even on a CE-side false
 * return, matching the original's unconditional read of bytes_read). */
bool rapi_op_read_file(rapi_session_t *session, rapi_handle_t file_handle, void *buffer,
	uint32_t bytes_to_read, uint32_t *out_bytes_read, uint32_t *out_last_error);

/* CeCloseHandle (opcode 0x08). Works for both a CeCreateFile handle and
 * (per the original's own rapi_api.c) other RAPI handle types — this
 * module only exercises it against file handles. */
bool rapi_op_close_handle(rapi_session_t *session, rapi_handle_t handle, uint32_t *out_last_error);

/* CeGetFileSize (opcode 0x1d). Returns the low DWORD, or
 * RAPI_INVALID_FILE_SIZE on failure. Pass out_size_high non-NULL to also
 * request the high DWORD (matching the original's lpFileSizeHigh
 * optional-out parameter — presence on the wire is gated on this pointer
 * being non-NULL, not on the value it points to). */
uint32_t rapi_op_get_file_size(rapi_session_t *session, rapi_handle_t file_handle,
	uint32_t *out_size_high, uint32_t *out_last_error);

/* CeSetFilePointer (opcode 0x15) — pulled forward from M5, see deviation
 * §3 above. `distance_to_move` is a signed 32-bit byte offset (matching
 * the original's LONG parameter, and therefore the same <2GiB-per-file
 * ceiling for seeking as the reference implementation — this rewrite
 * doesn't send a distance-high word, matching every original caller of
 * this opcode, all of which pass a NULL lpDistanceToMoveHigh). Returns the
 * new file position (low DWORD) on success, or RAPI_INVALID_FILE_SIZE on
 * failure. */
uint32_t rapi_op_set_file_pointer(rapi_session_t *session, rapi_handle_t file_handle,
	int32_t distance_to_move, uint32_t move_method, uint32_t *out_last_error);

/* --- Milestone 5: write ops (API_ROADMAP_V2.md §3) ---
 *
 * HARDWARE-CONFIRMED (user-confirmed on a real Jornada, 2026-10-07): every
 * verb in this section — CeWriteFile, CeSetEndOfFile, CeDeleteFile,
 * CeCreateDirectory, CeRemoveDirectory, CeMoveFile, CeCopyFile,
 * CeSetFileAttributes (CeCreateDirectory/CeRemoveDirectory earlier, on
 * 2026-09-26). Ported the same way as the read verbs (Tier 1 source:
 * file_access.c/file_management.c) and also exercised against
 * test_file_ops.c's fake device.
 *
 * Path-parameter wire shape note: every verb below that takes a path
 * uses rapi_buffer_write_optional_string() (presence + size + a redundant
 * always-1 send_data flag + data), NOT the plain rapi_buffer_write_string()
 * the read verbs above use — confirmed per-verb from file_management.c,
 * not assumed uniform. rapi_op_set_file_attributes() is the one exception:
 * it uses plain write_string(), matching _CeSetFileAttributes() exactly. */

/* CeWriteFile (opcode 0x07). `buffer` must have room for `bytes_to_write`
 * — unlike rapi_op_read_file(), there's no meaningful NULL-buffer case
 * here. *out_bytes_written is set whenever the wire reply got far enough
 * to carry it, matching the original's unconditional read of it. */
bool rapi_op_write_file(rapi_session_t *session, rapi_handle_t file_handle, const void *buffer,
	uint32_t bytes_to_write, uint32_t *out_bytes_written, uint32_t *out_last_error);

/* CeSetEndOfFile (opcode 0x16). Truncates (or extends — CE's own
 * semantics, not this rewrite's) the file at its CURRENT file pointer
 * position — call rapi_op_set_file_pointer() first to truncate at a
 * specific length. */
bool rapi_op_set_end_of_file(rapi_session_t *session, rapi_handle_t file_handle, uint32_t *out_last_error);

/* CeDeleteFile (opcode 0x1c). */
bool rapi_op_delete_file(rapi_session_t *session, const char *path_utf8, uint32_t *out_last_error);

/* CeCreateDirectory (opcode 0x17). lpSecurityAttributes has no meaningful
 * use over RAPI (see rapi_op_create_file's own note on the same parameter
 * family) so it isn't exposed here either. */
bool rapi_op_create_directory(rapi_session_t *session, const char *path_utf8, uint32_t *out_last_error);

/* CeRemoveDirectory (opcode 0x18). CE's own semantics on a non-empty
 * directory are untested here — expect whatever last_error it reports
 * back, not a guess at one. */
bool rapi_op_remove_directory(rapi_session_t *session, const char *path_utf8, uint32_t *out_last_error);

/* CeMoveFile (opcode 0x1a). Same-volume rename/move — CE's own semantics
 * for a cross-volume move (e.g. main store to Storage Card) are untested. */
bool rapi_op_move_file(rapi_session_t *session, const char *existing_path_utf8,
	const char *new_path_utf8, uint32_t *out_last_error);

/* CeCopyFile (opcode 0x1b). `fail_if_exists` matches the Win32 parameter
 * name exactly: true refuses to overwrite an existing destination. */
bool rapi_op_copy_file(rapi_session_t *session, const char *existing_path_utf8,
	const char *new_path_utf8, bool fail_if_exists, uint32_t *out_last_error);

/* CeSetFileAttributes (opcode 0x04). Replaces the WHOLE attribute bitmask
 * — this is not a set-one-bit operation. A caller that wants to flip a
 * single flag (e.g. FUSE's chmod mapping onto FILE_ATTRIBUTE_READONLY)
 * must read the current attributes first (rapi_op_get_file_attributes)
 * and write back the modified bitmask. */
bool rapi_op_set_file_attributes(rapi_session_t *session, const char *path_utf8,
	uint32_t attributes, uint32_t *out_last_error);

#endif /* SYNCD_FILE_OPS_H */
