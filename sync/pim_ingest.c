/* SPDX-License-Identifier: MIT */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "pim_ingest.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

canon_kind_t pim_ingest_canon_kind(pim_kind_t kind)
{
	switch (kind) {
	case PIM_KIND_CONTACT: return CANON_KIND_CONTACTS;
	case PIM_KIND_APPOINTMENT: return CANON_KIND_CALENDAR;
	case PIM_KIND_TASK: return CANON_KIND_TASKS;
	}
	return CANON_KIND_CONTACTS;
}

rra_status_t pim_ingest_object(canon_store_t *canon, const rra_store_entry_t *raw, const uint8_t *payload, size_t len,
	const pim_tz_t *tz, pim_ingest_result_t *result, pim_decoded_t *decoded)
{
	pim_ingest_result_t local;
	if (!result)
		result = &local;
	memset(result, 0, sizeof(*result));
	if (decoded)
		memset(decoded, 0, sizeof(*decoded));
	pim_kind_t kind;
	if (!raw || !pim_kind_from_datastore(raw->datastore, &kind))
		return RRA_ERR_ARG;
	result->object_id = raw->object_id;
	result->kind = kind;
	result->state = PIM_DECODE_FAILED;
	canon_kind_t ckind = pim_ingest_canon_kind(kind);

	/* Identity comes from the store, never from the device object id. */
	char uid[CANON_UID_SIZE] = "00000000-0000-0000-0000-000000000000"; /* decode-only runs: nothing is stored */
	if (canon) {
		canon->have_partner_id = raw->have_partner_id;
		canon->partner_id = raw->partner_id;
		if (canon_store_uid_for(canon, ckind, raw->object_id, uid) != CANON_OK) {
			result->store_status = CANON_ERR_IO;
			return RRA_ERR_STORE;
		}
		snprintf(result->uid, sizeof(result->uid), "%s", uid);
	}

	/* DTSTAMP = when the object was captured: stable across re-decodes. */
	char dtstamp[24] = "";
	struct tm tmv;
	time_t at = raw->captured_at;
	if (at > 0 && gmtime_r(&at, &tmv))
		strftime(dtstamp, sizeof(dtstamp), "%Y%m%dT%H%M%SZ", &tmv);

	pim_decode_options_t opt = { .uid = uid, .tz = tz, .dtstamp = dtstamp[0] ? dtstamp : NULL };
	pim_decoded_t d;
	pim_status_t ps = pim_decode(kind, payload, len, &opt, &d);
	if (ps == PIM_ERR_NOMEM || ps == PIM_ERR_ARG) {
		pim_decoded_free(&d);
		return ps == PIM_ERR_NOMEM ? RRA_ERR_NOMEM : RRA_ERR_ARG;
	}
	result->state = d.state;
	result->warnings = d.warnings;
	result->unmapped = d.unmapped;
	snprintf(result->summary, sizeof(result->summary), "%s", d.summary ? d.summary : "");

	rra_status_t rc = RRA_OK;
	if (canon) {
		canon_item_t item = {
			.kind = ckind,
			.uid = uid,
			.source_datastore = raw->datastore,
			.source_type_id = raw->type_id,
			.source_object_id = raw->object_id,
			.raw_sha256 = raw->sha256,
			.media_type = d.media_type,
			.extension = d.extension,
			.body = (const uint8_t *)d.text,
			.length = d.text_len,
			.summary = d.summary,
			.decoder_version = PIM_DECODER_VERSION,
			.status = d.state == PIM_DECODE_OK ? CANON_DECODE_OK
				: d.state == PIM_DECODE_PARTIAL ? CANON_DECODE_PARTIAL : CANON_DECODE_FAILED,
			.notes = d.notes,
		};
		result->store_status = canon_store_put(canon, &item, NULL, &result->changed);
		result->stored = result->store_status == CANON_OK;
		if (!result->stored)
			rc = RRA_ERR_STORE;
	}
	if (decoded)
		*decoded = d;
	else
		pim_decoded_free(&d);
	return rc;
}

static int cmp_u32(const void *a, const void *b)
{
	uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
	return x < y ? -1 : x > y;
}

