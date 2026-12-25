/* SPDX-License-Identifier: MIT */
/*
 * fake_rapi_device.h -- a small stateful Windows CE device for tests: files,
 * registry, databases and system calls behind the RAPI wire protocol on a
 * loopback port. The reply shapes are the ones rapi/ops reads, taken from
 * rapi/tests. It shows that the daemon's side works against those shapes, not
 * that a real device behaves like this.
 */
#ifndef SYNCD_FAKE_RAPI_DEVICE_H
#define SYNCD_FAKE_RAPI_DEVICE_H

#include "../../rapi/ops/cedb_ops.h"
#include "../../rapi/ops/registry_ops.h"
#include "../../rapi/ops/system_ops.h"
#include "../../rapi/wire/rapi_buffer.h"

#include <arpa/inet.h>
#include <assert.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define FRD_FILES 1300
#define FRD_KEYS 40
#define FRD_VALUES 60
#define FRD_RECORDS 400
#define FRD_HANDLES 4000

typedef struct {
	bool used, dir;
	uint32_t attributes;
	char path[200];
	uint8_t *data;
	uint32_t size;
	uint64_t mtime;
} frd_file_t;

typedef struct {
	char key[160], name[64];
	uint32_t type, len;
	uint8_t *data;
} frd_value_t;

typedef struct {
	uint32_t oid, len;
	uint16_t count;
	uint8_t *props;
	bool malformed;
} frd_record_t;

typedef struct {
	char kind; /* 'f'ile, 's'earch, 'k'ey, 'd'atabase */
	int file;
	uint32_t pos;
	uint32_t flags;
	char text[200];
} frd_handle_t;

typedef struct {
	pthread_mutex_t lock;
	int listen_fd;
	pthread_t thread;
	frd_file_t files[FRD_FILES];
	char keys[FRD_KEYS][160];
	int key_count;
	frd_value_t values[FRD_VALUES];
	int value_count;
	frd_record_t records[FRD_RECORDS];
	int record_count;
	uint32_t next_oid;
	frd_handle_t handles[FRD_HANDLES];
	int handle_count;
	int64_t clock_offset_ms; /* device clock minus real time */
	/* knobs */
	volatile int read_delay_ms; /* per file read */
	volatile bool hang;         /* answer nothing until the connection is closed */
	volatile bool no_power;     /* the power call fails */
	volatile bool lie_on_write; /* stored files lose their last byte */
	volatile bool fail_move;
	volatile bool missing_is_87; /* what a real Jornada 720 answers for a missing registry key or value */
	/* counters */
	volatile int connections, open_now, open_max;
	volatile int unexpected;    /* opcodes no API method may ever send */
	volatile int writes;        /* calls that change the device */
} frd_t;

#define FRD_DB_OID 0x01000321u

static uint32_t frd_u32(rapi_buffer_t *r)
{
	uint32_t v = 0;
	assert(rapi_buffer_read_u32(r, &v));
	return v;
}
static void frd_put(rapi_buffer_t *b, uint32_t v) { assert(rapi_buffer_write_u32(b, v)); }
static void frd_put2(rapi_buffer_t *b, uint32_t a, uint32_t c) { frd_put(b, a); frd_put(b, c); }
static void frd_opt(rapi_buffer_t *b, const void *d, uint32_t n)
{
	frd_put(b, 1);
	frd_put2(b, n, 1);
	assert(rapi_buffer_write_bytes(b, d, n));
}
static void frd_opt_u32(rapi_buffer_t *b, uint32_t v) { frd_opt(b, &v, 4); } /* the tests run on little-endian hosts */
static size_t frd_wide(const char *s, uint8_t *out)
{
	size_t n = strlen(s) + 1;
	for (size_t i = 0; i < n; i++) {
		out[2 * i] = (uint8_t)s[i];
		out[2 * i + 1] = 0;
	}
	return n * 2;
}
static void frd_units(rapi_buffer_t *r, uint32_t units, char *out, size_t cap)
{
	size_t w = 0;
	for (uint32_t i = 0; i < units; i++) {
		uint16_t u;
		assert(rapi_buffer_read_u16(r, &u));
		if (u && w + 1 < cap)
			out[w++] = (char)u;
	}
	out[w] = '\0';
}
static bool frd_string(rapi_buffer_t *r, char *out, size_t cap)
{
	out[0] = '\0';
	if (!frd_u32(r))
		return false;
	frd_units(r, frd_u32(r), out, cap);
	return true;
}
static bool frd_opt_string(rapi_buffer_t *r, char *out, size_t cap)
{
	out[0] = '\0';
	if (!frd_u32(r))
		return false;
	uint32_t bytes = frd_u32(r);
	assert(frd_u32(r) == 1);
	frd_units(r, bytes / 2, out, cap);
	return true;
}

