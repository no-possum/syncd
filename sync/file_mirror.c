/* SPDX-License-Identifier: MIT */
/* file_mirror.c -- see file_mirror.h. */
#define _GNU_SOURCE /* getgrouplist */
#include "file_mirror.h"

#include "../rra/replication/rra_file_object.h"
#include "../rra/store/rra_sha256.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <pwd.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/fsuid.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#define MAX_ENTRIES 4096
#define MAX_DEPTH 32
#define MAX_GROUPS 64
#define PATH_SIZE 512 /* store_item_info_t.path */

/* ---------------- acting as the folder's user ---------------- */

typedef struct {
	bool switched;
	int ngroups;
	gid_t groups[MAX_GROUPS];
	uid_t uid;
	gid_t gid;
} identity_t;

/* The raw system call: glibc's setgroups() would change every thread of the daemon. */
static int thread_setgroups(size_t n, const gid_t *list)
{
#ifdef SYS_setgroups32
	return (int)syscall(SYS_setgroups32, n, list);
#else
	return (int)syscall(SYS_setgroups, n, list);
#endif
}

static void leave_user(identity_t *id)
{
	if (!id->switched)
		return;
	setfsuid(id->uid);
	setfsgid(id->gid);
	/* a daemon thread left with the wrong identity must not carry on */
	if (thread_setgroups((size_t)id->ngroups, id->groups) != 0 || (uid_t)setfsuid((uid_t)-1) != id->uid)
		abort();
	id->switched = false;
}

static bool enter_user(const file_mirror_config_t *cfg, identity_t *id)
{
	memset(id, 0, sizeof(*id));
	if (cfg->uid == geteuid())
		return true;
	if (geteuid() != 0)
		return false;
	gid_t list[MAX_GROUPS];
	int n = MAX_GROUPS;
	if (!cfg->user || getgrouplist(cfg->user, cfg->gid, list, &n) < 0) {
		list[0] = cfg->gid;
		n = 1;
	}
	id->ngroups = getgroups(MAX_GROUPS, id->groups);
	if (id->ngroups < 0)
		return false;
	id->uid = geteuid();
	id->gid = getegid();
	if (thread_setgroups((size_t)n, list) != 0)
		return false;
	id->switched = true;
	setfsgid(cfg->gid);
	setfsuid(cfg->uid);
	if ((uid_t)setfsuid((uid_t)-1) != cfg->uid || (gid_t)setfsgid((gid_t)-1) != cfg->gid) {
		leave_user(id);
		return false;
	}
	return true;
}

/* A pass runs as the folder's user, so that forgetting a switch fails with
 * "permission denied" instead of touching the folder as root. The store is
 * root's: its calls step out and back in. */
static _Thread_local identity_t t_identity;
static _Thread_local const file_mirror_config_t *t_cfg;

static void as_daemon(void)
{
	leave_user(&t_identity);
}

static void as_user(void)
{
	if (!enter_user(t_cfg, &t_identity))
		abort(); /* it worked a moment ago; never carry on with the wrong identity */
}

/* ---------------- reporting and names ---------------- */

