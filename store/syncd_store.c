/* SPDX-License-Identifier: MIT */
/*
 * syncd_store.c -- canonical store: SQLite index + content-addressed blob files.
 * See syncd_store.h for the contract.
 *
 * Write order everywhere: blob files first (temp, fsync, rename, fsync dir),
 * then the database transaction that refers to them. A crash can leave an
 * unreferenced blob (syncd_store_check finds it); it can never leave a row
 * that points at missing data.
 */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "syncd_store.h"

#include "../rra/store/rra_sha256.h"
#include "../support/log.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sqlite3.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>

#define STORE_SCHEMA_VERSION 1
#define STORE_MAX_ACTIVE_SYNCS 16
#define STORE_BUSY_TIMEOUT_MS 15000

int syncd_store_fault_stage = 0;

struct syncd_store {
	char root[512];
	sqlite3 *db; /* host-side connection, guarded by lock */
	pthread_mutex_t lock;
	int64_t active_devices[STORE_MAX_ACTIVE_SYNCS]; /* device ids with an open sync transaction; 0 = free */
};

struct syncd_store_sync {
	syncd_store_t *store;
	sqlite3 *db; /* this transaction's own connection */
	int64_t device_id, replica_id, run_id;
	store_conflict_policy_t policy;
	bool in_txn;
	store_sync_summary_t pending_counts; /* since the last checkpoint */
	store_sync_summary_t counts;         /* durable */
};

/* Every column of an item row, plus its mapping in the device's current replica. */
typedef struct {
	int64_t id, collection;
	int kind;
	char uid[STORE_UID_SIZE];
	uint64_t rev, synced;
	int deleted, origin;
	char origin_detail[64];
	int64_t modified;
	char raw_sha[STORE_SHA256_HEX];
	uint64_t raw_len;
	uint32_t raw_flags, raw_type;
	char dec_sha[STORE_SHA256_HEX];
	uint64_t dec_len;
	int64_t dec_raw_off; /* >= 0: the decoded body is a slice of the raw blob */
	char media[64];
	int dstatus;
	uint32_t dver;
	char warnings[256];
	char summary[160];
	char path[512];
	int is_dir;
	int64_t dts, dte;
	bool have_oid;
	uint32_t oid;
} row_t;

static _Thread_local char g_err[512];

static void set_err(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(g_err, sizeof(g_err), fmt, ap);
	va_end(ap);
}

const char *syncd_store_last_error(const syncd_store_t *store)
{
	(void)store;
	return g_err;
}

static void copy_str(char *dst, size_t size, const char *src)
{
	snprintf(dst, size, "%s", src ? src : "");
}

/* ---------- names ---------- */

const char *store_status_str(store_status_t s)
{
	switch (s) {
	case STORE_OK: return "ok";
	case STORE_ERR_NOT_FOUND: return "not found";
	case STORE_ERR_CONFLICT: return "conflict";
	case STORE_ERR_INVALID: return "invalid argument";
	case STORE_ERR_IO: return "storage error";
	case STORE_ERR_BUSY: return "busy";
	case STORE_ERR_CORRUPT: return "corrupt";
	}
	return "?";
}

static const char *const g_kind_names[STORE_KIND_COUNT] = {"files", "contacts", "calendar", "tasks", "other"};

const char *store_kind_str(store_kind_t k)
{
	return (k >= 0 && k < STORE_KIND_COUNT) ? g_kind_names[k] : "?";
}

bool store_kind_parse(const char *text, store_kind_t *out)
{
	for (int i = 0; text && i < STORE_KIND_COUNT; i++)
		if (strcmp(text, g_kind_names[i]) == 0) {
			*out = (store_kind_t)i;
			return true;
		}
	return false;
}

const char *store_decode_status_str(store_decode_status_t s)
{
	switch (s) {
	case STORE_DECODE_NONE: return "none";
	case STORE_DECODE_OK: return "ok";
	case STORE_DECODE_PARTIAL: return "partial";
	case STORE_DECODE_FAILED: return "failed";
	}
	return "?";
}

const char *store_origin_str(store_origin_t o)
{
	switch (o) {
	case STORE_ORIGIN_DEVICE: return "device";
	case STORE_ORIGIN_API: return "api";
	case STORE_ORIGIN_DAV: return "dav";
	}
	return "?";
}

const char *store_conflict_policy_str(store_conflict_policy_t p)
{
	switch (p) {
	case STORE_CONFLICT_DEVICE_WINS: return "device";
	case STORE_CONFLICT_HOST_WINS: return "host";
	case STORE_CONFLICT_DUPLICATE: return "duplicate";
	}
	return "?";
}

bool store_conflict_policy_parse(const char *text, store_conflict_policy_t *out)
{
	if (!text)
		return false;
	if (strcmp(text, "device") == 0)
		*out = STORE_CONFLICT_DEVICE_WINS;
	else if (strcmp(text, "host") == 0)
		*out = STORE_CONFLICT_HOST_WINS;
	else if (strcmp(text, "duplicate") == 0)
		*out = STORE_CONFLICT_DUPLICATE;
	else
		return false;
	return true;
}

const char *store_put_result_str(store_put_result_t r)
{
	switch (r) {
	case STORE_PUT_UNCHANGED: return "unchanged";
	case STORE_PUT_CREATED: return "created";
	case STORE_PUT_UPDATED: return "updated";
	case STORE_PUT_RELINKED: return "relinked";
	case STORE_PUT_CONFLICT_DEVICE_WON: return "conflict, device version kept";
	case STORE_PUT_CONFLICT_HOST_WON: return "conflict, host version kept";
	case STORE_PUT_CONFLICT_DUPLICATED: return "conflict, both kept";
	}
	return "?";
}

static bool uid_valid(const char *uid)
{
	if (!uid || !*uid)
		return false;
	size_t n = 0;
	for (const char *p = uid; *p; p++, n++) {
		char c = *p;
		bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '_' ||
			c == '@' || c == '-';
		if (!ok)
			return false;
	}
	return n < STORE_UID_SIZE && uid[0] != '.';
}

static bool uid_generate(char out[STORE_UID_SIZE])
{
	uint8_t b[16];
	size_t got = 0;
	while (got < sizeof(b)) {
		ssize_t n = getrandom(b + got, sizeof(b) - got, 0);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			return false;
		}
		got += (size_t)n;
	}
	b[6] = (uint8_t)((b[6] & 0x0f) | 0x40);
	b[8] = (uint8_t)((b[8] & 0x3f) | 0x80);
	snprintf(out, STORE_UID_SIZE, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x", b[0], b[1], b[2],
		b[3], b[4], b[5], b[6], b[7], b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
	return true;
}

/* ---------- blobs ---------- */

static void blob_path(const char *root, const char *sha, char *out, size_t size)
{
	snprintf(out, size, "%s/blobs/%.2s/%s", root, sha, sha);
}

static bool fsync_dir(const char *dir)
{
	int fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (fd < 0)
		return false;
	bool ok = fsync(fd) == 0;
	close(fd);
	return ok;
}

/* Stores the bytes under their digest. Idempotent. */
static store_status_t blob_put(const char *root, const void *data, size_t len, char sha[STORE_SHA256_HEX])
{
	static const uint8_t empty = 0;
	if (!data)
		data = &empty;
	rra_sha256_hex(data, len, sha);

	char dir[600], path[700], tmp[700];
	snprintf(dir, sizeof(dir), "%s/blobs/%.2s", root, sha);
	blob_path(root, sha, path, sizeof(path));

	struct stat st;
	if (stat(path, &st) == 0 && S_ISREG(st.st_mode) && (uint64_t)st.st_size == (uint64_t)len)
		return STORE_OK;

	if (mkdir(dir, 0700) != 0 && errno != EEXIST) {
		set_err("cannot create %s: %s", dir, strerror(errno));
		return STORE_ERR_IO;
	}
	snprintf(tmp, sizeof(tmp), "%s/tmp/blob.XXXXXX", root);
	int fd = mkstemp(tmp);
	if (fd < 0) {
		set_err("cannot create a temp file under %s/tmp: %s", root, strerror(errno));
		return STORE_ERR_IO;
	}
	fchmod(fd, 0600);
	const uint8_t *p = data;
	size_t left = len;
	while (left > 0) {
		ssize_t n = write(fd, p, left);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			set_err("write to %s failed: %s", tmp, strerror(errno));
			close(fd);
			unlink(tmp);
			return STORE_ERR_IO;
		}
		p += n;
		left -= (size_t)n;
	}
	if (fsync(fd) != 0) {
		set_err("fsync of %s failed: %s", tmp, strerror(errno));
		close(fd);
		unlink(tmp);
		return STORE_ERR_IO;
	}
	close(fd);
	if (syncd_store_fault_stage == 1) {
		set_err("fault injected before the blob rename");
		return STORE_ERR_IO;
	}
	if (rename(tmp, path) != 0) {
		set_err("rename to %s failed: %s", path, strerror(errno));
		unlink(tmp);
		return STORE_ERR_IO;
	}
	if (!fsync_dir(dir)) {
		set_err("fsync of %s failed: %s", dir, strerror(errno));
		return STORE_ERR_IO;
	}
	if (syncd_store_fault_stage == 2) {
		set_err("fault injected after the blob rename");
		return STORE_ERR_IO;
	}
	return STORE_OK;
}

/* Reads [offset, offset+max) of a blob. Verifies the digest on a full read. */
static store_status_t blob_read(const char *root, const char *sha, uint64_t offset, size_t max, uint8_t **out,
	size_t *out_len)
{
	char path[700];
	blob_path(root, sha, path, sizeof(path));
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		set_err("blob %s is missing: %s", sha, strerror(errno));
		return STORE_ERR_CORRUPT;
	}
	struct stat st;
	if (fstat(fd, &st) != 0) {
		close(fd);
		return STORE_ERR_IO;
	}
	uint64_t size = (uint64_t)st.st_size;
	if (offset > size)
		offset = size;
	uint64_t want = size - offset;
	if (want > max)
		want = max;
	uint8_t *buf = malloc((size_t)want + 1);
	if (!buf) {
		close(fd);
		return STORE_ERR_IO;
	}
	size_t got = 0;
	while (got < want) {
		ssize_t n = pread(fd, buf + got, (size_t)want - got, (off_t)(offset + got));
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			break;
		got += (size_t)n;
	}
	close(fd);
	if (got != want) {
		free(buf);
		set_err("short read of blob %s", sha);
		return STORE_ERR_IO;
	}
	buf[got] = 0;
	if (offset == 0 && want == size) {
		char check[STORE_SHA256_HEX];
		rra_sha256_hex(buf, got, check);
		if (strcmp(check, sha) != 0) {
			free(buf);
			set_err("blob %s does not match its digest", sha);
			return STORE_ERR_CORRUPT;
		}
	}
	*out = buf;
	*out_len = got;
	return STORE_OK;
}

/* ---------- small SQLite helpers ---------- */

/*
 * "disk I/O error" covers some thirty different failures. SQLite tells its log which file, which call and
 * which errno it was; the last such line of this thread goes into the error text and the daemon's log.
 */
static _Thread_local int g_sqlite_log_code;
static _Thread_local char g_sqlite_log[300];

static bool is_storage_code(int code)
{
	switch (code & 0xff) {
	case SQLITE_IOERR:
	case SQLITE_FULL:
	case SQLITE_CANTOPEN:
	case SQLITE_READONLY:
	case SQLITE_CORRUPT:
	case SQLITE_NOTADB:
		return true;
	}
	return false;
}

static void sqlite_log(void *ctx, int code, const char *text)
{
	(void)ctx;
	if (!is_storage_code(code))
		return;
	/* One failure logs the system call first, then the statement it broke. The first says more. */
	if (g_sqlite_log_code == code && g_sqlite_log[0])
		return;
	g_sqlite_log_code = code;
	snprintf(g_sqlite_log, sizeof(g_sqlite_log), "%s", text);
	sr_error("store: SQLite error %d: %s", code, text);
}

static void sqlite_setup(void)
{
	sqlite3_config(SQLITE_CONFIG_LOG, sqlite_log, NULL); /* refused, harmlessly, if SQLite is already in use */
}

static store_status_t db_fail(sqlite3 *db, const char *what)
{
	int rc = sqlite3_errcode(db), ext = sqlite3_extended_errcode(db);
	if (is_storage_code(rc) && g_sqlite_log_code == ext && g_sqlite_log[0])
		set_err("%s: %s (SQLite error %d: %s)", what, sqlite3_errmsg(db), ext, g_sqlite_log);
	else if (is_storage_code(rc))
		set_err("%s: %s (SQLite error %d; the system said: %s)", what, sqlite3_errmsg(db), ext,
			sqlite3_system_errno(db) ? strerror(sqlite3_system_errno(db)) : "nothing");
	else
		set_err("%s: %s", what, sqlite3_errmsg(db));
	g_sqlite_log_code = 0;
	g_sqlite_log[0] = '\0';
	return (rc == SQLITE_BUSY || rc == SQLITE_LOCKED) ? STORE_ERR_BUSY : STORE_ERR_IO;
}

