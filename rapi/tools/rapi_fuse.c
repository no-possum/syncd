/* SPDX-License-Identifier: MIT */
/*
 * rapi_fuse.c — Milestone 4: a read-only FUSE mount of a RAPI-connected
 * device's filesystem. This is the milestone that actually delivers
 * "the device participates in modern tools and workflows" — once mounted,
 * `ls`, `cp`, `grep`, a GUI file manager, anything, just works against it,
 * with no per-tool RAPI awareness needed.
 *
 * Thin wrapper layer only, per API_ROADMAP_V2.md's M4 scope:
 * getattr/opendir/readdir/releasedir/open/read/release, each built
 * directly on the file_ops.h verbs Milestone 1 already proved against
 * real hardware. No new wire protocol knowledge lives here.
 *
 * --- Concurrency: forced single-threaded, on purpose ---
 *
 * A rapi_session_t is one sequential wire connection (send request, block
 * for the matching response) — it has no notion of pipelining or
 * interleaving two in-flight calls. FUSE's default multi-threaded mode
 * would happily fire concurrent callbacks from the kernel (e.g. a
 * getattr() and a read() at the same time) straight into that same
 * session, corrupting the request/response stream. Two layers of defense,
 * not one: main() passes "-s" to fuse_main() (single-threaded dispatch),
 * and every RAPI call in this file is additionally wrapped in
 * g_session_lock — belt and suspenders, since a future change to how this
 * is invoked (or a libfuse version that treats "-s" differently) shouldn't
 * silently reopen this hazard.
 *
 * --- Path translation ---
 *
 * FUSE hands this module POSIX-style paths ("/", "/Windows/foo.txt", UTF-8,
 * forward slashes). RAPI wants CE's convention (backslash-rooted, e.g.
 * "\Windows\foo.txt") — see pcommon.c's convert_to_backward_slashes() and
 * pls.c's absolutize_path() for how the original tooling handled this same
 * translation. rapi_path_from_fuse() below does the minimal version of
 * that: prefix a single backslash, translate every '/' to '\'.
 *
 * Enumerating a directory needs a wildcard suffix (file_ops.h's own
 * documented real-hardware finding: a bare directory path matches just
 * that one name, exactly like desktop Win32) — build_wildcard_path()
 * handles that.
 *
 * --- Seeking ---
 *
 * FUSE's read() callback is offset-based (pread semantics). file_ops.h
 * pulled CeSetFilePointer forward from M5 specifically so this module can
 * honor that correctly — see file_ops.h's deviation §3. Each open file
 * handle tracks its last known device-side position and only issues a
 * CeSetFilePointer call when the kernel actually asks for a different
 * offset, so purely sequential reads (the common case: cp, cat, grep)
 * don't pay for an extra round trip per read() call.
 *
 * --- Error mapping ---
 *
 * API_ROADMAP_V2.md §1 flagged that last_error decodes as real Win32
 * error codes end to end (0x02 ERROR_FILE_NOT_FOUND, 0x12
 * ERROR_NO_MORE_FILES, 0x50 ERROR_FILE_EXISTS, all confirmed against real
 * hardware) and suggested "a small table of these mappings somewhere
 * central once M4/M5 need to translate them into errno values for FUSE" —
 * fuse_errno_from_last_error() (fuse_rename.c) is that table. It only carries the handful
 * of codes actually seen so far; extend it as new codes turn up rather
 * than guessing ahead of evidence.
 *
 * --- Untested assumption, flagged rather than silently assumed ---
 *
 * Whether CeFindFirstFile on a wildcard against a genuinely EMPTY
 * directory returns ERROR_NO_MORE_FILES (0x12, "no entries") or something
 * that looks like ERROR_FILE_NOT_FOUND (0x02, "path doesn't exist") is not
 * yet confirmed on real hardware — every real-hardware run so far has
 * listed non-empty directories. opendir() below treats 0x12 at the
 * find-first stage as "empty directory, present it as such" rather than
 * an error; if real hardware disagrees, that's a one-line fix once
 * observed, not a design problem.
 *
 * --- Milestone 5: write support, opt-in only ---
 *
 * write/create/truncate/mkdir/rmdir/unlink/rename/chmod are all present
 * below, but every one of them checks g_read_write first and returns
 * -EROFS if it's false. Every file_ops.h write verb is now confirmed on a
 * real Jornada (2026-10-07), so syncd mounts read-write by default
 * (`--fuse-read-only` opts out); rapi-fuse itself still defaults read-only
 * unless `--read-write` is passed, which fuse_mount.c does on syncd's behalf.
 *
 * chmod is mapped onto the one bit CE actually has an equivalent for
 * (FILE_ATTRIBUTE_READONLY, via the owner-write bit) and silently drops
 * everything else in the requested mode — see rapi_fuse_chmod()'s own
 * comment. utimens is deliberately NOT implemented: CeSetFileTime has no
 * working opcode on this device family at all (backend_ops_1.c wires it to
 * a `_NotImplementedCeSetFileTime` stub — E_NOTIMPL unconditionally), so
 * there's nothing real to send; leaving the callback unset makes FUSE
 * return ENOSYS, which most tools already tolerate as a soft failure.
 * CeCopyFile (file_ops.h's rapi_op_copy_file) is ported but not wired to a
 * FUSE callback — POSIX/FUSE has no direct "copy" verb; a `cp` decomposes
 * to open+read+write on the client side, which already works without it.
 */
