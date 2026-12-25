/* SPDX-License-Identifier: MIT */
/*
 * rapi-get-version — a minimal standalone tool proving the first real RAPI
 * :990 call against actual hardware (opcode 0x3b, CeGetVersionEx),
 * deliberately kept separate from syncd/main.c and any future rapi_ops
 * abstraction. Per the project roadmap's Phase B ("prove RAPI" before
 * "turn RAPI into an API"), the goal right now is confirming the wire
 * exchange works end-to-end against a real Jornada, not building the
 * eventual public API surface — that's next, once this is proven.
 *
 * Confirmed directly from source (misc.c's _CeGetVersionEx(), Tier 1):
 * opcode 0x3b, no request parameters. Response, read in this order (after
 * the generic protocol result_1/result_2 header rapi_session_call()
 * already consumes via rapi_buffer_read_response_header()):
 *
 *   last_error : u32
 *   result     : u32 (BOOL — CE's own success/failure for this call)
 *   size       : u32 (byte length of the CEOSVERSIONINFO blob that follows)
 *   data       : `size` raw bytes — CEOSVERSIONINFO: 5x DWORD (LE), then a
 *                fixed-size WCHAR szCSDVersion[128] (UTF-16LE, NUL-padded)
 *
 * Usage: rapi-get-version <device_ip> [--password-fd N | -W] [-k KEY]
 *   device_ip: the PPP remote IP syncd/main.c printed when it connected
 *              (e.g. 192.168.131.129 for the first serial device on the
 *              default address scheme).
 *   credentials: only needed if the device requires one — the Jornada
 *              728 tested so far did not (ORCHESTRATOR_CONNECTED, not
 *              AUTHENTICATED, in the DCCM handshake). The password is read
 *              from --password-fd, $SYNCD_PASSWORD, or a -W
 *              prompt, never from argv (see tool_creds.h). The legacy
 *              positional `[password] [pw_key]` form still works for one
 *              release but warns and is deprecated.
 */
#define _DEFAULT_SOURCE
#include "../session/rapi_session.h"
#include "tool_creds.h"
#include "../../support/byteorder.h"
#include "../../support/wstr.h"
#include "../../support/version_flag.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CE_VERSION_INFO_WIRE_MIN_SIZE 20 /* 5 DWORDs, before any szCSDVersion bytes */