/* fmt: one char per bind. 'i' = int64_t, 's' = const char * (NULL binds ""). */
static int db_bind(sqlite3_stmt *st, const char *fmt, va_list ap)
{
	int idx = 1;
	for (const char *f = fmt; f && *f; f++, idx++) {
		int rc;
		if (*f == 'i')
			rc = sqlite3_bind_int64(st, idx, va_arg(ap, int64_t));
		else {
			const char *s = va_arg(ap, const char *);
			rc = sqlite3_bind_text(st, idx, s ? s : "", -1, SQLITE_TRANSIENT);
		}
		if (rc != SQLITE_OK)
			return rc;
	}
	return SQLITE_OK;
}

static store_status_t db_run(sqlite3 *db, const char *sql, const char *fmt, ...)
{
	sqlite3_stmt *st = NULL;
	if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK)
		return db_fail(db, sql);
	va_list ap;
	va_start(ap, fmt);
	int rc = db_bind(st, fmt, ap);
	va_end(ap);
	if (rc == SQLITE_OK) {
		do
			rc = sqlite3_step(st);
		while (rc == SQLITE_ROW);
	}
	store_status_t status = (rc == SQLITE_DONE) ? STORE_OK : db_fail(db, sql);
	sqlite3_finalize(st);
	return status;
}

/* First column of the first row. STORE_ERR_NOT_FOUND when there is no row. */
static store_status_t db_get_i64(sqlite3 *db, int64_t *out, const char *sql, const char *fmt, ...)
{
	sqlite3_stmt *st = NULL;
	if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK)
		return db_fail(db, sql);
	va_list ap;
	va_start(ap, fmt);
	int rc = db_bind(st, fmt, ap);
	va_end(ap);
	store_status_t status;
	if (rc == SQLITE_OK)
		rc = sqlite3_step(st);
	if (rc == SQLITE_ROW) {
		*out = sqlite3_column_int64(st, 0);
		status = STORE_OK;
	} else if (rc == SQLITE_DONE) {
		status = STORE_ERR_NOT_FOUND;
	} else {
		status = db_fail(db, sql);
	}
	sqlite3_finalize(st);
	return status;
}

static void col_text(sqlite3_stmt *st, int col, char *out, size_t size)
{
	const unsigned char *t = sqlite3_column_text(st, col);
	snprintf(out, size, "%s", t ? (const char *)t : "");
}

static const char *const g_schema =
	"CREATE TABLE IF NOT EXISTS meta (key TEXT PRIMARY KEY, value TEXT NOT NULL);"
	"CREATE TABLE IF NOT EXISTS device ("
	" id INTEGER PRIMARY KEY, device_key TEXT NOT NULL UNIQUE, name TEXT NOT NULL DEFAULT '',"
	" first_seen INTEGER NOT NULL, last_seen INTEGER NOT NULL, current_replica_id INTEGER NOT NULL DEFAULT 0);"
	"CREATE TABLE IF NOT EXISTS replica ("
	" id INTEGER PRIMARY KEY, device_id INTEGER NOT NULL, partner_id INTEGER NOT NULL,"
	" first_seen INTEGER NOT NULL, last_seen INTEGER NOT NULL, UNIQUE(device_id, partner_id));"
	"CREATE TABLE IF NOT EXISTS collection ("
	" id INTEGER PRIMARY KEY, device_id INTEGER NOT NULL, kind INTEGER NOT NULL, name TEXT NOT NULL,"
	" rra_datastore TEXT NOT NULL DEFAULT '', rra_type_id INTEGER NOT NULL DEFAULT 0, seq INTEGER NOT NULL DEFAULT 0,"
	" UNIQUE(device_id, kind, name));"
	"CREATE TABLE IF NOT EXISTS item ("
	" id INTEGER PRIMARY KEY, collection_id INTEGER NOT NULL, uid TEXT NOT NULL UNIQUE, rev INTEGER NOT NULL,"
	" deleted INTEGER NOT NULL DEFAULT 0, origin INTEGER NOT NULL, origin_detail TEXT NOT NULL DEFAULT '',"
	" modified INTEGER NOT NULL, device_synced_rev INTEGER NOT NULL DEFAULT 0,"
	" raw_sha256 TEXT NOT NULL DEFAULT '', raw_length INTEGER NOT NULL DEFAULT 0, raw_flags INTEGER NOT NULL DEFAULT 0,"
	" raw_type_id INTEGER NOT NULL DEFAULT 0,"
	" decoded_sha256 TEXT NOT NULL DEFAULT '', decoded_length INTEGER NOT NULL DEFAULT 0,"
	" decoded_raw_offset INTEGER NOT NULL DEFAULT -1, media_type TEXT NOT NULL DEFAULT '',"
	" decode_status INTEGER NOT NULL DEFAULT 0, decoder_version INTEGER NOT NULL DEFAULT 0,"
	" decode_warnings TEXT NOT NULL DEFAULT '', summary TEXT NOT NULL DEFAULT '', path TEXT NOT NULL DEFAULT '',"
	" is_directory INTEGER NOT NULL DEFAULT 0, dt_start INTEGER NOT NULL DEFAULT 0, dt_end INTEGER NOT NULL DEFAULT 0);"
	"CREATE INDEX IF NOT EXISTS item_by_rev ON item(collection_id, rev);"
	"CREATE INDEX IF NOT EXISTS item_by_raw ON item(collection_id, raw_sha256);"
	"CREATE INDEX IF NOT EXISTS item_by_time ON item(collection_id, dt_start, dt_end);"
	"CREATE TABLE IF NOT EXISTS item_map ("
	" replica_id INTEGER NOT NULL, collection_id INTEGER NOT NULL, object_id INTEGER NOT NULL, item_id INTEGER NOT NULL,"
	" PRIMARY KEY(replica_id, collection_id, object_id));"
	"CREATE UNIQUE INDEX IF NOT EXISTS item_map_by_item ON item_map(replica_id, item_id);"
	"CREATE TABLE IF NOT EXISTS item_prev ("
	" id INTEGER PRIMARY KEY, item_id INTEGER NOT NULL, rev INTEGER NOT NULL, reason TEXT NOT NULL,"
	" saved_at INTEGER NOT NULL, origin INTEGER NOT NULL, raw_sha256 TEXT NOT NULL DEFAULT '',"
	" raw_length INTEGER NOT NULL DEFAULT 0, decoded_sha256 TEXT NOT NULL DEFAULT '',"
	" decoded_length INTEGER NOT NULL DEFAULT 0, decoded_raw_offset INTEGER NOT NULL DEFAULT -1,"
	" media_type TEXT NOT NULL DEFAULT '');"
	"CREATE INDEX IF NOT EXISTS item_prev_by_item ON item_prev(item_id);"
	"CREATE TABLE IF NOT EXISTS sync_run ("
	" id INTEGER PRIMARY KEY, device_id INTEGER NOT NULL, replica_id INTEGER NOT NULL, started INTEGER NOT NULL,"
	" finished INTEGER NOT NULL DEFAULT 0, result TEXT NOT NULL DEFAULT 'running', created INTEGER NOT NULL DEFAULT 0,"
	" updated INTEGER NOT NULL DEFAULT 0, unchanged INTEGER NOT NULL DEFAULT 0, relinked INTEGER NOT NULL DEFAULT 0,"
	" deleted INTEGER NOT NULL DEFAULT 0, conflicts INTEGER NOT NULL DEFAULT 0, pushed INTEGER NOT NULL DEFAULT 0);";

static store_status_t db_open(const char *root, sqlite3 **out)
{
	static pthread_once_t once = PTHREAD_ONCE_INIT;
	pthread_once(&once, sqlite_setup);
	char path[600];
	snprintf(path, sizeof(path), "%s/store.db", root);
	sqlite3 *db = NULL;
	int rc = sqlite3_open_v2(path, &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX, NULL);
	if (rc != SQLITE_OK) {
		set_err("cannot open %s: %s", path, db ? sqlite3_errmsg(db) : "out of memory");
		if (db)
			sqlite3_close(db);
		return STORE_ERR_IO;
	}
	sqlite3_busy_timeout(db, STORE_BUSY_TIMEOUT_MS);
	/* WAL: readers keep working while a sync writes. synchronous=FULL: a
	 * commit that returned is on disk, which the acknowledge rule needs. */
	if (sqlite3_exec(db, "PRAGMA journal_mode=WAL; PRAGMA synchronous=FULL;", NULL, NULL, NULL) != SQLITE_OK) {
		store_status_t s = db_fail(db, "PRAGMA");
		sqlite3_close(db);
		return s;
	}
	chmod(path, 0600);
	*out = db;
	return STORE_OK;
}

static bool ensure_dir(const char *path)
{
	if (mkdir(path, 0700) == 0 || errno == EEXIST)
		return true;
	set_err("cannot create %s: %s", path, strerror(errno));
	return false;
}

static bool mkdir_parents(const char *path)
{
	char buf[512];
	snprintf(buf, sizeof(buf), "%s", path);
	for (char *p = buf + 1; *p; p++) {
		if (*p != '/')
			continue;
		*p = '\0';
		if (mkdir(buf, 0755) != 0 && errno != EEXIST) {
			set_err("cannot create %s: %s", buf, strerror(errno));
			return false;
		}
		*p = '/';
	}
	return true;
}

store_status_t syncd_store_open(const char *root, syncd_store_t **out)
{
	if (!root || !*root || !out || strlen(root) >= sizeof(((syncd_store_t *)0)->root)) {
		set_err("store root missing or too long");
		return STORE_ERR_INVALID;
	}
	char sub[600];
	if (!mkdir_parents(root) || !ensure_dir(root))
		return STORE_ERR_IO;
	snprintf(sub, sizeof(sub), "%s/blobs", root);
	if (!ensure_dir(sub))
		return STORE_ERR_IO;
	snprintf(sub, sizeof(sub), "%s/tmp", root);
	if (!ensure_dir(sub))
		return STORE_ERR_IO;

	syncd_store_t *store = calloc(1, sizeof(*store));
	if (!store)
		return STORE_ERR_IO;
	snprintf(store->root, sizeof(store->root), "%s", root);
	pthread_mutex_init(&store->lock, NULL);
	store_status_t s = db_open(root, &store->db);
	if (s == STORE_OK && sqlite3_exec(store->db, g_schema, NULL, NULL, NULL) != SQLITE_OK)
		s = db_fail(store->db, "creating the schema");
	int64_t version = 0;
	if (s == STORE_OK) {
		s = db_get_i64(store->db, &version, "SELECT CAST(value AS INTEGER) FROM meta WHERE key='schema_version'", "");
		if (s == STORE_ERR_NOT_FOUND)
			s = db_run(store->db, "INSERT INTO meta(key, value) VALUES('schema_version', ?)", "i",
				(int64_t)STORE_SCHEMA_VERSION);
		else if (s == STORE_OK && version > STORE_SCHEMA_VERSION) {
			set_err("store schema version %lld is newer than this build understands (%d)", (long long)version,
				STORE_SCHEMA_VERSION);
			s = STORE_ERR_INVALID;
		}
	}
	if (s != STORE_OK) {
		syncd_store_close(store);
		return s;
	}
	*out = store;
	return STORE_OK;
}

void syncd_store_close(syncd_store_t *store)
{
	if (!store)
		return;
	if (store->db)
		sqlite3_close(store->db);
	pthread_mutex_destroy(&store->lock);
	free(store);
}

/* ---------- rows ---------- */

#define ROW_SELECT \
	"SELECT i.id, i.collection_id, c.kind, i.uid, i.rev, i.device_synced_rev, i.deleted, i.origin, i.origin_detail," \
	" i.modified, i.raw_sha256, i.raw_length, i.raw_flags, i.raw_type_id, i.decoded_sha256, i.decoded_length," \
	" i.decoded_raw_offset, i.media_type, i.decode_status, i.decoder_version, i.decode_warnings, i.summary, i.path," \
	" i.is_directory, i.dt_start, i.dt_end, m.object_id" \
	" FROM item i JOIN collection c ON c.id = i.collection_id JOIN device d ON d.id = c.device_id" \
	" LEFT JOIN item_map m ON m.item_id = i.id AND m.replica_id = d.current_replica_id "