#define FUSE_USE_VERSION 31
#include <fuse.h>

#include "../ops/file_ops.h"
#include "../ops/system_ops.h"
#include "fuse_rename.h"
#include "../../support/log.h"
#include "../../support/secure.h"
#include "../../support/version_flag.h"

#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/statvfs.h>
#include <sys/stat.h>
#include <unistd.h>

#define MAX_RAPI_PATH 1024

#ifndef RENAME_NOREPLACE
#define RENAME_NOREPLACE (1 << 0)
#endif

/* The device's file pointer after a failed call: not known, so the next read
 * or write must seek. No real offset reaches it (all are <= INT32_MAX). */
#define POSITION_UNKNOWN UINT32_MAX

static rapi_session_t *g_session = NULL;
static pthread_mutex_t g_session_lock = PTHREAD_MUTEX_INITIALIZER;
static bool g_read_write = false; /* set by main() from a literal "--read-write" argv token */

/* --- path helpers --- */

/* "/Windows/foo.txt" -> "\Windows\foo.txt"; "/" -> "\". */
static void rapi_path_from_fuse(const char *fuse_path, char *out, size_t out_size)
{
	size_t oi = 0;
	if (out_size > 0)
		out[oi++] = '\\';

	for (const char *p = fuse_path; *p && oi + 1 < out_size; p++) {
		if (*p == '/') {
			/* Collapse fuse_path's own leading '/' into the backslash we
			 * already emitted, rather than doubling it. */
			if (oi > 0 && out[oi - 1] == '\\')
				continue;
			out[oi++] = '\\';
		} else {
			out[oi++] = *p;
		}
	}
	if (out_size > 0)
		out[oi < out_size ? oi : out_size - 1] = '\0';
}

/* "\Windows" -> "\Windows\*.*"; "\" -> "\*.*" (never "\\*.*"). */
static void build_wildcard_path(const char *rapi_dir_path, char *out, size_t out_size)
{
	size_t len = strlen(rapi_dir_path);
	if (len > 0 && rapi_dir_path[len - 1] == '\\')
		snprintf(out, out_size, "%s*.*", rapi_dir_path);
	else
		snprintf(out, out_size, "%s\\*.*", rapi_dir_path);
}

/* --- error / attribute translation --- */

/* FILETIME (100ns ticks since 1601-01-01) -> Unix time_t. */
#define FILETIME_UNIX_EPOCH_DIFF_100NS 116444736000000000ULL
#define FILETIME_TICKS_PER_SEC 10000000ULL

static time_t filetime_to_unix(uint32_t low, uint32_t high)
{
	uint64_t ticks = ((uint64_t)high << 32) | low;
	if (ticks < FILETIME_UNIX_EPOCH_DIFF_100NS)
		return 0;
	return (time_t)((ticks - FILETIME_UNIX_EPOCH_DIFF_100NS) / FILETIME_TICKS_PER_SEC);
}

static void fill_stat_from_find_data(const rapi_find_data_t *fd, struct stat *stbuf)
{
	bool is_dir = (fd->attributes & RAPI_FILE_ATTRIBUTE_DIRECTORY) != 0;
	bool ce_readonly = (fd->attributes & RAPI_FILE_ATTRIBUTE_READONLY) != 0;

	/* Everything shows owned by root (getuid() == 0, since syncd/rapi-fuse
	 * runs as root) but mounted with allow_other for a different UID — so
	 * it's the "other" bits below, not the owner bits, that actually gate
	 * that user's read()/write() calls once allow_other has let them past
	 * FUSE's own same-UID check. A file the device itself marks
	 * FILE_ATTRIBUTE_READONLY stays non-writable even when the mount as a
	 * whole is --read-write. */
	mode_t mode;
	if (is_dir)
		mode = g_read_write ? 0777 : 0555;
	else
		mode = (g_read_write && !ce_readonly) ? 0666 : 0444;

	stbuf->st_mode = (is_dir ? S_IFDIR : S_IFREG) | mode;
	stbuf->st_nlink = is_dir ? 2 : 1;
	stbuf->st_size = is_dir ? 0 : (off_t)(((uint64_t)fd->file_size_high << 32) | fd->file_size_low);
	stbuf->st_mtime = filetime_to_unix(fd->last_write_time_low, fd->last_write_time_high);
	stbuf->st_atime = filetime_to_unix(fd->last_access_time_low, fd->last_access_time_high);
	stbuf->st_ctime = filetime_to_unix(fd->creation_time_low, fd->creation_time_high);
	stbuf->st_uid = getuid();
	stbuf->st_gid = getgid();
}

