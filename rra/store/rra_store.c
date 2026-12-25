/* SPDX-License-Identifier: MIT */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "rra_store.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

int rra_store_fault_stage = 0;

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
	/* never "", "." or "..": those would escape or collapse the layout */
	if (n == 0 || strcmp(out, ".") == 0 || strcmp(out, "..") == 0)
		snprintf(out, out_size, "_unnamed");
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

void rra_store_datastore_dir(const rra_store_t *store, const char *datastore, char *out, size_t out_size)
{
	char dev[128], ds[128];
	sanitize(store->device, dev, sizeof(dev));
	sanitize(datastore, ds, sizeof(ds));
	snprintf(out, out_size, "%s/%s/%s", store->root, dev, ds);
}

rra_status_t rra_store_open(rra_store_t *store, const char *root, const char *device, bool have_partner_id,
	uint32_t partner_id)
{
	if (!store || !root || !*root || !device || !*device)
		return RRA_ERR_ARG;
	memset(store, 0, sizeof(*store));
	if (snprintf(store->root, sizeof(store->root), "%s", root) >= (int)sizeof(store->root))
		return RRA_ERR_ARG;
	snprintf(store->device, sizeof(store->device), "%s", device);
	store->have_partner_id = have_partner_id;
	store->partner_id = partner_id;

	char dev[128], path[700];
	sanitize(device, dev, sizeof(dev));
	snprintf(path, sizeof(path), "%s/%s", store->root, dev);
	return mkdir_p(path) ? RRA_OK : RRA_ERR_STORE;
}

/* Writes `len` bytes to a new file `path` (0600, must not exist), fsyncs, closes. */
static bool write_new_file(const char *path, const void *data, size_t len)
{
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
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
			unlink(path);
			return false;
		}
		done += (size_t)n;
	}
	if (fsync(fd) != 0) {
		close(fd);
		unlink(path);
		return false;
	}
	return close(fd) == 0;
}

static void one_line(const char *in, char *out, size_t out_size)
{
	size_t n = 0;
	for (; in && *in && n + 1 < out_size; in++)
		out[n++] = (*in == '\n' || *in == '\r') ? ' ' : *in;
	out[n] = '\0';
}

rra_status_t rra_store_put(rra_store_t *store, const char *datastore, uint32_t type_id, uint32_t object_id,
	uint32_t flags, const uint8_t *payload, size_t length, time_t captured_at, rra_store_entry_t *out)
{
	if (!store || !datastore || (length && !payload))
		return RRA_ERR_ARG;
	char dir[900];
	rra_store_datastore_dir(store, datastore, dir, sizeof(dir));
	if (!mkdir_p(dir))
		return RRA_ERR_STORE;

	rra_store_entry_t e;
	memset(&e, 0, sizeof(e));
	one_line(store->device, e.device, sizeof(e.device));
	one_line(datastore, e.datastore, sizeof(e.datastore));
	e.have_partner_id = store->have_partner_id;
	e.partner_id = store->partner_id;
	e.type_id = type_id;
	e.object_id = object_id;
	e.flags = flags;
	e.length = length;
	e.captured_at = captured_at ? captured_at : time(NULL);
	rra_sha256_hex(payload, length, e.sha256);
	snprintf(e.payload_file, sizeof(e.payload_file), "%08x-%.16s.bin", object_id, e.sha256);

	char bin_path[1024], bin_tmp[1024], meta_path[1024], meta_tmp[1024];
	snprintf(bin_path, sizeof(bin_path), "%s/%s", dir, e.payload_file);
	snprintf(bin_tmp, sizeof(bin_tmp), "%s/.%08x.bin.tmp", dir, object_id);
	snprintf(meta_path, sizeof(meta_path), "%s/%08x.meta", dir, object_id);
	snprintf(meta_tmp, sizeof(meta_tmp), "%s/.%08x.meta.tmp", dir, object_id);

	/* What the previous capture of this object (if any) pointed at. */
	char old_payload[64] = "";
	rra_store_entry_t previous;
	if (rra_store_verify(store, datastore, object_id, &previous) != RRA_ERR_NOT_FOUND)
		snprintf(old_payload, sizeof(old_payload), "%s", previous.payload_file);

	/* 1. payload */
	if (!write_new_file(bin_tmp, payload, length))
		return RRA_ERR_STORE;
	if (rra_store_fault_stage == 1)
		return RRA_ERR_STORE;
	if (rename(bin_tmp, bin_path) != 0) {
		unlink(bin_tmp);
		return RRA_ERR_STORE;
	}
	fsync_dir(dir);
	if (rra_store_fault_stage == 2)
		return RRA_ERR_STORE;

	/* 2. metadata (the commit) */
	char text[1024], stamp[32] = "", partner[24] = "unknown";
	if (e.have_partner_id)
		snprintf(partner, sizeof(partner), "0x%08x", e.partner_id);
	struct tm tmv;
	if (gmtime_r(&e.captured_at, &tmv))
		strftime(stamp, sizeof(stamp), "%Y-%m-%dT%H:%M:%SZ", &tmv);
	int n = snprintf(text, sizeof(text),
		"format=rra-raw-object-1\n"
		"device=%s\n"
		"partner_id=%s\n"
		"datastore=%s\n"
		"type_id=0x%08x\n"
		"object_id=0x%08x\n"
		"flags=0x%08x\n"
		"length=%" PRIu64 "\n"
		"sha256=%s\n"
		"captured_at=%s\n"
		"captured_at_unix=%lld\n"
		"payload_file=%s\n",
		e.device, partner, e.datastore, e.type_id, e.object_id, e.flags,
		e.length, e.sha256, stamp, (long long)e.captured_at, e.payload_file);
	if (n < 0 || n >= (int)sizeof(text) || !write_new_file(meta_tmp, text, (size_t)n))
		return RRA_ERR_STORE;
	if (rra_store_fault_stage == 3)
		return RRA_ERR_STORE;
	if (rename(meta_tmp, meta_path) != 0) {
		unlink(meta_tmp);
		return RRA_ERR_STORE;
	}
	fsync_dir(dir);

	/* 3. the superseded payload, now unreferenced */
	if (old_payload[0] && strcmp(old_payload, e.payload_file) != 0 && !strchr(old_payload, '/')) {
		char old_path[1024];
		snprintf(old_path, sizeof(old_path), "%s/%s", dir, old_payload);
		unlink(old_path);
	}
	store->objects_written++;
	store->bytes_written += length;
	if (out)
		*out = e;
	return RRA_OK;
}