static void row_from_stmt(sqlite3_stmt *st, row_t *r)
{
	memset(r, 0, sizeof(*r));
	r->id = sqlite3_column_int64(st, 0);
	r->collection = sqlite3_column_int64(st, 1);
	r->kind = sqlite3_column_int(st, 2);
	col_text(st, 3, r->uid, sizeof(r->uid));
	r->rev = (uint64_t)sqlite3_column_int64(st, 4);
	r->synced = (uint64_t)sqlite3_column_int64(st, 5);
	r->deleted = sqlite3_column_int(st, 6);
	r->origin = sqlite3_column_int(st, 7);
	col_text(st, 8, r->origin_detail, sizeof(r->origin_detail));
	r->modified = sqlite3_column_int64(st, 9);
	col_text(st, 10, r->raw_sha, sizeof(r->raw_sha));
	r->raw_len = (uint64_t)sqlite3_column_int64(st, 11);
	r->raw_flags = (uint32_t)sqlite3_column_int64(st, 12);
	r->raw_type = (uint32_t)sqlite3_column_int64(st, 13);
	col_text(st, 14, r->dec_sha, sizeof(r->dec_sha));
	r->dec_len = (uint64_t)sqlite3_column_int64(st, 15);
	r->dec_raw_off = sqlite3_column_int64(st, 16);
	col_text(st, 17, r->media, sizeof(r->media));
	r->dstatus = sqlite3_column_int(st, 18);
	r->dver = (uint32_t)sqlite3_column_int64(st, 19);
	col_text(st, 20, r->warnings, sizeof(r->warnings));
	col_text(st, 21, r->summary, sizeof(r->summary));
	col_text(st, 22, r->path, sizeof(r->path));
	r->is_dir = sqlite3_column_int(st, 23);
	r->dts = sqlite3_column_int64(st, 24);
	r->dte = sqlite3_column_int64(st, 25);
	r->have_oid = sqlite3_column_type(st, 26) != SQLITE_NULL;
	r->oid = (uint32_t)sqlite3_column_int64(st, 26);
}

static bool row_has_decoded(const row_t *r)
{
	return r->dec_sha[0] != '\0' || r->dec_raw_off >= 0;
}

static void row_to_info(const row_t *r, store_item_info_t *info)
{
	if (!info)
		return;
	memset(info, 0, sizeof(*info));
	info->collection = r->collection;
	copy_str(info->uid, sizeof(info->uid), r->uid);
	info->kind = (store_kind_t)r->kind;
	info->rev = r->rev;
	info->deleted = r->deleted != 0;
	info->origin = (store_origin_t)r->origin;
	copy_str(info->origin_detail, sizeof(info->origin_detail), r->origin_detail);
	info->modified = (time_t)r->modified;
	info->have_object_id = r->have_oid;
	info->object_id = r->oid;
	info->device_synced_rev = r->synced;
	info->pending = r->rev > r->synced;
	info->have_raw = r->raw_sha[0] != '\0';
	copy_str(info->raw_sha256, sizeof(info->raw_sha256), r->raw_sha);
	info->raw_length = r->raw_len;
	info->raw_flags = r->raw_flags;
	info->have_decoded = row_has_decoded(r);
	info->decoded_length = r->dec_len;
	copy_str(info->media_type, sizeof(info->media_type), r->media);
	info->decode_status = (store_decode_status_t)r->dstatus;
	info->decoder_version = r->dver;
	copy_str(info->summary, sizeof(info->summary), r->summary);
	copy_str(info->path, sizeof(info->path), r->path);
	info->is_directory = r->is_dir != 0;
	info->dt_start = r->dts;
	info->dt_end = r->dte;
}

/* where: SQL after ROW_SELECT, with binds per fmt. */
static store_status_t row_load(sqlite3 *db, row_t *r, const char *where, const char *fmt, ...)
{
	char sql[1400];
	snprintf(sql, sizeof(sql), ROW_SELECT "%s", where);
	sqlite3_stmt *st = NULL;
	if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK)
		return db_fail(db, "loading an item");
	va_list ap;
	va_start(ap, fmt);
	int rc = db_bind(st, fmt, ap);
	va_end(ap);
	if (rc == SQLITE_OK)
		rc = sqlite3_step(st);
	store_status_t s;
	if (rc == SQLITE_ROW) {
		row_from_stmt(st, r);
		s = STORE_OK;
	} else if (rc == SQLITE_DONE) {
		s = STORE_ERR_NOT_FOUND;
	} else {
		s = db_fail(db, "loading an item");
	}
	sqlite3_finalize(st);
	return s;
}

/* Rows matching `where`, as a malloc'd array. */
static store_status_t rows_load(sqlite3 *db, row_t **out, size_t *count, const char *where, const char *fmt, ...)
{
	char sql[1600];
	snprintf(sql, sizeof(sql), ROW_SELECT "%s", where);
	sqlite3_stmt *st = NULL;
	*out = NULL;
	*count = 0;
	if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK)
		return db_fail(db, "listing items");
	va_list ap;
	va_start(ap, fmt);
	int rc = db_bind(st, fmt, ap);
	va_end(ap);
	row_t *rows = NULL;
	size_t n = 0, cap = 0;
	store_status_t s = STORE_OK;
	while (rc == SQLITE_OK || rc == SQLITE_ROW) {
		rc = sqlite3_step(st);
		if (rc != SQLITE_ROW)
			break;
		if (n == cap) {
			size_t ncap = cap ? cap * 2 : 32;
			row_t *grown = realloc(rows, ncap * sizeof(*rows));
			if (!grown) {
				s = STORE_ERR_IO;
				set_err("out of memory");
				break;
			}
			rows = grown;
			cap = ncap;
		}
		row_from_stmt(st, &rows[n++]);
	}
	if (s == STORE_OK && rc != SQLITE_DONE)
		s = db_fail(db, "listing items");
	sqlite3_finalize(st);
	if (s != STORE_OK) {
		free(rows);
		return s;
	}
	*out = rows;
	*count = n;
	return STORE_OK;
}

static store_status_t row_write(sqlite3 *db, row_t *r)
{
	const char *sql_insert =
		"INSERT INTO item(collection_id, uid, rev, device_synced_rev, deleted, origin, origin_detail, modified,"
		" raw_sha256, raw_length, raw_flags, raw_type_id, decoded_sha256, decoded_length, decoded_raw_offset,"
		" media_type, decode_status, decoder_version, decode_warnings, summary, path, is_directory, dt_start, dt_end)"
		" VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)";
	const char *sql_update =
		"UPDATE item SET collection_id=?, uid=?, rev=?, device_synced_rev=?, deleted=?, origin=?, origin_detail=?,"
		" modified=?, raw_sha256=?, raw_length=?, raw_flags=?, raw_type_id=?, decoded_sha256=?, decoded_length=?,"
		" decoded_raw_offset=?, media_type=?, decode_status=?, decoder_version=?, decode_warnings=?, summary=?, path=?,"
		" is_directory=?, dt_start=?, dt_end=? WHERE id=?";
	store_status_t s;
	if (r->id == 0) {
		s = db_run(db, sql_insert, "isiiiisisiiisiisiisssiii", r->collection, r->uid, (int64_t)r->rev,
			(int64_t)r->synced, (int64_t)r->deleted, (int64_t)r->origin, r->origin_detail, r->modified, r->raw_sha,
			(int64_t)r->raw_len, (int64_t)r->raw_flags, (int64_t)r->raw_type, r->dec_sha, (int64_t)r->dec_len,
			r->dec_raw_off, r->media, (int64_t)r->dstatus, (int64_t)r->dver, r->warnings, r->summary, r->path,
			(int64_t)r->is_dir, r->dts, r->dte);
		if (s == STORE_OK)
			r->id = sqlite3_last_insert_rowid(db);
	} else {
		s = db_run(db, sql_update, "isiiiisisiiisiisiisssiiii", r->collection, r->uid, (int64_t)r->rev,
			(int64_t)r->synced, (int64_t)r->deleted, (int64_t)r->origin, r->origin_detail, r->modified, r->raw_sha,
			(int64_t)r->raw_len, (int64_t)r->raw_flags, (int64_t)r->raw_type, r->dec_sha, (int64_t)r->dec_len,
			r->dec_raw_off, r->media, (int64_t)r->dstatus, (int64_t)r->dver, r->warnings, r->summary, r->path,
			(int64_t)r->is_dir, r->dts, r->dte, r->id);
	}
	return s;
}

static store_status_t bump_seq(sqlite3 *db, int64_t collection, uint64_t *seq)
{
	store_status_t s = db_run(db, "UPDATE collection SET seq = seq + 1 WHERE id = ?", "i", collection);
	if (s != STORE_OK)
		return s;
	int64_t v = 0;
	s = db_get_i64(db, &v, "SELECT seq FROM collection WHERE id = ?", "i", collection);
	*seq = (uint64_t)v;
	return s;
}

/* Keeps the row's current forms in the history. "previous" rows are capped at
 * one per item; conflict rows are kept until pruned by hand. */
static store_status_t save_prev(sqlite3 *db, const row_t *r, const char *reason)
{
	if (r->raw_sha[0] == '\0' && !row_has_decoded(r))
		return STORE_OK;
	store_status_t s = STORE_OK;
	if (strcmp(reason, "previous") == 0)
		s = db_run(db, "DELETE FROM item_prev WHERE item_id = ? AND reason = 'previous'", "i", r->id);
	if (s != STORE_OK)
		return s;
	return db_run(db,
		"INSERT INTO item_prev(item_id, rev, reason, saved_at, origin, raw_sha256, raw_length, decoded_sha256,"
		" decoded_length, decoded_raw_offset, media_type) VALUES(?,?,?,?,?,?,?,?,?,?,?)",
		"iisiisisiis", r->id, (int64_t)r->rev, reason, (int64_t)time(NULL), (int64_t)r->origin, r->raw_sha,
		(int64_t)r->raw_len, r->dec_sha, (int64_t)r->dec_len, r->dec_raw_off, r->media);
}

static void row_clear_decoded(row_t *r)
{
	r->dec_sha[0] = '\0';
	r->dec_len = 0;
	r->dec_raw_off = -1;
	r->media[0] = '\0';
	r->dstatus = STORE_DECODE_NONE;
	r->dver = 0;
	r->warnings[0] = '\0';
}

static store_status_t decoded_validate(const store_decoded_t *d, const store_raw_t *raw)
{
	if (!d)
		return STORE_OK;
	if (d->in_raw) {
		if (!raw || d->raw_offset > raw->length || d->length > raw->length - d->raw_offset) {
			set_err("decoded body range lies outside the raw payload");
			return STORE_ERR_INVALID;
		}
	} else if (!d->body && d->length > 0) {
		set_err("decoded body missing");
		return STORE_ERR_INVALID;
	}
	if (d->path) {
		/* collection-relative, no escapes: this text may later name a host file */
		const char *p = d->path;
		if (p[0] == '/' || p[0] == '\\' || strlen(p) >= sizeof(((row_t *)0)->path)) {
			set_err("item path must be relative and shorter than %zu bytes", sizeof(((row_t *)0)->path));
			return STORE_ERR_INVALID;
		}
		while (*p) {
			const char *end = strchr(p, '/');
			size_t len = end ? (size_t)(end - p) : strlen(p);
			if (len == 0 || (len == 1 && p[0] == '.') || (len == 2 && p[0] == '.' && p[1] == '.') ||
				memchr(p, '\\', len)) {
				set_err("item path has an empty, '.', '..' or backslash component");
				return STORE_ERR_INVALID;
			}
			p += len;
			if (*p == '/')
				p++;
		}
	}
	return STORE_OK;
}

/* Writes the decoded body blob if it is separate from raw. Call BEFORE the
 * database transaction touches the row. */
static store_status_t decoded_blob(const char *root, const store_decoded_t *d, char sha[STORE_SHA256_HEX])
{
	sha[0] = '\0';
	if (!d || d->in_raw)
		return STORE_OK;
	return blob_put(root, d->body, d->length, sha);
}