/* --- directory handle --- */

typedef struct {
	rapi_handle_t find_handle; /* RAPI_INVALID_HANDLE if this directory turned out empty */
	rapi_find_data_t pending;  /* the next entry to hand to readdir()'s filler */
	bool has_pending;
	bool listed; /* the enumeration has been read; a rewind needs a new one */
	char wildcard[MAX_RAPI_PATH];
} rapi_dir_handle_t;

/* Starts (or restarts) dh's enumeration. Returns 0 or a negative errno. */
static int dir_start(rapi_dir_handle_t *dh)
{
	uint32_t last_error = 0;

	pthread_mutex_lock(&g_session_lock);
	if (dh->find_handle != RAPI_INVALID_HANDLE)
		rapi_op_find_close(g_session, dh->find_handle, NULL);
	dh->find_handle = rapi_op_find_first_file(g_session, dh->wildcard, &dh->pending,
		&last_error);
	pthread_mutex_unlock(&g_session_lock);

	dh->listed = false;
	dh->has_pending = dh->find_handle != RAPI_INVALID_HANDLE;
	/* 0x12 is an empty directory: see the file header's flagged assumption. */
	if (!dh->has_pending && last_error != 0x12)
		return -fuse_errno_from_last_error(last_error);
	return 0;
}

static int rapi_fuse_opendir(const char *path, struct fuse_file_info *fi)
{
	char rapi_path[MAX_RAPI_PATH];
	rapi_path_from_fuse(path, rapi_path, sizeof(rapi_path));

	rapi_dir_handle_t *dh = calloc(1, sizeof(*dh));
	if (!dh)
		return -ENOMEM;
	dh->find_handle = RAPI_INVALID_HANDLE;
	build_wildcard_path(rapi_path, dh->wildcard, sizeof(dh->wildcard));

	int rc = dir_start(dh);
	if (rc != 0) {
		free(dh);
		return rc;
	}

	fi->fh = (uint64_t)(uintptr_t)dh;
	return 0;
}

static int rapi_fuse_readdir(const char *path, void *buf, fuse_fill_dir_t filler,
	off_t offset, struct fuse_file_info *fi, enum fuse_readdir_flags flags)
{
	(void)path;
	(void)offset;
	rapi_dir_handle_t *dh = (rapi_dir_handle_t *)(uintptr_t)fi->fh;

	filler(buf, ".", NULL, 0, 0);
	filler(buf, "..", NULL, 0, 0);

	if (dh->listed) { /* rewinddir() */
		int rc = dir_start(dh);
		if (rc != 0)
			return rc;
	}
	dh->listed = true;

	while (dh->has_pending) {
		const char *name = dh->pending.file_name;

		/* Whether this device's own listing ever includes "." / ".."
		 * entries alongside real ones isn't confirmed either way on real
		 * hardware — skip them defensively so this can't ever double-list
		 * regardless of which way that turns out. Harmless if the device
		 * never sends them. */
		bool skip = name && (strcmp(name, ".") == 0 || strcmp(name, "..") == 0);
		if (!skip) {
			struct stat st;
			memset(&st, 0, sizeof(st));
			fill_stat_from_find_data(&dh->pending, &st);
			/* READDIRPLUS lets the kernel cache each entry's attributes from this
			 * one listing instead of issuing a getattr (2 RAPI round trips)
			 * per file afterwards. Only requested when the kernel asked. */
			filler(buf, name ? name : "(unnamed)", &st, 0,
				(flags & FUSE_READDIR_PLUS) ? FUSE_FILL_DIR_PLUS : 0);
		}

		rapi_find_data_free(&dh->pending);
		dh->has_pending = false;

		uint32_t last_error = 0;
		rapi_find_data_t next;
		memset(&next, 0, sizeof(next));
		pthread_mutex_lock(&g_session_lock);
		bool got_more = rapi_op_find_next_file(g_session, dh->find_handle, &next, &last_error);
		pthread_mutex_unlock(&g_session_lock);

		if (got_more) {
			dh->pending = next;
			dh->has_pending = true;
		} else if (last_error != 0x12) {
			sr_warning("readdir: FindNextFile ended unexpectedly, last_error=0x%08x", last_error);
		}
	}

	return 0;
}

static int rapi_fuse_releasedir(const char *path, struct fuse_file_info *fi)
{
	(void)path;
	rapi_dir_handle_t *dh = (rapi_dir_handle_t *)(uintptr_t)fi->fh;

	if (dh->has_pending)
		rapi_find_data_free(&dh->pending);

	if (dh->find_handle != RAPI_INVALID_HANDLE) {
		pthread_mutex_lock(&g_session_lock);
		rapi_op_find_close(g_session, dh->find_handle, NULL);
		pthread_mutex_unlock(&g_session_lock);
	}

	free(dh);
	return 0;
}

/* --- getattr --- */