static rra_status_t load_meta(const char *dir, uint32_t object_id, rra_store_entry_t *e)
{
	char path[1024];
	snprintf(path, sizeof(path), "%s/%08x.meta", dir, object_id);
	FILE *f = fopen(path, "r");
	if (!f)
		return errno == ENOENT ? RRA_ERR_NOT_FOUND : RRA_ERR_STORE;
	memset(e, 0, sizeof(*e));
	bool have_len = false, have_sha = false, have_file = false, have_id = false;
	char line[512];
	while (fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\r\n")] = '\0';
		char *eq = strchr(line, '=');
		if (!eq)
			continue;
		*eq = '\0';
		const char *v = eq + 1;
		if (strcmp(line, "device") == 0)
			snprintf(e->device, sizeof(e->device), "%s", v);
		else if (strcmp(line, "datastore") == 0)
			snprintf(e->datastore, sizeof(e->datastore), "%s", v);
		else if (strcmp(line, "partner_id") == 0) {
			if (strncmp(v, "0x", 2) == 0) {
				e->have_partner_id = true;
				e->partner_id = (uint32_t)strtoul(v, NULL, 16);
			}
		} else if (strcmp(line, "type_id") == 0)
			e->type_id = (uint32_t)strtoul(v, NULL, 16);
		else if (strcmp(line, "object_id") == 0) {
			e->object_id = (uint32_t)strtoul(v, NULL, 16);
			have_id = true;
		} else if (strcmp(line, "flags") == 0)
			e->flags = (uint32_t)strtoul(v, NULL, 16);
		else if (strcmp(line, "length") == 0) {
			e->length = strtoull(v, NULL, 10);
			have_len = true;
		} else if (strcmp(line, "sha256") == 0) {
			have_sha = strlen(v) == 64;
			snprintf(e->sha256, sizeof(e->sha256), "%s", v);
		} else if (strcmp(line, "captured_at_unix") == 0)
			e->captured_at = (time_t)strtoll(v, NULL, 10);
		else if (strcmp(line, "payload_file") == 0) {
			have_file = *v && !strchr(v, '/') && strlen(v) < sizeof(e->payload_file);
			snprintf(e->payload_file, sizeof(e->payload_file), "%s", v);
		}
	}
	fclose(f);
	if (!have_len || !have_sha || !have_file || !have_id || e->object_id != object_id)
		return RRA_ERR_STORE;
	return RRA_OK;
}

rra_status_t rra_store_read(const rra_store_t *store, const char *datastore, uint32_t object_id, uint8_t **payload,
	size_t *length, rra_store_entry_t *out)
{
	if (!store || !datastore)
		return RRA_ERR_ARG;
	char dir[900];
	rra_store_datastore_dir(store, datastore, dir, sizeof(dir));
	rra_store_entry_t e;
	memset(&e, 0, sizeof(e));
	rra_status_t st = load_meta(dir, object_id, &e);
	if (out)
		*out = e;
	if (st != RRA_OK)
		return st;

	char path[1024];
	snprintf(path, sizeof(path), "%s/%s", dir, e.payload_file);
	FILE *f = fopen(path, "rb");
	if (!f)
		return RRA_ERR_STORE;
	struct stat sb;
	if (fstat(fileno(f), &sb) != 0 || (uint64_t)sb.st_size != e.length) {
		fclose(f);
		return RRA_ERR_STORE;
	}
	uint8_t *buf = malloc(e.length ? (size_t)e.length : 1);
	if (!buf) {
		fclose(f);
		return RRA_ERR_NOMEM;
	}
	size_t got = fread(buf, 1, (size_t)e.length, f);
	fclose(f);
	char hex[RRA_SHA256_HEX_SIZE];
	rra_sha256_hex(buf, got, hex);
	if (got != e.length || strcmp(hex, e.sha256) != 0) {
		free(buf);
		return RRA_ERR_STORE;
	}
	if (payload) {
		*payload = buf;
		if (length)
			*length = got;
	} else {
		free(buf);
	}
	return RRA_OK;
}

rra_status_t rra_store_verify(const rra_store_t *store, const char *datastore, uint32_t object_id,
	rra_store_entry_t *out)
{
	return rra_store_read(store, datastore, object_id, NULL, NULL, out);
}

rra_status_t rra_store_sink(void *ctx, const rra_object_t *object)
{
	rra_store_t *store = ctx;
	const char *name = object->type->name1[0] ? object->type->name1 : object->type->name2;
	rra_status_t st = rra_store_put(store, name, object->type->id, object->object_id, object->flags, object->payload,
		object->length, 0, NULL);
	if (st != RRA_OK)
		return st;
	/* "Verify the payload digest" (brief phase F): read back what was written. */
	return rra_store_verify(store, name, object->object_id, NULL);
}
