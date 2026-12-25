/* SPDX-License-Identifier: MIT */
#define _DEFAULT_SOURCE /* must precede any system header */
#include "version_ops.h"
#include "../../support/byteorder.h"
#include "../../support/log.h"
#include "../../support/wstr.h"

#include <stdlib.h>
#include <string.h>

#define RAPI_OP_GET_VERSION_EX 0x3bu
#define CE_VERSION_INFO_WIRE_MIN_SIZE 20 /* 5 DWORDs, before any szCSDVersion bytes — see rapi-get-version.c */

/* Same convention as file_ops.h's RAPI_OP_DEFAULT_TIMEOUT_SECONDS (defined
 * there too — not shared via a common header yet since these are still the
 * only two op modules; worth hoisting into rapi_session.h once a third
 * needs it). */
#define VERSION_OPS_DEFAULT_TIMEOUT_SECONDS 30

void rapi_version_info_free(rapi_version_info_t *info)
{
	if (!info)
		return;
	free(info->csd_version);
	memset(info, 0, sizeof(*info));
}

bool rapi_op_get_version_ex(rapi_session_t *session, rapi_version_info_t *out_info, uint32_t *out_last_error)
{
	if (out_info)
		memset(out_info, 0, sizeof(*out_info));

	if (!rapi_session_begin_command(session, RAPI_OP_GET_VERSION_EX))
		return false;

	rapi_response_header_t header;
	if (!rapi_session_call(session, VERSION_OPS_DEFAULT_TIMEOUT_SECONDS, &header))
		return false;
	if (header.protocol_failed) {
		sr_error("CeGetVersionEx: protocol failure, hresult=0x%08x", (uint32_t)header.hresult);
		return false;
	}

	rapi_buffer_t *recv = rapi_session_recv_buffer(session);
	uint32_t last_error = 0, ce_result = 0, size = 0;
	if (!rapi_buffer_read_u32(recv, &last_error) ||
	    !rapi_buffer_read_u32(recv, &ce_result) ||
	    !rapi_buffer_read_u32(recv, &size)) {
		sr_error("CeGetVersionEx: failed to parse response header");
		return false;
	}
	if (out_last_error)
		*out_last_error = last_error;

	if (size < CE_VERSION_INFO_WIRE_MIN_SIZE) {
		sr_error("CeGetVersionEx: implausibly small CEOSVERSIONINFO (%u bytes)", size);
		return false;
	}

	uint8_t *raw = malloc(size);
	if (!raw || !rapi_buffer_read_bytes(recv, raw, size)) {
		sr_error("CeGetVersionEx: failed to read %u-byte CEOSVERSIONINFO body", size);
		free(raw);
		return false;
	}

	uint32_t fields_le[5];
	memcpy(fields_le, raw, sizeof(fields_le));

	rapi_version_info_t info;
	memset(&info, 0, sizeof(info));
	info.os_version_info_size = letoh32(fields_le[0]);
	info.major_version = letoh32(fields_le[1]);
	info.minor_version = letoh32(fields_le[2]);
	info.build_number = letoh32(fields_le[3]);
	info.platform_id = letoh32(fields_le[4]);
	info.ce_result = ce_result != 0;

	if (size > CE_VERSION_INFO_WIRE_MIN_SIZE) {
		size_t csd_units = (size - CE_VERSION_INFO_WIRE_MIN_SIZE) / sizeof(wchar16_t);
		wchar16_t *csd_raw = malloc(csd_units * sizeof(wchar16_t));
		size_t actual_len = 0;
		if (csd_raw) {
			for (size_t i = 0; i < csd_units; i++) {
				uint16_t unit_le;
				memcpy(&unit_le, raw + CE_VERSION_INFO_WIRE_MIN_SIZE + i * sizeof(wchar16_t), sizeof(unit_le));
				uint16_t unit = letoh16(unit_le);
				if (unit == 0)
					break;
				csd_raw[actual_len++] = unit;
			}
			info.csd_version = wstr_to_utf8(csd_raw, actual_len);
			free(csd_raw);
		}
	}

	free(raw);

	if (out_info)
		*out_info = info;
	else
		rapi_version_info_free(&info);

	return true;
}