static int rapi_fuse_getattr(const char *path, struct stat *stbuf, struct fuse_file_info *fi)
{
	(void)fi;
	memset(stbuf, 0, sizeof(*stbuf));

	if (strcmp(path, "/") == 0) {
		stbuf->st_mode = S_IFDIR | (g_read_write ? 0777 : 0555);
		stbuf->st_nlink = 2;
		stbuf->st_uid = getuid();
		stbuf->st_gid = getgid();
		return 0;
	}

	char rapi_path[MAX_RAPI_PATH];
	rapi_path_from_fuse(path, rapi_path, sizeof(rapi_path));

	rapi_find_data_t fd;
	uint32_t last_error = 0;
	pthread_mutex_lock(&g_session_lock);
	rapi_handle_t h = rapi_op_find_first_file(g_session, rapi_path, &fd, &last_error);
	if (h != RAPI_INVALID_HANDLE)
		rapi_op_find_close(g_session, h, NULL);
	pthread_mutex_unlock(&g_session_lock);

	if (h == RAPI_INVALID_HANDLE)
		return -fuse_errno_from_last_error(last_error);

	fill_stat_from_find_data(&fd, stbuf);
	rapi_find_data_free(&fd);
	return 0;
}

/* --- free space and times --- */

/* CeGetStoreInformation describes the built-in object store only. Storage
 * cards show up as root directories marked temporary. */
#define RAPI_ATTRIBUTE_TEMPORARY 0x00000100

static int rapi_fuse_statfs(const char *path, struct statvfs *st)
{
	memset(st, 0, sizeof(*st));
	st->f_bsize = st->f_frsize = 1024;
	st->f_namemax = 255;

	char top[MAX_RAPI_PATH];
	rapi_path_from_fuse(path, top, sizeof(top));
	char *end = top[0] ? strchr(top + 1, '\\') : NULL;
	if (end)
		*end = '\0';

	sys_store_info_t info;
	uint32_t last_error = 0;
	bool card = false;

	pthread_mutex_lock(&g_session_lock);
	if (strcmp(path, "/") != 0) {
		uint32_t attrs = rapi_op_get_file_attributes(g_session, top, &last_error);
		card = attrs != RAPI_INVALID_FILE_SIZE &&
			(attrs & RAPI_FILE_ATTRIBUTE_DIRECTORY) &&
			(attrs & RAPI_ATTRIBUTE_TEMPORARY);
	}
	sys_status_t status = card ? SYS_OK
		: rapi_op_get_store_information(g_session, &info, &last_error);
	pthread_mutex_unlock(&g_session_lock);

	/* All zero reads as "unknown": better than another volume's figure. */
	if (card || status != SYS_OK)
		return 0;

	st->f_blocks = info.store_size / 1024;
	st->f_bfree = st->f_bavail = info.free_size / 1024;
	return 0;
}

/* There is no set-file-time call here, so this accepts and changes nothing:
 * touch and cp -p succeed, and the device keeps its own timestamps. */
static int rapi_fuse_utimens(const char *path, const struct timespec tv[2],
	struct fuse_file_info *fi)
{
	(void)path;
	(void)tv;
	(void)fi;
	return g_read_write ? 0 : -EROFS;
}

/* --- file handle --- */

typedef struct {
	rapi_handle_t handle;
	uint32_t position; /* device-side file pointer, as far as we know it */
} rapi_file_handle_t;

static int rapi_fuse_open(const char *path, struct fuse_file_info *fi)
{
	int accmode = fi->flags & O_ACCMODE;
	if (!g_read_write && accmode != O_RDONLY)
		return -EROFS; /* write support is opt-in — see file header */

	uint32_t desired_access;
	switch (accmode) {
	case O_WRONLY: desired_access = RAPI_GENERIC_WRITE; break;
	case O_RDWR:   desired_access = RAPI_GENERIC_READ | RAPI_GENERIC_WRITE; break;
	default:       desired_access = RAPI_GENERIC_READ; break;
	}

	/* O_CREAT paths go through rapi_fuse_create() instead (libfuse only
	 * calls .open, not .create, for a path that already exists) — this
	 * function only ever needs OPEN_EXISTING, plus TRUNCATE_EXISTING for
	 * the O_TRUNC-on-an-existing-file case (e.g. a shell's "> existing"). */
	uint32_t disposition = (fi->flags & O_TRUNC) ? RAPI_TRUNCATE_EXISTING : RAPI_OPEN_EXISTING;

	char rapi_path[MAX_RAPI_PATH];
	rapi_path_from_fuse(path, rapi_path, sizeof(rapi_path));

	uint32_t last_error = 0;
	pthread_mutex_lock(&g_session_lock);
	rapi_handle_t h = rapi_op_create_file(g_session, rapi_path, desired_access,
		RAPI_FILE_SHARE_READ, disposition, RAPI_FILE_ATTRIBUTE_NORMAL,
		RAPI_INVALID_HANDLE, &last_error);
	pthread_mutex_unlock(&g_session_lock);

	if (h == RAPI_INVALID_HANDLE)
		return -fuse_errno_from_last_error(last_error);

	rapi_file_handle_t *fh = calloc(1, sizeof(*fh));
	if (!fh) {
		pthread_mutex_lock(&g_session_lock);
		rapi_op_close_handle(g_session, h, NULL);
		pthread_mutex_unlock(&g_session_lock);
		return -ENOMEM;
	}
	fh->handle = h;
	fh->position = 0;

	fi->fh = (uint64_t)(uintptr_t)fh;
	return 0;
}

