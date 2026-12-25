/* SPDX-License-Identifier: MIT */
/*
 * system_ops.h — the "system / misc" RAPI family (the original's misc.c):
 * device information, process launch, power/memory/time management, registry
 * file backup/restore, shortcuts, config-manager XML, and CeStartReplication.
 *
 * Reference (Tier 1): the original SynCE backend_ops_1/misc.c, with
 * rapi_api.c for the argument order and pkillall.c / prun.c / pshortcut.c /
 * rapiconfig.c / synce-list-programs.c for how the tools drive them. As of
 * this file only CeGetVersionEx (version_ops.h) has been confirmed on
 * hardware: EVERY wire shape below is [SRC] / [HW-needed] until
 * docs/hardware-tests/PROTOCOL_FINDINGS.md says otherwise. Each op's comment says what its
 * wire shape is and which part is a guess.
 *
 * Access classes (handler table / rapi-sys gating):
 *   read    store_info, system_info, power_status, memory_division (get),
 *           special_folder_path, process_config WITHOUT the process flag
 *   write   create_process, create_shortcut, reg_copy_file, clock probe
 *   danger  kill_all_apps, sync_time_to_pc, set_memory_division,
 *           reg_restore_file, process_config WITH the process flag,
 *           start_replication (only the RRA session owner should call it)
 *
 * Departures from the original (deliberate, same stance as cedb_ops/registry_ops):
 *   1. Replies are parsed field by field with explicit little-endian decoding
 *      and bounded against the frame; no struct blits, no unchecked mallocs,
 *      no NULL dereferences (the original dereferenced the caller's
 *      SYSTEM_POWER_STATUS_EX unconditionally).
 *   2. Out-parameters are requested with rapi_buffer_write_optional_out
 *      (presence, size, send_data 0). The original's write_optional_uint32(…,
 *      false) puts the identical bytes on the wire but also byte-swaps the
 *      caller's variable in place; we never mutate caller data.
 *   3. UTF-8 at the API; this module owns the UTF-16LE conversion.
 *   4. Status enum (not bool), so "device said no" / "reply was garbage" /
 *      "wire layer failed" are distinguishable, same as cedb_ops.h.
 *   5. Every struct also reports `wire_size`: how many bytes the device
 *      really sent for it, which is the cheapest way to settle the struct-size
 *      guesses below on the first hardware run.
 */
#ifndef SYNCD_SYSTEM_OPS_H
#define SYNCD_SYSTEM_OPS_H

#include "file_ops.h" /* rapi_handle_t, rapi_session_t, RAPI_INVALID_HANDLE */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* --- opcodes (README opcode table) --- */
#define RAPI_OP_GET_SPECIAL_FOLDER_PATH 0x44u
#define RAPI_OP_CREATE_PROCESS          0x19u
#define RAPI_OP_GET_STORE_INFORMATION   0x29u
#define RAPI_OP_GET_SYSTEM_INFO         0x2fu
#define RAPI_OP_GET_POWER_STATUS_EX     0x41u
#define RAPI_OP_GET_MEMORY_DIVISION     0x28u
#define RAPI_OP_SET_MEMORY_DIVISION     0x42u
#define RAPI_OP_SYNC_TIME_TO_PC         0x37u
#define RAPI_OP_START_REPLICATION       0x38u
#define RAPI_OP_KILL_ALL_APPS           0x49u
#define RAPI_OP_REG_COPY_FILE           0x2du
#define RAPI_OP_REG_RESTORE_FILE        0x2eu
#define RAPI_OP_CREATE_SHORTCUT         0x30u
#define RAPI_OP_PROCESS_CONFIG          0x56u

/* CeProcessConfig flags (rapi.h). */
#define RAPI_CONFIG_PROCESS_DOCUMENT 1u
#define RAPI_CONFIG_RETURN_METADATA  2u