/* Puts the decoded form into the row. *changed says whether the body differs. */
static void row_set_decoded(row_t *r, const store_decoded_t *d, const char *sha, bool *changed)
{
	bool diff;
	if (d->in_raw)
		diff = r->dec_raw_off != (int64_t)d->raw_offset || r->dec_len != d->length || r->dec_sha[0] != '\0';
	else
		diff = strcmp(r->dec_sha, sha) != 0 || r->dec_raw_off >= 0;
	if (strcmp(r->media, d->media_type ? d->media_type : "") != 0)
		diff = true;
	if (d->path && strcmp(r->path, d->path) != 0)
		diff = true;
	if ((r->is_dir != 0) != d->is_directory)
		diff = true;
	if (changed)
		*changed = diff;
	if (d->in_raw) {
		r->dec_sha[0] = '\0';
		r->dec_raw_off = (int64_t)d->raw_offset;
	} else {
		copy_str(r->dec_sha, sizeof(r->dec_sha), sha);
		r->dec_raw_off = -1;
	}
	r->dec_len = d->length;
	copy_str(r->media, sizeof(r->media), d->media_type);
	r->dstatus = d->status;
	r->dver = d->decoder_version;
	copy_str(r->warnings, sizeof(r->warnings), d->warnings);
	copy_str(r->summary, sizeof(r->summary), d->summary);
	if (d->path)
		copy_str(r->path, sizeof(r->path), d->path);
	r->is_dir = d->is_directory ? 1 : 0;
	r->dts = d->dt_start;
	r->dte = d->dt_end;
}

/* If the decoded body is a slice of the raw blob, gives it a blob of its own,
 * so the raw form can change without disturbing it. */
static store_status_t row_detach_decoded(const char *root, row_t *r)
{
	if (r->dec_raw_off < 0 || r->raw_sha[0] == '\0')
		return STORE_OK;
	uint8_t *buf = NULL;
	size_t len = 0;
	store_status_t s = blob_read(root, r->raw_sha, (uint64_t)r->dec_raw_off, (size_t)r->dec_len, &buf, &len);
	if (s != STORE_OK)
		return s;
	if (len != r->dec_len) {
		free(buf);
		set_err("decoded slice of item %s lies outside its raw payload", r->uid);
		return STORE_ERR_CORRUPT;
	}
	s = blob_put(root, buf, len, r->dec_sha);
	free(buf);
	if (s == STORE_OK)
		r->dec_raw_off = -1;
	return s;
}

/* ---------- devices and collections ---------- */

static store_status_t device_ensure(sqlite3 *db, const char *device_key, const char *device_name, int64_t *id)
{
	if (!device_key || !*device_key) {
		set_err("device key missing");
		return STORE_ERR_INVALID;
	}
	int64_t now = (int64_t)time(NULL);
	store_status_t s = db_get_i64(db, id, "SELECT id FROM device WHERE device_key = ?", "s", device_key);
	if (s == STORE_ERR_NOT_FOUND) {
		s = db_run(db, "INSERT INTO device(device_key, name, first_seen, last_seen) VALUES(?,?,?,?)", "ssii", device_key,
			device_name ? device_name : device_key, now, now);
		if (s == STORE_OK)
			*id = sqlite3_last_insert_rowid(db);
	} else if (s == STORE_OK && device_name && *device_name) {
		s = db_run(db, "UPDATE device SET name = ? WHERE id = ?", "si", device_name, *id);
	}
	return s;
}

static store_status_t collection_ensure(sqlite3 *db, int64_t device_id, store_kind_t kind, const char *name,
	const char *rra_datastore, uint32_t type_id, int64_t *id)
{
	if (kind < 0 || kind >= STORE_KIND_COUNT) {
		set_err("unknown collection kind");
		return STORE_ERR_INVALID;
	}
	if (!name || !*name)
		name = STORE_DEFAULT_COLLECTION;
	if (strlen(name) >= sizeof(((store_collection_info_t *)0)->name)) {
		set_err("collection name too long");
		return STORE_ERR_INVALID;
	}
	store_status_t s = db_get_i64(db, id, "SELECT id FROM collection WHERE device_id = ? AND kind = ? AND name = ?",
		"iis", device_id, (int64_t)kind, name);
	if (s == STORE_ERR_NOT_FOUND) {
		s = db_run(db, "INSERT INTO collection(device_id, kind, name, rra_datastore, rra_type_id) VALUES(?,?,?,?,?)",
			"iissi", device_id, (int64_t)kind, name, rra_datastore ? rra_datastore : "", (int64_t)type_id);
		if (s == STORE_OK)
			*id = sqlite3_last_insert_rowid(db);
	} else if (s == STORE_OK && rra_datastore && *rra_datastore) {
		s = db_run(db, "UPDATE collection SET rra_datastore = ?, rra_type_id = ? WHERE id = ?", "sii", rra_datastore,
			(int64_t)type_id, *id);
	}
	return s;
}

static store_status_t txn_begin(sqlite3 *db)
{
	g_sqlite_log_code = 0; /* what an earlier, unreported failure left behind */
	return db_run(db, "BEGIN IMMEDIATE", "");
}

static store_status_t txn_end(sqlite3 *db, store_status_t s)
{
	if (s == STORE_OK) {
		s = db_run(db, "COMMIT", "");
		if (s == STORE_OK)
			return STORE_OK;
	}
	char keep[sizeof(g_err)];
	snprintf(keep, sizeof(keep), "%s", g_err);
	sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
	snprintf(g_err, sizeof(g_err), "%s", keep);
	return s;
}

store_status_t syncd_store_collection_ensure(syncd_store_t *store, const char *device_key, const char *device_name,
	store_kind_t kind, const char *name, int64_t *collection)
{
	if (!store || !collection)
		return STORE_ERR_INVALID;
	pthread_mutex_lock(&store->lock);
	store_status_t s = txn_begin(store->db);
	if (s == STORE_OK) {
		int64_t device_id = 0;
		s = device_ensure(store->db, device_key, device_name, &device_id);
		if (s == STORE_OK)
			s = collection_ensure(store->db, device_id, kind, name, NULL, 0, collection);
		s = txn_end(store->db, s);
	}
	pthread_mutex_unlock(&store->lock);
	return s;
}

store_status_t syncd_store_collection_find(syncd_store_t *store, const char *device_key, store_kind_t kind,
	const char *name, int64_t *collection)
{
	if (!store || !device_key || !collection)
		return STORE_ERR_INVALID;
	if (!name || !*name)
		name = STORE_DEFAULT_COLLECTION;
	pthread_mutex_lock(&store->lock);
	store_status_t s = db_get_i64(store->db, collection,
		"SELECT c.id FROM collection c JOIN device d ON d.id = c.device_id"
		" WHERE d.device_key = ? AND c.kind = ? AND c.name = ?",
		"sis", device_key, (int64_t)kind, name);
	pthread_mutex_unlock(&store->lock);
	return s;
}

#define COLLECTION_SELECT \
	"SELECT c.id, d.device_key, d.name, c.kind, c.name, c.rra_datastore, c.rra_type_id, c.seq," \
	" (SELECT COUNT(*) FROM item i WHERE i.collection_id = c.id AND i.deleted = 0)," \
	" (SELECT COUNT(*) FROM item i WHERE i.collection_id = c.id AND i.rev > i.device_synced_rev)" \
	" FROM collection c JOIN device d ON d.id = c.device_id "

static void collection_from_stmt(sqlite3_stmt *st, store_collection_info_t *c)
{
	memset(c, 0, sizeof(*c));
	c->id = sqlite3_column_int64(st, 0);
	col_text(st, 1, c->device_key, sizeof(c->device_key));
	col_text(st, 2, c->device_name, sizeof(c->device_name));
	c->kind = (store_kind_t)sqlite3_column_int(st, 3);
	col_text(st, 4, c->name, sizeof(c->name));
	col_text(st, 5, c->rra_datastore, sizeof(c->rra_datastore));
	c->rra_type_id = (uint32_t)sqlite3_column_int64(st, 6);
	c->seq = (uint64_t)sqlite3_column_int64(st, 7);
	c->item_count = (uint64_t)sqlite3_column_int64(st, 8);
	c->pending_count = (uint64_t)sqlite3_column_int64(st, 9);
}

store_status_t syncd_store_collections(syncd_store_t *store, const char *device_key, store_collection_info_t **out,
	size_t *count)
{
	if (!store || !out || !count)
		return STORE_ERR_INVALID;
	*out = NULL;
	*count = 0;
	pthread_mutex_lock(&store->lock);
	sqlite3_stmt *st = NULL;
	const char *sql = device_key ? COLLECTION_SELECT "WHERE d.device_key = ? ORDER BY d.device_key, c.kind, c.name"
								 : COLLECTION_SELECT "ORDER BY d.device_key, c.kind, c.name";
	store_status_t s = STORE_OK;
	if (sqlite3_prepare_v2(store->db, sql, -1, &st, NULL) != SQLITE_OK) {
		s = db_fail(store->db, "listing collections");
	} else {
		if (device_key)
			sqlite3_bind_text(st, 1, device_key, -1, SQLITE_TRANSIENT);
		store_collection_info_t *list = NULL;
		size_t n = 0, cap = 0;
		int rc;
		while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
			if (n == cap) {
				size_t ncap = cap ? cap * 2 : 8;
				store_collection_info_t *grown = realloc(list, ncap * sizeof(*list));
				if (!grown) {
					s = STORE_ERR_IO;
					break;
				}
				list = grown;
				cap = ncap;
			}
			collection_from_stmt(st, &list[n++]);
		}
		if (s == STORE_OK && rc != SQLITE_DONE)
			s = db_fail(store->db, "listing collections");
		sqlite3_finalize(st);
		if (s == STORE_OK) {
			*out = list;
			*count = n;
		} else {
			free(list);
		}
	}
	pthread_mutex_unlock(&store->lock);
	return s;
}

store_status_t syncd_store_collection_info(syncd_store_t *store, int64_t collection, store_collection_info_t *out)
{
	if (!store || !out)
		return STORE_ERR_INVALID;
	pthread_mutex_lock(&store->lock);
	sqlite3_stmt *st = NULL;
	store_status_t s;
	if (sqlite3_prepare_v2(store->db, COLLECTION_SELECT "WHERE c.id = ?", -1, &st, NULL) != SQLITE_OK) {
		s = db_fail(store->db, "reading a collection");
	} else {
		sqlite3_bind_int64(st, 1, collection);
		int rc = sqlite3_step(st);
		if (rc == SQLITE_ROW) {
			collection_from_stmt(st, out);
			s = STORE_OK;
		} else {
			s = rc == SQLITE_DONE ? STORE_ERR_NOT_FOUND : db_fail(store->db, "reading a collection");
		}
		sqlite3_finalize(st);
	}
	pthread_mutex_unlock(&store->lock);
	return s;
}

/* ---------- sync transaction ---------- */

static store_status_t sync_txn(syncd_store_sync_t *sync)
{
	if (sync->in_txn)
		return STORE_OK;
	store_status_t s = txn_begin(sync->db);
	if (s == STORE_OK)
		sync->in_txn = true;
	return s;
}

static void sync_release(syncd_store_sync_t *sync)
{
	syncd_store_t *store = sync->store;
	pthread_mutex_lock(&store->lock);
	for (int i = 0; i < STORE_MAX_ACTIVE_SYNCS; i++)
		if (store->active_devices[i] == sync->device_id)
			store->active_devices[i] = 0;
	pthread_mutex_unlock(&store->lock);
	if (sync->db)
		sqlite3_close(sync->db);
	free(sync);
}

store_status_t syncd_store_sync_begin(syncd_store_t *store, const char *device_key, const char *device_name,
	uint32_t partner_id, store_conflict_policy_t policy, syncd_store_sync_t **out)
{
	if (!store || !out || !device_key || !*device_key) {
		set_err("device key missing");
		return STORE_ERR_INVALID;
	}
	syncd_store_sync_t *sync = calloc(1, sizeof(*sync));
	if (!sync)
		return STORE_ERR_IO;
	sync->store = store;
	sync->policy = policy;
	store_status_t s = db_open(store->root, &sync->db);
	if (s != STORE_OK) {
		free(sync);
		return s;
	}
	int64_t now = (int64_t)time(NULL);
	s = txn_begin(sync->db);
	if (s == STORE_OK) {
		s = device_ensure(sync->db, device_key, device_name, &sync->device_id);
		if (s == STORE_OK) {
			s = db_get_i64(sync->db, &sync->replica_id, "SELECT id FROM replica WHERE device_id = ? AND partner_id = ?",
				"ii", sync->device_id, (int64_t)partner_id);
			if (s == STORE_ERR_NOT_FOUND) {
				s = db_run(sync->db, "INSERT INTO replica(device_id, partner_id, first_seen, last_seen) VALUES(?,?,?,?)",
					"iiii", sync->device_id, (int64_t)partner_id, now, now);
				if (s == STORE_OK)
					sync->replica_id = sqlite3_last_insert_rowid(sync->db);
			} else if (s == STORE_OK) {
				s = db_run(sync->db, "UPDATE replica SET last_seen = ? WHERE id = ?", "ii", now, sync->replica_id);
			}
		}
		if (s == STORE_OK)
			s = db_run(sync->db, "UPDATE device SET last_seen = ?, current_replica_id = ? WHERE id = ?", "iii", now,
				sync->replica_id, sync->device_id);
		if (s == STORE_OK) {
			s = db_run(sync->db, "INSERT INTO sync_run(device_id, replica_id, started) VALUES(?,?,?)", "iii",
				sync->device_id, sync->replica_id, now);
			if (s == STORE_OK)
				sync->run_id = sqlite3_last_insert_rowid(sync->db);
		}
		/* claim the device before the commit, so two begins cannot both pass */
		if (s == STORE_OK) {
			pthread_mutex_lock(&store->lock);
			int free_slot = -1;
			for (int i = 0; i < STORE_MAX_ACTIVE_SYNCS; i++) {
				if (store->active_devices[i] == sync->device_id) {
					s = STORE_ERR_BUSY;
					set_err("a sync transaction is already open for device '%s'", device_key);
				} else if (store->active_devices[i] == 0 && free_slot < 0) {
					free_slot = i;
				}
			}
			if (s == STORE_OK && free_slot < 0) {
				s = STORE_ERR_BUSY;
				set_err("too many sync transactions are open");
			}
			if (s == STORE_OK)
				store->active_devices[free_slot] = sync->device_id;
			pthread_mutex_unlock(&store->lock);
			if (s != STORE_OK) {
				txn_end(sync->db, s);
				sqlite3_close(sync->db);
				free(sync);
				return s;
			}
		}
		s = txn_end(sync->db, s);
	}
	if (s != STORE_OK) {
		sync_release(sync);
		return s;
	}
	*out = sync;
	return STORE_OK;
}