/* CeCreateFile (opcode 0x05), opcode-level, doesn't distinguish "create a
 * new file" from "open an existing one" — CREATE_ALWAYS/CREATE_NEW/
 * OPEN_ALWAYS/etc. are just dispositions on the same verb. FUSE's .create
 * exists as its own callback (rather than folding into .open) specifically
 * for the O_CREAT case, so that's the only distinction this makes:
 * CREATE_NEW when the kernel asked for O_EXCL (fail if it already exists),
 * CREATE_ALWAYS otherwise (truncate-or-create, matching a shell's "> path"
 * semantics for a path that may or may not already exist). */
static int rapi_fuse_create(const char *path, mode_t mode, struct fuse_file_info *fi)
{
	(void)mode; /* CE has no POSIX permission bits to honor here */
	if (!g_read_write)
		return -EROFS;

	int accmode = fi->flags & O_ACCMODE;
	uint32_t desired_access = (accmode == O_WRONLY) ? RAPI_GENERIC_WRITE
		: (RAPI_GENERIC_READ | RAPI_GENERIC_WRITE);
	uint32_t disposition = (fi->flags & O_EXCL) ? RAPI_CREATE_NEW : RAPI_CREATE_ALWAYS;

	char rapi_path[MAX_RAPI_PATH];
	rapi_path_from_fuse(path, rapi_path, sizeof(rapi_path));

	uint32_t last_error = 0;
	pthread_mutex_lock(&g_session_lock);
	rapi_handle_t h = rapi_op_create_file(g_session, rapi_path, desired_access,
		RAPI_FILE_SHARE_READ, disposition, RAPI_FILE_ATTRIBUTE_NORMAL,
		RAPI_INVALID_HANDLE, &last_error);
	pthread_mutex_unlock(&g_session_lock);

	if (h == RAPI_INVALID_HANDLE)
		return -fuse_errno_from_last_error(last_error);

	rapi_file_handle_t *fh = calloc(1, sizeof(*fh));
	if (!fh) {
		pthread_mutex_lock(&g_session_lock);
		rapi_op_close_handle(g_session, h, NULL);
		pthread_mutex_unlock(&g_session_lock);
		return -ENOMEM;
	}
	fh->handle = h;
	fh->position = 0;

	fi->fh = (uint64_t)(uintptr_t)fh;
	return 0;
}

static int rapi_fuse_read(const char *path, char *buf, size_t size, off_t offset,
	struct fuse_file_info *fi)
{
	(void)path;
	rapi_file_handle_t *fh = (rapi_file_handle_t *)(uintptr_t)fi->fh;

	/* CeSetFilePointer's distance is a signed 32-bit LONG (see
	 * file_ops.h's deviation §3) — a >2GiB offset can't be expressed on
	 * this wire at all, not just on this rewrite's API surface. */
	if (offset < 0 || offset > (off_t)INT32_MAX)
		return -EFBIG;

	pthread_mutex_lock(&g_session_lock);

	if ((uint32_t)offset != fh->position) {
		uint32_t last_error = 0;
		uint32_t new_position = rapi_op_set_file_pointer(g_session, fh->handle,
			(int32_t)offset, RAPI_FILE_BEGIN, &last_error);
		if (new_position == RAPI_INVALID_FILE_SIZE) {
			pthread_mutex_unlock(&g_session_lock);
			return -fuse_errno_from_last_error(last_error);
		}
		fh->position = new_position;
	}

	uint32_t bytes_read = 0;
	uint32_t last_error = 0;
	bool ok = rapi_op_read_file(g_session, fh->handle, buf, (uint32_t)size, &bytes_read, &last_error);

	pthread_mutex_unlock(&g_session_lock);

	if (!ok) {
		fh->position = POSITION_UNKNOWN;
		return -fuse_errno_from_last_error(last_error);
	}

	fh->position += bytes_read;
	return (int)bytes_read;
}

static int rapi_fuse_release(const char *path, struct fuse_file_info *fi)
{
	(void)path;
	rapi_file_handle_t *fh = (rapi_file_handle_t *)(uintptr_t)fi->fh;

	pthread_mutex_lock(&g_session_lock);
	rapi_op_close_handle(g_session, fh->handle, NULL);
	pthread_mutex_unlock(&g_session_lock);

	free(fh);
	return 0;
}

