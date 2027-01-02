/* SPDX-License-Identifier: MIT */
#include "fuse_rename.h"

#include "../../support/log.h"

#include <errno.h>
#include <stdio.h>
#include <strings.h>

/* Room for a RAPI path (rapi_fuse.c's MAX_RAPI_PATH) plus a suffix. */
#define ASIDE_PATH_SIZE 1056
#define ASIDE_ATTEMPTS 10

int fuse_errno_from_last_error(uint32_t last_error)
{
	switch (last_error) {
	case 0x02: return ENOENT;    /* ERROR_FILE_NOT_FOUND */
	case 0x03: return ENOENT;    /* ERROR_PATH_NOT_FOUND */
	case 0x05: return EACCES;    /* ERROR_ACCESS_DENIED */
	case 0x12: return ENOENT;    /* ERROR_NO_MORE_FILES — see rapi_fuse.c's note on opendir() */
	case 0x50: return EEXIST;    /* ERROR_FILE_EXISTS (e.g. CeCreateFile pointed at a directory) */
	case 0x91: return ENOTEMPTY; /* ERROR_DIR_NOT_EMPTY */
	case 0xb7: return EEXIST;    /* ERROR_ALREADY_EXISTS */
	default:
		sr_warning("unmapped RAPI last_error 0x%08x, reporting EIO", last_error);
		return EIO;
	}
}

static bool move(rapi_session_t *s, const char *from, const char *to, uint32_t *le)
{
	*le = 0;
	return rapi_op_move_file(s, from, to, le);
}

static bool already_exists(uint32_t le)
{
	return le == 0xb7 || le == 0x50;
}

/* Moves `path` to a free sibling name, written to `aside`. */
static int set_aside(rapi_session_t *s, const char *path, char *aside, size_t size)
{
	uint32_t le = 0;
	for (int i = 0; i < ASIDE_ATTEMPTS; i++) {
		snprintf(aside, size, "%s.syncd-old%d", path, i);
		if (move(s, path, aside, &le))
			return 0;
		if (!already_exists(le))
			break;
	}
	return -fuse_errno_from_last_error(le);
}

/* Replaces a file without ever being left with neither copy: the old one is
 * only deleted once the new one has its name. */
static int replace_file(rapi_session_t *s, const char *from, const char *to)
{
	char aside[ASIDE_PATH_SIZE];
	int rc = set_aside(s, to, aside, sizeof(aside));
	if (rc != 0)
		return rc;

	uint32_t le = 0;
	if (!move(s, from, to, &le)) {
		uint32_t restore_le = 0;
		if (!move(s, aside, to, &restore_le))
			sr_warning("rename: could not restore %s (0x%08x); its content is in %s",
				to, restore_le, aside);
		return -fuse_errno_from_last_error(le);
	}

	le = 0;
	if (!rapi_op_delete_file(s, aside, &le))
		sr_warning("rename: replaced %s but could not delete %s (0x%08x)", to, aside, le);
	return 0;
}

/* CeRemoveDirectory only removes an empty directory, which is the one case
 * rename(2) allows a directory to be replaced in. */
static int replace_directory(rapi_session_t *s, const char *from, const char *to)
{
	uint32_t le = 0;
	if (!rapi_op_remove_directory(s, to, &le))
		return -fuse_errno_from_last_error(le);
	if (move(s, from, to, &le))
		return 0;

	uint32_t restore_le = 0;
	if (!rapi_op_create_directory(s, to, &restore_le))
		sr_warning("rename: could not recreate directory %s (0x%08x)", to, restore_le);
	return -fuse_errno_from_last_error(le);
}

int fuse_rename_on_device(rapi_session_t *session, const char *from, const char *to,
	bool noreplace)
{
	uint32_t le = 0;
	if (move(session, from, to, &le))
		return 0;
	if (!already_exists(le) || noreplace)
		return -fuse_errno_from_last_error(le);

	/* CE names ignore case, so "a.txt" -> "A.txt" finds itself in the way.
	 * Go through a third name; setting "the destination" aside would move
	 * the source. (strcasecmp() folds ASCII only; for other letters the
	 * replace path below fails and restores the file.) */
	if (strcasecmp(from, to) == 0) {
		char aside[ASIDE_PATH_SIZE];
		int rc = set_aside(session, from, aside, sizeof(aside));
		if (rc != 0)
			return rc;
		if (move(session, aside, to, &le))
			return 0;
		uint32_t restore_le = 0;
		if (!move(session, aside, from, &restore_le))
			sr_warning("rename: could not restore %s (0x%08x); it is at %s",
				from, restore_le, aside);
		return -fuse_errno_from_last_error(le);
	}

	uint32_t src = rapi_op_get_file_attributes(session, from, &le);
	if (src == RAPI_INVALID_FILE_SIZE)
		return -fuse_errno_from_last_error(le);
	uint32_t dst = rapi_op_get_file_attributes(session, to, &le);
	if (dst == RAPI_INVALID_FILE_SIZE)
		return -fuse_errno_from_last_error(le);

	bool src_dir = (src & RAPI_FILE_ATTRIBUTE_DIRECTORY) != 0;
	bool dst_dir = (dst & RAPI_FILE_ATTRIBUTE_DIRECTORY) != 0;
	if (src_dir && !dst_dir)
		return -ENOTDIR;
	if (!src_dir && dst_dir)
		return -EISDIR;
	if (dst & RAPI_FILE_ATTRIBUTE_READONLY)
		return -EACCES; /* as device.files.put: a read-only file stays */

	return dst_dir ? replace_directory(session, from, to) : replace_file(session, from, to);
}
