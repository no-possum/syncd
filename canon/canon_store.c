/* SPDX-License-Identifier: MIT */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "canon_store.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

const char *canon_status_str(canon_status_t status)
{
	switch (status) {
	case CANON_OK: return "ok";
	case CANON_ERR_ARG: return "bad argument";
	case CANON_ERR_NOT_FOUND: return "not found";
	case CANON_ERR_IO: return "i/o error";
	case CANON_ERR_NOMEM: return "out of memory";
	}
	return "unknown";
}

const char *canon_kind_dir(canon_kind_t kind)
{
	switch (kind) {
	case CANON_KIND_CONTACTS: return "contacts";
	case CANON_KIND_CALENDAR: return "calendar";
	case CANON_KIND_TASKS: return "tasks";
	}
	return "unknown";
}

const char *canon_decode_status_str(canon_decode_status_t status)
{
	switch (status) {
	case CANON_DECODE_OK: return "ok";
	case CANON_DECODE_PARTIAL: return "partial";
	case CANON_DECODE_FAILED: return "failed";
	}
	return "unknown";
}

static void sanitize(const char *in, char *out, size_t out_size)
{
	size_t n = 0;
	for (; in && *in && n + 1 < out_size; in++) {
		char c = *in;
		bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' ||
			c == '_' || c == '-';
		out[n++] = ok ? c : '_';
	}
	out[n] = '\0';
	if (n == 0 || strcmp(out, ".") == 0 || strcmp(out, "..") == 0)
		snprintf(out, out_size, "_unnamed");
}

static void one_line(const char *in, char *out, size_t out_size)
{
	size_t n = 0;
	for (; in && *in && n + 1 < out_size; in++)
		out[n++] = (*in == '\n' || *in == '\r') ? ' ' : *in;
	out[n] = '\0';
}

static bool mkdir_p(const char *path)
{
	char tmp[1024];
	if (snprintf(tmp, sizeof(tmp), "%s", path) >= (int)sizeof(tmp))
		return false;
	for (char *p = tmp + 1; *p; p++) {
		if (*p == '/') {
			*p = '\0';
			if (mkdir(tmp, 0700) != 0 && errno != EEXIST)
				return false;
			*p = '/';
		}
	}
	return mkdir(tmp, 0700) == 0 || errno == EEXIST;
}

static void fsync_dir(const char *dir)
{
	int fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (fd >= 0) {
		fsync(fd);
		close(fd);
	}
}

/* temp file + fsync + rename */
static bool write_atomic(const char *dir, const char *name, const void *data, size_t len)
{
	char path[1100], tmp[1100];
	if (snprintf(path, sizeof(path), "%s/%s", dir, name) >= (int)sizeof(path) ||
		snprintf(tmp, sizeof(tmp), "%s/.%s.tmp", dir, name) >= (int)sizeof(tmp))
		return false;
	int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	if (fd < 0)
		return false;
	const uint8_t *p = data;
	size_t done = 0;
	while (done < len) {
		ssize_t n = write(fd, p + done, len - done);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			close(fd);
			unlink(tmp);
			return false;
		}
		done += (size_t)n;
	}
	if (fsync(fd) != 0 || close(fd) != 0 || rename(tmp, path) != 0) {
		unlink(tmp);
		return false;
	}
	return true;
}

void canon_store_kind_dir(const canon_store_t *store, canon_kind_t kind, char *out, size_t out_size)
{
	char dev[128];
	sanitize(store->device, dev, sizeof(dev));
	snprintf(out, out_size, "%s/%s/%s", store->root, dev, canon_kind_dir(kind));
}

static void item_key(const canon_store_t *store, uint32_t object_id, char out[24])
{
	if (store->have_partner_id)
		snprintf(out, 24, "p%08x-%08x", store->partner_id, object_id);
	else
		snprintf(out, 24, "p---------%08x", object_id);
}

