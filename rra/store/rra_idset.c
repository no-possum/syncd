/* SPDX-License-Identifier: MIT */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "rra_idset.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

void rra_idset_free(rra_idset_t *set)
{
	if (!set)
		return;
	free(set->ids);
	memset(set, 0, sizeof(*set));
}

/* Index of the first element >= id. */
static size_t lower_bound(const rra_idset_t *set, uint32_t id)
{
	size_t lo = 0, hi = set->count;
	while (lo < hi) {
		size_t mid = lo + (hi - lo) / 2;
		if (set->ids[mid] < id)
			lo = mid + 1;
		else
			hi = mid;
	}
	return lo;
}

bool rra_idset_contains(const rra_idset_t *set, uint32_t id)
{
	size_t i = lower_bound(set, id);
	return i < set->count && set->ids[i] == id;
}

rra_status_t rra_idset_add(rra_idset_t *set, uint32_t id)
{
	size_t i = lower_bound(set, id);
	if (i < set->count && set->ids[i] == id)
		return RRA_OK;
	if (set->count == set->cap) {
		size_t cap = set->cap ? set->cap * 2 : 64;
		uint32_t *grown = realloc(set->ids, cap * sizeof(*grown));
		if (!grown)
			return RRA_ERR_NOMEM;
		set->ids = grown;
		set->cap = cap;
	}
	memmove(set->ids + i + 1, set->ids + i, (set->count - i) * sizeof(*set->ids));
	set->ids[i] = id;
	set->count++;
	return RRA_OK;
}

void rra_idset_remove(rra_idset_t *set, uint32_t id)
{
	size_t i = lower_bound(set, id);
	if (i == set->count || set->ids[i] != id)
		return;
	memmove(set->ids + i, set->ids + i + 1, (set->count - i - 1) * sizeof(*set->ids));
	set->count--;
}

static void sanitize(const char *in, char *out, size_t out_size)
{
	size_t n = 0;
	for (; in && *in && n + 1 < out_size; in++) {
		char c = *in;
		bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '_' ||
			c == '-';
		out[n++] = ok ? c : '_';
	}
	out[n] = '\0';
	if (n == 0 || strcmp(out, ".") == 0 || strcmp(out, "..") == 0)
		snprintf(out, out_size, "_");
}

static bool make_dirs(char *path)
{
	for (char *p = path + 1; *p; p++) {
		if (*p != '/')
			continue;
		*p = '\0';
		if (mkdir(path, 0700) != 0 && errno != EEXIST) {
			*p = '/';
			return false;
		}
		*p = '/';
	}
	return true;
}

rra_status_t rra_idset_path(const char *root, const char *device, uint32_t partner_id, const char *datastore,
	char *out, size_t out_size)
{
	if (!root || !*root || !device || !*device || !datastore || !*datastore || !out)
		return RRA_ERR_ARG;
	char dev[128], ds[128];
	sanitize(device, dev, sizeof(dev));
	sanitize(datastore, ds, sizeof(ds));
	int n = snprintf(out, out_size, "%s/%s/_ids/partner-%08x-%s.ids", root, dev, partner_id, ds);
	if (n < 0 || (size_t)n >= out_size)
		return RRA_ERR_LIMIT;
	return make_dirs(out) ? RRA_OK : RRA_ERR_STORE;
}

rra_status_t rra_idset_load(const char *path, rra_idset_t *out)
{
	memset(out, 0, sizeof(*out));
	FILE *f = fopen(path, "r");
	if (!f)
		return errno == ENOENT ? RRA_OK : RRA_ERR_STORE;
	char line[64];
	rra_status_t st = RRA_OK;
	while (st == RRA_OK && fgets(line, sizeof(line), f)) {
		size_t n = strcspn(line, "\r\n");
		line[n] = '\0';
		if (n == 0)
			continue;
		char *end = NULL;
		errno = 0;
		unsigned long v = strtoul(line, &end, 16);
		if (n != 8 || errno || !end || *end || v > 0xfffffffful)
			st = RRA_ERR_STORE;
		else
			st = rra_idset_add(out, (uint32_t)v);
	}
	if (ferror(f))
		st = RRA_ERR_STORE;
	fclose(f);
	if (st != RRA_OK)
		rra_idset_free(out);
	return st;
}

rra_status_t rra_idset_save(const char *path, const rra_idset_t *set)
{
	char tmp[1100];
	int n = snprintf(tmp, sizeof(tmp), "%s.tmp.%ld", path, (long)getpid());
	if (n < 0 || (size_t)n >= sizeof(tmp))
		return RRA_ERR_LIMIT;
	int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (fd < 0)
		return RRA_ERR_STORE;
	FILE *f = fdopen(fd, "w");
	if (!f) {
		close(fd);
		unlink(tmp);
		return RRA_ERR_STORE;
	}
	bool ok = true;
	for (size_t i = 0; ok && i < set->count; i++)
		ok = fprintf(f, "%08x\n", set->ids[i]) == 9;
	ok = ok && fflush(f) == 0 && fsync(fileno(f)) == 0;
	ok = (fclose(f) == 0) && ok;
	if (!ok || rename(tmp, path) != 0) {
		unlink(tmp);
		return RRA_ERR_STORE;
	}
	return RRA_OK;
}

rra_status_t rra_idset_missing(const rra_idset_t *previous, const rra_idset_t *current, rra_idset_t *deleted)
{
	memset(deleted, 0, sizeof(*deleted));
	for (size_t i = 0; i < previous->count; i++) {
		if (rra_idset_contains(current, previous->ids[i]))
			continue;
		rra_status_t st = rra_idset_add(deleted, previous->ids[i]);
		if (st != RRA_OK) {
			rra_idset_free(deleted);
			return st;
		}
	}
	return RRA_OK;
}

rra_status_t rra_idset_purge_deleted(const char *path, const uint32_t *ids, size_t count)
{
	rra_idset_t set;
	rra_status_t st = rra_idset_load(path, &set);
	if (st != RRA_OK)
		return st;
	for (size_t i = 0; i < count; i++)
		rra_idset_remove(&set, ids[i]);
	st = rra_idset_save(path, &set);
	rra_idset_free(&set);
	return st;
}

rra_status_t rra_idset_register_added(const char *path, const uint32_t *ids, size_t count)
{
	rra_idset_t set;
	rra_status_t st = rra_idset_load(path, &set);
	if (st != RRA_OK)
		return st;
	for (size_t i = 0; st == RRA_OK && i < count; i++)
		st = rra_idset_add(&set, ids[i]);
	if (st == RRA_OK)
		st = rra_idset_save(path, &set);
	rra_idset_free(&set);
	return st;
}
