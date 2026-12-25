/* SPDX-License-Identifier: MIT */
/*
 * file_ops.c — see file_ops.h for the module-level contract, the porting
 * convention, and the three documented deviations from the original.
 *
 * Written directly against the Tier-1 reference sources for each opcode
 * (cited per-function below), not against a prior draft of this file —
 * none was available when this was written. Anyone who already has a
 * working file_ops.c should diff it against this rather than assume this
 * supersedes it.
 */
#define _DEFAULT_SOURCE
#include "file_ops.h"
#include "../../support/log.h"
#include "../../support/wstr.h"

#include <stdlib.h>
#include <string.h>

/*
 * Parses one CE_FIND_DATA off the wire, per file_ops.h's deviation §2:
 * a u32 total size, then the 10 fixed u32 fields (40 bytes: attributes,
 * creation low/high, last-access low/high, last-write low/high, size
 * high, size low, oid — matching rapitypes.h's CE_FIND_DATA field order
 * exactly), then (total_size - 40) bytes of NUL-terminated UTF-16LE name.
 *
 * Reference: rapi_buffer.c's rapi_buffer_read_find_data(), which reads the
 * same 10 fields in the same order via a raw struct blit rather than field
 * by field — this rewrite reads each field through rapi_buffer_read_u32()
 * instead (already endian-correct, and doesn't depend on struct-padding
 * agreement between wire and host, per deviation §2).
 *
 * Matches the original's unconditional-read behavior: the caller reads
 * this immediately after last_error/handle-or-return-value, regardless of
 * whether that value indicated success — the real device sends find-data
 * bytes either way (confirmed indirectly: the original's own
 * _CeFindFirstFile/_CeFindNextFile never skip this read on a failure
 * path). Skipping this on a failure branch would desync every subsequent
 * read on the connection.
 */
static bool parse_find_data(rapi_buffer_t *buf, rapi_find_data_t *out)
{
	uint32_t total_size = 0;
	if (!rapi_buffer_read_u32(buf, &total_size))
		return false;
	if (total_size < 40) {
		sr_error("find-data size %u smaller than the fixed 40-byte header", total_size);
		return false;
	}

	if (!rapi_buffer_read_u32(buf, &out->attributes) ||
	    !rapi_buffer_read_u32(buf, &out->creation_time_low) ||
	    !rapi_buffer_read_u32(buf, &out->creation_time_high) ||
	    !rapi_buffer_read_u32(buf, &out->last_access_time_low) ||
	    !rapi_buffer_read_u32(buf, &out->last_access_time_high) ||
	    !rapi_buffer_read_u32(buf, &out->last_write_time_low) ||
	    !rapi_buffer_read_u32(buf, &out->last_write_time_high) ||
	    !rapi_buffer_read_u32(buf, &out->file_size_high) ||
	    !rapi_buffer_read_u32(buf, &out->file_size_low) ||
	    !rapi_buffer_read_u32(buf, &out->oid))
		return false;

	uint32_t name_bytes = total_size - 40;
	out->file_name = NULL;
	if (name_bytes == 0)
		return true;

	size_t unit_count = name_bytes / sizeof(wchar16_t);
	wchar16_t *raw = malloc(unit_count * sizeof(wchar16_t));
	if (unit_count > 0 && !raw)
		return false;

	for (size_t i = 0; i < unit_count; i++) {
		/* rapi_buffer_read_u16() already converts from wire (LE) to host
		 * order — never bulk-memcpy wire bytes into a wchar16_t[], which
		 * would silently do the wrong thing on a big-endian host. */
		uint16_t unit;
		if (!rapi_buffer_read_u16(buf, &unit)) {
			free(raw);
			return false;
		}
		raw[i] = unit;
	}

	/* The field is NUL-terminated but not length-prefixed beyond the outer
	 * total_size, so trim at the first NUL rather than assuming
	 * unit_count itself is the exact name length (it includes the NUL and
	 * any padding, matching the original's fixed-size WCHAR cFileName[]
	 * destination). */
	size_t actual_len = 0;
	while (actual_len < unit_count && raw[actual_len] != 0)
		actual_len++;

	out->file_name = wstr_to_utf8(raw, actual_len);
	free(raw);
	return true;
}

