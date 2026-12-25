/* SPDX-License-Identifier: MIT */
/*
 * rapi-probe — Milestone 3: the promoted, CMake-integrated form of the
 * earlier rapi-file-probe.c. Same four subcommands, same behavior — this
 * run already confirmed Milestone 1's read verbs against a real Jornada
 * 720 (see API_ROADMAP_V2.md §1/§3), so this is a packaging move, not a
 * rewrite. Renamed rather than copied so there's exactly one copy of this
 * tool going forward; retire rapi-file-probe.c once this is in the build.
 *
 * `attrs` still exercises CeGetFileAttributes as its own opcode (0x03) —
 * per API_ROADMAP_V2.md this was the one remaining loose end (everything
 * else in Milestone 1 was confirmed directly; attributes had only been
 * seen indirectly via CeFindFirstFile's response). Run `rapi-probe attrs`
 * against real hardware and fold the result into API_ROADMAP_V2.md's
 * status table once it's done.
 *
 * Usage:
 *   rapi-probe <device_ip> attrs <path>
 *   rapi-probe <device_ip> ls <path>      (path e.g. "\\*.*" or "\\My Documents\\*.*")
 *   rapi-probe <device_ip> cat <path>     (writes file contents to stdout)
 *   rapi-probe <device_ip> size <path>
 *   rapi-probe <device_ip> pull <remote_path> <local_file> [--force]
 *   rapi-probe <device_ip> cp   <remote_src> <remote_dst>   (--allow-write; runs ON the device)
 *   rapi-probe <device_ip> rm   <remote_path>               (--allow-write)
 *
 * `pull` copies a device file to the host (64 KiB reads until a zero-byte
 * read, as pcp does) and checks the byte count against the directory
 * listing. Hardware finding (2026-10-22): ROM *modules* (attribute 0x2000:
 * calstore.dll, pegobj.dll, calnot.exe, pimstore.dll, poombas.exe ...) are
 * listed and have attributes, but CeCreateFile on them fails with
 * ERROR_FILE_NOT_FOUND (0x2). Other ROM files (0x40 without 0x2000, e.g.
 * initdb.ini, default.fdf) read normally. `cp` exercises CeCopyFile, which
 * may or may not behave differently for modules (untested).
 *
 * Credentials for a password-protected device never go on argv: see
 * tool_creds.h (--password-fd N, $SYNCD_PASSWORD, or -W prompt,
 * plus -k KEY). Options may appear anywhere.
 */
#define _DEFAULT_SOURCE
#include "../ops/file_ops.h"
#include "tool_creds.h"
#include "../../support/version_flag.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void print_attributes(uint32_t attrs)
{
	printf("  raw: 0x%08x", attrs);
	if (attrs == RAPI_INVALID_FILE_SIZE) {
		printf(" (sentinel — call failed)\n");
		return;
	}
	printf(" (");
	bool first = true;
#define FLAG(bit, name) do { \
	if (attrs & (bit)) { printf("%s%s", first ? "" : "|", name); first = false; } \
} while (0)
	FLAG(RAPI_FILE_ATTRIBUTE_DIRECTORY, "DIRECTORY");
	FLAG(RAPI_FILE_ATTRIBUTE_READONLY, "READONLY");
	FLAG(RAPI_FILE_ATTRIBUTE_ARCHIVE, "ARCHIVE");
	FLAG(RAPI_FILE_ATTRIBUTE_NORMAL, "NORMAL");
#undef FLAG
	if (first)
		printf("none of the flags this tool decodes");
	printf(")\n");
}

static int cmd_attrs(rapi_session_t *session, const char *path)
{
	uint32_t last_error = 0;
	uint32_t attrs = rapi_op_get_file_attributes(session, path, &last_error);
	printf("CeGetFileAttributes(\"%s\")\n", path);
	print_attributes(attrs);
	printf("  last_error: 0x%08x\n", last_error);
	return attrs == RAPI_INVALID_FILE_SIZE ? 1 : 0;
}

static int cmd_ls(rapi_session_t *session, const char *path)
{
	uint32_t last_error = 0;
	rapi_find_data_t fd;
	rapi_handle_t handle = rapi_op_find_first_file(session, path, &fd, &last_error);
	if (handle == RAPI_INVALID_HANDLE) {
		printf("CeFindFirstFile(\"%s\") failed, last_error=0x%08x\n", path, last_error);
		return 1;
	}

	int count = 0;
	do {
		printf("  %-32s  attrs=0x%08x  size=%u  oid=0x%x\n",
			fd.file_name ? fd.file_name : "(no name)",
			fd.attributes, fd.file_size_low, fd.oid);
		rapi_find_data_free(&fd);
		count++;
	} while (rapi_op_find_next_file(session, handle, &fd, &last_error));

	printf("(%d entr%s, last_error=0x%08x after the final call)\n",
		count, count == 1 ? "y" : "ies", last_error);

	rapi_op_find_close(session, handle, NULL);
	return 0;
}

#define PULL_CHUNK (64u * 1024u)
#define ATTR_ROM_MODULE 0x00002000u

static bool g_allow_write = false;
static bool g_force = false;

