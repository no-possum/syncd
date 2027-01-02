/* SPDX-License-Identifier: MIT */
/*
 * rra_file_object.h — the payload of an object in the "File" datastore.
 *
 * Layout: u32 attributes, NUL-terminated UTF-16LE path relative to the
 * device's synchronized-files folder (backslash separators), then the file's
 * bytes.
 *   [V hardware 2026-12-18] three objects read from the Jornada 720 fit this
 *   exactly (CAPT0000.BMP, CAPT0001.BMP, BIO.TXT), all with attributes 0x20.
 *   [I sync-engine rrasyncmanager.py _fhdr/_unpack_file] 0x10 marks a
 *   directory (then there is no content) and a file is WRITTEN with 0x20.
 * 0x10 / 0x20 coincide with Win32 FILE_ATTRIBUTE_DIRECTORY / _ARCHIVE; that
 * the word is really a Win32 attribute mask is an inference.
 *   [V hardware 2026-12-18] the Jornada 720 accepts the same layout when the
 *     HOST creates, updates and deletes a file (`rra-write selftest`, 11/11).
 * NOT KNOWN: where a modification time travels (the payload has none).
 */
#ifndef SYNCD_RRA_FILE_OBJECT_H
#define SYNCD_RRA_FILE_OBJECT_H

#include "../rra_status.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define RRA_FILE_ATTR_DIRECTORY 0x10u
#define RRA_FILE_ATTR_FILE      0x20u
#define RRA_FILE_PATH_MAX_UNITS 259 /* MAX_PATH - 1 */

typedef struct {
	uint32_t attributes;
	char path[RRA_FILE_PATH_MAX_UNITS * 3 + 1]; /* UTF-8, backslash separators as on the device */
	const uint8_t *content;                     /* points into the decoded buffer */
	size_t content_length;
} rra_file_object_t;

/* RRA_ERR_PROTOCOL when the buffer does not fit the layout (too short, no
 * terminated name, empty or over-long name). */
rra_status_t rra_file_object_decode(const uint8_t *payload, size_t length, rra_file_object_t *out);

/* True for a relative path that is safe to send: non-empty, at most
 * RRA_FILE_PATH_MAX_UNITS UTF-16 units, no leading separator, no drive colon,
 * no "." / ".." / empty component, no control or wildcard characters. */
bool rra_file_object_path_ok(const char *relative_path_utf8);

/* Builds a payload. '/' in the path becomes '\\'. RRA_ERR_ARG for a path that
 * fails rra_file_object_path_ok, for attributes other than 0x10 / 0x20, or for
 * a directory with content. *out is malloc'd. */
rra_status_t rra_file_object_encode(uint32_t attributes, const char *relative_path_utf8, const uint8_t *content,
	size_t content_length, uint8_t **out, size_t *out_length);

#endif /* SYNCD_RRA_FILE_OBJECT_H */