void rapi_find_data_free(rapi_find_data_t *find_data)
{
	if (!find_data)
		return;
	free(find_data->file_name);
	memset(find_data, 0, sizeof(*find_data));
}

/* CeGetFileAttributes, opcode 0x03. Reference: file_management.c's
 * _CeGetFileAttributes(). */
uint32_t rapi_op_get_file_attributes(rapi_session_t *session, const char *path_utf8, uint32_t *out_last_error)
{
	if (out_last_error)
		*out_last_error = 0;

	wchar16_t *wpath = wstr_from_utf8(path_utf8);
	if (!wpath)
		return RAPI_INVALID_FILE_SIZE;

	bool ok = rapi_session_begin_command(session, 0x03) &&
		  rapi_buffer_write_string(rapi_session_send_buffer(session), wpath);
	wstr_free(wpath);
	if (!ok)
		return RAPI_INVALID_FILE_SIZE;

	rapi_response_header_t header;
	if (!rapi_session_call(session, RAPI_OP_DEFAULT_TIMEOUT_SECONDS, &header))
		return RAPI_INVALID_FILE_SIZE;
	if (header.protocol_failed) {
		if (out_last_error)
			*out_last_error = (uint32_t)header.hresult;
		return RAPI_INVALID_FILE_SIZE;
	}

	rapi_buffer_t *recv = rapi_session_recv_buffer(session);
	uint32_t last_error = 0, attrs = 0;
	if (!rapi_buffer_read_u32(recv, &last_error) || !rapi_buffer_read_u32(recv, &attrs))
		return RAPI_INVALID_FILE_SIZE;
	if (out_last_error)
		*out_last_error = last_error;

	return attrs;
}

/* CeFindFirstFile, opcode 0x00. Reference: file_management.c's
 * _CeFindFirstFile(). */
rapi_handle_t rapi_op_find_first_file(rapi_session_t *session, const char *path_utf8,
	rapi_find_data_t *out_find_data, uint32_t *out_last_error)
{
	if (out_find_data)
		memset(out_find_data, 0, sizeof(*out_find_data));
	if (out_last_error)
		*out_last_error = 0;

	wchar16_t *wpath = wstr_from_utf8(path_utf8);
	if (!wpath)
		return RAPI_INVALID_HANDLE;

	bool ok = rapi_session_begin_command(session, 0x00) &&
		  rapi_buffer_write_string(rapi_session_send_buffer(session), wpath);
	wstr_free(wpath);
	if (!ok)
		return RAPI_INVALID_HANDLE;

	rapi_response_header_t header;
	if (!rapi_session_call(session, RAPI_OP_DEFAULT_TIMEOUT_SECONDS, &header))
		return RAPI_INVALID_HANDLE;
	if (header.protocol_failed) {
		if (out_last_error)
			*out_last_error = (uint32_t)header.hresult;
		return RAPI_INVALID_HANDLE;
	}

	rapi_buffer_t *recv = rapi_session_recv_buffer(session);
	uint32_t last_error = 0, handle_raw = 0;
	if (!rapi_buffer_read_u32(recv, &last_error) || !rapi_buffer_read_u32(recv, &handle_raw))
		return RAPI_INVALID_HANDLE;
	if (out_last_error)
		*out_last_error = last_error;

	/* Unconditional read, matching the original — see parse_find_data()'s
	 * doc comment. */
	rapi_find_data_t parsed;
	memset(&parsed, 0, sizeof(parsed));
	bool parsed_ok = parse_find_data(recv, &parsed);

	if (handle_raw == RAPI_INVALID_HANDLE || !parsed_ok) {
		rapi_find_data_free(&parsed);
		return RAPI_INVALID_HANDLE;
	}

	if (out_find_data)
		*out_find_data = parsed;
	else
		rapi_find_data_free(&parsed);

	return handle_raw;
}

