/* SPDX-License-Identifier: MIT */
/*
 * rapi_buffer.h — RAPI1 wire framing and marshaling.
 *
 * This is a from-scratch rewrite of the original rapi_buffer.c's role, built
 * directly against the fully-confirmed wire spec in
 * synce-revisited-re-findings.md §4 rather than ported line-for-line. Kept
 * dependency-free (bare fd + poll(), no GLib/GObject) so it's testable in
 * isolation, per the architecture doc's Phase 2 / module-boundary intent
 * (§4: "the wire codec — buildable/testable independent of the rest").
 *
 * Framing (both directions): [4-byte length LE][payload]. No magic number,
 * no version byte.
 *
 * Request payload: [4-byte opcode LE][per-verb parameters]. Parameters are
 * raw LE uint32s for handles/flags/sizes; strings are
 * [presence:u32][length:u32][UTF-16LE data] ([0] alone for NULL). The
 * "optional" wrapper (in/out/inout) adds a presence flag and, for output
 * parameters, a size.
 *
 * Response payload, read in this fixed order:
 *   1. result_1 (bool-ish) — 1 means the call failed at the protocol level.
 *   2. if result_1 == 1: result_2 (HRESULT), call aborts here.
 *   3. otherwise: verb-specific last_error, return value, out-parameters.
 * See rapi_response_header_t / rapi_buffer_read_response_header() below for
 * (1)-(2); (3) is necessarily verb-specific and belongs in each op-family
 * module built on top of this one (see rapi/ops, architecture doc section 2.5).
 */
#ifndef SYNCD_RAPI_BUFFER_H
#define SYNCD_RAPI_BUFFER_H

#include "../../support/wstr.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Largest frame rapi_buffer_recv() will accept (and rapi_buffer_send() will
 * emit). Matches RAPI_INVOKE_MAX_OUTPUT in rapi/ops/invoke_ops.h. A device's
 * declared length is untrusted input and must never drive an unbounded
 * allocation. */
#define RAPI_BUFFER_MAX_FRAME (16u * 1024u * 1024u)

typedef struct rapi_buffer rapi_buffer_t;

/* --- lifecycle --- */

rapi_buffer_t *rapi_buffer_new(void);
void rapi_buffer_free(rapi_buffer_t *buf);

/* Drop any written/read content and start a fresh write buffer, without
 * freeing the underlying allocation (reuse across many small messages). */
void rapi_buffer_clear(rapi_buffer_t *buf);

size_t rapi_buffer_size(const rapi_buffer_t *buf);
const uint8_t *rapi_buffer_data(const rapi_buffer_t *buf);

/* --- writing (building a request, or a test fixture for a response) --- */

bool rapi_buffer_write_bytes(rapi_buffer_t *buf, const void *data, size_t size);
bool rapi_buffer_write_u16(rapi_buffer_t *buf, uint16_t value);
bool rapi_buffer_write_u32(rapi_buffer_t *buf, uint32_t value);

/* Convenience: opcode is just a u32, but naming this distinctly documents
 * intent at every call site that starts building a request. */
static inline bool rapi_buffer_write_opcode(rapi_buffer_t *buf, uint32_t opcode)
{
	return rapi_buffer_write_u32(buf, opcode);
}

/* [presence:1][length in wchar16_t units incl. NUL:u32][UTF-16LE data].
 * Pass str == NULL to write the "no string" ([0]) form. Used by the
 * verbs that take a path/name as their own dedicated parameter type —
 * CeFindFirstFile, CeCreateFile, CeGetFileAttributes, CeSetFileAttributes
 * (its path, not its DWORD), CeRapiInvoke's pDllPath/pFunctionName. */
bool rapi_buffer_write_string(rapi_buffer_t *buf, const wchar16_t *str);

/* [presence:1][size in bytes incl. NUL:u32][send_data flag, always 1:u32]
 * [UTF-16LE data]. A DIFFERENT wire shape from rapi_buffer_write_string()
 * above — no separate "length in units" field, and an extra always-1
 * send_data flag baked in (a quirk of the original protocol reusing its
 * generic optional-parameter wrapper for string params rather than a
 * dedicated one). Confirmed per-verb from file_management.c, not assumed
 * uniform with the shape above: _CeDeleteFile / _CeCreateDirectory /
 * _CeRemoveDirectory / _CeMoveFile / _CeCopyFile all marshal their path
 * arguments through exactly this shape (the original's own
 * rapi_buffer_write_optional_string(), built on its generic
 * rapi_buffer_write_optional()) — never plain write_string(). Getting
 * this distinction wrong doesn't fail cleanly: it desyncs every byte read
 * after it on the wire, not just the one field. Pass str == NULL for the
 * "no string" ([0]) form. */