/* CSIDL values for CeGetSpecialFolderPath (rapitypes.h). */
#define RAPI_CSIDL_PROGRAMS          0x0002
#define RAPI_CSIDL_PERSONAL          0x0005
#define RAPI_CSIDL_FAVORITES_GRYPHON 0x0006
#define RAPI_CSIDL_STARTUP           0x0007
#define RAPI_CSIDL_RECENT            0x0008
#define RAPI_CSIDL_STARTMENU         0x000b
#define RAPI_CSIDL_DESKTOPDIRECTORY  0x0010
#define RAPI_CSIDL_FONTS             0x0014
#define RAPI_CSIDL_FAVORITES         0x0016

/* SYSMEM_* results of CeSetSystemMemoryDivision (rapitypes.h). */
#define RAPI_SYSMEM_CHANGED       0u
#define RAPI_SYSMEM_MUSTREBOOT    1u
#define RAPI_SYSMEM_REBOOTPENDING 2u
#define RAPI_SYSMEM_FAILED        3u

/* Power-status constants (rapitypes.h). */
#define RAPI_AC_LINE_OFFLINE      0x00
#define RAPI_AC_LINE_ONLINE       0x01
#define RAPI_AC_LINE_BACKUP_POWER 0x02
#define RAPI_AC_LINE_UNKNOWN      0xFF
#define RAPI_BATTERY_FLAG_HIGH     0x01
#define RAPI_BATTERY_FLAG_LOW      0x02
#define RAPI_BATTERY_FLAG_CRITICAL 0x04
#define RAPI_BATTERY_FLAG_CHARGING 0x08
#define RAPI_BATTERY_FLAG_NO_BATTERY 0x80
#define RAPI_BATTERY_FLAG_UNKNOWN  0xFF
#define RAPI_BATTERY_PERCENT_UNKNOWN 0xFF
#define RAPI_BATTERY_LIFE_UNKNOWN  0xFFFFFFFFu

/* Sanity ceilings on device-supplied sizes (the 16 MiB frame cap is the outer bound). */
#define SYS_PATH_MAX_UNITS         1024u
#define SYS_CONFIG_REPLY_MAX_BYTES (4u * 1024u * 1024u)

/* FILETIME epoch difference (100 ns ticks between 1601-01-01 and 1970-01-01). */
#define SYS_FILETIME_UNIX_EPOCH_100NS 116444736000000000ULL

typedef enum {
	SYS_OK = 0,
	SYS_ERR_BAD_ARGS,   /* caller error; nothing was sent */
	SYS_ERR_IO,         /* send/recv failed at the I/O level */
	SYS_ERR_PROTOCOL,   /* RAPI-level failure (result_1 == 1); *out_last_error = the HRESULT */
	SYS_ERR_DEVICE,     /* the device ran the call and reported failure; see *out_last_error */
	SYS_ERR_MALFORMED,  /* reply didn't parse or failed a bounds check; session still usable */
	SYS_ERR_NOMEM,
} sys_status_t;

const char *sys_status_str(sys_status_t status);

/* ===================== portable result types ===================== */

typedef struct {
	uint32_t store_size;   /* bytes */
	uint32_t free_size;
	uint32_t wire_size;    /* bytes the device sent (expected 8) */
} sys_store_info_t;

typedef struct {
	uint16_t processor_architecture; /* PROCESSOR_ARCHITECTURE_*: 5 = ARM */
	uint16_t reserved;
	uint32_t page_size;
	uint32_t min_app_address;
	uint32_t max_app_address;
	uint32_t active_processor_mask;
	uint32_t num_processors;
	uint32_t processor_type;         /* PROCESSOR_* e.g. 2577 StrongARM (SA1110) */
	uint32_t alloc_granularity;
	uint16_t processor_level;
	uint16_t processor_revision;
	uint32_t wire_size;              /* expected 36 (the original struct without dwOemId padding) */
} sys_system_info_t;

typedef struct {
	uint8_t  ac_line_status;
	uint8_t  battery_flag;
	uint8_t  battery_life_percent;
	uint8_t  reserved1;
	uint32_t battery_life_time;      /* seconds, or RAPI_BATTERY_LIFE_UNKNOWN */
	uint32_t battery_full_life_time;
	uint8_t  reserved2;
	uint8_t  backup_battery_flag;
	uint8_t  backup_battery_life_percent;
	uint8_t  reserved3;
	uint32_t backup_battery_life_time;
	uint32_t backup_battery_full_life_time;
	uint32_t wire_size;              /* expected 24 */
} sys_power_status_t;