/* CeFindNextFile, opcode 0x01. Reference: file_management.c's
 * _CeFindNextFile(). */
bool rapi_op_find_next_file(rapi_session_t *session, rapi_handle_t find_handle,
	rapi_find_data_t *out_find_data, uint32_t *out_last_error)
{
	if (out_find_data)
		memset(out_find_data, 0, sizeof(*out_find_data));
	if (out_last_error)
		*out_last_error = 0;

	if (!rapi_session_begin_command(session, 0x01) ||
	    !rapi_buffer_write_u32(rapi_session_send_buffer(session), find_handle))
		return false;

	rapi_response_header_t header;
	if (!rapi_session_call(session, RAPI_OP_DEFAULT_TIMEOUT_SECONDS, &header))
		return false;
	if (header.protocol_failed) {
		if (out_last_error)
			*out_last_error = (uint32_t)header.hresult;
		return false;
	}

	rapi_buffer_t *recv = rapi_session_recv_buffer(session);
	uint32_t last_error = 0, return_value = 0;
	if (!rapi_buffer_read_u32(recv, &last_error) || !rapi_buffer_read_u32(recv, &return_value))
		return false;
	if (out_last_error)
		*out_last_error = last_error;

	rapi_find_data_t parsed;
	memset(&parsed, 0, sizeof(parsed));
	bool parsed_ok = parse_find_data(recv, &parsed);

	if (!return_value || !parsed_ok) {
		rapi_find_data_free(&parsed);
		return false;
	}

	if (out_find_data)
		*out_find_data = parsed;
	else
		rapi_find_data_free(&parsed);

	return true;
}

/* CeFindClose, opcode 0x02. Reference: file_management.c's
 * _CeFindClose(). */
bool rapi_op_find_close(rapi_session_t *session, rapi_handle_t find_handle, uint32_t *out_last_error)
{
	if (out_last_error)
		*out_last_error = 0;

	if (!rapi_session_begin_command(session, 0x02) ||
	    !rapi_buffer_write_u32(rapi_session_send_buffer(session), find_handle))
		return false;

	rapi_response_header_t header;
	if (!rapi_session_call(session, RAPI_OP_DEFAULT_TIMEOUT_SECONDS, &header))
		return false;
	if (header.protocol_failed) {
		if (out_last_error)
			*out_last_error = (uint32_t)header.hresult;
		return false;
	}

	rapi_buffer_t *recv = rapi_session_recv_buffer(session);
	uint32_t last_error = 0, return_value = 0;
	if (!rapi_buffer_read_u32(recv, &last_error) || !rapi_buffer_read_u32(recv, &return_value))
		return false;
	if (out_last_error)
		*out_last_error = last_error;

	return return_value != 0;
}

/* CeCreateFile, opcode 0x05. Reference: file_access.c's _CeCreateFile(). */
rapi_handle_t rapi_op_create_file(rapi_session_t *session, const char *path_utf8,
	uint32_t desired_access, uint32_t share_mode, uint32_t creation_disposition,
	uint32_t flags_and_attributes, rapi_handle_t template_file, uint32_t *out_last_error)
{
	if (out_last_error)
		*out_last_error = 0;

	wchar16_t *wpath = wstr_from_utf8(path_utf8);
	if (!wpath)
		return RAPI_INVALID_HANDLE;

	rapi_buffer_t *send = rapi_session_send_buffer(session);
	bool ok = rapi_session_begin_command(session, 0x05) &&
		  rapi_buffer_write_u32(send, desired_access) &&
		  rapi_buffer_write_u32(send, share_mode) &&
		  rapi_buffer_write_u32(send, creation_disposition) &&
		  rapi_buffer_write_u32(send, flags_and_attributes) &&
		  rapi_buffer_write_u32(send, template_file) &&
		  rapi_buffer_write_string(send, wpath);
	wstr_free(wpath);
	if (!ok)
		return RAPI_INVALID_HANDLE;

	rapi_response_header_t header;
	if (!rapi_session_call(session, RAPI_OP_DEFAULT_TIMEOUT_SECONDS, &header))
		return RAPI_INVALID_HANDLE;
	if (header.protocol_failed) {
		if (out_last_error)
			*out_last_error = (uint32_t)header.hresult;
		return RAPI_INVALID_HANDLE;
	}

	rapi_buffer_t *recv = rapi_session_recv_buffer(session);
	uint32_t last_error = 0, handle_raw = 0;
	if (!rapi_buffer_read_u32(recv, &last_error) || !rapi_buffer_read_u32(recv, &handle_raw))
		return RAPI_INVALID_HANDLE;
	if (out_last_error)
		*out_last_error = last_error;

	return handle_raw;
}