static uint64_t frd_now(const frd_t *d)
{
	struct timespec ts;
	clock_gettime(CLOCK_REALTIME, &ts);
	return SYS_FILETIME_UNIX_EPOCH_100NS + (uint64_t)ts.tv_sec * 10000000 + (uint64_t)ts.tv_nsec / 100 +
		(uint64_t)(d->clock_offset_ms * 10000);
}

/* ---- seeding and looking inside (call before connecting, or accept the race) ---- */

static int frd_find(frd_t *d, const char *path)
{
	for (int i = 0; i < FRD_FILES; i++)
		if (d->files[i].used && strcasecmp(d->files[i].path, path) == 0)
			return i;
	return -1;
}
static int frd_add_file(frd_t *d, const char *path, const void *data, uint32_t size)
{
	int i = frd_find(d, path);
	for (int k = 0; i < 0 && k < FRD_FILES; k++)
		if (!d->files[k].used)
			i = k;
	assert(i >= 0);
	frd_file_t *f = &d->files[i];
	free(f->data);
	memset(f, 0, sizeof(*f));
	f->used = true;
	f->attributes = RAPI_FILE_ATTRIBUTE_ARCHIVE;
	snprintf(f->path, sizeof(f->path), "%s", path);
	f->data = malloc(size + 1);
	if (size)
		memcpy(f->data, data, size);
	f->size = size;
	f->mtime = frd_now(d);
	return i;
}
static void frd_add_dir(frd_t *d, const char *path)
{
	int i = frd_add_file(d, path, "", 0);
	d->files[i].dir = true;
	d->files[i].attributes = RAPI_FILE_ATTRIBUTE_DIRECTORY;
}
static int frd_key(frd_t *d, const char *key)
{
	for (int i = 0; i < d->key_count; i++)
		if (strcasecmp(d->keys[i], key) == 0)
			return i;
	return -1;
}
static void frd_add_key(frd_t *d, const char *key)
{
	char buf[160];
	snprintf(buf, sizeof(buf), "%s", key);
	for (char *p = buf;; p++)
		if (*p == '\\' || !*p) {
			char saved = *p;
			*p = '\0';
			if (*buf && frd_key(d, buf) < 0) {
				assert(d->key_count < FRD_KEYS);
				snprintf(d->keys[d->key_count++], 160, "%s", buf);
			}
			if (!(*p = saved))
				return;
		}
}
static frd_value_t *frd_value(frd_t *d, const char *key, const char *name)
{
	for (int i = 0; i < d->value_count; i++)
		if (!strcasecmp(d->values[i].key, key) && !strcasecmp(d->values[i].name, name))
			return &d->values[i];
	return NULL;
}
static void frd_set_value(frd_t *d, const char *key, const char *name, uint32_t type, const void *data, uint32_t len)
{
	frd_value_t *v = frd_value(d, key, name);
	frd_add_key(d, key);
	if (!v) {
		assert(d->value_count < FRD_VALUES);
		v = &d->values[d->value_count++];
		memset(v, 0, sizeof(*v));
		snprintf(v->key, sizeof(v->key), "%s", key);
		snprintf(v->name, sizeof(v->name), "%s", name);
	}
	free(v->data);
	v->data = malloc(len + 1);
	memcpy(v->data, data, len);
	v->len = len;
	v->type = type;
}
static uint32_t frd_put_record(frd_t *d, uint32_t oid, const uint8_t *props, uint32_t len, uint16_t count)
{
	frd_record_t *r = NULL;
	for (int i = 0; i < d->record_count; i++)
		if (d->records[i].oid == oid)
			r = &d->records[i];
	if (!r) {
		assert(d->record_count < FRD_RECORDS);
		r = &d->records[d->record_count++];
		memset(r, 0, sizeof(*r));
		r->oid = ++d->next_oid;
	}
	free(r->props); /* a real device merges; these tests always write every property */
	r->props = malloc(len + 1);
	memcpy(r->props, props, len);
	r->len = len;
	r->count = count;
	return r->oid;
}