store_status_t syncd_store_sync_collection(syncd_store_sync_t *sync, store_kind_t kind, const char *name,
	const char *rra_datastore, uint32_t type_id, int64_t *collection)
{
	if (!sync || !collection)
		return STORE_ERR_INVALID;
	store_status_t s = sync_txn(sync);
	if (s == STORE_OK)
		s = collection_ensure(sync->db, sync->device_id, kind, name, rra_datastore, type_id, collection);
	return s;
}

static store_status_t map_set(syncd_store_sync_t *sync, int64_t collection, uint32_t object_id, int64_t item_id)
{
	store_status_t s = db_run(sync->db, "DELETE FROM item_map WHERE replica_id = ? AND item_id = ?", "ii",
		sync->replica_id, item_id);
	if (s == STORE_OK)
		s = db_run(sync->db, "INSERT OR REPLACE INTO item_map(replica_id, collection_id, object_id, item_id) VALUES(?,?,?,?)",
			"iiii", sync->replica_id, collection, (int64_t)object_id, item_id);
	return s;
}

static store_status_t map_drop(syncd_store_sync_t *sync, int64_t item_id)
{
	return db_run(sync->db, "DELETE FROM item_map WHERE replica_id = ? AND item_id = ?", "ii", sync->replica_id, item_id);
}

/* Makes `r` hold the version the device just sent, as a new revision. */
static store_status_t apply_device_version(syncd_store_sync_t *sync, row_t *r, const store_raw_t *raw,
	const char *raw_sha, const store_decoded_t *decoded, const char *dec_sha)
{
	copy_str(r->raw_sha, sizeof(r->raw_sha), raw_sha);
	r->raw_len = raw->length;
	r->raw_flags = raw->flags;
	r->raw_type = raw->type_id;
	if (decoded)
		row_set_decoded(r, decoded, dec_sha, NULL);
	else
		row_clear_decoded(r);
	r->deleted = 0;
	r->origin = STORE_ORIGIN_DEVICE;
	r->origin_detail[0] = '\0';
	r->modified = (int64_t)time(NULL);
	uint64_t seq = 0;
	store_status_t s = bump_seq(sync->db, r->collection, &seq);
	if (s != STORE_OK)
		return s;
	r->rev = seq;
	r->synced = seq;
	return row_write(sync->db, r);
}

static store_status_t create_device_item(syncd_store_sync_t *sync, int64_t collection, const store_raw_t *raw,
	const char *raw_sha, const store_decoded_t *decoded, const char *dec_sha, const char *uid_hint, row_t *r)
{
	memset(r, 0, sizeof(*r));
	r->collection = collection;
	r->dec_raw_off = -1;
	bool adopted = false;
	if (uid_valid(uid_hint)) {
		int64_t taken = 0;
		store_status_t s = db_get_i64(sync->db, &taken, "SELECT id FROM item WHERE uid = ?", "s", uid_hint);
		if (s == STORE_ERR_NOT_FOUND) {
			copy_str(r->uid, sizeof(r->uid), uid_hint);
			adopted = true;
		} else if (s != STORE_OK) {
			return s;
		}
	}
	if (!adopted && !uid_generate(r->uid)) {
		set_err("cannot generate an item id: %s", strerror(errno));
		return STORE_ERR_IO;
	}
	store_status_t s = apply_device_version(sync, r, raw, raw_sha, decoded, dec_sha);
	if (s == STORE_OK)
		s = map_set(sync, collection, raw->object_id, r->id);
	if (s == STORE_OK) {
		r->have_oid = true;
		r->oid = raw->object_id;
	}
	return s;
}

store_status_t syncd_store_sync_put(syncd_store_sync_t *sync, int64_t collection, const store_raw_t *raw,
	const store_decoded_t *decoded, const char *uid_hint, store_item_info_t *out, store_put_result_t *result)
{
	if (!sync || !raw || (!raw->payload && raw->length > 0)) {
		set_err("raw payload missing");
		return STORE_ERR_INVALID;
	}
	store_status_t s = decoded_validate(decoded, raw);
	if (s != STORE_OK)
		return s;

	/* blobs first, outside any row change */
	char raw_sha[STORE_SHA256_HEX], dec_sha[STORE_SHA256_HEX];
	s = blob_put(sync->store->root, raw->payload, raw->length, raw_sha);
	if (s == STORE_OK)
		s = decoded_blob(sync->store->root, decoded, dec_sha);
	if (s == STORE_OK)
		s = sync_txn(sync);
	if (s != STORE_OK)
		return s;

	int64_t kind_check = 0;
	s = db_get_i64(sync->db, &kind_check, "SELECT kind FROM collection WHERE id = ? AND device_id = ?", "ii", collection,
		sync->device_id);
	if (s == STORE_ERR_NOT_FOUND)
		set_err("collection %lld does not belong to this device", (long long)collection);
	if (s != STORE_OK)
		return s;

	row_t r;
	store_put_result_t res = STORE_PUT_UNCHANGED;
	bool mapped = true;
	s = row_load(sync->db, &r, "WHERE m.object_id = ? AND i.collection_id = ?", "ii", (int64_t)raw->object_id, collection);
	if (s == STORE_ERR_NOT_FOUND) {
		mapped = false;
		/* A new object id. Before creating an item, see whether it is an
		 * item we already hold that has no id in this replica (re-pair). */
		s = row_load(sync->db, &r,
			"WHERE i.collection_id = ? AND i.deleted = 0 AND i.raw_sha256 = ? AND m.object_id IS NULL LIMIT 1", "is",
			collection, raw_sha);
		if (s == STORE_ERR_NOT_FOUND && decoded && decoded->path && kind_check == STORE_KIND_FILES)
			s = row_load(sync->db, &r,
				"WHERE i.collection_id = ? AND i.deleted = 0 AND i.path = ? AND m.object_id IS NULL LIMIT 1", "is",
				collection, decoded->path);
		if (s == STORE_ERR_NOT_FOUND && uid_valid(uid_hint))
			s = row_load(sync->db, &r,
				"WHERE i.collection_id = ? AND i.deleted = 0 AND i.uid = ? AND m.object_id IS NULL LIMIT 1", "is",
				collection, uid_hint);
		if (s == STORE_ERR_NOT_FOUND) {
			s = create_device_item(sync, collection, raw, raw_sha, decoded, dec_sha, uid_hint, &r);
			if (s != STORE_OK)
				return s;
			sync->pending_counts.created++;
			row_to_info(&r, out);
			if (result)
				*result = STORE_PUT_CREATED;
			return STORE_OK;
		}
		if (s != STORE_OK)
			return s;
		s = map_set(sync, collection, raw->object_id, r.id);
		if (s != STORE_OK)
			return s;
		r.have_oid = true;
		r.oid = raw->object_id;
		res = STORE_PUT_RELINKED;
	} else if (s != STORE_OK) {
		return s;
	}

	bool pending = r.rev > r.synced;
	if (!r.deleted && strcmp(r.raw_sha, raw_sha) == 0) {
		/* The device still holds what we have. Attach a decoded form if we
		 * had none or the codec is newer, unless a host edit is waiting. */
		bool changed = false;
		if (decoded && !pending && (!row_has_decoded(&r) || decoded->decoder_version > r.dver)) {
			row_set_decoded(&r, decoded, dec_sha, &changed);
			if (changed) {
				uint64_t seq = 0;
				s = bump_seq(sync->db, r.collection, &seq);
				if (s != STORE_OK)
					return s;
				r.rev = r.synced = seq;
				r.modified = (int64_t)time(NULL);
			}
			s = row_write(sync->db, &r);
			if (s != STORE_OK)
				return s;
		}
		if (changed && res == STORE_PUT_UNCHANGED)
			res = STORE_PUT_UPDATED;
		if (res == STORE_PUT_RELINKED)
			sync->pending_counts.relinked++;
		else if (res == STORE_PUT_UPDATED)
			sync->pending_counts.updated++;
		else
			sync->pending_counts.unchanged++;
	} else if (!pending) {
		s = save_prev(sync->db, &r, "previous");
		if (s == STORE_OK)
			s = apply_device_version(sync, &r, raw, raw_sha, decoded, dec_sha);
		if (s != STORE_OK)
			return s;
		if (mapped)
			res = STORE_PUT_UPDATED;
		if (res == STORE_PUT_RELINKED)
			sync->pending_counts.relinked++;
		else
			sync->pending_counts.updated++;
	} else {
		/* Changed on the device while a host edit was waiting: a conflict. */
		sync->pending_counts.conflicts++;
		switch (sync->policy) {
		case STORE_CONFLICT_HOST_WINS: {
			/* Keep the device's version in the history, and take its raw
			 * payload as the base the host edit will be encoded over. */
			row_t lost = r;
			copy_str(lost.raw_sha, sizeof(lost.raw_sha), raw_sha);
			lost.raw_len = raw->length;
			lost.origin = STORE_ORIGIN_DEVICE;
			if (decoded)
				row_set_decoded(&lost, decoded, dec_sha, NULL);
			else
				row_clear_decoded(&lost);
			s = save_prev(sync->db, &lost, "conflict-device-lost");
			if (s == STORE_OK)
				s = row_detach_decoded(sync->store->root, &r);
			if (s != STORE_OK)
				return s;
			copy_str(r.raw_sha, sizeof(r.raw_sha), raw_sha);
			r.raw_len = raw->length;
			r.raw_flags = raw->flags;
			r.raw_type = raw->type_id;
			s = row_write(sync->db, &r);
			res = STORE_PUT_CONFLICT_HOST_WON;
			break;
		}
		case STORE_CONFLICT_DUPLICATE: {
			/* The host's item lets go of the object id (it will be sent as
			 * a new object, or stays a tombstone); the device's version
			 * becomes an item of its own. */
			s = map_drop(sync, r.id);
			if (s == STORE_OK && r.deleted) {
				r.synced = r.rev;
				s = row_write(sync->db, &r);
			}
			if (s == STORE_OK)
				s = create_device_item(sync, collection, raw, raw_sha, decoded, dec_sha, NULL, &r);
			res = STORE_PUT_CONFLICT_DUPLICATED;
			break;
		}
		case STORE_CONFLICT_DEVICE_WINS:
		default:
			s = save_prev(sync->db, &r, "conflict-host-lost");
			if (s == STORE_OK)
				s = apply_device_version(sync, &r, raw, raw_sha, decoded, dec_sha);
			res = STORE_PUT_CONFLICT_DEVICE_WON;
			break;
		}
		if (s != STORE_OK)
			return s;
	}
	row_to_info(&r, out);
	if (result)
		*result = res;
	return STORE_OK;
}

store_status_t syncd_store_sync_lookup(syncd_store_sync_t *sync, int64_t collection, uint32_t object_id,
	store_item_info_t *out)
{
	if (!sync)
		return STORE_ERR_INVALID;
	store_status_t s = sync_txn(sync);
	if (s != STORE_OK)
		return s;
	row_t r;
	s = row_load(sync->db, &r, "WHERE m.object_id = ? AND i.collection_id = ? AND d.id = ?", "iii", (int64_t)object_id,
		collection, sync->device_id);
	if (s == STORE_OK)
		row_to_info(&r, out);
	return s;
}