/* CeReadFile, opcode 0x06. Reference: file_access.c's _CeReadFile(). */
bool rapi_op_read_file(rapi_session_t *session, rapi_handle_t file_handle, void *buffer,
	uint32_t bytes_to_read, uint32_t *out_bytes_read, uint32_t *out_last_error)
{
	if (out_bytes_read)
		*out_bytes_read = 0;
	if (out_last_error)
		*out_last_error = 0;

	rapi_buffer_t *send = rapi_session_send_buffer(session);
	bool ok = rapi_session_begin_command(session, 0x06) &&
		  rapi_buffer_write_u32(send, file_handle) &&
		  rapi_buffer_write_optional_out(send, buffer != NULL, bytes_to_read) &&
		  rapi_buffer_write_optional_in(send, NULL, 0); /* lpOverlapped: always NULL */
	if (!ok)
		return false;

	rapi_response_header_t header;
	if (!rapi_session_call(session, RAPI_OP_DEFAULT_TIMEOUT_SECONDS, &header))
		return false;
	if (header.protocol_failed) {
		if (out_last_error)
			*out_last_error = (uint32_t)header.hresult;
		return false;
	}

	rapi_buffer_t *recv = rapi_session_recv_buffer(session);
	uint32_t last_error = 0, return_value = 0, bytes_read = 0;
	if (!rapi_buffer_read_u32(recv, &last_error) ||
	    !rapi_buffer_read_u32(recv, &return_value) ||
	    !rapi_buffer_read_u32(recv, &bytes_read))
		return false;
	if (out_last_error)
		*out_last_error = last_error;
	if (out_bytes_read)
		*out_bytes_read = bytes_read;

	if (buffer && bytes_read > bytes_to_read) /* more than was asked for would not fit the caller's buffer */
		return false;
	if (buffer && bytes_read > 0) {
		if (!rapi_buffer_read_bytes(recv, buffer, bytes_read))
			return false;
	}

	return return_value != 0;
}

/* CeCloseHandle, opcode 0x08. Reference: file_access.c's
 * _CeCloseHandle(). */
bool rapi_op_close_handle(rapi_session_t *session, rapi_handle_t handle, uint32_t *out_last_error)
{
	if (out_last_error)
		*out_last_error = 0;

	if (!rapi_session_begin_command(session, 0x08) ||
	    !rapi_buffer_write_u32(rapi_session_send_buffer(session), handle))
		return false;

	rapi_response_header_t header;
	if (!rapi_session_call(session, RAPI_OP_DEFAULT_TIMEOUT_SECONDS, &header))
		return false;
	if (header.protocol_failed) {
		if (out_last_error)
			*out_last_error = (uint32_t)header.hresult;
		return false;
	}

	rapi_buffer_t *recv = rapi_session_recv_buffer(session);
	uint32_t last_error = 0, return_value = 0;
	if (!rapi_buffer_read_u32(recv, &last_error) || !rapi_buffer_read_u32(recv, &return_value))
		return false;
	if (out_last_error)
		*out_last_error = last_error;

	return return_value != 0;
}

/* CeGetFileSize, opcode 0x1d. Reference: file_management.c's
 * _CeGetFileSize(). */