typedef struct {
	uint32_t storage_pages;
	uint32_t ram_pages;
	uint32_t page_size;
} sys_memory_division_t;

typedef struct {
	bool     info_present;  /* the device sent a PROCESS_INFORMATION block */
	uint32_t process_handle;
	uint32_t thread_handle;
	uint32_t process_id;
	uint32_t thread_id;
} sys_process_info_t;

typedef struct {
	uint64_t device_filetime;    /* device clock as FILETIME (via a probe file's last-write time) */
	int64_t  device_unix_ms;     /* the same, as Unix milliseconds */
	int64_t  host_before_ms;     /* host CLOCK_REALTIME just before the probe file was created */
	int64_t  host_after_ms;      /* ... and just after its timestamp was read back */
	int64_t  skew_ms;            /* device - host midpoint; resolution is bounded by the round trips */
	char    *probe_folder;       /* UTF-8, owned: where the probe file lived */
} sys_clock_probe_t;

/* Release functions: free owned memory, zero the struct, safe on zeroed/NULL. */
void sys_clock_probe_free(sys_clock_probe_t *probe);

/* ===================== helpers ===================== */

/* Unix seconds -> FILETIME ticks. Negative or pre-1601 inputs clamp to 0. */
uint64_t sys_filetime_from_unix(int64_t unix_seconds);

/* ===================== read-class ops ===================== */

/*
 * CeGetStoreInformation (0x29). [SRC] Request: optional-out(8). Reply:
 * last_error, BOOL result, optional 8 bytes {dwStoreSize, dwFreeSize}.
 */
sys_status_t rapi_op_get_store_information(rapi_session_t *session, sys_store_info_t *out,
	uint32_t *out_last_error);

/*
 * CeGetSystemInfo (0x2f). [SRC] Request: optional-out(36). Reply: last_error
 * and — unlike every other op here — NO BOOL result, then the optional block;
 * success is "the block arrived". The 36-byte size is the original's struct
 * layout [INF for this device]: wire_size reports what really came back; a
 * block shorter than 36 is rejected, a longer one is decoded from its first
 * 36 bytes.
 */
sys_status_t rapi_op_get_system_info(rapi_session_t *session, sys_system_info_t *out,
	uint32_t *out_last_error);

/*
 * CeGetSystemPowerStatusEx (0x41). [SRC] Request: optional-out(24), then
 * u32 `refresh`. Reply: last_error, BOOL, optional block. 24 bytes is the
 * packed layout of SYSTEM_POWER_STATUS_EX [INF]. `refresh` true asks the
 * device to re-poll its battery rather than return the cached state.
 */
sys_status_t rapi_op_get_power_status(rapi_session_t *session, bool refresh, sys_power_status_t *out,
	uint32_t *out_last_error);

/*
 * CeGetSystemMemoryDivision (0x28). [SRC] Request: three optional-out(4)
 * (the original's "optional uint32 with send_data false" — same bytes).
 * Reply: last_error, BOOL, three optional u32. All three must be present.
 * Pages are units of `page_size` bytes; storage + ram is the total.
 */
sys_status_t rapi_op_get_memory_division(rapi_session_t *session, sys_memory_division_t *out,
	uint32_t *out_last_error);

/*
 * CeGetSpecialFolderPath (0x44). [SRC] Request: u32 CSIDL, u32 buffer length.
 * Reply: last_error, then a COUNTED string [u32 count][UTF-16LE] — NO
 * presence flag and NO BOOL (success is a non-empty path). `buffer_units` is
 * what we tell the device our buffer holds. [HW-NEEDED] whether the device
 * counts characters or bytes: the original tools disagree (pcommon.c passes
 * sizeof(path) = bytes, the CeCreateFile test passes MAX_PATH = characters).
 * 260 is the default the tool uses; try 520 if the device answers an empty
 * path. The reply is decoded up to the first NUL, so a count that includes
 * the terminator is handled too.
 */
sys_status_t rapi_op_get_special_folder_path(rapi_session_t *session, int32_t csidl, uint32_t buffer_units,
	char **out_path_utf8, uint32_t *out_last_error);