static int rapi_fuse_write(const char *path, const char *buf, size_t size, off_t offset,
	struct fuse_file_info *fi)
{
	(void)path;
	rapi_file_handle_t *fh = (rapi_file_handle_t *)(uintptr_t)fi->fh;

	if (offset < 0 || offset > (off_t)INT32_MAX)
		return -EFBIG;

	pthread_mutex_lock(&g_session_lock);

	if ((uint32_t)offset != fh->position) {
		uint32_t last_error = 0;
		uint32_t new_position = rapi_op_set_file_pointer(g_session, fh->handle,
			(int32_t)offset, RAPI_FILE_BEGIN, &last_error);
		if (new_position == RAPI_INVALID_FILE_SIZE) {
			pthread_mutex_unlock(&g_session_lock);
			return -fuse_errno_from_last_error(last_error);
		}
		fh->position = new_position;
	}

	uint32_t bytes_written = 0;
	uint32_t last_error = 0;
	bool ok = rapi_op_write_file(g_session, fh->handle, buf, (uint32_t)size, &bytes_written, &last_error);

	pthread_mutex_unlock(&g_session_lock);

	if (!ok) {
		fh->position = POSITION_UNKNOWN;
		return -fuse_errno_from_last_error(last_error);
	}

	fh->position += bytes_written;
	return (int)bytes_written;
}

/* `fi` is non-NULL for ftruncate() on an already-open fd, NULL for a
 * path-based truncate() with no open file (e.g. the `truncate` command
 * line tool) — the latter has to open its own handle for the duration of
 * the call, matching how most FUSE filesystems without a native "set
 * length by path" primitive handle this callback. */
static int rapi_fuse_truncate(const char *path, off_t size, struct fuse_file_info *fi)
{
	if (!g_read_write)
		return -EROFS;
	if (size < 0 || size > (off_t)INT32_MAX)
		return -EFBIG;

	pthread_mutex_lock(&g_session_lock);

	rapi_handle_t handle = RAPI_INVALID_HANDLE;
	bool opened_here = false;
	uint32_t last_error = 0;

	if (fi) {
		handle = ((rapi_file_handle_t *)(uintptr_t)fi->fh)->handle;
	} else {
		char rapi_path[MAX_RAPI_PATH];
		rapi_path_from_fuse(path, rapi_path, sizeof(rapi_path));
		handle = rapi_op_create_file(g_session, rapi_path, RAPI_GENERIC_WRITE,
			RAPI_FILE_SHARE_READ, RAPI_OPEN_EXISTING, RAPI_FILE_ATTRIBUTE_NORMAL,
			RAPI_INVALID_HANDLE, &last_error);
		opened_here = true;
	}

	bool ok = (handle != RAPI_INVALID_HANDLE) &&
		(rapi_op_set_file_pointer(g_session, handle, (int32_t)size, RAPI_FILE_BEGIN, &last_error)
			!= RAPI_INVALID_FILE_SIZE) &&
		rapi_op_set_end_of_file(g_session, handle, &last_error);

	if (opened_here) {
		if (handle != RAPI_INVALID_HANDLE)
			rapi_op_close_handle(g_session, handle, NULL);
	} else {
		((rapi_file_handle_t *)(uintptr_t)fi->fh)->position =
			ok ? (uint32_t)size : POSITION_UNKNOWN;
	}

	pthread_mutex_unlock(&g_session_lock);

	return ok ? 0 : -fuse_errno_from_last_error(last_error);
}

static int rapi_fuse_mkdir(const char *path, mode_t mode)
{
	(void)mode; /* CE has no POSIX permission bits to honor here */
	if (!g_read_write)
		return -EROFS;

	char rapi_path[MAX_RAPI_PATH];
	rapi_path_from_fuse(path, rapi_path, sizeof(rapi_path));

	uint32_t last_error = 0;
	pthread_mutex_lock(&g_session_lock);
	bool ok = rapi_op_create_directory(g_session, rapi_path, &last_error);
	pthread_mutex_unlock(&g_session_lock);

	return ok ? 0 : -fuse_errno_from_last_error(last_error);
}

static int rapi_fuse_rmdir(const char *path)
{
	if (!g_read_write)
		return -EROFS;

	char rapi_path[MAX_RAPI_PATH];
	rapi_path_from_fuse(path, rapi_path, sizeof(rapi_path));

	uint32_t last_error = 0;
	pthread_mutex_lock(&g_session_lock);
	bool ok = rapi_op_remove_directory(g_session, rapi_path, &last_error);
	pthread_mutex_unlock(&g_session_lock);

	return ok ? 0 : -fuse_errno_from_last_error(last_error);
}

static int rapi_fuse_unlink(const char *path)
{
	if (!g_read_write)
		return -EROFS;

	char rapi_path[MAX_RAPI_PATH];
	rapi_path_from_fuse(path, rapi_path, sizeof(rapi_path));

	uint32_t last_error = 0;
	pthread_mutex_lock(&g_session_lock);
	bool ok = rapi_op_delete_file(g_session, rapi_path, &last_error);
	pthread_mutex_unlock(&g_session_lock);

	return ok ? 0 : -fuse_errno_from_last_error(last_error);
}