uint32_t rapi_op_get_file_size(rapi_session_t *session, rapi_handle_t file_handle,
	uint32_t *out_size_high, uint32_t *out_last_error)
{
	if (out_last_error)
		*out_last_error = 0;
	if (out_size_high)
		*out_size_high = 0;

	rapi_buffer_t *send = rapi_session_send_buffer(session);
	bool ok = rapi_session_begin_command(session, 0x1d) &&
		  rapi_buffer_write_u32(send, file_handle) &&
		  rapi_buffer_write_optional_out(send, out_size_high != NULL, sizeof(uint32_t));
	if (!ok)
		return RAPI_INVALID_FILE_SIZE;

	rapi_response_header_t header;
	if (!rapi_session_call(session, RAPI_OP_DEFAULT_TIMEOUT_SECONDS, &header))
		return RAPI_INVALID_FILE_SIZE;
	if (header.protocol_failed) {
		if (out_last_error)
			*out_last_error = (uint32_t)header.hresult;
		return RAPI_INVALID_FILE_SIZE;
	}

	rapi_buffer_t *recv = rapi_session_recv_buffer(session);
	uint32_t last_error = 0, size_low = 0;
	if (!rapi_buffer_read_u32(recv, &last_error) || !rapi_buffer_read_u32(recv, &size_low))
		return RAPI_INVALID_FILE_SIZE;
	if (out_last_error)
		*out_last_error = last_error;

	bool present = false;
	uint32_t size_high = 0;
	if (!rapi_buffer_read_optional_u32(recv, &present, &size_high))
		return RAPI_INVALID_FILE_SIZE;
	if (out_size_high && present)
		*out_size_high = size_high;

	return size_low;
}

/* CeSetFilePointer, opcode 0x15 — pulled forward from M5, see file_ops.h's
 * deviation §3. Reference: file_access.c's _CeSetFilePointer(). Every
 * original caller of this opcode passes a NULL lpDistanceToMoveHigh, so
 * this rewrite doesn't expose a distance-high parameter at all — a
 * deliberate, matching simplification, not an oversight. */
uint32_t rapi_op_set_file_pointer(rapi_session_t *session, rapi_handle_t file_handle,
	int32_t distance_to_move, uint32_t move_method, uint32_t *out_last_error)
{
	if (out_last_error)
		*out_last_error = 0;

	rapi_buffer_t *send = rapi_session_send_buffer(session);
	bool ok = rapi_session_begin_command(session, 0x15) &&
		  rapi_buffer_write_u32(send, file_handle) &&
		  rapi_buffer_write_u32(send, (uint32_t)distance_to_move) &&
		  rapi_buffer_write_u32(send, 0) /* lpDistanceToMoveHigh: always NULL */ &&
		  rapi_buffer_write_u32(send, move_method);
	if (!ok)
		return RAPI_INVALID_FILE_SIZE;

	rapi_response_header_t header;
	if (!rapi_session_call(session, RAPI_OP_DEFAULT_TIMEOUT_SECONDS, &header))
		return RAPI_INVALID_FILE_SIZE;
	if (header.protocol_failed) {
		if (out_last_error)
			*out_last_error = (uint32_t)header.hresult;
		return RAPI_INVALID_FILE_SIZE;
	}

	rapi_buffer_t *recv = rapi_session_recv_buffer(session);
	uint32_t last_error = 0, new_position = 0;
	if (!rapi_buffer_read_u32(recv, &last_error) || !rapi_buffer_read_u32(recv, &new_position))
		return RAPI_INVALID_FILE_SIZE;
	if (out_last_error)
		*out_last_error = last_error;

	return new_position;
}

/*
 * Shared tail for every M5 op below that returns a plain BOOL with no
 * verb-specific fields beyond last_error — CeDeleteFile, CeCreateDirectory,
 * CeRemoveDirectory, CeMoveFile, CeCopyFile, CeSetFileAttributes. Callers
 * still write their own params before calling this; this only owns the
 * call + response-header + last_error/return_value parsing that all six
 * share byte-for-byte.
 */