/* ===================== write-class ops ===================== */

/*
 * CeCreateProcess (0x19). [SRC] Request: optional-string(app), optional-
 * string(command line; NULL -> bare 0), seven zero u32 (security attrs,
 * inherit, flags, environment, current dir, startup info — the original
 * never forwards any of them, and neither do we), optional-out(16). Reply:
 * last_error, BOOL, optional 16 bytes {hProcess, hThread, dwProcessId,
 * dwThreadId}. There is no exit code and no way to wait: success means
 * "launched".
 *
 * The two handles are DEVICE-side handles that stay open until closed:
 * always call sys_process_release() (prun.c closes both immediately).
 */
sys_status_t rapi_op_create_process(rapi_session_t *session, const char *app_utf8, const char *command_line_utf8,
	sys_process_info_t *out, uint32_t *out_last_error);

/* Closes process_handle and thread_handle via CeCloseHandle (skips invalid ones) and zeroes
 * them. Returns how many CeCloseHandle calls FAILED (0 = both closed cleanly). */
int sys_process_release(rapi_session_t *session, sys_process_info_t *info);

/* CeSHCreateShortcut (0x30). [SRC] Request: optional-string(shortcut path), optional-string(target). Reply: last_error, BOOL. */
sys_status_t rapi_op_create_shortcut(rapi_session_t *session, const char *shortcut_utf8, const char *target_utf8,
	uint32_t *out_last_error);

/* CeRegCopyFile (0x2d). [SRC] Request: optional-string(path). Reply: last_error, BOOL. Writes a registry backup file on the device. */
sys_status_t rapi_op_reg_copy_file(rapi_session_t *session, const char *device_path_utf8, uint32_t *out_last_error);

/*
 * Composite: reads the device clock without a helper DLL. RAPI has no
 * get-time call and CeGetFileTime is E_NOTIMPL on this family, so this
 * creates a zero-byte probe file in the device's "My Documents", reads its
 * last-write time back through FindFirstFile, and deletes it (the file is
 * always removed if it was created). Needs write access to the store, hence
 * write class. The file system stamps the file with the DEVICE's RTC; the
 * FILETIME is UTC if the RTC is. Skew is accurate to roughly one round trip.
 */
sys_status_t sys_probe_device_clock(rapi_session_t *session, sys_clock_probe_t *out, uint32_t *out_last_error);

/* ===================== danger-class ops ===================== */

/* CeKillAllApps (0x49). [SRC] Request: none. Reply: last_error, BOOL. Terminates user applications; unsaved work is lost. */
sys_status_t rapi_op_kill_all_apps(rapi_session_t *session, uint32_t *out_last_error);

/*
 * CeSyncTimeToPc (0x37). [SRC] Request: FILETIME (low, high) of "now",
 * u32 0, u32 10000 (the original: "Not sure what these are. Clock
 * resolution?" — sent verbatim). Reply: last_error ONLY; the original forces
 * its own BOOL to TRUE, so a clean return does NOT prove the clock changed —
 * read it back with sys_probe_device_clock(). SYS_OK means the frame parsed;
 * the caller inspects *out_last_error. The caller supplies the instant so
 * tests are deterministic; the tool passes the host's UTC time.
 */
sys_status_t rapi_op_sync_time_to_pc(rapi_session_t *session, uint64_t filetime_utc, uint32_t *out_last_error);

/*
 * CeSetSystemMemoryDivision (0x42). [SRC] Request: u32 storage pages.
 * Reply: last_error, then the SYSMEM_* code AS the result (not a BOOL).
 * *out_code is set whenever the reply parsed. SYS_OK for CHANGED /
 * MUSTREBOOT / REBOOTPENDING, SYS_ERR_DEVICE for FAILED or an unknown code.
 * Can force a reboot and lose RAM data. Callers must read the current
 * division first; setting the CURRENT value is the safest wire test.
 */
sys_status_t rapi_op_set_memory_division(rapi_session_t *session, uint32_t storage_pages, uint32_t *out_code,
	uint32_t *out_last_error);