bool rapi_buffer_write_optional_string(rapi_buffer_t *buf, const wchar16_t *str);

/* "Optional" parameter wrapper variants — see file header. `data`/`size`
 * describe the value being sent (an "in" parameter is always fully present
 * when data != NULL; "out"/"inout" reserve space without necessarily
 * sending the current local value). */
bool rapi_buffer_write_optional_in(rapi_buffer_t *buf, const void *data, size_t size);
bool rapi_buffer_write_optional_out(rapi_buffer_t *buf, bool present, size_t size);
bool rapi_buffer_write_optional_inout(rapi_buffer_t *buf, const void *data, size_t size);

/* --- reading (parsing a response, or a captured request in a test) --- */

bool rapi_buffer_read_bytes(rapi_buffer_t *buf, void *out, size_t size);
bool rapi_buffer_read_u16(rapi_buffer_t *buf, uint16_t *out);
bool rapi_buffer_read_u32(rapi_buffer_t *buf, uint32_t *out);

/* Reads a string written by rapi_buffer_write_string(): presence flag, then
 * (if present) length+data. `out` must have room for *inout_count units.
 * On return *inout_count is the exact number of units the wire said were
 * present (0 if the wire said NULL). Returns false if `out` is too small for
 * that count, but still consumes the wire bytes correctly.
 *
 * Deliberate deviation from the reference implementation: the original
 * rapi_buffer_read_string() reads only [length][data] and never checks the
 * presence flag its own rapi_buffer_write_string() writes — the two aren't
 * actually a matched pair there; callers were expected to have consumed the
 * presence flag separately beforehand. That asymmetry isn't preserved here;
 * this function reads the full thing write_string produced, presence flag
 * included, so the pair is self-consistent. */
bool rapi_buffer_read_string(rapi_buffer_t *buf, wchar16_t *out, uint32_t *inout_count);

/* Reads a string of the shape [count:u32][UTF-16LE data] — NO presence flag.
 * This is the shape the original rapi_buffer_read_string() consumed, and what
 * _CeGetSpecialFolderPath's reply uses (confirmed from source; NOT YET
 * confirmed against a real capture — WP6). `count` is the string length in
 * units WITHOUT a terminator. *inout_count is the caller's capacity in units
 * and MUST include room for the NUL this function appends; on return it holds
 * the exact count the wire carried. Returns false if the capacity was too
 * small (the wire bytes are still consumed so the stream stays aligned) or
 * the count exceeds what remains in the buffer. */
bool rapi_buffer_read_counted_string(rapi_buffer_t *buf, wchar16_t *out, uint32_t *inout_count);

/* Two u32 (low, high), little-endian — the wire form of a FILETIME. */
bool rapi_buffer_write_filetime(rapi_buffer_t *buf, uint32_t low, uint32_t high);
bool rapi_buffer_read_filetime(rapi_buffer_t *buf, uint32_t *out_low, uint32_t *out_high);

/* Discards n unread bytes; false (and no movement) if fewer than n remain. */
bool rapi_buffer_skip(rapi_buffer_t *buf, size_t n);

bool rapi_buffer_read_optional_u32(rapi_buffer_t *buf, bool *out_present, uint32_t *out_value);
bool rapi_buffer_read_optional_bytes(rapi_buffer_t *buf, void *out, size_t max_size);

/* How many bytes remain unread in the buffer. */
size_t rapi_buffer_remaining(const rapi_buffer_t *buf);

/* --- framing I/O over a bare fd (a connected port-990 socket; see
 * transport/session, not yet built — Phase 3+) --- */

/* Sends [4-byte LE size][current write-buffer contents] on fd. */
bool rapi_buffer_send(int fd, rapi_buffer_t *buf);

/* Waits up to timeout_seconds via poll(), then reads a full framed message
 * into buf as a fresh read buffer (discarding prior content). Matches the
 * reference implementation's 120-second wait. */
bool rapi_buffer_recv(int fd, rapi_buffer_t *buf, int timeout_seconds);

/* --- response header (see file comment, step 1-2) --- */

typedef struct {
	bool protocol_failed; /* result_1 != 0 */
	int32_t hresult;      /* result_2; only meaningful if protocol_failed */
} rapi_response_header_t;

/* Reads result_1 and, if it indicates failure, result_2. If this returns
 * true with header->protocol_failed == true, the caller must NOT try to read
 * any verb-specific fields — the device-side call aborted before producing
 * them. */
bool rapi_buffer_read_response_header(rapi_buffer_t *buf, rapi_response_header_t *header);

#endif /* SYNCD_RAPI_BUFFER_H */