static int rapi_fuse_rename(const char *from, const char *to, unsigned int flags)
{
	if (!g_read_write)
		return -EROFS;
	if (flags & ~(unsigned int)RENAME_NOREPLACE)
		return -EINVAL; /* RENAME_EXCHANGE has no CeMoveFile equivalent */

	char rapi_from[MAX_RAPI_PATH], rapi_to[MAX_RAPI_PATH];
	rapi_path_from_fuse(from, rapi_from, sizeof(rapi_from));
	rapi_path_from_fuse(to, rapi_to, sizeof(rapi_to));

	/* Held across every step, so nothing sees a half-done replacement. */
	pthread_mutex_lock(&g_session_lock);
	int rc = fuse_rename_on_device(g_session, rapi_from, rapi_to,
		(flags & RENAME_NOREPLACE) != 0);
	pthread_mutex_unlock(&g_session_lock);

	return rc;
}

/* CeSetFileAttributes replaces the whole bitmask (see file_ops.h), so this
 * is read-modify-write, not a bit twiddle in place. Only the owner-write
 * bit maps onto anything CE actually has (FILE_ATTRIBUTE_READONLY) —
 * group/other/exec/setuid bits in `mode` have no CE-side meaning and are
 * silently dropped rather than rejected, so a tool like `cp -p` that
 * always chmods after copying doesn't hard-fail over bits CE never had a
 * concept of. */
static int rapi_fuse_chmod(const char *path, mode_t mode, struct fuse_file_info *fi)
{
	(void)fi;
	if (!g_read_write)
		return -EROFS;

	char rapi_path[MAX_RAPI_PATH];
	rapi_path_from_fuse(path, rapi_path, sizeof(rapi_path));

	pthread_mutex_lock(&g_session_lock);

	uint32_t last_error = 0;
	uint32_t current = rapi_op_get_file_attributes(g_session, rapi_path, &last_error);
	if (current == RAPI_INVALID_FILE_SIZE) {
		pthread_mutex_unlock(&g_session_lock);
		return -fuse_errno_from_last_error(last_error);
	}

	uint32_t updated = (mode & S_IWUSR) ? (current & ~RAPI_FILE_ATTRIBUTE_READONLY)
					     : (current | RAPI_FILE_ATTRIBUTE_READONLY);

	bool ok = (updated == current) || rapi_op_set_file_attributes(g_session, rapi_path, updated, &last_error);

	pthread_mutex_unlock(&g_session_lock);

	return ok ? 0 : -fuse_errno_from_last_error(last_error);
}

/* --- entry point --- */

static void print_usage(const char *argv0)
{
	fprintf(stderr, "usage: %s <device_ip> <mountpoint> [--read-write] [--cred-fd N] [-- <fuse options>]\n", argv0);
	fprintf(stderr, "\n");
	fprintf(stderr, "  Mount of a RAPI-connected device's filesystem. Read-only\n");
	fprintf(stderr, "  unless --read-write is given — see this file's header comment on why write\n");
	fprintf(stderr, "  support defaults off. Runs single-threaded and in the foreground: the\n");
	fprintf(stderr, "  underlying RAPI session is one sequential wire connection and cannot\n");
	fprintf(stderr, "  safely serve concurrent requests. Ctrl+C to unmount and exit.\n");
	fprintf(stderr, "\n");
	fprintf(stderr, "  --cred-fd N  read the device password from file descriptor N (written as\n");
	fprintf(stderr, "               'password' NUL <key byte>, then EOF) instead of argv, so it never\n");
	fprintf(stderr, "               shows up in ps. Used by syncd; also fine for manual use, e.g.\n");
	fprintf(stderr, "               --cred-fd 3 3< <(printf 'pw\\0\\x5a')\n");
}

/* Reads the credential blob from `fd` (see fuse_mount.h): password, a NUL,
 * then one key byte, then EOF. Waits at most a few seconds for the writer.
 * On success fills `password` (NUL-terminated) and `*key`; the raw blob is
 * zeroed before returning either way. */
static bool read_credentials(int fd, char *password, size_t password_size, uint8_t *key)
{
	uint8_t blob[260];
	size_t got = 0;
	bool ok = false;

	for (;;) {
		struct pollfd pfd = { .fd = fd, .events = POLLIN };
		int rc = poll(&pfd, 1, 5000);
		if (rc < 0 && errno == EINTR)
			continue;
		if (rc <= 0)
			break; /* error or timeout: parent never wrote */
		if (got == sizeof(blob))
			break; /* oversized: refuse rather than truncate silently */
		ssize_t n = read(fd, blob + got, sizeof(blob) - got);
		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0)
			break;
		if (n == 0) {
			ok = true; /* clean EOF */
			break;
		}
		got += (size_t)n;
	}

	if (ok) {
		/* Find the NUL separating password from key byte. */
		size_t pw_len = 0;
		while (pw_len < got && blob[pw_len] != '\0')
			pw_len++;
		if (pw_len + 2 == got && pw_len < password_size) {
			memcpy(password, blob, pw_len);
			password[pw_len] = '\0';
			*key = blob[pw_len + 1];
		} else {
			ok = false;
		}
	}

	sr_secure_zero(blob, sizeof(blob));
	return ok;
}