static bool call_and_read_bool_result(rapi_session_t *session, uint32_t *out_last_error)
{
	if (out_last_error)
		*out_last_error = 0;

	rapi_response_header_t header;
	if (!rapi_session_call(session, RAPI_OP_DEFAULT_TIMEOUT_SECONDS, &header))
		return false;
	if (header.protocol_failed) {
		if (out_last_error)
			*out_last_error = (uint32_t)header.hresult;
		return false;
	}

	rapi_buffer_t *recv = rapi_session_recv_buffer(session);
	uint32_t last_error = 0, return_value = 0;
	if (!rapi_buffer_read_u32(recv, &last_error) || !rapi_buffer_read_u32(recv, &return_value))
		return false;
	if (out_last_error)
		*out_last_error = last_error;

	return return_value != 0;
}

/* CeWriteFile, opcode 0x07. Reference: file_access.c's _CeWriteFile(). */
bool rapi_op_write_file(rapi_session_t *session, rapi_handle_t file_handle, const void *buffer,
	uint32_t bytes_to_write, uint32_t *out_bytes_written, uint32_t *out_last_error)
{
	if (out_bytes_written)
		*out_bytes_written = 0;
	if (out_last_error)
		*out_last_error = 0;

	rapi_buffer_t *send = rapi_session_send_buffer(session);
	bool ok = rapi_session_begin_command(session, 0x07) &&
		  rapi_buffer_write_u32(send, file_handle) &&
		  rapi_buffer_write_optional_in(send, buffer, bytes_to_write) &&
		  rapi_buffer_write_optional_in(send, NULL, 0); /* lpOverlapped: always NULL */
	if (!ok)
		return false;

	rapi_response_header_t header;
	if (!rapi_session_call(session, RAPI_OP_DEFAULT_TIMEOUT_SECONDS, &header))
		return false;
	if (header.protocol_failed) {
		if (out_last_error)
			*out_last_error = (uint32_t)header.hresult;
		return false;
	}

	rapi_buffer_t *recv = rapi_session_recv_buffer(session);
	uint32_t last_error = 0, return_value = 0, bytes_written = 0;
	if (!rapi_buffer_read_u32(recv, &last_error) ||
	    !rapi_buffer_read_u32(recv, &return_value) ||
	    !rapi_buffer_read_u32(recv, &bytes_written))
		return false;
	if (out_last_error)
		*out_last_error = last_error;
	if (out_bytes_written)
		*out_bytes_written = bytes_written;

	return return_value != 0;
}

/* CeSetEndOfFile, opcode 0x16. Reference: file_access.c's
 * _CeSetEndOfFile(). */
bool rapi_op_set_end_of_file(rapi_session_t *session, rapi_handle_t file_handle, uint32_t *out_last_error)
{
	if (!rapi_session_begin_command(session, 0x16) ||
	    !rapi_buffer_write_u32(rapi_session_send_buffer(session), file_handle))
		return false;
	return call_and_read_bool_result(session, out_last_error);
}

/* CeDeleteFile, opcode 0x1c. Reference: file_management.c's
 * _CeDeleteFile() — uses write_optional_string(), not write_string(). */
bool rapi_op_delete_file(rapi_session_t *session, const char *path_utf8, uint32_t *out_last_error)
{
	wchar16_t *wpath = wstr_from_utf8(path_utf8);
	if (!wpath)
		return false;

	bool ok = rapi_session_begin_command(session, 0x1c) &&
		  rapi_buffer_write_optional_string(rapi_session_send_buffer(session), wpath);
	wstr_free(wpath);
	if (!ok)
		return false;

	return call_and_read_bool_result(session, out_last_error);
}

/* CeCreateDirectory, opcode 0x17. Reference: file_management.c's
 * _CeCreateDirectory(). */