static store_status_t device_deleted_row(syncd_store_sync_t *sync, row_t *r)
{
	store_status_t s;
	bool pending = r->rev > r->synced;
	if (r->deleted) {
		/* deleted on both sides: nothing left to send */
		s = map_drop(sync, r->id);
		r->synced = r->rev;
		if (s == STORE_OK)
			s = row_write(sync->db, r);
		if (s == STORE_OK)
			sync->pending_counts.deleted++;
		return s;
	}
	if (pending) {
		sync->pending_counts.conflicts++;
		if (sync->policy != STORE_CONFLICT_DEVICE_WINS)
			/* the host edit survives: without an id it is sent as a new object */
			return map_drop(sync, r->id);
		s = save_prev(sync->db, r, "conflict-host-lost");
		if (s != STORE_OK)
			return s;
	}
	uint64_t seq = 0;
	s = bump_seq(sync->db, r->collection, &seq);
	if (s != STORE_OK)
		return s;
	r->rev = r->synced = seq;
	r->deleted = 1;
	r->origin = STORE_ORIGIN_DEVICE;
	r->origin_detail[0] = '\0';
	r->modified = (int64_t)time(NULL);
	s = row_write(sync->db, r);
	if (s == STORE_OK)
		s = map_drop(sync, r->id);
	if (s == STORE_OK)
		sync->pending_counts.deleted++;
	return s;
}

store_status_t syncd_store_sync_deleted(syncd_store_sync_t *sync, int64_t collection, uint32_t object_id)
{
	if (!sync)
		return STORE_ERR_INVALID;
	store_status_t s = sync_txn(sync);
	if (s != STORE_OK)
		return s;
	row_t r;
	s = row_load(sync->db, &r, "WHERE m.object_id = ? AND i.collection_id = ? AND d.id = ?", "iii", (int64_t)object_id,
		collection, sync->device_id);
	if (s != STORE_OK)
		return s;
	return device_deleted_row(sync, &r);
}

static int cmp_u32(const void *a, const void *b)
{
	uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
	return x < y ? -1 : x > y;
}

store_status_t syncd_store_sync_inventory(syncd_store_sync_t *sync, int64_t collection, const uint32_t *object_ids,
	size_t count, size_t *deleted)
{
	if (!sync || (!object_ids && count > 0))
		return STORE_ERR_INVALID;
	if (deleted)
		*deleted = 0;
	store_status_t s = sync_txn(sync);
	if (s != STORE_OK)
		return s;
	uint32_t *sorted = malloc((count ? count : 1) * sizeof(*sorted));
	if (!sorted)
		return STORE_ERR_IO;
	if (count)
		memcpy(sorted, object_ids, count * sizeof(*sorted));
	qsort(sorted, count, sizeof(*sorted), cmp_u32);

	row_t *rows = NULL;
	size_t n = 0;
	s = rows_load(sync->db, &rows, &n, "WHERE i.collection_id = ? AND d.id = ? AND m.object_id IS NOT NULL", "ii",
		collection, sync->device_id);
	for (size_t i = 0; s == STORE_OK && i < n; i++) {
		if (bsearch(&rows[i].oid, sorted, count, sizeof(*sorted), cmp_u32))
			continue;
		s = device_deleted_row(sync, &rows[i]);
		if (s == STORE_OK && deleted)
			(*deleted)++;
	}
	free(rows);
	free(sorted);
	return s;
}

store_status_t syncd_store_sync_pending(syncd_store_sync_t *sync, int64_t collection, bool include_unmapped,
	store_push_t **out, size_t *count)
{
	if (!sync || !out || !count)
		return STORE_ERR_INVALID;
	*out = NULL;
	*count = 0;
	store_status_t s = sync_txn(sync);
	if (s != STORE_OK)
		return s;
	row_t *rows = NULL;
	size_t n = 0;
	s = rows_load(sync->db, &rows, &n,
		include_unmapped ? "WHERE i.collection_id = ? AND d.id = ? AND (i.rev > i.device_synced_rev OR"
						   " (i.deleted = 0 AND m.object_id IS NULL)) ORDER BY i.rev"
						 : "WHERE i.collection_id = ? AND d.id = ? AND i.rev > i.device_synced_rev ORDER BY i.rev",
		"ii", collection, sync->device_id);
	if (s != STORE_OK)
		return s;
	store_push_t *list = calloc(n ? n : 1, sizeof(*list));
	if (!list) {
		free(rows);
		return STORE_ERR_IO;
	}
	size_t m = 0;
	for (size_t i = 0; s == STORE_OK && i < n; i++) {
		row_t *r = &rows[i];
		if (r->deleted && !r->have_oid) {
			/* deleted on the host before the device ever had it: nothing to send */
			r->synced = r->rev;
			s = row_write(sync->db, r);
			continue;
		}
		list[m].op = r->deleted ? STORE_PUSH_DELETE : (r->have_oid ? STORE_PUSH_UPDATE : STORE_PUSH_CREATE);
		row_to_info(r, &list[m].item);
		m++;
	}
	free(rows);
	if (s != STORE_OK) {
		free(list);
		return s;
	}
	*out = list;
	*count = m;
	return STORE_OK;
}

store_status_t syncd_store_sync_pushed(syncd_store_sync_t *sync, const char *uid, uint64_t pushed_rev,
	uint32_t new_object_id, const store_raw_t *sent)
{
	if (!sync || !uid)
		return STORE_ERR_INVALID;
	if (sent && !sent->payload && sent->length > 0)
		return STORE_ERR_INVALID;
	char sha[STORE_SHA256_HEX] = "";
	store_status_t s = STORE_OK;
	if (sent)
		s = blob_put(sync->store->root, sent->payload, sent->length, sha);
	if (s == STORE_OK)
		s = sync_txn(sync);
	if (s != STORE_OK)
		return s;
	row_t r;
	s = row_load(sync->db, &r, "WHERE i.uid = ? AND d.id = ?", "si", uid, sync->device_id);
	if (s != STORE_OK)
		return s;
	if (pushed_rev > r.rev) {
		set_err("pushed revision %llu is newer than item %s (rev %llu)", (unsigned long long)pushed_rev, uid,
			(unsigned long long)r.rev);
		return STORE_ERR_INVALID;
	}
	if (!sent) {
		s = map_drop(sync, r.id);
	} else {
		if (strcmp(r.raw_sha, sha) != 0)
			s = row_detach_decoded(sync->store->root, &r);
		if (s == STORE_OK) {
			copy_str(r.raw_sha, sizeof(r.raw_sha), sha);
			r.raw_len = sent->length;
			r.raw_flags = sent->flags;
			r.raw_type = sent->type_id;
			s = map_set(sync, r.collection, new_object_id, r.id);
		}
	}
	if (s != STORE_OK)
		return s;
	if (pushed_rev > r.synced)
		r.synced = pushed_rev;
	s = row_write(sync->db, &r);
	if (s == STORE_OK)
		sync->pending_counts.pushed++;
	return s;
}

static void counts_add(store_sync_summary_t *to, const store_sync_summary_t *from)
{
	to->created += from->created;
	to->updated += from->updated;
	to->unchanged += from->unchanged;
	to->relinked += from->relinked;
	to->deleted += from->deleted;
	to->conflicts += from->conflicts;
	to->pushed += from->pushed;
}

store_status_t syncd_store_sync_checkpoint(syncd_store_sync_t *sync)
{
	if (!sync)
		return STORE_ERR_INVALID;
	if (!sync->in_txn)
		return STORE_OK;
	store_status_t s = txn_end(sync->db, STORE_OK);
	sync->in_txn = false;
	if (s == STORE_OK)
		counts_add(&sync->counts, &sync->pending_counts);
	memset(&sync->pending_counts, 0, sizeof(sync->pending_counts));
	return s;
}

static void sync_record_run(syncd_store_sync_t *sync, const char *result)
{
	db_run(sync->db,
		"UPDATE sync_run SET finished = ?, result = ?, created = ?, updated = ?, unchanged = ?, relinked = ?,"
		" deleted = ?, conflicts = ?, pushed = ? WHERE id = ?",
		"isiiiiiiii", (int64_t)time(NULL), result, (int64_t)sync->counts.created, (int64_t)sync->counts.updated,
		(int64_t)sync->counts.unchanged, (int64_t)sync->counts.relinked, (int64_t)sync->counts.deleted,
		(int64_t)sync->counts.conflicts, (int64_t)sync->counts.pushed, sync->run_id);
}

store_status_t syncd_store_sync_commit(syncd_store_sync_t *sync, const char *result, store_sync_summary_t *summary)
{
	if (!sync)
		return STORE_ERR_INVALID;
	store_status_t s = syncd_store_sync_checkpoint(sync);
	sync_record_run(sync, s == STORE_OK ? (result && *result ? result : "ok") : "failed");
	if (summary) {
		*summary = sync->counts;
		summary->run_id = (uint64_t)sync->run_id;
	}
	sync_release(sync);
	return s;
}

void syncd_store_sync_abort(syncd_store_sync_t *sync)
{
	if (!sync)
		return;
	if (sync->in_txn)
		sqlite3_exec(sync->db, "ROLLBACK", NULL, NULL, NULL);
	sync->in_txn = false;
	sync_record_run(sync, "aborted");
	sync_release(sync);
}

/* ---------- host side ---------- */

store_status_t syncd_store_get(syncd_store_t *store, const char *uid, store_item_info_t *out)
{
	if (!store || !uid)
		return STORE_ERR_INVALID;
	row_t r;
	pthread_mutex_lock(&store->lock);
	store_status_t s = row_load(store->db, &r, "WHERE i.uid = ?", "s", uid);
	pthread_mutex_unlock(&store->lock);
	if (s == STORE_OK)
		row_to_info(&r, out);
	return s;
}

static store_status_t read_form(syncd_store_t *store, const char *uid, bool decoded, uint64_t offset, size_t max,
	uint8_t **out, size_t *length)
{
	if (!store || !uid || !out || !length)
		return STORE_ERR_INVALID;
	row_t r;
	pthread_mutex_lock(&store->lock);
	store_status_t s = row_load(store->db, &r, "WHERE i.uid = ?", "s", uid);
	pthread_mutex_unlock(&store->lock);
	if (s != STORE_OK)
		return s;
	/* blobs are immutable, so reading outside the lock is safe */
	if (!decoded) {
		if (r.raw_sha[0] == '\0') {
			set_err("item %s has no raw form", uid);
			return STORE_ERR_NOT_FOUND;
		}
		return blob_read(store->root, r.raw_sha, offset, max, out, length);
	}
	if (r.dec_sha[0] != '\0')
		return blob_read(store->root, r.dec_sha, offset, max, out, length);
	if (r.dec_raw_off >= 0 && r.raw_sha[0] != '\0') {
		if (offset > r.dec_len)
			offset = r.dec_len;
		uint64_t want = r.dec_len - offset;
		if (want > max)
			want = max;
		s = blob_read(store->root, r.raw_sha, (uint64_t)r.dec_raw_off + offset, (size_t)want, out, length);
		if (s == STORE_OK && *length != want) {
			free(*out);
			*out = NULL;
			set_err("decoded slice of item %s lies outside its raw payload", uid);
			return STORE_ERR_CORRUPT;
		}
		return s;
	}
	set_err("item %s has no decoded form", uid);
	return STORE_ERR_NOT_FOUND;
}

store_status_t syncd_store_read_decoded(syncd_store_t *store, const char *uid, uint64_t offset, size_t max,
	uint8_t **body, size_t *length)
{
	return read_form(store, uid, true, offset, max, body, length);
}

store_status_t syncd_store_read_raw(syncd_store_t *store, const char *uid, uint64_t offset, size_t max,
	uint8_t **payload, size_t *length)
{
	return read_form(store, uid, false, offset, max, payload, length);
}

