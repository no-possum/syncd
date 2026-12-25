/* SPDX-License-Identifier: MIT */
/*
 * version_ops.h — CeGetVersionEx (opcode 0x3b), the one misc-family verb
 * this rewrite already proved end-to-end against a real Jornada via the
 * standalone rapi-get-version.c tool. Pulled out into a reusable op ahead
 * of the rest of the misc/db/registry families (API_ROADMAP.md §1 Tier 3)
 * specifically so API_ROADMAP.md's Milestone 2 ("daemon-owned RAPI") can
 * log a real, informative probe —
 *
 *   [tty] RAPI available: CE 3.0 build 126 (HP Jornada 720)
 *
 * — the moment a device comes online, instead of requiring a human to run
 * rapi-get-version by hand afterward. Wire format is unchanged from
 * rapi-get-version.c's own doc comment (Tier 1, confirmed against real
 * hardware, not just misc.c's _CeGetVersionEx() source reading):
 *
 *   last_error : u32
 *   result     : u32 (BOOL — CE's own success/failure for this call)
 *   size       : u32 (byte length of the CEOSVERSIONINFO blob that follows)
 *   data       : `size` raw bytes — 5x DWORD (LE), then a NUL-padded
 *                WCHAR szCSDVersion[128] (UTF-16LE)
 *
 * Same UTF-8-at-the-boundary convention as file_ops.h: csd_version comes
 * back as owned UTF-8, not a wide string.
 */
#ifndef SYNCD_VERSION_OPS_H
#define SYNCD_VERSION_OPS_H

#include "../session/rapi_session.h"

#include <stdbool.h>
#include <stdint.h>

/* Matches rapitypes.h's VER_PLATFORM_WIN32_CE (3) — the only platform_id a
 * RAPI-speaking device will ever report, but named here rather than left
 * as a bare magic number at call sites. */
#define RAPI_VER_PLATFORM_WIN32_CE 3u

typedef struct {
	uint32_t os_version_info_size; /* dwOSVersionInfoSize, as CE itself reported it */
	uint32_t major_version;
	uint32_t minor_version;
	uint32_t build_number;
	uint32_t platform_id;
	char *csd_version;             /* UTF-8, owned; NULL if the wire sent no CSD string bytes */
	bool ce_result;                /* CE's own BOOL return value for this call */
} rapi_version_info_t;

/* Frees csd_version and zeroes the struct. Safe on an already-zeroed or
 * already-freed rapi_version_info_t. */
void rapi_version_info_free(rapi_version_info_t *info);

/* CeGetVersionEx (opcode 0x3b). Returns false on any I/O/protocol failure
 * or a malformed/implausibly-small response; true whenever the wire reply
 * parsed successfully, REGARDLESS of *out_info->ce_result (matching
 * rapi-get-version.c's own behavior of printing the parsed info either
 * way and only using the BOOL for its exit code). *out_info is populated
 * on true (caller must rapi_version_info_free() it) and left zeroed on
 * false. *out_last_error is set whenever the wire reply got that far (may
 * be NULL). */
bool rapi_op_get_version_ex(rapi_session_t *session, rapi_version_info_t *out_info, uint32_t *out_last_error);

#endif /* SYNCD_VERSION_OPS_H */