/* CeRegRestoreFile (0x2e). [SRC] Request: optional-string(path). Reply: last_error, BOOL. Replaces registry contents from a file. */
sys_status_t rapi_op_reg_restore_file(rapi_session_t *session, const char *device_path_utf8, uint32_t *out_last_error);

/*
 * CeProcessConfig (0x56). [SRC] Request: optional-string(XML), u32 flags.
 * Reply: the HRESULT directly after the generic header (NO last_error),
 * then u32 has_reply, and if set: u32 size, u32 dummy, then `size` bytes of
 * UTF-16LE XML. *out_hresult is set whenever it parsed; a FAILED HRESULT
 * returns SYS_ERR_DEVICE. *out_reply_utf8 (may be NULL) is owned (free()),
 * or NULL when the device sent none; it is decoded up to the first NUL.
 * With RAPI_CONFIG_PROCESS_DOCUMENT this CHANGES device settings (danger);
 * RETURN_METADATA alone is a query. [HW-NEEDED] CE 3.0 H/PC Pro probably
 * predates the configuration manager; expect a failure HRESULT [INF].
 */
sys_status_t rapi_op_process_config(rapi_session_t *session, const char *xml_utf8, uint32_t flags,
	int32_t *out_hresult, char **out_reply_utf8);

/*
 * CeStartReplication (0x38). Request: none. Reply: ONE u32 and nothing else (no
 * last_error). [BIN] rapisrv.exe, handler at VA 0x175d8: it finds the top-level window of
 * class L"ReplLog" (owned by repllog.exe, ActiveSync's device agent, coredll ordinal 286 =
 * FindWindowW) and, if found, SENDS it message 0x4C9 (ordinal 868 = SendMessageW, the same
 * ordinal repllog itself uses for WM_SETICON; PostMessageW is 865) and replies with the
 * window procedure's return value, i.e. an HRESULT. If no such window exists it replies
 * E_FAIL (0x80004005). It starts nothing itself and opens no socket: it is a synchronous
 * "sync now" request to an already-running repllog.exe.
 *
 *   result == 0            S_OK: repllog's 0x4C9 handler (VA 0x16f78) ran its sync-start
 *                          routine and returned 0 [BIN]. The normal success value.
 *   result  < 0 (HRESULT)  failure; 0x80004005 = no ReplLog window (repllog not running);
 *                          0x8000ffff-class values = repllog tried and failed to start.
 *
 * SYS_OK for any non-negative result (FAILED() semantics, as librra's rrac_connect does).
 * History: one revision accepted any non-zero value (wrongly accepting E_FAIL); the next
 * accepted only 1 and so reported genuine success (result 0) as "post failed". Both were
 * wrong. The host must already be listening (TCP 5678 on the PPP local address, per librra)
 * BEFORE this is called.
 */
sys_status_t rapi_op_start_replication(rapi_session_t *session, uint32_t *out_result);

/* HRESULT rapisrv returns from 0x38 when repllog.exe has no window. */
#define SYS_E_FAIL 0x80004005u

/*
 * Composite: nudges replication, optionally launching repllog.exe first.
 *   1. call 0x38. Any non-negative result (normally 0 = S_OK) -> SYS_OK.
 *   2. result E_FAIL and `launch_repllog_if_missing`: CeCreateProcess
 *      "\\Windows\\repllog.exe" "/remote" (handles released), then retry 0x38 every
 *      500 ms for up to `wait_seconds`.
 * repllog.exe is normally already running (the device starts it on serial-cradle
 * detect, see DB_notify_events event 9 in the 2026-10-11 fixtures), so the default
 * should be launch=false. "/remote" is the switch repllog.exe parses from its command
 * line; what a COLD start with it does is [HW-NEEDED]. A second instance does not start
 * a second agent: [BIN] its WinMain finds the existing "ReplLog" window, posts it
 * message 0x46F (with /remote) or 0x471 (without), and exits.
 * *out_result is the last 0x38 result seen. The host listener must already be up.
 */
sys_status_t sys_request_replication(rapi_session_t *session, bool launch_repllog_if_missing, int wait_seconds,
	uint32_t *out_result, uint32_t *out_last_error);

#endif /* SYNCD_SYSTEM_OPS_H */