canon_status_t canon_store_open(canon_store_t *store, const char *root, const char *device, bool have_partner_id,
	uint32_t partner_id)
{
	if (!store || !root || !*root || !device || !*device)
		return CANON_ERR_ARG;
	memset(store, 0, sizeof(*store));
	if (snprintf(store->root, sizeof(store->root), "%s", root) >= (int)sizeof(store->root))
		return CANON_ERR_ARG;
	snprintf(store->device, sizeof(store->device), "%s", device);
	store->have_partner_id = have_partner_id;
	store->partner_id = partner_id;
	char dev[128], path[700];
	sanitize(device, dev, sizeof(dev));
	snprintf(path, sizeof(path), "%s/%s", store->root, dev);
	return mkdir_p(path) ? CANON_OK : CANON_ERR_IO;
}

static bool is_uuid(const char *s)
{
	if (strlen(s) != 36)
		return false;
	for (int i = 0; i < 36; i++) {
		bool dash = i == 8 || i == 13 || i == 18 || i == 23;
		char c = s[i];
		bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
		if (dash ? c != '-' : !hex)
			return false;
	}
	return true;
}

static canon_status_t load_meta(const canon_store_t *store, canon_kind_t kind, uint32_t object_id, canon_entry_t *e)
{
	char dir[900], key[24], path[1024];
	canon_store_kind_dir(store, kind, dir, sizeof(dir));
	item_key(store, object_id, key);
	snprintf(path, sizeof(path), "%s/%s.meta", dir, key);
	FILE *f = fopen(path, "r");
	if (!f)
		return errno == ENOENT ? CANON_ERR_NOT_FOUND : CANON_ERR_IO;
	memset(e, 0, sizeof(*e));
	e->kind = kind;
	bool have_uid = false, have_status = false;
	char line[700];
	while (fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\r\n")] = '\0';
		char *eq = strchr(line, '=');
		if (!eq)
			continue;
		*eq = '\0';
		const char *v = eq + 1;
		if (!strcmp(line, "uid")) {
			have_uid = is_uuid(v);
			snprintf(e->uid, sizeof(e->uid), "%s", v);
		} else if (!strcmp(line, "partner_id")) {
			if (!strncmp(v, "0x", 2)) {
				e->have_partner_id = true;
				e->partner_id = (uint32_t)strtoul(v, NULL, 16);
			}
		} else if (!strcmp(line, "source_datastore"))
			snprintf(e->source_datastore, sizeof(e->source_datastore), "%s", v);
		else if (!strcmp(line, "source_type_id"))
			e->source_type_id = (uint32_t)strtoul(v, NULL, 16);
		else if (!strcmp(line, "source_object_id"))
			e->source_object_id = (uint32_t)strtoul(v, NULL, 16);
		else if (!strcmp(line, "raw_sha256"))
			snprintf(e->raw_sha256, sizeof(e->raw_sha256), "%s", v);
		else if (!strcmp(line, "media_type"))
			snprintf(e->media_type, sizeof(e->media_type), "%s", v);
		else if (!strcmp(line, "body_file")) {
			if (!strchr(v, '/') && strlen(v) < sizeof(e->body_file))
				snprintf(e->body_file, sizeof(e->body_file), "%s", v);
		} else if (!strcmp(line, "length"))
			e->length = strtoull(v, NULL, 10);
		else if (!strcmp(line, "summary"))
			snprintf(e->summary, sizeof(e->summary), "%s", v);
		else if (!strcmp(line, "decoder_version"))
			e->decoder_version = (uint32_t)strtoul(v, NULL, 10);
		else if (!strcmp(line, "decode_status")) {
			have_status = true;
			if (!strcmp(v, "ok"))
				e->status = CANON_DECODE_OK;
			else if (!strcmp(v, "partial"))
				e->status = CANON_DECODE_PARTIAL;
			else if (!strcmp(v, "failed"))
				e->status = CANON_DECODE_FAILED;
			else
				have_status = false;
		} else if (!strcmp(line, "updated_at_unix"))
			e->updated_at = (time_t)strtoll(v, NULL, 10);
	}
	fclose(f);
	if (!have_uid || !have_status || e->source_object_id != object_id)
		return CANON_ERR_IO;
	return CANON_OK;
}