int main(int argc, char **argv)
{
	if (version_flag(argc, argv, "rapi-get-version"))
		return 0;
	tool_creds_t creds;
	tool_creds_init(&creds);

	const char *device_ip = NULL;
	char *legacy_positional[2] = { NULL, NULL };
	int npos = 0;
	for (int i = 1; i < argc; i++) {
		int r = tool_creds_parse_option(&creds, argc, argv, &i);
		if (r < 0)
			return 2;
		if (r > 0)
			continue;
		if (npos == 0)
			device_ip = argv[i];
		else if (npos <= 2)
			legacy_positional[npos - 1] = argv[i]; /* old [password] [pw_key] form */
		else {
			npos = -1;
			break;
		}
		npos++;
	}
	if (npos < 1) {
		fprintf(stderr, "usage: %s <device_ip> %s\n", argv[0], tool_creds_usage());
		return 2;
	}
	if (legacy_positional[0])
		tool_creds_set_legacy(&creds, legacy_positional[0]);
	if (legacy_positional[1])
		creds.key = (uint8_t)strtoul(legacy_positional[1], NULL, 0);
	if (!tool_creds_resolve(&creds))
		return 1;
	const char *password = tool_creds_password(&creds);
	uint8_t pw_key = creds.key;

	rapi_session_t *session = NULL;
	rapi_session_open_result_t open_result = rapi_session_open(device_ip, password, pw_key, &session);
	tool_creds_wipe(&creds);
	switch (open_result) {
	case RAPI_SESSION_OK:
		break;
	case RAPI_SESSION_CONNECT_FAILED:
		fprintf(stderr, "failed to connect to %s:%d — is the PPP link still up?\n", device_ip, RAPI_PORT);
		return 1;
	case RAPI_SESSION_ACCESS_DENIED:
		fprintf(stderr, "password rejected (or one is required and none was given)\n");
		return 1;
	case RAPI_SESSION_IO_ERROR:
	default:
		fprintf(stderr, "I/O error opening RAPI session\n");
		return 1;
	}

	printf("RAPI session open to %s:%d. Sending CeGetVersionEx (opcode 0x3b)...\n", device_ip, RAPI_PORT);

	if (!rapi_session_begin_command(session, 0x3b)) {
		fprintf(stderr, "failed to build request\n");
		rapi_session_close(session);
		return 1;
	}

	/* 120s matches the reference implementation's own wait in
	 * rapi_buffer_recv() (connection.c's rapi_context_connect() comment). */
	rapi_response_header_t header;
	if (!rapi_session_call(session, 120, &header)) {
		fprintf(stderr, "RAPI call failed at the I/O level\n");
		rapi_session_close(session);
		return 1;
	}
	if (header.protocol_failed) {
		fprintf(stderr, "RAPI call failed at the protocol level: hresult=0x%08x\n", (uint32_t)header.hresult);
		rapi_session_close(session);
		return 1;
	}

	rapi_buffer_t *recv_buf = rapi_session_recv_buffer(session);
	uint32_t last_error = 0, result = 0, size = 0;
	if (!rapi_buffer_read_u32(recv_buf, &last_error) ||
	    !rapi_buffer_read_u32(recv_buf, &result) ||
	    !rapi_buffer_read_u32(recv_buf, &size)) {
		fprintf(stderr, "failed to parse CeGetVersionEx response header\n");
		rapi_session_close(session);
		return 1;
	}

	if (size < CE_VERSION_INFO_WIRE_MIN_SIZE) {
		fprintf(stderr, "CeGetVersionEx returned an implausibly small structure (%u bytes)\n", size);
		rapi_session_close(session);
		return 1;
	}

	uint8_t *raw = malloc(size);
	if (!raw || !rapi_buffer_read_bytes(recv_buf, raw, size)) {
		fprintf(stderr, "failed to read %u-byte CEOSVERSIONINFO body\n", size);
		free(raw);
		rapi_session_close(session);
		return 1;
	}

	uint32_t info_size, major, minor, build, platform_id;
	memcpy(&info_size, raw + 0, 4);
	memcpy(&major, raw + 4, 4);
	memcpy(&minor, raw + 8, 4);
	memcpy(&build, raw + 12, 4);
	memcpy(&platform_id, raw + 16, 4);
	info_size = letoh32(info_size);
	major = letoh32(major);
	minor = letoh32(minor);
	build = letoh32(build);
	platform_id = letoh32(platform_id);

	char *csd_version = NULL;
	if (size > CE_VERSION_INFO_WIRE_MIN_SIZE) {
		size_t csd_units = (size - CE_VERSION_INFO_WIRE_MIN_SIZE) / sizeof(wchar16_t);
		wchar16_t *csd_raw = malloc(csd_units * sizeof(wchar16_t));
		for (size_t i = 0; csd_raw && i < csd_units; i++) {
			uint16_t unit_le;
			memcpy(&unit_le, raw + CE_VERSION_INFO_WIRE_MIN_SIZE + i * sizeof(wchar16_t), sizeof(unit_le));
			csd_raw[i] = letoh16(unit_le);
		}
		/* szCSDVersion is a fixed-size, NUL-padded field -- trim at the
		 * first NUL unit rather than assuming the whole remaining blob is
		 * meaningful text. */
		size_t actual_len = 0;
		while (csd_raw && actual_len < csd_units && csd_raw[actual_len] != 0)
			actual_len++;
		if (csd_raw)
			csd_version = wstr_to_utf8(csd_raw, actual_len);
		free(csd_raw);
	}

	free(raw);

	printf("\nCeGetVersionEx result:\n");
	printf("  last_error:          0x%08x\n", last_error);
	printf("  return value (BOOL): %u\n", result);
	printf("  dwOSVersionInfoSize: %u\n", info_size);
	printf("  dwMajorVersion:      %u\n", major);
	printf("  dwMinorVersion:      %u\n", minor);
	printf("  dwBuildNumber:       %u\n", build);
	printf("  dwPlatformId:        %u%s\n", platform_id, platform_id == 3 ? " (VER_PLATFORM_WIN32_CE)" : "");
	printf("  szCSDVersion:        \"%s\"\n", csd_version ? csd_version : "");

	free(csd_version);
	rapi_session_close(session);
	return result ? 0 : 1; /* CE's own BOOL return value: nonzero == success */
}