static bool write_all(int fd, const uint8_t *p, size_t n)
{
	while (n > 0) {
		ssize_t w = write(fd, p, n);
		if (w < 0) {
			if (errno == EINTR)
				continue;
			return false;
		}
		p += (size_t)w;
		n -= (size_t)w;
	}
	return true;
}

/* Size and attributes straight from the directory entry (works for ROM
 * modules too, unlike opening them). */
static bool stat_remote(rapi_session_t *session, const char *path, uint32_t *attrs, uint64_t *size,
	uint32_t *last_error)
{
	rapi_find_data_t fd;
	rapi_handle_t h = rapi_op_find_first_file(session, path, &fd, last_error);
	if (h == RAPI_INVALID_HANDLE)
		return false;
	*attrs = fd.attributes;
	*size = ((uint64_t)fd.file_size_high << 32) | fd.file_size_low;
	rapi_find_data_free(&fd);
	rapi_op_find_close(session, h, NULL);
	return true;
}

/* Streams a whole device file to out_fd. Reads until a ZERO-byte read (not
 * the first short one), like pcp. */
static bool stream_remote_file(rapi_session_t *session, const char *path, int out_fd, uint64_t *out_total,
	uint32_t *last_error)
{
	*out_total = 0;
	rapi_handle_t handle = rapi_op_create_file(session, path, RAPI_GENERIC_READ, RAPI_FILE_SHARE_READ,
		RAPI_OPEN_EXISTING, RAPI_FILE_ATTRIBUTE_NORMAL, RAPI_INVALID_HANDLE, last_error);
	if (handle == RAPI_INVALID_HANDLE) {
		fprintf(stderr, "CeCreateFile(\"%s\") failed, last_error=0x%08x\n", path, *last_error);
		return false;
	}

	uint8_t *buffer = malloc(PULL_CHUNK);
	bool ok = buffer != NULL;
	while (ok) {
		uint32_t bytes_read = 0;
		if (!rapi_op_read_file(session, handle, buffer, PULL_CHUNK, &bytes_read, last_error)) {
			fprintf(stderr, "CeReadFile failed after %llu bytes, last_error=0x%08x\n",
				(unsigned long long)*out_total, *last_error);
			ok = false;
			break;
		}
		if (bytes_read == 0)
			break;
		if (!write_all(out_fd, buffer, bytes_read)) {
			fprintf(stderr, "local write failed: %s\n", strerror(errno));
			ok = false;
			break;
		}
		*out_total += bytes_read;
	}
	free(buffer);
	rapi_op_close_handle(session, handle, NULL);
	return ok;
}

static int cmd_cat(rapi_session_t *session, const char *path)
{
	uint64_t total = 0;
	uint32_t last_error = 0;
	bool ok = stream_remote_file(session, path, STDOUT_FILENO, &total, &last_error);
	fprintf(stderr, "\n(%llu bytes read)\n", (unsigned long long)total);
	return ok ? 0 : 1;
}

static int cmd_pull(rapi_session_t *session, const char *path, const char *local)
{
	uint32_t attrs = 0, last_error = 0;
	uint64_t listed = 0, total = 0;
	if (!stat_remote(session, path, &attrs, &listed, &last_error)) {
		fprintf(stderr, "cannot stat \"%s\" on the device, last_error=0x%08x\n", path, last_error);
		return 1;
	}
	if (attrs & ATTR_ROM_MODULE)
		fprintf(stderr, "note: \"%s\" is a ROM module (attr 0x%08x); CE has refused to open these as files "
			"(last_error 0x2) - trying anyway\n", path, attrs);

	int flags = O_WRONLY | O_CREAT | (g_force ? O_TRUNC : O_EXCL);
	int fd = open(local, flags, 0600);
	if (fd < 0) {
		fprintf(stderr, "cannot create %s: %s%s\n", local, strerror(errno),
			errno == EEXIST ? " (use --force to overwrite)" : "");
		return 1;
	}

	bool ok = stream_remote_file(session, path, fd, &total, &last_error);
	if (close(fd) != 0)
		ok = false;
	if (!ok) {
		unlink(local); /* never leave a partial file that looks like a good one */
		return 1;
	}
	if (total != listed)
		fprintf(stderr, "warning: pulled %llu bytes but the directory entry says %llu\n",
			(unsigned long long)total, (unsigned long long)listed);
	printf("pulled %llu bytes -> %s%s\n", (unsigned long long)total, local,
		total == listed ? " (matches listing)" : "");
	return total == listed ? 0 : 1;
}

static int cmd_cp(rapi_session_t *session, const char *src, const char *dst)
{
	if (!g_allow_write) {
		fprintf(stderr, "cp changes the device (it creates a file); re-run with --allow-write\n");
		return 2;
	}
	uint32_t last_error = 0;
	bool ok = rapi_op_copy_file(session, src, dst, true /* fail_if_exists */, &last_error);
	printf("CeCopyFile(\"%s\" -> \"%s\"): %s, last_error=0x%08x\n", src, dst, ok ? "ok" : "FAILED", last_error);
	return ok ? 0 : 1;
}