store_status_t syncd_store_put(syncd_store_t *store, int64_t collection, const char *uid,
	const store_decoded_t *decoded, store_origin_t origin, const char *origin_detail, uint64_t expected_rev,
	store_item_info_t *out)
{
	if (!store || !decoded || decoded->in_raw) {
		set_err("a decoded body is required");
		return STORE_ERR_INVALID;
	}
	if (uid && !uid_valid(uid)) {
		set_err("item id may only contain letters, digits, '.', '_', '@' and '-'");
		return STORE_ERR_INVALID;
	}
	store_status_t s = decoded_validate(decoded, NULL);
	if (s != STORE_OK)
		return s;
	char dec_sha[STORE_SHA256_HEX];
	s = decoded_blob(store->root, decoded, dec_sha);
	if (s != STORE_OK)
		return s;

	row_t r;
	pthread_mutex_lock(&store->lock);
	s = txn_begin(store->db);
	if (s != STORE_OK) {
		pthread_mutex_unlock(&store->lock);
		return s;
	}
	int64_t found = 0;
	s = db_get_i64(store->db, &found, "SELECT id FROM collection WHERE id = ?", "i", collection);
	if (s == STORE_ERR_NOT_FOUND)
		set_err("no such collection");
	bool exists = false;
	if (s == STORE_OK && uid) {
		s = row_load(store->db, &r, "WHERE i.uid = ?", "s", uid);
		if (s == STORE_OK)
			exists = true;
		else if (s == STORE_ERR_NOT_FOUND)
			s = STORE_OK;
	}
	if (s == STORE_OK && exists) {
		if (r.collection != collection) {
			set_err("item %s belongs to another collection", uid);
			s = STORE_ERR_CONFLICT;
		} else if (expected_rev != STORE_REV_ANY && expected_rev != r.rev && !(expected_rev == STORE_REV_NEW && r.deleted)) {
			set_err("item %s is at revision %llu", uid, (unsigned long long)r.rev);
			row_to_info(&r, out);
			s = STORE_ERR_CONFLICT;
		} else {
			s = save_prev(store->db, &r, "previous");
		}
	} else if (s == STORE_OK) {
		if (expected_rev != STORE_REV_ANY && expected_rev != STORE_REV_NEW) {
			set_err("no such item");
			s = STORE_ERR_NOT_FOUND;
		} else {
			memset(&r, 0, sizeof(r));
			r.collection = collection;
			r.dec_raw_off = -1;
			if (uid)
				copy_str(r.uid, sizeof(r.uid), uid);
			else if (!uid_generate(r.uid)) {
				set_err("cannot generate an item id: %s", strerror(errno));
				s = STORE_ERR_IO;
			}
		}
	}
	if (s == STORE_OK) {
		row_set_decoded(&r, decoded, dec_sha, NULL);
		r.deleted = 0;
		r.origin = origin;
		copy_str(r.origin_detail, sizeof(r.origin_detail), origin_detail);
		r.modified = (int64_t)time(NULL);
		uint64_t seq = 0;
		s = bump_seq(store->db, collection, &seq);
		r.rev = seq; /* device_synced_rev stays behind: the item is now pending for the device */
		if (s == STORE_OK)
			s = row_write(store->db, &r);
	}
	store_status_t done = txn_end(store->db, s);
	if (done == STORE_OK)
		s = row_load(store->db, &r, "WHERE i.uid = ?", "s", r.uid);
	else
		s = done;
	pthread_mutex_unlock(&store->lock);
	if (s == STORE_OK)
		row_to_info(&r, out);
	return s;
}

store_status_t syncd_store_delete(syncd_store_t *store, const char *uid, store_origin_t origin,
	const char *origin_detail, uint64_t expected_rev, store_item_info_t *out)
{
	if (!store || !uid)
		return STORE_ERR_INVALID;
	row_t r;
	pthread_mutex_lock(&store->lock);
	store_status_t s = txn_begin(store->db);
	if (s != STORE_OK) {
		pthread_mutex_unlock(&store->lock);
		return s;
	}
	s = row_load(store->db, &r, "WHERE i.uid = ?", "s", uid);
	if (s == STORE_OK && expected_rev != STORE_REV_ANY && expected_rev != r.rev) {
		set_err("item %s is at revision %llu", uid, (unsigned long long)r.rev);
		row_to_info(&r, out);
		s = STORE_ERR_CONFLICT;
	}
	if (s == STORE_OK && !r.deleted) {
		uint64_t seq = 0;
		s = bump_seq(store->db, r.collection, &seq);
		r.rev = seq;
		r.deleted = 1;
		r.origin = origin;
		copy_str(r.origin_detail, sizeof(r.origin_detail), origin_detail);
		r.modified = (int64_t)time(NULL);
		if (s == STORE_OK)
			s = row_write(store->db, &r);
	}
	s = txn_end(store->db, s);
	pthread_mutex_unlock(&store->lock);
	if (s == STORE_OK)
		row_to_info(&r, out);
	return s;
}

static store_status_t rows_to_infos(row_t *rows, size_t n, store_item_info_t **out, size_t *count)
{
	store_item_info_t *list = calloc(n ? n : 1, sizeof(*list));
	if (!list) {
		free(rows);
		return STORE_ERR_IO;
	}
	for (size_t i = 0; i < n; i++)
		row_to_info(&rows[i], &list[i]);
	free(rows);
	*out = list;
	*count = n;
	return STORE_OK;
}

store_status_t syncd_store_changes(syncd_store_t *store, int64_t collection, uint64_t since, size_t limit,
	store_item_info_t **out, size_t *count, uint64_t *cursor)
{
	if (!store || !out || !count)
		return STORE_ERR_INVALID;
	*out = NULL;
	*count = 0;
	row_t *rows = NULL;
	size_t n = 0;
	int64_t seq = 0;
	pthread_mutex_lock(&store->lock);
	/* one read snapshot, so the cursor matches exactly the rows returned */
	store_status_t s = db_run(store->db, "BEGIN", "");
	if (s == STORE_OK) {
		s = db_get_i64(store->db, &seq, "SELECT seq FROM collection WHERE id = ?", "i", collection);
		if (s == STORE_ERR_NOT_FOUND)
			set_err("no such collection");
		if (s == STORE_OK)
			s = rows_load(store->db, &rows, &n, "WHERE i.collection_id = ? AND i.rev > ? ORDER BY i.rev LIMIT ?", "iii",
				collection, (int64_t)since, limit ? (int64_t)limit : (int64_t)-1);
		sqlite3_exec(store->db, "COMMIT", NULL, NULL, NULL);
	}
	pthread_mutex_unlock(&store->lock);
	if (s != STORE_OK)
		return s;
	if (cursor)
		*cursor = (limit && n == limit) ? rows[n - 1].rev : (uint64_t)seq;
	return rows_to_infos(rows, n, out, count);
}

store_status_t syncd_store_list(syncd_store_t *store, int64_t collection, const char *after_uid, size_t limit,
	int64_t range_start, int64_t range_end, store_item_info_t **out, size_t *count)
{
	if (!store || !out || !count)
		return STORE_ERR_INVALID;
	*out = NULL;
	*count = 0;
	row_t *rows = NULL;
	size_t n = 0;
	pthread_mutex_lock(&store->lock);
	/* dt_end 0 with a dt_start = open-ended (recurring): kept whenever it starts before the range ends */
	store_status_t s = rows_load(store->db, &rows, &n,
		"WHERE i.collection_id = ?1 AND i.deleted = 0 AND i.uid > ?2"
		" AND (i.dt_start = 0 OR ((?4 = 0 OR i.dt_start < ?4) AND (?3 = 0 OR i.dt_end = 0 OR i.dt_end > ?3)))"
		" ORDER BY i.uid LIMIT ?5",
		"isiii", collection, after_uid ? after_uid : "", range_start, range_end, limit ? (int64_t)limit : (int64_t)-1);
	pthread_mutex_unlock(&store->lock);
	if (s != STORE_OK)
		return s;
	return rows_to_infos(rows, n, out, count);
}

store_status_t syncd_store_redecode(syncd_store_t *store, const char *uid, const store_decoded_t *decoded)
{
	if (!store || !uid || !decoded)
		return STORE_ERR_INVALID;
	char dec_sha[STORE_SHA256_HEX];
	store_status_t s = STORE_OK;
	if (!decoded->in_raw) {
		s = decoded_validate(decoded, NULL);
		if (s == STORE_OK)
			s = decoded_blob(store->root, decoded, dec_sha);
	} else {
		dec_sha[0] = '\0';
	}
	if (s != STORE_OK)
		return s;
	row_t r;
	pthread_mutex_lock(&store->lock);
	s = txn_begin(store->db);
	if (s != STORE_OK) {
		pthread_mutex_unlock(&store->lock);
		return s;
	}
	s = row_load(store->db, &r, "WHERE i.uid = ?", "s", uid);
	if (s == STORE_OK && decoded->in_raw &&
		(decoded->raw_offset > r.raw_len || decoded->length > r.raw_len - decoded->raw_offset)) {
		set_err("decoded body range lies outside the raw payload");
		s = STORE_ERR_INVALID;
	}
	if (s == STORE_OK && r.rev > r.synced) {
		set_err("item %s has a host edit waiting; it is not re-decoded", uid);
		s = STORE_ERR_CONFLICT;
	}
	if (s == STORE_OK) {
		bool changed = false;
		row_set_decoded(&r, decoded, dec_sha, &changed);
		if (changed) {
			uint64_t seq = 0;
			s = bump_seq(store->db, r.collection, &seq);
			r.rev = r.synced = seq;
			r.modified = (int64_t)time(NULL);
		}
		if (s == STORE_OK)
			s = row_write(store->db, &r);
	}
	s = txn_end(store->db, s);
	pthread_mutex_unlock(&store->lock);
	return s;
}

/* ---------- maintenance ---------- */

static bool blob_file_ok(const char *root, const char *sha, uint64_t *size)
{
	char path[700];
	blob_path(root, sha, path, sizeof(path));
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return false;
	rra_sha256_t ctx;
	rra_sha256_init(&ctx);
	uint8_t buf[65536];
	uint64_t total = 0;
	ssize_t n;
	while ((n = read(fd, buf, sizeof(buf))) > 0) {
		rra_sha256_update(&ctx, buf, (size_t)n);
		total += (uint64_t)n;
	}
	close(fd);
	if (n < 0)
		return false;
	uint8_t digest[RRA_SHA256_SIZE];
	rra_sha256_final(&ctx, digest);
	char hex[STORE_SHA256_HEX];
	for (int i = 0; i < RRA_SHA256_SIZE; i++)
		snprintf(hex + i * 2, 3, "%02x", digest[i]);
	*size = total;
	return strcmp(hex, sha) == 0;
}

#define REFERENCED_BLOBS \
	"SELECT raw_sha256 AS sha FROM item WHERE raw_sha256 != ''" \
	" UNION SELECT decoded_sha256 FROM item WHERE decoded_sha256 != ''" \
	" UNION SELECT raw_sha256 FROM item_prev WHERE raw_sha256 != ''" \
	" UNION SELECT decoded_sha256 FROM item_prev WHERE decoded_sha256 != ''"

/* SQLite's own check, dangling references between tables, and recorded blob lengths. */
static void check_index(syncd_store_t *store, store_check_report_t *report)
{
	sqlite3_stmt *st = NULL;
	report->db_ok = false;
	snprintf(report->db_message, sizeof(report->db_message), "integrity_check did not run");
	if (sqlite3_prepare_v2(store->db, "PRAGMA integrity_check", -1, &st, NULL) == SQLITE_OK) {
		int rc = sqlite3_step(st);
		if (rc == SQLITE_ROW) {
			char line[160];
			col_text(st, 0, line, sizeof(line));
			report->db_ok = strcmp(line, "ok") == 0;
			snprintf(report->db_message, sizeof(report->db_message), "%s", report->db_ok ? "ok" : line);
		}
		sqlite3_finalize(st);
	}

	static const struct {
		const char *name, *sql;
	} dangling[] = {
		{ "item->collection", "SELECT COUNT(*) FROM item WHERE collection_id NOT IN (SELECT id FROM collection)" },
		{ "collection->device", "SELECT COUNT(*) FROM collection WHERE device_id NOT IN (SELECT id FROM device)" },
		{ "replica->device", "SELECT COUNT(*) FROM replica WHERE device_id NOT IN (SELECT id FROM device)" },
		{ "item_map->item", "SELECT COUNT(*) FROM item_map WHERE item_id NOT IN (SELECT id FROM item)" },
		{ "item_map->collection", "SELECT COUNT(*) FROM item_map WHERE collection_id NOT IN (SELECT id FROM collection)" },
		{ "item_map->replica", "SELECT COUNT(*) FROM item_map WHERE replica_id NOT IN (SELECT id FROM replica)" },
		{ "item_prev->item", "SELECT COUNT(*) FROM item_prev WHERE item_id NOT IN (SELECT id FROM item)" },
	};
	size_t used = 0;
	report->orphan_detail[0] = '\0';
	for (size_t i = 0; i < sizeof(dangling) / sizeof(dangling[0]); i++) {
		int64_t n = 0;
		if (db_get_i64(store->db, &n, dangling[i].sql, "") != STORE_OK || n <= 0)
			continue;
		report->orphan_rows += (uint64_t)n;
		int w = snprintf(report->orphan_detail + used, sizeof(report->orphan_detail) - used, "%s%s %lld", used ? ", " : "",
			dangling[i].name, (long long)n);
		if (w > 0 && (size_t)w < sizeof(report->orphan_detail) - used)
			used += (size_t)w;
	}

	if (sqlite3_prepare_v2(store->db,
			"SELECT raw_sha256, raw_length FROM item WHERE raw_sha256 != ''"
			" UNION SELECT raw_sha256, raw_length FROM item_prev WHERE raw_sha256 != ''", -1, &st, NULL) == SQLITE_OK) {
		while (sqlite3_step(st) == SQLITE_ROW) {
			char sha[STORE_SHA256_HEX], path[700];
			col_text(st, 0, sha, sizeof(sha));
			blob_path(store->root, sha, path, sizeof(path));
			struct stat sb;
			if (stat(path, &sb) == 0 && (int64_t)sb.st_size != sqlite3_column_int64(st, 1))
				report->length_mismatches++;
		}
		sqlite3_finalize(st);
	}

	char tmp[600];
	snprintf(tmp, sizeof(tmp), "%s/tmp", store->root);
	DIR *d = opendir(tmp);
	struct dirent *e;
	while (d && (e = readdir(d)))
		if (e->d_name[0] != '.')
			report->tmp_files++;
	if (d)
		closedir(d);
}