static void problem(file_mirror_report_t *r, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void problem(file_mirror_report_t *r, const char *fmt, ...)
{
	size_t used = strlen(r->problems);
	if (used + 8 >= sizeof(r->problems))
		return;
	if (used)
		r->problems[used++] = '\n';
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(r->problems + used, sizeof(r->problems) - used, fmt, ap);
	va_end(ap);
}

/* Names that are never mirrored: hidden files, editors' temporary files, and
 * the copies this module sets aside. */
static bool ignored_name(const char *name)
{
	size_t n = strlen(name);
	static const char *const suffix[] = { "~", ".swp", ".swx", ".tmp", ".part", ".crdownload",
		FILE_MIRROR_CONFLICT_SUFFIX };
	if (name[0] == '.' || !strncmp(name, "~$", 2) || (name[0] == '#' && n > 1 && name[n - 1] == '#') ||
		!strcmp(name, "4913")) /* vim's write probe */
		return true;
	for (size_t i = 0; i < sizeof(suffix) / sizeof(suffix[0]); i++) {
		size_t s = strlen(suffix[i]);
		if (n >= s && !strcasecmp(name + n - s, suffix[i]))
			return true;
	}
	return false;
}

static bool ignored_path(const char *path)
{
	char copy[PATH_SIZE];
	snprintf(copy, sizeof(copy), "%s", path);
	char *save = NULL;
	for (char *c = strtok_r(copy, "/", &save); c; c = strtok_r(NULL, "/", &save))
		if (ignored_name(c))
			return true;
	return false;
}

/* `dir` (of length n) is a leading directory of `path`, in any spelling of case. */
static bool under(const char *path, const char *dir)
{
	size_t n = strlen(dir);
	return !strncasecmp(path, dir, n) && path[n] == '/';
}

/* ---------------- safe access below the root ---------------- */

/* Opens the directory that holds `rel`, never through a symbolic link, and
 * points *leaf at the last component. `create` makes missing directories. */
static int open_parent(int root, const char *rel, bool create, const char **leaf)
{
	int fd = dup(root);
	const char *p = rel;
	for (const char *slash; fd >= 0 && (slash = strchr(p, '/')); p = slash + 1) {
		char name[NAME_MAX + 1];
		size_t n = (size_t)(slash - p);
		if (!n || n > NAME_MAX || (n <= 2 && p[0] == '.' && (n == 1 || p[1] == '.'))) {
			close(fd);
			errno = EINVAL;
			return -1;
		}
		memcpy(name, p, n);
		name[n] = '\0';
		if (create && mkdirat(fd, name, 0755) != 0 && errno != EEXIST) {
			close(fd);
			return -1;
		}
		int next = openat(fd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
		close(fd);
		fd = next;
	}
	*leaf = p;
	if (fd >= 0 && (!*p || !strcmp(p, ".") || !strcmp(p, ".."))) {
		close(fd);
		errno = EINVAL;
		return -1;
	}
	return fd;
}

/* malloc'd content of a regular file that did not change while it was read. */
static bool read_at(int dirfd, const char *name, uint8_t **data, size_t *length, struct stat *st_out)
{
	int fd = openat(dirfd, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
	if (fd < 0)
		return false;
	struct stat a, b;
	uint8_t *buf = NULL;
	size_t got = 0;
	bool ok = fstat(fd, &a) == 0 && S_ISREG(a.st_mode) && (uint64_t)a.st_size <= FILE_MIRROR_MAX_FILE &&
		(buf = malloc((size_t)a.st_size + 1)) != NULL;
	while (ok && got < (size_t)a.st_size) {
		ssize_t n = read(fd, buf + got, (size_t)a.st_size - got);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			ok = false;
		else
			got += (size_t)n;
	}
	ok = ok && fstat(fd, &b) == 0 && a.st_size == b.st_size && a.st_mtim.tv_sec == b.st_mtim.tv_sec &&
		a.st_mtim.tv_nsec == b.st_mtim.tv_nsec;
	close(fd);
	if (!ok) {
		free(buf);
		return false;
	}
	*data = buf;
	*length = got;
	if (st_out)
		*st_out = a;
	return true;
}

static bool write_all(int fd, const uint8_t *data, size_t length)
{
	while (length) {
		ssize_t n = write(fd, data, length);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return false;
		data += n;
		length -= (size_t)n;
	}
	return true;
}

/* Replaces `name` atomically. */
static bool write_at(int dirfd, const char *name, const uint8_t *data, size_t length)
{
	struct stat st;
	mode_t mode = 0644;
	if (fstatat(dirfd, name, &st, AT_SYMLINK_NOFOLLOW) == 0) {
		if (!S_ISREG(st.st_mode))
			return false;
		mode = st.st_mode & 0777;
	}
	char tmp[64];
	snprintf(tmp, sizeof(tmp), ".syncd-tmp-%ld", (long)syscall(SYS_gettid));
	unlinkat(dirfd, tmp, 0);
	int fd = openat(dirfd, tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, mode);
	if (fd < 0)
		return false;
	bool ok = write_all(fd, data, length) && fsync(fd) == 0;
	ok = close(fd) == 0 && ok;
	ok = ok && renameat(dirfd, tmp, dirfd, name) == 0;
	if (!ok)
		unlinkat(dirfd, tmp, 0);
	return ok;
}

/* ---------------- the folder as it is now ---------------- */

typedef struct {
	char path[PATH_SIZE];
	bool dir;
	const char *skip; /* why it is present but not mirrored, or NULL */
	uint64_t size;
	int64_t mtime;    /* nanoseconds */
	char hash[RRA_SHA256_HEX_SIZE];
} entry_t;

typedef struct {
	entry_t *e;
	size_t n, cap;
} scan_t;

static entry_t *scan_add(scan_t *s)
{
	if (s->n >= MAX_ENTRIES)
		return NULL;
	if (s->n == s->cap) {
		size_t cap = s->cap ? s->cap * 2 : 32;
		entry_t *e = realloc(s->e, cap * sizeof(*e));
		if (!e)
			return NULL;
		s->e = e;
		s->cap = cap;
	}
	entry_t *e = &s->e[s->n++];
	memset(e, 0, sizeof(*e));
	return e;
}

/* false = the listing is not complete, so nothing may be concluded from it.
 * Takes over dirfd. */
static bool scan_dir(scan_t *s, int dirfd, const char *prefix, int depth, bool hashes)
{
	DIR *d = fdopendir(dirfd);
	if (!d) {
		close(dirfd);
		return false;
	}
	bool ok = true;
	for (;;) {
		errno = 0;
		struct dirent *de = readdir(d);
		if (!de) {
			ok = ok && errno == 0;
			break;
		}
		if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..") || ignored_name(de->d_name))
			continue;
		struct stat st;
		if (fstatat(dirfd, de->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
			if (errno == ENOENT)
				continue;
			ok = false;
			break;
		}
		char path[PATH_SIZE];
		int len = snprintf(path, sizeof(path), "%s%s%s", prefix, *prefix ? "/" : "", de->d_name);
		if (len < 0 || len >= (int)sizeof(path))
			continue; /* too long for the store, so it was never tracked */
		entry_t *e = scan_add(s);
		if (!e) {
			ok = false;
			break;
		}
		memcpy(e->path, path, (size_t)len + 1);
		e->dir = S_ISDIR(st.st_mode);
		e->size = e->dir ? 0 : (uint64_t)st.st_size;
		e->mtime = e->dir ? 0 : (int64_t)st.st_mtim.tv_sec * 1000000000 + st.st_mtim.tv_nsec;
		if (S_ISLNK(st.st_mode))
			e->skip = "symbolic links are not followed";
		else if (!e->dir && !S_ISREG(st.st_mode))
			e->skip = "not a regular file";
		else if (!rra_file_object_path_ok(path) || strchr(de->d_name, '\\'))
			e->skip = "the device cannot hold this name";
		else if (!e->dir && e->size > FILE_MIRROR_MAX_FILE)
			e->skip = "larger than 16 MiB";
		if (e->skip)
			continue;
		if (e->dir) {
			int sub = openat(dirfd, de->d_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
			if (sub < 0 || depth >= MAX_DEPTH) {
				if (sub >= 0)
					close(sub);
				ok = false;
				break;
			}
			/* e may move when the array grows: pass the local copy of the path */
			if (!scan_dir(s, sub, path, depth + 1, hashes)) {
				ok = false;
				break;
			}
		} else if (hashes) {
			uint8_t *data = NULL;
			size_t n = 0;
			if (read_at(dirfd, de->d_name, &data, &n, NULL)) {
				rra_sha256_hex(data, n, e->hash);
				free(data);
			} else {
				e->skip = "cannot be read, or is still being written";
			}
		}
	}
	closedir(d);
	return ok;
}

static int entry_cmp(const void *a, const void *b)
{
	return strcmp(((const entry_t *)a)->path, ((const entry_t *)b)->path);
}

static bool scan_root(scan_t *s, int root, bool hashes)
{
	memset(s, 0, sizeof(*s));
	int fd = openat(root, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (fd < 0 || !scan_dir(s, fd, "", 0, hashes))
		return false;
	if (s->n)
		qsort(s->e, s->n, sizeof(*s->e), entry_cmp);
	return true;
}

static entry_t *scan_find(const scan_t *s, const char *path)
{
	for (size_t i = 0; i < s->n; i++)
		if (!strcmp(s->e[i].path, path))
			return &s->e[i];
	return NULL;
}

/* Something still stands where `path` was: another spelling of it, or a
 * directory above it that is present but not being read. */
static bool shadowed(const scan_t *s, const char *path)
{
	for (size_t i = 0; i < s->n; i++)
		if (!strcasecmp(s->e[i].path, path) || (s->e[i].skip && under(path, s->e[i].path)))
			return true;
	return false;
}

/* ---------------- what folder and store last agreed on ---------------- */

typedef struct {
	char path[PATH_SIZE];
	bool dir;
	bool unsent; /* holds a host version the device has not taken yet */
	bool gone;
	uint64_t rev;
	char uid[STORE_UID_SIZE];
	char hash[RRA_SHA256_HEX_SIZE]; /* "-" for a directory */
} tracked_t;

typedef struct {
	char folder[PATH_SIZE * 2];
	char marker[40];
	tracked_t *t;
	size_t n, cap;
} state_t;

static tracked_t *state_find(state_t *s, const char *path)
{
	for (size_t i = 0; i < s->n; i++)
		if (!s->t[i].gone && !strcmp(s->t[i].path, path))
			return &s->t[i];
	return NULL;
}

static bool state_set(state_t *s, const char *path, bool dir, const store_item_info_t *item, const char *hash,
	bool unsent)
{
	tracked_t *t = state_find(s, path);
	if (!t) {
		if (s->n == s->cap) {
			size_t cap = s->cap ? s->cap * 2 : 32;
			tracked_t *n = realloc(s->t, cap * sizeof(*n));
			if (!n)
				return false;
			s->t = n;
			s->cap = cap;
		}
		t = &s->t[s->n++];
	}
	memset(t, 0, sizeof(*t));
	snprintf(t->path, sizeof(t->path), "%s", path);
	t->dir = dir;
	t->unsent = unsent;
	t->rev = item->rev;
	snprintf(t->uid, sizeof(t->uid), "%s", item->uid);
	snprintf(t->hash, sizeof(t->hash), "%s", dir ? "-" : hash);
	return true;
}

static size_t state_live(const state_t *s)
{
	size_t n = 0;
	for (size_t i = 0; i < s->n; i++)
		n += !s->t[i].gone;
	return n;
}

static bool state_load(const char *path, state_t *s)
{
	memset(s, 0, sizeof(*s));
	FILE *f = fopen(path, "r");
	if (!f)
		return errno == ENOENT;
	char line[PATH_SIZE * 2 + 256];
	bool ok = true;
	while (ok && fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\n")] = '\0';
		if (!strncmp(line, "folder\t", 7)) {
			snprintf(s->folder, sizeof(s->folder), "%s", line + 7);
		} else if (!strncmp(line, "marker\t", 7)) {
			snprintf(s->marker, sizeof(s->marker), "%s", line + 7);
		} else if (!strncmp(line, "item\t", 5)) {
			char *f_[7], *save = NULL;
			int n = 0;
			for (char *p = strtok_r(line + 5, "\t", &save); p && n < 6; p = strtok_r(NULL, "\t", &save))
				f_[n++] = p;
			if (n != 6) {
				ok = false;
				break;
			}
			store_item_info_t it;
			memset(&it, 0, sizeof(it));
			it.rev = strtoull(f_[2], NULL, 10);
			snprintf(it.uid, sizeof(it.uid), "%s", f_[3]);
			ok = state_set(s, f_[5], f_[0][0] == 'd', &it, f_[4], f_[1][0] == '1');
		}
	}
	ok = ok && !ferror(f);
	fclose(f);
	return ok;
}

static bool state_save(const char *path, const state_t *s)
{
	char tmp[PATH_SIZE * 2];
	snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	if (fd < 0)
		return false;
	FILE *f = fdopen(fd, "w");
	if (!f) {
		close(fd);
		return false;
	}
	fprintf(f, "folder\t%s\nmarker\t%s\n", s->folder, s->marker);
	for (size_t i = 0; i < s->n; i++) {
		const tracked_t *t = &s->t[i];
		if (!t->gone)
			fprintf(f, "item\t%c\t%d\t%llu\t%s\t%s\t%s\n", t->dir ? 'd' : 'f', t->unsent ? 1 : 0,
				(unsigned long long)t->rev, t->uid, t->hash, t->path);
	}
	bool ok = fflush(f) == 0 && fsync(fileno(f)) == 0;
	ok = fclose(f) == 0 && ok;
	ok = ok && rename(tmp, path) == 0;
	if (!ok)
		unlink(tmp);
	return ok;
}

/* ---------------- opening the folder ---------------- */

static bool make_folders(const char *path)
{
	char copy[PATH_SIZE * 2];
	snprintf(copy, sizeof(copy), "%s", path);
	for (char *p = copy + 1;; p++) {
		if (*p != '/' && *p != '\0')
			continue;
		char c = *p;
		*p = '\0';
		if (mkdir(copy, 0755) != 0 && errno != EEXIST)
			return false;
		if (!c)
			return true;
		*p = c;
	}
}

static bool read_marker(int root, char *out, size_t size)
{
	uint8_t *data = NULL;
	size_t n = 0;
	if (!read_at(root, FILE_MIRROR_MARKER, &data, &n, NULL))
		return false;
	while (n && (data[n - 1] == '\n' || data[n - 1] == '\r'))
		n--;
	bool ok = n > 0 && n < size;
	if (ok) {
		memcpy(out, data, n);
		out[n] = '\0';
	}
	free(data);
	return ok;
}

/* Call as the folder's user. Returns the open root, or -1 (paused). A folder
 * that was filled before is never created again: it may be unmounted or moved,
 * and an empty stand-in must not look like a mass deletion. */
static int open_root(const file_mirror_config_t *cfg, state_t *state, file_mirror_report_t *r)
{
	if (strcmp(state->folder, cfg->folder) != 0) { /* first use, or the setting changed */
		state->n = 0;
		state->marker[0] = '\0';
		snprintf(state->folder, sizeof(state->folder), "%s", cfg->folder);
	}
	bool fresh = !state->marker[0];
	if (fresh && !make_folders(cfg->folder)) {
		problem(r, "paused: cannot create %s: %s", cfg->folder, strerror(errno));
		return -1;
	}
	int root = open(cfg->folder, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (root < 0) {
		problem(r, "paused: %s: %s (nothing was deleted)", cfg->folder, strerror(errno));
		return -1;
	}
	char marker[40] = "";
	bool have = read_marker(root, marker, sizeof(marker));
	if (!fresh) {
		if (have && !strcmp(marker, state->marker))
			return root;
		problem(r, "paused: %s is not the folder that was filled before (no matching " FILE_MIRROR_MARKER
			"); is it unmounted or replaced? Nothing was deleted. To start over, remove %s",
			cfg->folder, cfg->state_path);
		close(root);
		return -1;
	}
	if (!have) {
		unsigned char b[16];
		int rnd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
		bool ok = rnd >= 0 && read(rnd, b, sizeof(b)) == (ssize_t)sizeof(b);
		if (rnd >= 0)
			close(rnd);
		for (int i = 0; ok && i < 16; i++)
			snprintf(marker + 2 * i, 3, "%02x", b[i]);
		if (!ok || !write_at(root, FILE_MIRROR_MARKER, (const uint8_t *)marker, strlen(marker))) {
			problem(r, "paused: cannot write into %s", cfg->folder);
			close(root);
			return -1;
		}
	}
	snprintf(state->marker, sizeof(state->marker), "%s", marker);
	return root;
}

/* ---------------- the store side ---------------- */

typedef struct {
	store_item_info_t *item; /* live items and tombstones */
	size_t n;
} items_t;

static bool load_items(const file_mirror_config_t *cfg, items_t *items, file_mirror_report_t *r)
{
	memset(items, 0, sizeof(*items));
	uint64_t cursor = 0;
	as_daemon();
	store_status_t s = syncd_store_collection_ensure(cfg->store, cfg->device_key, cfg->device_name, STORE_KIND_FILES,
		NULL, &r->collection);
	if (s == STORE_OK)
		s = syncd_store_changes(cfg->store, r->collection, 0, 0, &items->item, &items->n, &cursor);
	as_user();
	if (s != STORE_OK)
		problem(r, "the store could not be read: %s", store_status_str(s));
	return s == STORE_OK;
}

static store_item_info_t *item_by_uid(const items_t *items, const char *uid)
{
	for (size_t i = 0; i < items->n; i++)
		if (!strcmp(items->item[i].uid, uid))
			return &items->item[i];
	return NULL;
}

static bool item_hash(const file_mirror_config_t *cfg, const store_item_info_t *it, uint8_t **body_out,
	size_t *length_out, char hash[RRA_SHA256_HEX_SIZE])
{
	uint8_t *body = NULL;
	size_t n = 0;
	if (!it->have_decoded)
		return false;
	as_daemon();
	store_status_t s = syncd_store_read_decoded(cfg->store, it->uid, 0, SIZE_MAX, &body, &n);
	as_user();
	if (s != STORE_OK)
		return false;
	rra_sha256_hex(body, n, hash);
	if (body_out) {
		*body_out = body;
		*length_out = n;
	} else {
		free(body);
	}
	return true;
}

static bool put_item(const file_mirror_config_t *cfg, int64_t collection, const char *uid, const char *path, bool dir,
	const uint8_t *body, size_t length, store_item_info_t *out, file_mirror_report_t *r)
{
	const char *base = strrchr(path, '/');
	store_decoded_t d = { .media_type = "application/octet-stream", .body = body, .length = length, .path = path,
		.summary = base ? base + 1 : path, .is_directory = dir, .decoder_version = 1, .status = STORE_DECODE_OK };
	as_daemon();
	store_status_t s = syncd_store_put(cfg->store, collection, uid, &d, STORE_ORIGIN_API, "files folder",
		STORE_REV_ANY, out);
	as_user();
	if (s != STORE_OK)
		problem(r, "%s: the store refused it: %s", path, store_status_str(s));
	return s == STORE_OK;
}

/* Sets the folder's version aside under a name that is not mirrored (or, for
 * the duplicate policy, under one that is). Never overwrites. */
static bool set_aside(int root, const char *path, bool mirrored)
{
	const char *leaf;
	int dir = open_parent(root, path, false, &leaf);
	if (dir < 0)
		return false;
	const char *dot = strrchr(leaf, '.');
	int stem = dot && dot != leaf ? (int)(dot - leaf) : (int)strlen(leaf);
	bool ok = false;
	for (int i = 1; i < 100 && !ok; i++) {
		char to[NAME_MAX + 32], n[8] = "";
		if (i > 1)
			snprintf(n, sizeof(n), " %d", i);
		if (mirrored)
			snprintf(to, sizeof(to), "%.*s (host copy%s)%s", stem, leaf, n, leaf + stem);
		else
			snprintf(to, sizeof(to), "%s%s" FILE_MIRROR_CONFLICT_SUFFIX, leaf, n);
		struct stat st;
		if (fstatat(dir, to, &st, AT_SYMLINK_NOFOLLOW) != 0) {
			ok = errno == ENOENT && renameat(dir, leaf, dir, to) == 0;
			if (!ok)
				break;
		}
	}
	close(dir);
	return ok;
}

/* ---------------- import: folder -> store ---------------- */

/* A folder entry that differs from a store item which also differs from what was agreed. */
static void conflict(const file_mirror_config_t *cfg, int root, state_t *state, const entry_t *e,
	const store_item_info_t *it, const uint8_t *body, size_t length, file_mirror_report_t *r)
{
	r->conflicts++;
	store_item_info_t out;
	if (cfg->conflict == STORE_CONFLICT_HOST_WINS) {
		if (put_item(cfg, r->collection, it->uid, e->path, false, body, length, &out, r))
			state_set(state, e->path, false, &out, e->hash, true);
		return;
	}
	bool both = cfg->conflict == STORE_CONFLICT_DUPLICATE;
	if (!set_aside(root, e->path, both)) {
		problem(r, "%s: changed on both sides and the folder's version could not be set aside; left alone", e->path);
		return;
	}
	tracked_t *t = state_find(state, e->path);
	if (t)
		t->gone = true;
	problem(r, "%s: changed on both sides; the folder's version was kept under another name", e->path);
}

static void import_entry(const file_mirror_config_t *cfg, int root, state_t *state, const scan_t *scan,
	const items_t *items, const entry_t *e, file_mirror_report_t *r)
{
	tracked_t *t = state_find(state, e->path);
	if (t && t->dir != e->dir)
		return; /* a file became a directory or back: the old one is deleted first */
	if (t && (e->dir || !strcmp(t->hash, e->hash)))
		return;

	const store_item_info_t *it = t ? item_by_uid(items, t->uid) : NULL;
	const store_item_info_t *live = NULL, *dead = NULL;
	size_t lives = 0;
	bool other_case = false;
	for (size_t i = 0; i < items->n; i++) {
		const store_item_info_t *x = &items->item[i];
		if (strcasecmp(x->path, e->path))
			continue;
		if (x->deleted) {
			if (x->pending && x->have_object_id)
				dead = x; /* the device still has it: the delete is waiting */
		} else if (strcmp(x->path, e->path)) {
			other_case = true;
		} else {
			live = x;
			lives++;
		}
	}

	uint8_t *body = NULL;
	size_t length = 0;
	if (!e->dir) {
		const char *leaf;
		int dir = open_parent(root, e->path, false, &leaf);
		bool ok = dir >= 0 && read_at(dir, leaf, &body, &length, NULL);
		if (dir >= 0)
			close(dir);
		if (!ok) {
			problem(r, "%s: could not be read; it will be looked at again", e->path);
			return;
		}
	}
	char hash[RRA_SHA256_HEX_SIZE] = "";
	if (!e->dir)
		rra_sha256_hex(body, length, hash);
	entry_t now = *e;
	memcpy(now.hash, hash, sizeof(now.hash));
	store_item_info_t out;

	if (it && !(it->deleted && !it->pending)) { /* an edit of something tracked */
		char had[RRA_SHA256_HEX_SIZE] = "";
		if (it->rev != t->rev && !it->deleted && item_hash(cfg, it, NULL, NULL, had) && strcmp(had, t->hash)) {
			if (strcmp(had, hash))
				conflict(cfg, root, state, &now, it, body, length, r);
		} else if (put_item(cfg, r->collection, it->uid, e->path, false, body, length, &out, r)) {
			state_set(state, e->path, false, &out, hash, true);
			r->host_changed++;
		}
	} else if (it) { /* edited here, deleted on the device */
		conflict(cfg, root, state, &now, it, body, length, r);
	} else if (lives > 1) {
		problem(r, "%s: the store holds two versions of this file; rename the folder's copy to keep both", e->path);
	} else if (live) { /* first meeting of a folder entry and a store item */
		if (live->is_directory != e->dir) {
			problem(r, "%s: a file on one side is a directory on the other; skipped", e->path);
		} else {
			char had[RRA_SHA256_HEX_SIZE] = "";
			if (e->dir || (item_hash(cfg, live, NULL, NULL, had) && !strcmp(had, hash)))
				state_set(state, e->path, e->dir, live, hash, live->pending);
			else
				conflict(cfg, root, state, &now, live, body, length, r);
		}
	} else if (dead) {
		if (!strcmp(dead->path, e->path) && dead->is_directory == e->dir) {
			if (put_item(cfg, r->collection, dead->uid, e->path, e->dir, body, length, &out, r)) {
				state_set(state, e->path, e->dir, &out, hash, true);
				r->host_changed++;
			}
		} else {
			problem(r, "%s: waits until the device has deleted the old '%s'", e->path, dead->path);
		}
	} else if (other_case) {
		problem(r, "%s: differs only in upper/lower case from a file the device has; skipped", e->path);
	} else {
		bool parent = false; /* a directory the device never listed as an object of its own */
		for (size_t i = 0; e->dir && i < items->n; i++)
			parent |= !items->item[i].deleted && under(items->item[i].path, e->path);
		bool twin = false; /* the first spelling in the folder wins */
		for (size_t i = 0; i < scan->n && &scan->e[i] != e; i++)
			twin |= !strcasecmp(scan->e[i].path, e->path);
		if (twin)
			problem(r, "%s: another file differs from it only in upper/lower case; skipped", e->path);
		else if (!parent && put_item(cfg, r->collection, NULL, e->path, e->dir, body, length, &out, r)) {
			state_set(state, e->path, e->dir, &out, hash, true);
			r->host_new++;
		}
	}
	free(body);
}

static void import_deletions(const file_mirror_config_t *cfg, state_t *state, const scan_t *scan,
	const items_t *items, file_mirror_report_t *r)
{
	/* deepest first, so a directory goes after what was in it */
	for (size_t i = state->n; i-- > 0;) {
		tracked_t *t = &state->t[i];
		if (t->gone)
			continue;
		const entry_t *e = scan_find(scan, t->path);
		if (e && (e->skip || e->dir == t->dir))
			continue;
		if (!e && shadowed(scan, t->path)) {
			problem(r, "%s: renamed only in upper/lower case, or hidden by a skipped directory; left alone", t->path);
			continue;
		}
		const store_item_info_t *it = item_by_uid(items, t->uid);
		char had[RRA_SHA256_HEX_SIZE] = "";
		bool device_changed = it && !it->deleted && !t->dir && it->rev != t->rev &&
			item_hash(cfg, it, NULL, NULL, had) && strcmp(had, t->hash);
		if (it && !it->deleted && (!device_changed || cfg->conflict == STORE_CONFLICT_HOST_WINS)) {
			store_item_info_t out;
			as_daemon();
			store_status_t s = syncd_store_delete(cfg->store, t->uid, STORE_ORIGIN_API, "files folder", it->rev, &out);
			as_user();
			if (s != STORE_OK) {
				problem(r, "%s: the deletion was not recorded: %s", t->path, store_status_str(s));
				continue;
			}
			r->host_deleted++;
		} else if (device_changed) {
			r->conflicts++; /* export brings the newer version back */
		}
		t->gone = true;
	}
}

/* Parents before children, so a new directory is queued before its files. */
static int state_cmp(const void *a, const void *b)
{
	return strcmp(((const tracked_t *)a)->path, ((const tracked_t *)b)->path);
}

static bool run_import(const file_mirror_config_t *cfg, state_t *state, int root, file_mirror_report_t *r)
{
	scan_t scan;
	items_t items = { 0 };
	bool ok = scan_root(&scan, root, true);
	if (!ok)
		problem(r, "paused: %s could not be listed completely (permissions, or more than %d entries)", cfg->folder,
			MAX_ENTRIES);
	if (ok) {
		size_t tracked = state_live(state), present = 0, usable = 0;
		for (size_t i = 0; i < state->n; i++)
			present += !state->t[i].gone && scan_find(&scan, state->t[i].path);
		for (size_t i = 0; i < scan.n; i++)
			usable += !scan.e[i].skip;
		if (tracked >= 2 && !present && !usable) {
			problem(r, "paused: %s is unexpectedly empty; nothing was deleted. If that was intended, put any file "
				"into it and sync again", cfg->folder);
			ok = false;
		}
	}
	ok = ok && load_items(cfg, &items, r);
	if (ok) {
		if (state->n)
			qsort(state->t, state->n, sizeof(*state->t), state_cmp);
		import_deletions(cfg, state, &scan, &items, r);
		for (size_t i = 0; i < scan.n; i++) {
			const entry_t *e = &scan.e[i];
			if (e->skip) {
				problem(r, "%s: skipped: %s", e->path, e->skip);
				r->skipped++;
				continue;
			}
			import_entry(cfg, root, state, &scan, &items, e, r);
		}
	}
	free(items.item);
	free(scan.e);
	return ok;
}

/* ---------------- export: store -> folder ---------------- */

/* true when the folder no longer holds `t` (removed here, or already absent). */
static bool remove_tracked(int root, const scan_t *scan, const tracked_t *t, file_mirror_report_t *r)
{
	const entry_t *e = scan_find(scan, t->path);
	if (!e)
		return true;
	if (e->dir != t->dir || e->skip || (!t->dir && strcmp(e->hash, t->hash)))
		return false; /* changed here since; the next import decides */
	const char *leaf;
	int dir = open_parent(root, t->path, false, &leaf);
	if (dir < 0)
		return false;
	bool ok = unlinkat(dir, leaf, t->dir ? AT_REMOVEDIR : 0) == 0;
	close(dir);
	if (ok)
		r->removed++;
	return ok;
}

static int item_cmp(const void *a, const void *b)
{
	return strcmp(((const store_item_info_t *)a)->path, ((const store_item_info_t *)b)->path);
}

static void export_item(const file_mirror_config_t *cfg, int root, state_t *state, const scan_t *scan,
	const store_item_info_t *it, file_mirror_report_t *r)
{
	tracked_t *t = state_find(state, it->path);
	const entry_t *e = scan_find(scan, it->path);
	if (t && !strcmp(t->uid, it->uid) && !e)
		return; /* deleted here since it was agreed: the next import records that */
	if (!e && shadowed(scan, it->path)) {
		problem(r, "%s: not written: the folder has a name that differs only in upper/lower case, or a skipped one",
			it->path);
		return;
	}
	if (e && (e->skip || e->dir != it->is_directory)) {
		if (!e->skip)
			problem(r, "%s: a file on one side is a directory on the other; skipped", it->path);
		return;
	}
	bool same_rev = t && !strcmp(t->uid, it->uid) && t->rev == it->rev;
	if (same_rev && e && (e->dir || !strcmp(e->hash, t->hash))) {
		if (!it->pending)
			t->unsent = false;
		return;
	}

	if (it->is_directory) {
		const char *leaf;
		int dir = open_parent(root, it->path, true, &leaf);
		if (dir >= 0 && (mkdirat(dir, leaf, 0755) == 0 || errno == EEXIST)) {
			state_set(state, it->path, true, it, "-", false);
			r->written += !e;
		} else {
			problem(r, "%s: cannot create the directory: %s", it->path, strerror(errno));
		}
		if (dir >= 0)
			close(dir);
		return;
	}

	uint8_t *body = NULL;
	size_t length = 0;
	char hash[RRA_SHA256_HEX_SIZE];
	if (!item_hash(cfg, it, &body, &length, hash)) {
		problem(r, "%s: the store has no readable content for it", it->path);
		return;
	}
	if (e && !strcmp(e->hash, hash)) {
		state_set(state, it->path, false, it, hash, t && t->unsent && it->pending);
	} else if (e && (!t || strcmp(e->hash, t->hash))) {
		/* changed here since the import: the next import decides */
	} else {
		/* The folder's version never reached the device and the device's replaced it: keep a copy. */
		bool keep = e && t && t->unsent && it->origin == STORE_ORIGIN_DEVICE && !it->pending;
		if (keep && !set_aside(root, it->path, false)) {
			problem(r, "%s: not updated: the folder's version could not be set aside", it->path);
		} else {
			if (keep) {
				r->conflicts++;
				problem(r, "%s: the device's version replaced yours, which was kept beside it", it->path);
			}
			const char *leaf;
			int dir = open_parent(root, it->path, true, &leaf);
			if (dir >= 0 && write_at(dir, leaf, body, length)) {
				state_set(state, it->path, false, it, hash, it->pending);
				r->written++;
			} else {
				problem(r, "%s: could not be written: %s", it->path, strerror(errno));
			}
			if (dir >= 0)
				close(dir);
		}
	}
	free(body);
}

static bool run_export(const file_mirror_config_t *cfg, state_t *state, int root, file_mirror_report_t *r)
{
	scan_t scan;
	items_t items = { 0 };
	bool ok = scan_root(&scan, root, true);
	if (!ok)
		problem(r, "paused: %s could not be listed completely", cfg->folder);
	ok = ok && load_items(cfg, &items, r);
	if (ok) {
		/* what was deleted or renamed on the device leaves the folder, deepest first */
		if (state->n)
			qsort(state->t, state->n, sizeof(*state->t), state_cmp);
		for (size_t i = state->n; i-- > 0;) {
			tracked_t *t = &state->t[i];
			if (t->gone)
				continue;
			const store_item_info_t *it = item_by_uid(&items, t->uid);
			if (!it)
				t->gone = true; /* a store that lost the item is no reason to delete the user's file */
			else if ((it->deleted || strcmp(it->path, t->path)) && remove_tracked(root, &scan, t, r))
				t->gone = true;
		}
		free(scan.e);
		ok = scan_root(&scan, root, true);
	}
	if (ok) {
		if (items.n)
			qsort(items.item, items.n, sizeof(*items.item), item_cmp);
		for (size_t i = 0; i < items.n; i++) {
			const store_item_info_t *it = &items.item[i];
			if (it->deleted || !it->path[0])
				continue;
			if (!rra_file_object_path_ok(it->path) || ignored_path(it->path)) {
				problem(r, "%s: a name that is not mirrored", it->path);
				r->skipped++;
				continue;
			}
			bool twice = false;
			for (size_t k = 0; k < items.n; k++)
				twice |= k != i && !items.item[k].deleted && !strcasecmp(items.item[k].path, it->path);
			if (twice) {
				problem(r, "%s: the store holds two versions of this file; rename the folder's copy to keep both",
					it->path);
				continue;
			}
			export_item(cfg, root, state, &scan, it, r);
		}
	}
	free(items.item);
	free(scan.e);
	return ok;
}

/* ---------------- entry points ---------------- */

typedef bool (*pass_fn)(const file_mirror_config_t *cfg, state_t *state, int root, file_mirror_report_t *r);

static bool run_pass(const file_mirror_config_t *cfg, file_mirror_report_t *r, pass_fn pass)
{
	memset(r, 0, sizeof(*r));
	state_t state;
	if (!state_load(cfg->state_path, &state)) {
		problem(r, "paused: the state file %s cannot be read", cfg->state_path);
		r->paused = true;
		free(state.t);
		return false;
	}
	bool ok = false;
	t_cfg = cfg;
	if (!enter_user(cfg, &t_identity)) {
		problem(r, "paused: cannot act as user %s", cfg->user ? cfg->user : "?");
	} else {
		int root = open_root(cfg, &state, r);
		if (root >= 0) {
			ok = pass(cfg, &state, root, r);
			close(root);
		}
		as_daemon(); /* the state file is the daemon's */
		if (root >= 0 && !state_save(cfg->state_path, &state)) {
			problem(r, "the state file %s could not be saved", cfg->state_path);
			ok = false;
		}
	}
	r->paused = !ok;
	free(state.t);
	return ok;
}

bool file_mirror_import(const file_mirror_config_t *cfg, file_mirror_report_t *report)
{
	return run_pass(cfg, report, run_import);
}

bool file_mirror_export(const file_mirror_config_t *cfg, file_mirror_report_t *report)
{
	return run_pass(cfg, report, run_export);
}

uint64_t file_mirror_signature(const file_mirror_config_t *cfg)
{
	uint64_t h = 1469598103934665603ull; /* FNV-1a */
	identity_t id;
	if (!enter_user(cfg, &id))
		return 0;
	int root = open(cfg->folder, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	scan_t scan = { 0 };
	struct stat st;
	bool ok = root >= 0 && fstatat(root, FILE_MIRROR_MARKER, &st, AT_SYMLINK_NOFOLLOW) == 0 &&
		scan_root(&scan, root, false);
	if (root >= 0)
		close(root);
	leave_user(&id);
	for (size_t i = 0; ok && i < scan.n; i++) {
		char line[PATH_SIZE + 64];
		int n = snprintf(line, sizeof(line), "%s|%d|%llu|%lld\n", scan.e[i].path, scan.e[i].dir,
			(unsigned long long)scan.e[i].size, (long long)scan.e[i].mtime);
		for (int k = 0; k < n; k++)
			h = (h ^ (unsigned char)line[k]) * 1099511628211ull;
	}
	free(scan.e);
	return ok ? h : 0;
}

bool file_mirror_resolve(const char *files_dir, const char *override, const char *device_name, const char *home,
	char *out, size_t out_size, char *why, size_t why_size)
{
	why[0] = '\0';
	int n;
	if (override && *override) {
		if (override[0] != '/') {
			snprintf(why, why_size, "the partnership's folder '%s' is not an absolute path", override);
			return false;
		}
		n = snprintf(out, out_size, "%s", override);
	} else {
		if (!files_dir || !*files_dir)
			return false;
		if (!device_name || !*device_name || strchr(device_name, '/') || device_name[0] == '.') {
			snprintf(why, why_size, "the device name cannot be used as a folder name");
			return false;
		}
		if (files_dir[0] == '/') {
			n = snprintf(out, out_size, "%s/%s", files_dir, device_name);
		} else {
			if (files_dir[0] == '~' && files_dir[1] && files_dir[1] != '/') {
				snprintf(why, why_size, "files_dir may not name another user's home ('%s')", files_dir);
				return false;
			}
			const char *rest = files_dir[0] == '~' ? files_dir + 1 : files_dir;
			while (*rest == '/')
				rest++;
			if (!home || home[0] != '/') {
				snprintf(why, why_size, "the user has no home directory for '%s'", files_dir);
				return false;
			}
			n = snprintf(out, out_size, "%s%s%s/%s", home, *rest ? "/" : "", rest, device_name);
		}
	}
	if (n < 0 || (size_t)n >= out_size) {
		snprintf(why, why_size, "the folder's path is too long");
		return false;
	}
	return true;
}
