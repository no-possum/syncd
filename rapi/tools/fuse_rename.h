/* SPDX-License-Identifier: MIT */
/*
 * fuse_rename.h — POSIX rename() on top of CeMoveFile, and the RAPI
 * last_error -> errno table rapi-fuse uses. Separate from rapi_fuse.c so both
 * can be tested without libfuse or a device.
 */
#ifndef SYNCD_FUSE_RENAME_H
#define SYNCD_FUSE_RENAME_H

#include "../ops/file_ops.h"

#include <stdbool.h>
#include <stdint.h>

/* A positive errno value for a RAPI last_error. */
int fuse_errno_from_last_error(uint32_t last_error);

/* Renames `from` to `to` (both device paths). CeMoveFile refuses an existing
 * destination, so unless `noreplace` is set an existing one is replaced as
 * rename(2) would. Returns 0 or a negative errno. The caller holds whatever
 * lock protects `session`. */
int fuse_rename_on_device(rapi_session_t *session, const char *from, const char *to,
	bool noreplace);

#endif /* SYNCD_FUSE_RENAME_H */