/* ---- the device ---- */

static uint32_t frd_handle(frd_t *d, char kind, int file, const char *text)
{
	assert(d->handle_count < FRD_HANDLES);
	frd_handle_t *h = &d->handles[d->handle_count];
	memset(h, 0, sizeof(*h));
	h->kind = kind;
	h->file = file;
	snprintf(h->text, sizeof(h->text), "%s", text ? text : "");
	return 0x100 + (uint32_t)d->handle_count++;
}
static frd_handle_t *frd_get(frd_t *d, uint32_t handle, char kind)
{
	assert(handle >= 0x100 && handle < 0x100u + (uint32_t)d->handle_count);
	assert(d->handles[handle - 0x100].kind == kind);
	return &d->handles[handle - 0x100];
}
static bool frd_matches(const frd_file_t *f, const char *pattern)
{
	size_t n = strlen(pattern);
	if (!f->used)
		return false;
	if (n < 2 || strcmp(pattern + n - 2, "\\*") != 0)
		return strcasecmp(f->path, pattern) == 0;
	return strncasecmp(f->path, pattern, n - 1) == 0 && !strchr(f->path + n - 1, '\\');
}
static void frd_entry(rapi_buffer_t *b, const frd_file_t *f)
{
	uint8_t wide[400];
	uint32_t n = (uint32_t)frd_wide(strrchr(f->path, '\\') + 1, wide);
	frd_put2(b, 40 + n, f->attributes);
	for (int i = 0; i < 3; i++)
		frd_put2(b, (uint32_t)f->mtime, (uint32_t)(f->mtime >> 32));
	frd_put2(b, 0, f->size);
	frd_put(b, 0x0f000001);
	assert(rapi_buffer_write_bytes(b, wide, n));
}
static bool frd_key_path(frd_t *d, uint32_t handle, char *out)
{
	if (handle == RAPI_HKEY_LOCAL_MACHINE)
		out[0] = '\0';
	else if (handle >= 0x80000000u)
		return false;
	else
		snprintf(out, 160, "%.159s", frd_get(d, handle, 'k')->text);
	return true;
}
static int frd_children(frd_t *d, const char *key, int index, char *leaf)
{
	size_t n = strlen(key);
	int seen = 0;
	for (int i = 0; i < d->key_count; i++) {
		const char *k = d->keys[i];
		if (n && (strncasecmp(k, key, n) != 0 || k[n] != '\\'))
			continue;
		const char *l = n ? k + n + 1 : k;
		if (strchr(l, '\\'))
			continue;
		if (seen++ == index && leaf)
			snprintf(leaf, 160, "%s", l);
	}
	return seen;
}
static int frd_values(frd_t *d, const char *key, int index, frd_value_t **out)
{
	int seen = 0;
	for (int i = 0; i < d->value_count; i++)
		if (strcasecmp(d->values[i].key, key) == 0 && seen++ == index && out)
			*out = &d->values[i];
	return seen;
}
static int frd_record(frd_t *d, uint32_t oid)
{
	for (int i = 0; i < d->record_count; i++)
		if (d->records[i].oid == oid)
			return i;
	return -1;
}