rra_status_t pim_ingest_datastore(const rra_store_t *raw, const char *datastore, canon_store_t *canon,
	const pim_tz_t *tz, pim_ingest_fn fn, void *ctx, pim_ingest_totals_t *totals)
{
	pim_kind_t kind;
	if (!raw || !pim_kind_from_datastore(datastore, &kind))
		return RRA_ERR_ARG;
	char dir[900];
	rra_store_datastore_dir(raw, datastore, dir, sizeof(dir));
	DIR *d = opendir(dir);
	if (!d)
		return errno == ENOENT ? RRA_ERR_NOT_FOUND : RRA_ERR_STORE;
	uint32_t *ids = NULL;
	size_t n = 0, cap = 0;
	struct dirent *de;
	while ((de = readdir(d))) {
		/* committed captures are exactly "<8 hex>.meta" */
		const char *name = de->d_name;
		if (strlen(name) != 13 || strcmp(name + 8, ".meta") != 0)
			continue;
		bool hex = true;
		for (int i = 0; i < 8; i++)
			hex = hex && ((name[i] >= '0' && name[i] <= '9') || (name[i] >= 'a' && name[i] <= 'f'));
		if (!hex)
			continue;
		if (n == cap) {
			size_t ncap = cap ? cap * 2 : 64;
			uint32_t *p = realloc(ids, ncap * sizeof(*ids));
			if (!p) {
				free(ids);
				closedir(d);
				return RRA_ERR_NOMEM;
			}
			ids = p;
			cap = ncap;
		}
		ids[n++] = (uint32_t)strtoul(name, NULL, 16);
	}
	closedir(d);
	if (n)
		qsort(ids, n, sizeof(*ids), cmp_u32);

	pim_ingest_totals_t local;
	if (!totals)
		totals = &local;
	memset(totals, 0, sizeof(*totals));
	rra_status_t rc = RRA_OK;
	for (size_t i = 0; i < n; i++) {
		rra_store_entry_t e;
		uint8_t *payload = NULL;
		size_t len = 0;
		totals->objects++;
		if (rra_store_read(raw, datastore, ids[i], &payload, &len, &e) != RRA_OK) {
			totals->read_errors++;
			continue;
		}
		/* the directory decides the kind; a capture filed under another name is not trusted */
		snprintf(e.datastore, sizeof(e.datastore), "%s", datastore);
		pim_ingest_result_t res;
		pim_decoded_t decoded;
		rra_status_t st = pim_ingest_object(canon, &e, payload, len, tz, &res, &decoded);
		if (st == RRA_ERR_NOMEM) {
			free(payload);
			rc = st;
			break;
		}
		if (canon && !res.stored)
			totals->store_errors++;
		else if (canon && !res.changed)
			totals->unchanged++;
		if (res.state == PIM_DECODE_OK)
			totals->ok++;
		else if (res.state == PIM_DECODE_PARTIAL)
			totals->partial++;
		else
			totals->failed++;
		if (fn)
			fn(ctx, &e, payload, len, &res, &decoded);
		pim_decoded_free(&decoded);
		free(payload);
	}
	free(ids);
	return rc;
}

void pim_ingest_tz_path(const rra_store_t *raw, char *out, size_t out_size)
{
	char dir[900];
	rra_store_datastore_dir(raw, "_device", dir, sizeof(dir));
	snprintf(out, out_size, "%s/TimeZoneInformation.bin", dir);
}

rra_status_t pim_ingest_save_tz(const rra_store_t *raw, const uint8_t *blob, size_t len)
{
	if (!raw || !blob || !len)
		return RRA_ERR_ARG;
	char dir[900], path[1024], tmp[1040];
	rra_store_datastore_dir(raw, "_device", dir, sizeof(dir));
	if (mkdir(dir, 0700) != 0 && errno != EEXIST)
		return RRA_ERR_STORE;
	pim_ingest_tz_path(raw, path, sizeof(path));
	snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	FILE *f = fopen(tmp, "wb");
	if (!f)
		return RRA_ERR_STORE;
	bool ok = fwrite(blob, 1, len, f) == len;
	ok = fflush(f) == 0 && ok;
	ok = fsync(fileno(f)) == 0 && ok;
	ok = fclose(f) == 0 && ok;
	if (!ok || rename(tmp, path) != 0) {
		unlink(tmp);
		return RRA_ERR_STORE;
	}
	chmod(path, 0600);
	return RRA_OK;
}

rra_status_t pim_ingest_load_tz_file(const char *path, pim_tz_t *tz)
{
	if (!path || !tz)
		return RRA_ERR_ARG;
	FILE *f = fopen(path, "rb");
	if (!f)
		return errno == ENOENT ? RRA_ERR_NOT_FOUND : RRA_ERR_STORE;
	uint8_t blob[PIM_TZ_BLOB_SIZE + 1];
	size_t got = fread(blob, 1, sizeof(blob), f);
	fclose(f);
	return pim_tz_parse(blob, got, tz) == PIM_OK ? RRA_OK : RRA_ERR_STORE;
}

rra_status_t pim_ingest_load_tz(const rra_store_t *raw, pim_tz_t *tz)
{
	if (!raw)
		return RRA_ERR_ARG;
	char path[1024];
	pim_ingest_tz_path(raw, path, sizeof(path));
	return pim_ingest_load_tz_file(path, tz);
}