static int cmd_rm(rapi_session_t *session, const char *path)
{
	if (!g_allow_write) {
		fprintf(stderr, "rm changes the device; re-run with --allow-write\n");
		return 2;
	}
	uint32_t last_error = 0;
	bool ok = rapi_op_delete_file(session, path, &last_error);
	printf("CeDeleteFile(\"%s\"): %s, last_error=0x%08x\n", path, ok ? "ok" : "FAILED", last_error);
	return ok ? 0 : 1;
}

static int cmd_size(rapi_session_t *session, const char *path)
{
	uint32_t last_error = 0;
	rapi_handle_t handle = rapi_op_create_file(session, path,
		RAPI_GENERIC_READ, RAPI_FILE_SHARE_READ, RAPI_OPEN_EXISTING,
		RAPI_FILE_ATTRIBUTE_NORMAL, RAPI_INVALID_HANDLE, &last_error);
	if (handle == RAPI_INVALID_HANDLE) {
		fprintf(stderr, "CeCreateFile(\"%s\") failed, last_error=0x%08x\n", path, last_error);
		return 1;
	}

	uint32_t size_high = 0;
	uint32_t size_low = rapi_op_get_file_size(session, handle, &size_high, &last_error);
	if (size_low == RAPI_INVALID_FILE_SIZE) {
		fprintf(stderr, "CeGetFileSize failed, last_error=0x%08x\n", last_error);
		rapi_op_close_handle(session, handle, NULL);
		return 1;
	}

	uint64_t size = ((uint64_t)size_high << 32) | size_low;
	printf("%s: %llu bytes (low=0x%08x high=0x%08x)\n", path, (unsigned long long)size, size_low, size_high);

	rapi_op_close_handle(session, handle, NULL);
	return 0;
}

int main(int argc, char **argv)
{
	if (version_flag(argc, argv, "rapi-probe"))
		return 0;
	tool_creds_t creds;
	tool_creds_init(&creds);

	const char *positional[4];
	int npos = 0;
	for (int i = 1; i < argc; i++) {
		int r = tool_creds_parse_option(&creds, argc, argv, &i);
		if (r < 0)
			return 2;
		if (r > 0)
			continue;
		if (strcmp(argv[i], "--allow-write") == 0) {
			g_allow_write = true;
			continue;
		}
		if (strcmp(argv[i], "--force") == 0) {
			g_force = true;
			continue;
		}
		if (npos < 4)
			positional[npos++] = argv[i];
		else
			npos = 5; /* too many */
	}
	bool two_paths = npos >= 2 && (strcmp(positional[1], "pull") == 0 || strcmp(positional[1], "cp") == 0);
	if (npos < 3 || npos > 4 || (two_paths && npos != 4) || (!two_paths && npos != 3)) {
		fprintf(stderr, "usage: %s <device_ip> <attrs|ls|cat|size|rm> <path> [--allow-write, for rm]\n"
			"       %s <device_ip> pull <remote_path> <local_file> [--force]\n"
			"       %s <device_ip> cp <remote_src> <remote_dst> --allow-write\n  %s\n",
			argv[0], argv[0], argv[0], tool_creds_usage());
		fprintf(stderr, "  path uses CE's backslash convention, e.g. \\ or \\My Documents\\*.*\n");
		return 2;
	}
	const char *device_ip = positional[0];
	const char *cmd = positional[1];
	const char *path = positional[2];
	const char *path2 = npos == 4 ? positional[3] : NULL;

	if (!tool_creds_resolve(&creds))
		return 1;

	rapi_session_t *session = NULL;
	rapi_session_open_result_t r = rapi_session_open(device_ip, tool_creds_password(&creds), creds.key, &session);
	tool_creds_wipe(&creds);
	if (r == RAPI_SESSION_ACCESS_DENIED) {
		fprintf(stderr, "device rejected the password (or requires one: see --password-fd / -W)\n");
		return 1;
	}
	if (r != RAPI_SESSION_OK) {
		fprintf(stderr, "failed to open RAPI session to %s:%d (result=%d) — "
			"is the PPP link up and is something else already holding a RAPI connection open?\n",
			device_ip, RAPI_PORT, r);
		return 1;
	}

	int rc;
	if (strcmp(cmd, "attrs") == 0)
		rc = cmd_attrs(session, path);
	else if (strcmp(cmd, "ls") == 0)
		rc = cmd_ls(session, path);
	else if (strcmp(cmd, "cat") == 0)
		rc = cmd_cat(session, path);
	else if (strcmp(cmd, "size") == 0)
		rc = cmd_size(session, path);
	else if (strcmp(cmd, "pull") == 0)
		rc = cmd_pull(session, path, path2);
	else if (strcmp(cmd, "cp") == 0)
		rc = cmd_cp(session, path, path2);
	else if (strcmp(cmd, "rm") == 0)
		rc = cmd_rm(session, path);
	else {
		fprintf(stderr, "unknown command '%s' (expected attrs|ls|cat|size|pull|cp|rm)\n", cmd);
		rc = 2;
	}

	rapi_session_close(session);
	return rc;
}