bool store_check_clean(const store_check_report_t *r)
{
	return r && r->db_ok && r->orphan_rows == 0 && r->length_mismatches == 0 && r->blobs_missing == 0 && r->blobs_corrupt == 0;
}

store_status_t syncd_store_check(syncd_store_t *store, bool remove_orphans, store_check_report_t *report)
{
	if (!store || !report)
		return STORE_ERR_INVALID;
	memset(report, 0, sizeof(*report));
	pthread_mutex_lock(&store->lock);
	store_status_t s = STORE_OK;
	check_index(store, report);
	sqlite3_stmt *st = NULL;
	if (sqlite3_prepare_v2(store->db, REFERENCED_BLOBS, -1, &st, NULL) != SQLITE_OK) {
		s = db_fail(store->db, "listing blobs");
	} else {
		int rc;
		while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
			char sha[STORE_SHA256_HEX], path[700];
			col_text(st, 0, sha, sizeof(sha));
			report->blobs_referenced++;
			blob_path(store->root, sha, path, sizeof(path));
			uint64_t size = 0;
			if (access(path, F_OK) != 0)
				report->blobs_missing++;
			else if (!blob_file_ok(store->root, sha, &size))
				report->blobs_corrupt++;
			else {
				report->blobs_ok++;
				report->bytes_referenced += size;
			}
		}
		if (rc != SQLITE_DONE)
			s = db_fail(store->db, "listing blobs");
		sqlite3_finalize(st);
	}
	/* orphans: files under blobs/ that nothing refers to */
	char dir[600];
	snprintf(dir, sizeof(dir), "%s/blobs", store->root);
	DIR *top = s == STORE_OK ? opendir(dir) : NULL;
	struct dirent *e;
	while (top && (e = readdir(top))) {
		if (e->d_name[0] == '.')
			continue;
		char sub[900];
		snprintf(sub, sizeof(sub), "%s/%s", dir, e->d_name);
		DIR *d = opendir(sub);
		if (!d)
			continue;
		struct dirent *f;
		while ((f = readdir(d))) {
			if (f->d_name[0] == '.')
				continue;
			int64_t hit = 0;
			store_status_t q = db_get_i64(store->db, &hit, "SELECT 1 FROM (" REFERENCED_BLOBS ") WHERE sha = ?", "s",
				f->d_name);
			if (q != STORE_ERR_NOT_FOUND)
				continue;
			report->orphans_found++;
			if (remove_orphans) {
				char path[1200];
				snprintf(path, sizeof(path), "%s/%s", sub, f->d_name);
				if (unlink(path) == 0)
					report->orphans_removed++;
			}
		}
		closedir(d);
	}
	if (top)
		closedir(top);
	pthread_mutex_unlock(&store->lock);
	return s;
}

store_status_t syncd_store_prune_tombstones(syncd_store_t *store, time_t older_than, size_t *removed)
{
	if (!store)
		return STORE_ERR_INVALID;
	pthread_mutex_lock(&store->lock);
	store_status_t s = txn_begin(store->db);
	if (s == STORE_OK) {
		const char *victims = "(SELECT id FROM item WHERE deleted = 1 AND modified < ?1 AND rev <= device_synced_rev"
							  " AND id NOT IN (SELECT item_id FROM item_map))";
		char sql[400];
		snprintf(sql, sizeof(sql), "DELETE FROM item_prev WHERE item_id IN %s", victims);
		s = db_run(store->db, sql, "i", (int64_t)older_than);
		if (s == STORE_OK) {
			snprintf(sql, sizeof(sql), "DELETE FROM item WHERE id IN %s", victims);
			s = db_run(store->db, sql, "i", (int64_t)older_than);
			if (s == STORE_OK && removed)
				*removed = (size_t)sqlite3_changes(store->db);
		}
		s = txn_end(store->db, s);
	}
	pthread_mutex_unlock(&store->lock);
	return s;
}

/* ---------- backup ---------- */

typedef enum { COPY_OK, COPY_MISSING, COPY_CORRUPT, COPY_IO } copy_result_t;

/* Copies one blob into another store root, hashing it on the way: a damaged
 * source is reported, not copied. */
static copy_result_t blob_copy(const char *src_root, const char *dst_root, const char *sha, uint64_t *bytes)
{
	char src[700], dst[700], dir[700], tmp[700];
	blob_path(src_root, sha, src, sizeof(src));
	blob_path(dst_root, sha, dst, sizeof(dst));
	int in = open(src, O_RDONLY | O_CLOEXEC);
	if (in < 0)
		return errno == ENOENT ? COPY_MISSING : COPY_IO;
	snprintf(dir, sizeof(dir), "%s/blobs/%.2s", dst_root, sha);
	if (mkdir(dir, 0700) != 0 && errno != EEXIST) {
		close(in);
		return COPY_IO;
	}
	snprintf(tmp, sizeof(tmp), "%s/tmp/blob.XXXXXX", dst_root);
	int out = mkstemp(tmp);
	if (out < 0) {
		close(in);
		return COPY_IO;
	}
	rra_sha256_t ctx;
	rra_sha256_init(&ctx);
	uint8_t buf[65536];
	uint64_t total = 0;
	copy_result_t result = COPY_OK;
	ssize_t n;
	while ((n = read(in, buf, sizeof(buf))) != 0) {
		if (n < 0) {
			if (errno == EINTR)
				continue;
			result = COPY_IO;
			break;
		}
		rra_sha256_update(&ctx, buf, (size_t)n);
		for (ssize_t off = 0; off < n;) {
			ssize_t w = write(out, buf + off, (size_t)(n - off));
			if (w < 0 && errno == EINTR)
				continue;
			if (w <= 0) {
				result = COPY_IO;
				break;
			}
			off += w;
		}
		if (result != COPY_OK)
			break;
		total += (uint64_t)n;
	}
	close(in);
	if (result == COPY_OK) {
		uint8_t digest[RRA_SHA256_SIZE];
		rra_sha256_final(&ctx, digest);
		char hex[STORE_SHA256_HEX];
		for (int i = 0; i < RRA_SHA256_SIZE; i++)
			snprintf(hex + i * 2, 3, "%02x", digest[i]);
		if (strcmp(hex, sha) != 0)
			result = COPY_CORRUPT;
	}
	if (result == COPY_OK && (fsync(out) != 0 || fchmod(out, 0600) != 0))
		result = COPY_IO;
	close(out);
	if (result == COPY_OK && rename(tmp, dst) != 0)
		result = COPY_IO;
	if (result != COPY_OK)
		unlink(tmp);
	else
		*bytes += total;
	return result;
}

store_status_t syncd_store_backup(syncd_store_t *store, const char *dest, store_backup_report_t *report)
{
	if (!store || !dest || !*dest || !report || strlen(dest) > 500) {
		if (store)
			set_err("backup destination missing or too long");
		return STORE_ERR_INVALID;
	}
	memset(report, 0, sizeof(*report));
	if (strcmp(dest, store->root) == 0) {
		set_err("the backup destination is the store itself");
		return STORE_ERR_INVALID;
	}
	DIR *existing = opendir(dest);
	if (existing) {
		struct dirent *e;
		while ((e = readdir(existing)))
			if (strcmp(e->d_name, ".") != 0 && strcmp(e->d_name, "..") != 0) {
				closedir(existing);
				set_err("%s exists and is not empty; a backup goes into a new directory", dest);
				return STORE_ERR_CONFLICT;
			}
		closedir(existing);
	} else if (errno != ENOENT) {
		set_err("cannot look at %s: %s", dest, strerror(errno));
		return STORE_ERR_IO;
	}
	char sub[700], dbpath[700];
	if (!mkdir_parents(dest) || !ensure_dir(dest))
		return STORE_ERR_IO;
	snprintf(sub, sizeof(sub), "%s/blobs", dest);
	if (!ensure_dir(sub))
		return STORE_ERR_IO;
	snprintf(sub, sizeof(sub), "%s/tmp", dest);
	if (!ensure_dir(sub))
		return STORE_ERR_IO;
	snprintf(dbpath, sizeof(dbpath), "%s/store.db", dest);

	pthread_mutex_lock(&store->lock);
	store_status_t s = STORE_OK;
	sqlite3_stmt *st = NULL;
	if (sqlite3_prepare_v2(store->db, "VACUUM INTO ?1", -1, &st, NULL) != SQLITE_OK ||
		sqlite3_bind_text(st, 1, dbpath, -1, SQLITE_STATIC) != SQLITE_OK || sqlite3_step(st) != SQLITE_DONE)
		s = db_fail(store->db, "copying the index");
	if (st)
		sqlite3_finalize(st);
	pthread_mutex_unlock(&store->lock);
	if (s != STORE_OK)
		return s;
	chmod(dbpath, 0600);

	/* the blobs the SNAPSHOT references (read from the copy, so index and blobs agree) */
	sqlite3 *copy = NULL;
	if (sqlite3_open_v2(dbpath, &copy, SQLITE_OPEN_READONLY, NULL) != SQLITE_OK) {
		set_err("cannot reopen the copied index %s: %s", dbpath, copy ? sqlite3_errmsg(copy) : "out of memory");
		if (copy)
			sqlite3_close(copy);
		return STORE_ERR_IO;
	}
	if (sqlite3_prepare_v2(copy, REFERENCED_BLOBS, -1, &st, NULL) != SQLITE_OK) {
		s = db_fail(copy, "listing blobs to copy");
	} else {
		while (sqlite3_step(st) == SQLITE_ROW) {
			char sha[STORE_SHA256_HEX];
			col_text(st, 0, sha, sizeof(sha));
			switch (blob_copy(store->root, dest, sha, &report->bytes_copied)) {
			case COPY_OK: report->blobs_copied++; break;
			case COPY_MISSING: report->blobs_missing++; break;
			case COPY_CORRUPT: report->blobs_corrupt++; break;
			case COPY_IO:
				set_err("cannot copy blob %s into %s: %s", sha, dest, strerror(errno));
				s = STORE_ERR_IO;
				break;
			}
			if (s != STORE_OK)
				break;
		}
		sqlite3_finalize(st);
	}
	sqlite3_close(copy);
	char marked[720];
	snprintf(marked, sizeof(marked), "%s.INCOMPLETE", dbpath);
	if (s != STORE_OK) {
		rename(dbpath, marked); /* a half-copied store must not look like a backup */
		return s;
	}

	/* make the copy durable: every blob directory, then the root */
	snprintf(sub, sizeof(sub), "%s/blobs", dest);
	DIR *top = opendir(sub);
	struct dirent *e;
	while (top && (e = readdir(top))) {
		if (e->d_name[0] == '.')
			continue;
		char d2[900];
		snprintf(d2, sizeof(d2), "%s/%s", sub, e->d_name);
		fsync_dir(d2);
	}
	if (top)
		closedir(top);
	fsync_dir(sub);
	fsync_dir(dest);
	if (report->blobs_missing || report->blobs_corrupt) {
		set_err("the backup is incomplete: %llu referenced blob(s) missing, %llu damaged in the source store;"
			" its index was renamed store.db.INCOMPLETE so it cannot be mistaken for a backup",
			(unsigned long long)report->blobs_missing, (unsigned long long)report->blobs_corrupt);
		rename(dbpath, marked);
		return STORE_ERR_CORRUPT;
	}
	return STORE_OK;
}