int main(int argc, char **argv)
{
	if (version_flag(argc, argv, "rapi-fuse"))
		return 0;
	if (argc < 3) {
		print_usage(argv[0]);
		return 2;
	}

	const char *device_ip = argv[1];
	const char *mountpoint = argv[2];

	/* Credentials arrive on an inherited fd, never argv (see fuse_mount.h).
	 * Pre-scan for --cred-fd here because the session must be open before
	 * fuse_main() starts; the main arg loop below then skips the pair. */
	char password[128] = "";
	uint8_t pw_key = 0;
	bool have_password = false;
	for (int i = 3; i < argc; i++) {
		if (strcmp(argv[i], "--cred-fd") == 0 && i + 1 < argc) {
			int fd = atoi(argv[i + 1]);
			if (fd < 0 || !read_credentials(fd, password, sizeof(password), &pw_key)) {
				fprintf(stderr, "failed to read credentials from fd %s\n", argv[i + 1]);
				return 1;
			}
			close(fd);
			have_password = password[0] != '\0';
			break;
		}
	}

	rapi_session_open_result_t r = rapi_session_open(device_ip, have_password ? password : NULL,
		pw_key, &g_session);
	sr_secure_zero(password, sizeof(password)); /* only needed to open the session */
	if (r == RAPI_SESSION_ACCESS_DENIED) {
		fprintf(stderr, "device %s rejected the RAPI password (or requires one and none was supplied) — "
			"not retrying\n", device_ip);
		return 1;
	}
	if (r != RAPI_SESSION_OK) {
		fprintf(stderr, "failed to open RAPI session to %s:%d (result=%d) — "
			"is the PPP link up and is something else already holding a RAPI connection open?\n",
			device_ip, RAPI_PORT, r);
		return 1;
	}

	/* Build fuse_main()'s own argv: our argv[0], the mountpoint, then "-s"
	 * (single-threaded — see the file header's concurrency note) and "-f"
	 * (foreground, matching this project's other standalone tools rather
	 * than silently daemonizing), then anything the caller passed after
	 * the mountpoint verbatim (a literal "--" separator is skipped if
	 * present, but not required) — EXCEPT a literal "--read-write" token,
	 * which libfuse's own option parser knows nothing about and would
	 * reject; that one sets g_read_write and is consumed here instead of
	 * being forwarded. */
	enum { MAX_FUSE_ARGS = 32 };
	char *fuse_argv[MAX_FUSE_ARGS];
	int fuse_argc = 0;

	fuse_argv[fuse_argc++] = argv[0];
	fuse_argv[fuse_argc++] = (char *)mountpoint;
	fuse_argv[fuse_argc++] = (char *)"-s";
	fuse_argv[fuse_argc++] = (char *)"-f";

	for (int i = 3; i < argc && fuse_argc < MAX_FUSE_ARGS; i++) {
		if (strcmp(argv[i], "--") == 0)
			continue;
		if (strcmp(argv[i], "--read-write") == 0) {
			g_read_write = true;
			continue;
		}
		if (strcmp(argv[i], "--cred-fd") == 0) {
			i++; /* consumed above, along with its value; libfuse mustn't see either */
			continue;
		}
		fuse_argv[fuse_argc++] = argv[i];
	}

	struct fuse_operations ops;
	memset(&ops, 0, sizeof(ops));
	ops.getattr    = rapi_fuse_getattr;
	ops.statfs     = rapi_fuse_statfs;
	ops.opendir    = rapi_fuse_opendir;
	ops.readdir    = rapi_fuse_readdir;
	ops.releasedir = rapi_fuse_releasedir;
	ops.open       = rapi_fuse_open;
	ops.read       = rapi_fuse_read;
	ops.release    = rapi_fuse_release;
	if (g_read_write) {
		ops.create   = rapi_fuse_create;
		ops.write    = rapi_fuse_write;
		ops.truncate = rapi_fuse_truncate;
		ops.mkdir    = rapi_fuse_mkdir;
		ops.rmdir    = rapi_fuse_rmdir;
		ops.unlink   = rapi_fuse_unlink;
		ops.rename   = rapi_fuse_rename;
		ops.chmod    = rapi_fuse_chmod;
		ops.utimens  = rapi_fuse_utimens;
	}

	sr_info("mounting %s at %s (%s)", device_ip, mountpoint, g_read_write ? "read-write" : "read-only");
	int rc = fuse_main(fuse_argc, fuse_argv, &ops, NULL);

	rapi_session_close(g_session);
	return rc;
}