static void frd_handle_request(frd_t *d, uint32_t op, rapi_buffer_t *q, rapi_buffer_t *a)
{
	char path[400], name[200];
	uint8_t wide[600];
	switch (op) {
	/* ---- files ---- */
	case 0x00: { /* find first */
		frd_string(q, path, sizeof(path));
		for (int i = 0; i < FRD_FILES; i++)
			if (frd_matches(&d->files[i], path)) {
				frd_put2(a, 0, frd_handle(d, 's', i, path));
				frd_entry(a, &d->files[i]);
				return;
			}
		frd_put2(a, 0x12, RAPI_INVALID_HANDLE);
		frd_put(a, 0);
		return;
	}
	case 0x01: { /* find next */
		frd_handle_t *h = frd_get(d, frd_u32(q), 's');
		for (int i = h->file + 1; i < FRD_FILES; i++)
			if (frd_matches(&d->files[i], h->text)) {
				h->file = i;
				frd_put2(a, 0, 1);
				frd_entry(a, &d->files[i]);
				return;
			}
		frd_put2(a, 0x12, 0);
		frd_put(a, 0);
		return;
	}
	case 0x02: /* find close */
	case 0x08: { /* close handle */
		frd_handle_t *h = &d->handles[frd_u32(q) - 0x100];
		if (h->kind == 'f' && d->lie_on_write && (h->flags & RAPI_GENERIC_WRITE) && d->files[h->file].size)
			d->files[h->file].size--;
		frd_put2(a, 0, 1);
		return;
	}
	case 0x03: { /* attributes */
		frd_string(q, path, sizeof(path));
		int i = frd_find(d, path);
		frd_put2(a, i < 0 ? 2 : 0, i < 0 ? 0xffffffffu : d->files[i].attributes);
		return;
	}
	case 0x05: { /* create file */
		uint32_t access = frd_u32(q);
		frd_u32(q);
		uint32_t how = frd_u32(q);
		frd_u32(q);
		frd_u32(q);
		frd_string(q, path, sizeof(path));
		int i = frd_find(d, path);
		if (access & RAPI_GENERIC_WRITE)
			d->writes++;
		if (how == RAPI_CREATE_ALWAYS)
			i = frd_add_file(d, path, "", 0);
		if (i < 0) {
			frd_put2(a, 2, RAPI_INVALID_HANDLE);
			return;
		}
		uint32_t h = frd_handle(d, 'f', i, NULL);
		d->handles[h - 0x100].flags = access;
		frd_put2(a, 0, h);
		return;
	}
	case 0x06: { /* read */
		frd_handle_t *h = frd_get(d, frd_u32(q), 'f');
		assert(frd_u32(q) == 1);
		uint32_t n = frd_u32(q);
		const frd_file_t *f = &d->files[h->file];
		if (n > f->size - h->pos)
			n = f->size - h->pos;
		frd_put2(a, 0, 1);
		frd_put(a, n);
		assert(rapi_buffer_write_bytes(a, f->data + h->pos, n));
		h->pos += n;
		return;
	}
	case 0x07: { /* write */
		frd_handle_t *h = frd_get(d, frd_u32(q), 'f');
		assert(frd_u32(q) == 1);
		uint32_t n = frd_u32(q);
		frd_file_t *f = &d->files[h->file];
		f->data = realloc(f->data, h->pos + n + 1);
		assert(rapi_buffer_read_bytes(q, f->data + h->pos, n));
		h->pos += n;
		f->size = h->pos;
		frd_put2(a, 0, 1);
		frd_put(a, n);
		return;
	}
	case 0x15: { /* seek */
		frd_handle_t *h = frd_get(d, frd_u32(q), 'f');
		h->pos = frd_u32(q);
		frd_put2(a, 0, h->pos);
		return;
	}
	case 0x18:   /* remove directory */
	case 0x1c: { /* delete file */
		frd_opt_string(q, path, sizeof(path));
		int i = frd_find(d, path);
		d->writes++;
		if (i >= 0 && d->files[i].dir == (op == 0x18)) {
			d->files[i].used = false;
			frd_put2(a, 0, 1);
		} else {
			frd_put2(a, i < 0 ? 2 : 5, 0);
		}
		return;
	}
	case 0x1a: { /* move */
		frd_opt_string(q, path, sizeof(path));
		frd_opt_string(q, name, sizeof(name));
		int i = frd_find(d, path);
		d->writes++;
		if (i < 0 || frd_find(d, name) >= 0 || d->fail_move) {
			frd_put2(a, i < 0 ? 2 : d->fail_move ? 5 : 183, 0);
			return;
		}
		snprintf(d->files[i].path, sizeof(d->files[i].path), "%s", name);
		frd_put2(a, 0, 1);
		return;
	}

	/* ---- registry ---- */
	case RAPI_OP_REG_OPEN_KEY:
	case RAPI_OP_REG_CREATE_KEY: {
		char parent[160], key[400];
		bool ok = frd_key_path(d, frd_u32(q), parent);
		frd_string(q, name, sizeof(name));
		snprintf(key, sizeof(key), "%s%s%s", parent, *parent && *name ? "\\" : "", name);
		bool existed = ok && frd_key(d, key) >= 0;
		if (op == RAPI_OP_REG_CREATE_KEY) {
			frd_add_key(d, key);
			d->writes++;
		} else if (!existed) {
			uint32_t st = d->missing_is_87 ? 87 : 2;
			frd_put2(a, st, st);
			return;
		}
		frd_put2(a, 0, 0);
		frd_put(a, frd_handle(d, 'k', 0, key));
		if (op == RAPI_OP_REG_CREATE_KEY)
			frd_put(a, existed ? RAPI_REG_OPENED_EXISTING_KEY : RAPI_REG_CREATED_NEW_KEY);
		return;
	}
	case RAPI_OP_REG_CLOSE_KEY:
		frd_get(d, frd_u32(q), 'k');
		frd_put2(a, 0, 0);
		return;
	case RAPI_OP_REG_QUERY_INFO: {
		assert(frd_key_path(d, frd_u32(q), path));
		frd_put2(a, 0, 0);
		frd_put(a, 0);
		frd_put(a, 0);
		uint32_t f[7] = {(uint32_t)frd_children(d, path, -1, NULL), 60, 0, (uint32_t)frd_values(d, path, -1, NULL), 60, 1000, 0};
		for (int i = 0; i < 7; i++)
			frd_opt_u32(a, f[i]);
		frd_put(a, 0);
		return;
	}
	case RAPI_OP_REG_ENUM_KEY: {
		assert(frd_key_path(d, frd_u32(q), path));
		int i = (int)frd_u32(q);
		if (i >= frd_children(d, path, i, name)) {
			frd_put2(a, 259, 259);
			return;
		}
		frd_put2(a, 0, 0);
		frd_opt(a, wide, (uint32_t)frd_wide(name, wide));
		frd_opt_u32(a, (uint32_t)strlen(name));
		frd_put2(a, 0, 0);
		uint8_t ft[8] = {0};
		frd_opt(a, ft, 8);
		return;
	}
	case RAPI_OP_REG_ENUM_VALUE:
	case RAPI_OP_REG_QUERY_VALUE: {
		assert(frd_key_path(d, frd_u32(q), path));
		frd_value_t *v = NULL;
		uint32_t cap;
		if (op == RAPI_OP_REG_ENUM_VALUE) {
			frd_values(d, path, (int)frd_u32(q), &v);
			frd_u32(q), cap = frd_u32(q), frd_u32(q);          /* name: optional out */
			frd_u32(q), frd_u32(q), frd_u32(q), frd_u32(q);    /* name length */
			frd_u32(q);
		} else {
			frd_opt_string(q, name, sizeof(name));
			frd_u32(q);
			v = frd_value(d, path, name);
		}
		frd_u32(q), frd_u32(q), frd_u32(q); /* type: optional out */
		frd_u32(q), cap = frd_u32(q), frd_u32(q);
		if (!v || v->len > cap) {
			uint32_t st = v ? 234 : op == RAPI_OP_REG_ENUM_VALUE ? 259 : d->missing_is_87 ? 87 : 2;
			frd_put2(a, st, st);
			return;
		}
		frd_put2(a, 0, 0);
		if (op == RAPI_OP_REG_ENUM_VALUE) {
			frd_opt(a, wide, (uint32_t)frd_wide(v->name, wide));
			frd_opt_u32(a, (uint32_t)strlen(v->name));
		}
		frd_opt_u32(a, v->type);
		frd_opt(a, v->data, v->len);
		frd_opt_u32(a, v->len);
		return;
	}
	case RAPI_OP_REG_SET_VALUE: {
		assert(frd_key_path(d, frd_u32(q), path));
		frd_opt_string(q, name, sizeof(name));
		uint32_t type = frd_u32(q), len = 0;
		if (frd_u32(q)) {
			len = frd_u32(q);
			frd_u32(q);
		}
		uint8_t *data = malloc(len + 1);
		assert(rapi_buffer_read_bytes(q, data, len));
		frd_set_value(d, path, name, type, data, len);
		free(data);
		d->writes++;
		frd_put2(a, 0, 0);
		return;
	}
	case RAPI_OP_REG_DELETE_KEY:
	case RAPI_OP_REG_DELETE_VALUE: {
		assert(frd_key_path(d, frd_u32(q), path));
		frd_opt_string(q, name, sizeof(name));
		d->writes++;
		bool done = false;
		if (op == RAPI_OP_REG_DELETE_KEY) {
			int i = frd_key(d, name);
			if ((done = i >= 0))
				memmove(d->keys[i], d->keys[i + 1], (size_t)(--d->key_count - i) * sizeof(d->keys[0]));
		} else {
			frd_value_t *v = frd_value(d, path, name);
			if ((done = v != NULL)) {
				free(v->data);
				*v = d->values[--d->value_count];
			}
		}
		uint32_t st = done ? 0 : d->missing_is_87 ? 87 : 2;
		frd_put2(a, st, st);
		return;
	}

	/* ---- databases: one, "Notes DB" ---- */
	case RAPI_OP_FIND_ALL_DATABASES: {
		uint16_t flags;
		frd_u32(q);
		assert(rapi_buffer_read_u16(q, &flags) && flags == CEDB_FAD_ALL);
		size_t n = frd_wide("Notes DB", wide);
		assert(rapi_buffer_write_u16(a, 1));
		frd_put(a, FRD_DB_OID);
		frd_put2(a, (uint32_t)(n / 2), 0);
		assert(rapi_buffer_write_bytes(a, wide, n));
		goto describe;
	}
	case RAPI_OP_OID_GET_INFO: {
		uint32_t oid = frd_u32(q);
		if (oid != FRD_DB_OID) {
			frd_put2(a, 2, 0);
			return;
		}
		size_t n = frd_wide("Notes DB", wide);
		frd_put2(a, 0, 1);
		assert(rapi_buffer_write_u16(a, CEDB_OBJTYPE_DATABASE) && rapi_buffer_write_u16(a, (uint16_t)(4 + n)));
		frd_put(a, 0);
		assert(rapi_buffer_write_bytes(a, wide, n));
	describe:
		frd_put(a, 24);
		assert(rapi_buffer_write_u16(a, (uint16_t)d->record_count) && rapi_buffer_write_u16(a, 1));
		frd_put(a, 4096);
		frd_put2(a, 0, 0x01c00000);
		for (int i = 0; i < 4; i++)
			frd_put2(a, 0x0001001f, i ? 0xdeadu : 2u);
		return;
	}
	case RAPI_OP_OPEN_DATABASE: {
		uint32_t oid = frd_u32(q);
		frd_u32(q);
		uint32_t h = frd_handle(d, 'd', 0, NULL);
		d->handles[h - 0x100].flags = frd_u32(q);
		frd_put2(a, oid == FRD_DB_OID ? 0 : 2, oid == FRD_DB_OID ? h : RAPI_INVALID_HANDLE);
		return;
	}
	case RAPI_OP_SEEK_DATABASE: {
		frd_handle_t *h = frd_get(d, frd_u32(q), 'd');
		assert(frd_u32(q) == CEDB_SEEK_CEOID);
		uint32_t oid = frd_u32(q);
		int i = frd_record(d, oid);
		if (i >= 0)
			h->pos = (uint32_t)i;
		frd_put2(a, i < 0 ? 87 : 0, i < 0 ? 0 : oid);
		frd_put(a, i < 0 ? 0 : (uint32_t)i);
		return;
	}
	case RAPI_OP_READ_RECORD_PROPS: {
		frd_handle_t *h = frd_get(d, frd_u32(q), 'd');
		if (h->pos >= (uint32_t)d->record_count) {
			frd_put2(a, CEDB_ERROR_NO_MORE_ITEMS, 0);
			return;
		}
		const frd_record_t *r = &d->records[h->pos];
		if (h->flags & CEDB_OPEN_AUTOINCREMENT)
			h->pos++;
		frd_put2(a, 0, r->oid);
		frd_put(a, r->malformed ? 3 : r->len);
		assert(rapi_buffer_write_u16(a, r->count) && rapi_buffer_write_bytes(a, r->props, r->malformed ? 3 : r->len));
		return;
	}
	case RAPI_OP_WRITE_RECORD_PROPS: {
		frd_get(d, frd_u32(q), 'd');
		uint32_t oid = frd_u32(q);
		uint16_t count;
		assert(rapi_buffer_read_u16(q, &count));
		uint32_t len = frd_u32(q);
		uint8_t *props = malloc(len + 1);
		assert(rapi_buffer_read_bytes(q, props, len));
		d->writes++;
		frd_put2(a, 0, frd_put_record(d, oid, props, len, count));
		free(props);
		return;
	}
	case RAPI_OP_DELETE_RECORD: {
		frd_get(d, frd_u32(q), 'd');
		int i = frd_record(d, frd_u32(q));
		d->writes++;
		if (i >= 0) {
			free(d->records[i].props);
			memmove(&d->records[i], &d->records[i + 1], (size_t)(--d->record_count - i) * sizeof(d->records[0]));
		}
		frd_put2(a, i < 0 ? 2 : 0, i >= 0);
		return;
	}

	/* ---- system ---- */
	case 0x3b: { /* version */
		uint8_t v[20 + 256] = {0};
		uint32_t f[5] = {276, 3, 0, 126, 3};
		memcpy(v, f, sizeof(f));
		frd_put2(a, 0, 1);
		frd_put(a, sizeof(v));
		assert(rapi_buffer_write_bytes(a, v, sizeof(v)));
		return;
	}
	case RAPI_OP_GET_SYSTEM_INFO: {
		uint32_t f[9] = {5, 4096, 0x10000, 0x7fffffff, 1, 1, 2577, 65536, 4};
		frd_put(a, 0);
		frd_opt(a, f, 36);
		return;
	}
	case RAPI_OP_GET_STORE_INFORMATION: {
		uint32_t f[2] = {16u << 20, 5u << 20};
		frd_put2(a, 0, 1);
		frd_opt(a, f, 8);
		return;
	}
	case RAPI_OP_GET_MEMORY_DIVISION:
		frd_put2(a, 0, 1);
		frd_opt_u32(a, 4096);
		frd_opt_u32(a, 4096);
		frd_opt_u32(a, 4096);
		return;
	case RAPI_OP_GET_POWER_STATUS_EX: {
		uint8_t p[24] = {1, 8, 88};
		memset(p + 4, 0xff, 8);
		p[13] = 1;
		p[14] = 100;
		if (d->no_power) {
			frd_put2(a, 120, 0);
			return;
		}
		frd_put2(a, 0, 1);
		frd_opt(a, p, 24);
		return;
	}
	case RAPI_OP_GET_SPECIAL_FOLDER_PATH: {
		size_t n = frd_wide("\\My Documents", wide);
		frd_put2(a, 0, (uint32_t)(n / 2));
		assert(rapi_buffer_write_bytes(a, wide, n));
		return;
	}
	case RAPI_OP_SYNC_TIME_TO_PC: {
		uint64_t t = frd_u32(q);
		t |= (uint64_t)frd_u32(q) << 32;
		d->clock_offset_ms = 0;
		d->clock_offset_ms = ((int64_t)t - (int64_t)frd_now(d)) / 10000;
		d->writes++;
		frd_put(a, 0);
		return;
	}
	}
	d->unexpected++; /* create process, kill apps, invoke, ... */
	fprintf(stderr, "fake device: unexpected opcode 0x%02x\n", op);
	frd_put2(a, 5, 0);
}