bool rapi_op_create_directory(rapi_session_t *session, const char *path_utf8, uint32_t *out_last_error)
{
	wchar16_t *wpath = wstr_from_utf8(path_utf8);
	if (!wpath)
		return false;

	rapi_buffer_t *send = rapi_session_send_buffer(session);
	bool ok = rapi_session_begin_command(session, 0x17) &&
		  rapi_buffer_write_optional_string(send, wpath) &&
		  rapi_buffer_write_optional_in(send, NULL, 0); /* lpSecurityAttributes: always NULL */
	wstr_free(wpath);
	if (!ok)
		return false;

	return call_and_read_bool_result(session, out_last_error);
}

/* CeRemoveDirectory, opcode 0x18. Reference: file_management.c's
 * _CeRemoveDirectory(). */
bool rapi_op_remove_directory(rapi_session_t *session, const char *path_utf8, uint32_t *out_last_error)
{
	wchar16_t *wpath = wstr_from_utf8(path_utf8);
	if (!wpath)
		return false;

	bool ok = rapi_session_begin_command(session, 0x18) &&
		  rapi_buffer_write_optional_string(rapi_session_send_buffer(session), wpath);
	wstr_free(wpath);
	if (!ok)
		return false;

	return call_and_read_bool_result(session, out_last_error);
}

/* CeMoveFile, opcode 0x1a. Reference: file_management.c's _CeMoveFile(). */
bool rapi_op_move_file(rapi_session_t *session, const char *existing_path_utf8,
	const char *new_path_utf8, uint32_t *out_last_error)
{
	wchar16_t *wold = wstr_from_utf8(existing_path_utf8);
	wchar16_t *wnew = wstr_from_utf8(new_path_utf8);
	if (!wold || !wnew) {
		wstr_free(wold);
		wstr_free(wnew);
		return false;
	}

	rapi_buffer_t *send = rapi_session_send_buffer(session);
	bool ok = rapi_session_begin_command(session, 0x1a) &&
		  rapi_buffer_write_optional_string(send, wold) &&
		  rapi_buffer_write_optional_string(send, wnew);
	wstr_free(wold);
	wstr_free(wnew);
	if (!ok)
		return false;

	return call_and_read_bool_result(session, out_last_error);
}

/* CeCopyFile, opcode 0x1b. Reference: file_management.c's _CeCopyFile(). */
bool rapi_op_copy_file(rapi_session_t *session, const char *existing_path_utf8,
	const char *new_path_utf8, bool fail_if_exists, uint32_t *out_last_error)
{
	wchar16_t *wold = wstr_from_utf8(existing_path_utf8);
	wchar16_t *wnew = wstr_from_utf8(new_path_utf8);
	if (!wold || !wnew) {
		wstr_free(wold);
		wstr_free(wnew);
		return false;
	}

	rapi_buffer_t *send = rapi_session_send_buffer(session);
	bool ok = rapi_session_begin_command(session, 0x1b) &&
		  rapi_buffer_write_optional_string(send, wold) &&
		  rapi_buffer_write_optional_string(send, wnew) &&
		  rapi_buffer_write_u32(send, fail_if_exists ? 1u : 0u);
	wstr_free(wold);
	wstr_free(wnew);
	if (!ok)
		return false;

	return call_and_read_bool_result(session, out_last_error);
}

/* CeSetFileAttributes, opcode 0x04. Reference: file_management.c's
 * _CeSetFileAttributes() — this one uses plain write_string(), unlike
 * every other path parameter in this section; order is attributes THEN
 * path, also unlike the others (path always comes first elsewhere). Both
 * confirmed straight from source, not assumed for consistency. */
bool rapi_op_set_file_attributes(rapi_session_t *session, const char *path_utf8,
	uint32_t attributes, uint32_t *out_last_error)
{
	wchar16_t *wpath = wstr_from_utf8(path_utf8);
	if (!wpath)
		return false;

	rapi_buffer_t *send = rapi_session_send_buffer(session);
	bool ok = rapi_session_begin_command(session, 0x04) &&
		  rapi_buffer_write_u32(send, attributes) &&
		  rapi_buffer_write_string(send, wpath);
	wstr_free(wpath);
	if (!ok)
		return false;

	return call_and_read_bool_result(session, out_last_error);
}
