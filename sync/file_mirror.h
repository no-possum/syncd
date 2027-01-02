/* SPDX-License-Identifier: MIT */
/*
 * file_mirror.h -- the device's synchronized files as a folder on the host
 * (docs/architecture/FILES_FOLDER.md).
 *
 * The store stays authoritative. file_mirror_import() turns what changed in the
 * folder into ordinary host changes in the store, which the engine then sends
 * like any other; file_mirror_export() writes what the store holds into the
 * folder. Neither talks to the device.
 *
 * Call both only while no store sync transaction of this device is open.
 *
 * The folder is only ever touched with the file system identity of `uid`
 * (per thread), and symbolic links inside it are never followed. The store and
 * the state file are accessed as the caller.
 */
#ifndef SYNCD_FILE_MIRROR_H
#define SYNCD_FILE_MIRROR_H

#include "../store/syncd_store.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#define FILE_MIRROR_MARKER ".syncd-folder"      /* proves the folder is the one we filled */
#define FILE_MIRROR_CONFLICT_SUFFIX ".syncd-conflict"
#define FILE_MIRROR_MAX_FILE (16u * 1024u * 1024u)

typedef struct {
	syncd_store_t *store;
	const char *device_key;
	const char *device_name;  /* may be NULL */
	const char *folder;       /* absolute */
	uid_t uid;
	gid_t gid;
	const char *user;         /* for the group list and messages */
	const char *state_path;   /* what the folder and the store last agreed on */
	store_conflict_policy_t conflict;
} file_mirror_config_t;

typedef struct {
	bool paused;              /* nothing was read from or written to the folder */
	int64_t collection;
	/* import */
	size_t host_new, host_changed, host_deleted;
	/* export */
	size_t written, removed;
	size_t conflicts, skipped;
	char problems[1024];      /* one per line, truncated */
} file_mirror_report_t;

/* false = paused or failed; report->problems says why. */
bool file_mirror_import(const file_mirror_config_t *cfg, file_mirror_report_t *report);
bool file_mirror_export(const file_mirror_config_t *cfg, file_mirror_report_t *report);

/* Changes when a name, size or time in the folder changes. Reads no content. */
uint64_t file_mirror_signature(const file_mirror_config_t *cfg);

/*
 * Where one device's folder is. `override` (may be NULL or "") is the
 * partnership's own folder and must be absolute; otherwise files_dir/<device>,
 * where a relative files_dir or "~" is under `home`. false = no folder, with
 * the reason in why ("" when none is configured).
 */
bool file_mirror_resolve(const char *files_dir, const char *override, const char *device_name, const char *home,
	char *out, size_t out_size, char *why, size_t why_size);

#endif /* SYNCD_FILE_MIRROR_H */