typedef struct {
	frd_t *d;
	int fd;
} frd_conn_t;

static void *frd_connection(void *arg)
{
	frd_conn_t c = *(frd_conn_t *)arg;
	free(arg);
	frd_t *d = c.d;
	rapi_buffer_t *q = rapi_buffer_new(), *a = rapi_buffer_new();
	while (rapi_buffer_recv(c.fd, q, 30)) {
		uint32_t op = frd_u32(q);
		if (d->hang) {
			char ch;
			while (recv(c.fd, &ch, 1, 0) > 0)
				;
			break;
		}
		if (op == 0x06 && d->read_delay_ms)
			usleep((useconds_t)d->read_delay_ms * 1000);
		rapi_buffer_clear(a);
		frd_put(a, 0);
		pthread_mutex_lock(&d->lock);
		frd_handle_request(d, op, q, a);
		pthread_mutex_unlock(&d->lock);
		if (!rapi_buffer_send(c.fd, a))
			break;
	}
	close(c.fd);
	rapi_buffer_free(q);
	rapi_buffer_free(a);
	pthread_mutex_lock(&d->lock);
	d->open_now--;
	pthread_mutex_unlock(&d->lock);
	return NULL;
}

static void *frd_main(void *arg)
{
	frd_t *d = arg;
	for (;;) {
		int fd = accept(d->listen_fd, NULL, NULL);
		if (fd < 0)
			return NULL;
		frd_conn_t *c = malloc(sizeof(*c));
		c->d = d;
		c->fd = fd;
		/* A connection the client has just closed is counted down by its own thread.
		 * Give that up to 200 ms, so open_max only records connections that overlap. */
		for (int i = 0; i < 40; i++) {
			pthread_mutex_lock(&d->lock);
			int open_now = d->open_now;
			pthread_mutex_unlock(&d->lock);
			if (!open_now)
				break;
			usleep(5000);
		}
		pthread_mutex_lock(&d->lock);
		d->connections++;
		if (++d->open_now > d->open_max)
			d->open_max = d->open_now;
		pthread_mutex_unlock(&d->lock);
		pthread_t t;
		assert(pthread_create(&t, NULL, frd_connection, c) == 0);
		pthread_detach(t);
	}
}

static void frd_start(frd_t *d, const char *address, int port)
{
	pthread_mutex_init(&d->lock, NULL);
	d->listen_fd = socket(AF_INET, SOCK_STREAM, 0);
	int one = 1;
	setsockopt(d->listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port)};
	assert(inet_pton(AF_INET, address, &addr.sin_addr) == 1);
	assert(bind(d->listen_fd, (struct sockaddr *)&addr, sizeof(addr)) == 0 && listen(d->listen_fd, 8) == 0);
	assert(pthread_create(&d->thread, NULL, frd_main, d) == 0);
}

static void frd_stop(frd_t *d)
{
	shutdown(d->listen_fd, SHUT_RDWR);
	pthread_join(d->thread, NULL);
	close(d->listen_fd);
	for (int i = 0; i < 100 && d->open_now; i++)
		usleep(20000);
	for (int i = 0; i < FRD_FILES; i++)
		free(d->files[i].data);
	for (int i = 0; i < d->value_count; i++)
		free(d->values[i].data);
	for (int i = 0; i < d->record_count; i++)
		free(d->records[i].props);
}

#endif