static bool random_uuid(char uid[CANON_UID_SIZE])
{
	uint8_t b[16];
	int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return false;
	size_t got = 0;
	while (got < sizeof(b)) {
		ssize_t n = read(fd, b + got, sizeof(b) - got);
		if (n <= 0) {
			if (n < 0 && errno == EINTR)
				continue;
			close(fd);
			return false;
		}
		got += (size_t)n;
	}
	close(fd);
	b[6] = (uint8_t)((b[6] & 0x0f) | 0x40); /* version 4 */
	b[8] = (uint8_t)((b[8] & 0x3f) | 0x80); /* RFC 4122 variant */
	snprintf(uid, CANON_UID_SIZE, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x", b[0], b[1], b[2],
		b[3], b[4], b[5], b[6], b[7], b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
	return true;
}

canon_status_t canon_store_uid_for(const canon_store_t *store, canon_kind_t kind, uint32_t object_id,
	char uid[CANON_UID_SIZE])
{
	if (!store || !uid)
		return CANON_ERR_ARG;
	canon_entry_t e;
	canon_status_t st = load_meta(store, kind, object_id, &e);
	if (st == CANON_OK) {
		snprintf(uid, CANON_UID_SIZE, "%s", e.uid);
		return CANON_OK;
	}
	/* no item yet, or an unreadable record that the next put will replace */
	return random_uuid(uid) ? CANON_OK : CANON_ERR_IO;
}

canon_status_t canon_store_put(canon_store_t *store, const canon_item_t *item, canon_entry_t *out, bool *changed)
{
	if (!store || !item || !item->uid || !is_uuid(item->uid) || !item->source_datastore || !item->raw_sha256 ||
		(item->status != CANON_DECODE_FAILED && (!item->body || !item->extension || !item->media_type)))
		return CANON_ERR_ARG;
	char dir[900], key[24];
	canon_store_kind_dir(store, item->kind, dir, sizeof(dir));
	item_key(store, item->source_object_id, key);
	if (!mkdir_p(dir))
		return CANON_ERR_IO;

	canon_entry_t prev;
	bool have_prev = load_meta(store, item->kind, item->source_object_id, &prev) == CANON_OK;
	if (have_prev && !strcmp(prev.uid, item->uid) && !strcmp(prev.raw_sha256, item->raw_sha256) &&
		prev.decoder_version == item->decoder_version && prev.status == item->status) {
		char body_path[1100];
		snprintf(body_path, sizeof(body_path), "%s/%s", dir, prev.body_file);
		if (!prev.body_file[0] || access(body_path, R_OK) == 0) {
			store->items_unchanged++;
			if (changed)
				*changed = false;
			if (out)
				*out = prev;
			return CANON_OK;
		}
	}

	canon_entry_t e;
	memset(&e, 0, sizeof(e));
	snprintf(e.uid, sizeof(e.uid), "%s", item->uid);
	e.kind = item->kind;
	e.have_partner_id = store->have_partner_id;
	e.partner_id = store->partner_id;
	one_line(item->source_datastore, e.source_datastore, sizeof(e.source_datastore));
	e.source_type_id = item->source_type_id;
	e.source_object_id = item->source_object_id;
	one_line(item->raw_sha256, e.raw_sha256, sizeof(e.raw_sha256));
	one_line(item->media_type ? item->media_type : "", e.media_type, sizeof(e.media_type));
	one_line(item->summary ? item->summary : "", e.summary, sizeof(e.summary));
	e.decoder_version = item->decoder_version;
	e.status = item->status;
	e.updated_at = time(NULL);

	bool has_body = item->status != CANON_DECODE_FAILED;
	if (has_body) {
		char ext[8];
		sanitize(item->extension, ext, sizeof(ext));
		snprintf(e.body_file, sizeof(e.body_file), "%s.%s", key, ext);
		e.length = item->length;
		if (!write_atomic(dir, e.body_file, item->body, item->length))
			return CANON_ERR_IO;
	}
	char notes_name[40];
	snprintf(notes_name, sizeof(notes_name), "%s.notes", key);
	if (item->notes && *item->notes) {
		if (!write_atomic(dir, notes_name, item->notes, strlen(item->notes)))
			return CANON_ERR_IO;
	} else {
		char p[1100];
		snprintf(p, sizeof(p), "%s/%s", dir, notes_name);
		unlink(p);
	}

	char text[2048], partner[24] = "unknown", stamp[32] = "", meta_name[40];
	if (e.have_partner_id)
		snprintf(partner, sizeof(partner), "0x%08x", e.partner_id);
	struct tm tmv;
	if (gmtime_r(&e.updated_at, &tmv))
		strftime(stamp, sizeof(stamp), "%Y-%m-%dT%H:%M:%SZ", &tmv);
	char device[128];
	one_line(store->device, device, sizeof(device));
	int n = snprintf(text, sizeof(text),
		"format=syncd-canon-provisional-1\n"
		"uid=%s\n"
		"kind=%s\n"
		"device=%s\n"
		"partner_id=%s\n"
		"source_datastore=%s\n"
		"source_type_id=0x%08x\n"
		"source_object_id=0x%08x\n"
		"raw_sha256=%s\n"
		"media_type=%s\n"
		"body_file=%s\n"
		"length=%" PRIu64 "\n"
		"summary=%s\n"
		"decoder_version=%u\n"
		"decode_status=%s\n"
		"updated_at=%s\n"
		"updated_at_unix=%lld\n",
		e.uid, canon_kind_dir(e.kind), device, partner, e.source_datastore, e.source_type_id, e.source_object_id,
		e.raw_sha256, e.media_type, e.body_file, e.length, e.summary, e.decoder_version,
		canon_decode_status_str(e.status), stamp, (long long)e.updated_at);
	snprintf(meta_name, sizeof(meta_name), "%s.meta", key);
	if (n < 0 || n >= (int)sizeof(text) || !write_atomic(dir, meta_name, text, (size_t)n))
		return CANON_ERR_IO;
	fsync_dir(dir);

	/* a body left over from an earlier, different decode of this object */
	if (have_prev && prev.body_file[0] && strcmp(prev.body_file, e.body_file) != 0) {
		char p[1100];
		snprintf(p, sizeof(p), "%s/%s", dir, prev.body_file);
		unlink(p);
	}
	store->items_written++;
	if (changed)
		*changed = true;
	if (out)
		*out = e;
	return CANON_OK;
}

canon_status_t canon_store_get(const canon_store_t *store, canon_kind_t kind, uint32_t object_id, canon_entry_t *out,
	char **body, size_t *length)
{
	if (!store)
		return CANON_ERR_ARG;
	canon_entry_t e;
	canon_status_t st = load_meta(store, kind, object_id, &e);
	if (out)
		*out = e;
	if (st != CANON_OK)
		return st;
	if (body)
		*body = NULL;
	if (length)
		*length = 0;
	if (!body || !e.body_file[0])
		return CANON_OK;
	char dir[900], path[1100];
	canon_store_kind_dir(store, kind, dir, sizeof(dir));
	snprintf(path, sizeof(path), "%s/%s", dir, e.body_file);
	FILE *f = fopen(path, "rb");
	if (!f)
		return CANON_ERR_IO;
	struct stat sb;
	if (fstat(fileno(f), &sb) != 0 || (uint64_t)sb.st_size != e.length) {
		fclose(f);
		return CANON_ERR_IO;
	}
	char *buf = malloc((size_t)e.length + 1);
	if (!buf) {
		fclose(f);
		return CANON_ERR_NOMEM;
	}
	size_t got = fread(buf, 1, (size_t)e.length, f);
	fclose(f);
	if (got != e.length) {
		free(buf);
		return CANON_ERR_IO;
	}
	buf[got] = '\0';
	*body = buf;
	if (length)
		*length = got;
	return CANON_OK;
}
