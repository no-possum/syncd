/* SPDX-License-Identifier: MIT */
/*
 * syncd-store-import -- brings the objects of an rra-pull capture directory
 * (rra/store: <capture>/<device>/<datastore>/<oid>.meta + .bin) into the
 * canonical store, so data already captured from a device can be seen through
 * the public API without another device run.
 *
 *   syncd-store-import --capture DIR --device NAME [--store PATH] [--dry-run]
 *
 * Each captured object becomes (or updates) one item, exactly as a device
 * read would: the raw payload is kept bit for bit. File objects also get
 * their path and content from the layout the 2026-12-18 hardware run decoded
 * real file names with (u32 type, bit 0x10 = directory; NUL-terminated
 * UTF-16LE relative path; content). Contact / Appointment / Task objects are
 * imported raw-only; their decoded forms come from the PIM codecs.
 *
 * Only for a datastore the store has nothing of yet: a capture says nothing
 * about what changed since, so importing one over synchronised data would put
 * old versions over newer ones. Such a datastore is skipped.
 *
 * Run it as the user that owns the store (root for /var/lib/syncd). It is
 * safe while syncd is running; clients see the new items on their next
 * store.changes call.
 */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "../../rra/store/rra_store.h"
#include "../syncd_store.h"
#include "../../support/version_flag.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static store_kind_t kind_for(const char *datastore)
{
	if (strcmp(datastore, "File") == 0)
		return STORE_KIND_FILES;
	if (strcmp(datastore, "Contact") == 0)
		return STORE_KIND_CONTACTS;
	if (strcmp(datastore, "Appointment") == 0)
		return STORE_KIND_CALENDAR;
	if (strcmp(datastore, "Task") == 0)
		return STORE_KIND_TASKS;
	return STORE_KIND_OTHER;
}

/* UTF-16LE to UTF-8 with '\' turned into '/'. Returns false on a lone surrogate or overflow. */
static bool utf16_path(const uint8_t *p, size_t units, char *out, size_t size)
{
	size_t n = 0;
	for (size_t i = 0; i < units; i++) {
		uint32_t cp = (uint32_t)p[i * 2] | ((uint32_t)p[i * 2 + 1] << 8);
		if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < units) {
			uint32_t lo = (uint32_t)p[i * 2 + 2] | ((uint32_t)p[i * 2 + 3] << 8);
			if (lo < 0xDC00 || lo > 0xDFFF)
				return false;
			cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
			i++;
		} else if (cp >= 0xD800 && cp <= 0xDFFF) {
			return false;
		}
		if (cp == '\\')
			cp = '/';
		if (n + 5 > size)
			return false;
		if (cp < 0x80)
			out[n++] = (char)cp;
		else if (cp < 0x800) {
			out[n++] = (char)(0xC0 | (cp >> 6));
			out[n++] = (char)(0x80 | (cp & 0x3F));
		} else if (cp < 0x10000) {
			out[n++] = (char)(0xE0 | (cp >> 12));
			out[n++] = (char)(0x80 | ((cp >> 6) & 0x3F));
			out[n++] = (char)(0x80 | (cp & 0x3F));
		} else {
			out[n++] = (char)(0xF0 | (cp >> 18));
			out[n++] = (char)(0x80 | ((cp >> 12) & 0x3F));
			out[n++] = (char)(0x80 | ((cp >> 6) & 0x3F));
			out[n++] = (char)(0x80 | (cp & 0x3F));
		}
	}
	out[n] = '\0';
	return n > 0;
}

/* Fills `d` for a File object. false = the payload does not have the expected shape. */
static bool decode_file(const uint8_t *p, size_t len, store_decoded_t *d, char *path, size_t path_size)
{
	if (len < 6)
		return false;
	uint32_t ftype = (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
	size_t units = 0, off = 4;
	while (off + units * 2 + 1 < len && (p[off + units * 2] || p[off + units * 2 + 1]))
		units++;
	if (off + units * 2 + 2 > len || !utf16_path(p + off, units, path, path_size))
		return false;
	const char *leading = path;
	while (*leading == '/')
		leading++;
	memmove(path, leading, strlen(leading) + 1);
	size_t content = off + units * 2 + 2;
	const char *base = strrchr(path, '/');
	memset(d, 0, sizeof(*d));
	d->media_type = "application/octet-stream";
	d->in_raw = true;
	d->raw_offset = content;
	d->length = len - content;
	d->path = path;
	d->is_directory = (ftype & 0x10) != 0;
	d->summary = base ? base + 1 : path;
	d->decoder_version = 1;
	d->status = STORE_DECODE_OK;
	return path[0] != '\0';
}

/* Whether the store has ever held anything of this kind for the device (deleted items count). -1 = cannot tell. */
static int already_in_store(syncd_store_t *store, const char *device, store_kind_t kind)
{
	int64_t collection = 0;
	store_status_t s = syncd_store_collection_find(store, device, kind, NULL, &collection);
	if (s == STORE_ERR_NOT_FOUND)
		return 0;
	store_collection_info_t info;
	if (s == STORE_OK)
		s = syncd_store_collection_info(store, collection, &info);
	return s == STORE_OK ? info.seq > 0 : -1;
}

int main(int argc, char **argv)
{
	if (version_flag(argc, argv, "syncd-store-import"))
		return 0;
	const char *capture = NULL, *device = NULL, *store_path = "/var/lib/syncd";
	bool dry_run = false;
	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--capture") == 0 && i + 1 < argc)
			capture = argv[++i];
		else if (strcmp(argv[i], "--device") == 0 && i + 1 < argc)
			device = argv[++i];
		else if (strcmp(argv[i], "--store") == 0 && i + 1 < argc)
			store_path = argv[++i];
		else if (strcmp(argv[i], "--dry-run") == 0)
			dry_run = true;
		else {
			capture = NULL;
			break;
		}
	}
	if (!capture || !device) {
		fprintf(stderr, "usage: %s --capture DIR --device NAME [--store PATH] [--dry-run]\n"
						"  DIR is what rra-pull --store wrote (it contains <device>/<datastore>/...)\n",
			argv[0]);
		return 2;
	}

	rra_store_t cap;
	if (rra_store_open(&cap, capture, device, false, 0) != RRA_OK) {
		fprintf(stderr, "cannot open capture directory %s\n", capture);
		return 1;
	}
	char device_dir[700], probe[900];
	rra_store_datastore_dir(&cap, "x", probe, sizeof(probe));
	snprintf(device_dir, sizeof(device_dir), "%.*s", (int)(strrchr(probe, '/') - probe), probe);
	DIR *dd = opendir(device_dir);
	if (!dd) {
		fprintf(stderr, "no captures for device '%s' under %s\n", device, capture);
		return 1;
	}

	syncd_store_t *store = NULL;
	syncd_store_sync_t *sync = NULL;
	int rc = 0;
	unsigned imported = 0, unchanged = 0, failed = 0, undecoded_files = 0, skipped = 0;
	struct dirent *de;
	while (rc == 0 && (de = readdir(dd))) {
		if (de->d_name[0] == '.' || de->d_name[0] == '_')
			continue;
		char ds_dir[1000];
		snprintf(ds_dir, sizeof(ds_dir), "%s/%s", device_dir, de->d_name);
		DIR *od = opendir(ds_dir);
		if (!od)
			continue;
		int64_t collection = 0;
		struct dirent *oe;
		bool skip = false;
		while (rc == 0 && !skip && (oe = readdir(od))) {
			size_t nl = strlen(oe->d_name);
			if (nl != 13 || strcmp(oe->d_name + 8, ".meta") != 0)
				continue;
			uint32_t oid = (uint32_t)strtoul(oe->d_name, NULL, 16);
			uint8_t *payload = NULL;
			size_t length = 0;
			rra_store_entry_t entry;
			if (rra_store_read(&cap, de->d_name, oid, &payload, &length, &entry) != RRA_OK) {
				fprintf(stderr, "  %s/%08x: capture is damaged, skipped\n", de->d_name, oid);
				failed++;
				continue;
			}
			store_kind_t kind = kind_for(entry.datastore);
			store_decoded_t decoded;
			char path[512];
			bool have_decoded = kind == STORE_KIND_FILES && decode_file(payload, length, &decoded, path, sizeof(path));
			if (kind == STORE_KIND_FILES && !have_decoded)
				undecoded_files++;
			if (dry_run) {
				printf("  %-12s %08x  %8zu bytes  %s\n", entry.datastore, oid, length, have_decoded ? path : "(raw only)");
				imported++;
				free(payload);
				continue;
			}
			if (!store && syncd_store_open(store_path, &store) != STORE_OK) {
				fprintf(stderr, "cannot open the store at %s: %s\n", store_path, syncd_store_last_error(NULL));
				rc = 1;
			}
			if (rc == 0 && collection == 0) {
				int has = already_in_store(store, device, kind);
				if (has < 0) {
					fprintf(stderr, "cannot read the store: %s\n", syncd_store_last_error(store));
					rc = 1;
				} else if (has) {
					fprintf(stderr, "  %s: skipped. The store already has this from '%s', maybe newer; 'syncd sync now --full' "
							"reads the device again\n", entry.datastore, device);
					skip = true;
					skipped++;
				}
			}
			if (skip) {
				free(payload);
				continue;
			}
			if (rc == 0 && !sync &&
				syncd_store_sync_begin(store, device, entry.device, entry.have_partner_id ? entry.partner_id : 0,
					STORE_CONFLICT_DEVICE_WINS, &sync) != STORE_OK) {
				fprintf(stderr, "cannot start the import: %s\n", syncd_store_last_error(store));
				rc = 1;
			}
			if (rc == 0 && collection == 0 &&
				syncd_store_sync_collection(sync, kind, NULL, entry.datastore, entry.type_id, &collection) != STORE_OK) {
				fprintf(stderr, "cannot create the collection: %s\n", syncd_store_last_error(store));
				rc = 1;
			}
			if (rc == 0) {
				store_raw_t raw = {.type_id = entry.type_id, .object_id = oid, .flags = entry.flags, .payload = payload,
					.length = length};
				store_item_info_t info;
				store_put_result_t result;
				store_status_t s = syncd_store_sync_put(sync, collection, &raw, have_decoded ? &decoded : NULL, NULL, &info,
					&result);
				if (s != STORE_OK) {
					fprintf(stderr, "  %s/%08x: %s: %s\n", entry.datastore, oid, store_status_str(s),
						syncd_store_last_error(store));
					failed++;
				} else {
					printf("  %-12s %08x  %-9s %s  %s\n", entry.datastore, oid, store_put_result_str(result), info.uid,
						have_decoded ? path : "(raw only)");
					if (result == STORE_PUT_UNCHANGED)
						unchanged++;
					else
						imported++;
				}
			}
			free(payload);
		}
		closedir(od);
	}
	closedir(dd);
	if (sync) {
		if (rc == 0 && syncd_store_sync_commit(sync, failed ? "partial" : "ok", NULL) != STORE_OK) {
			fprintf(stderr, "the import could not be committed: %s\n", syncd_store_last_error(store));
			rc = 1;
		} else if (rc != 0) {
			syncd_store_sync_abort(sync);
		}
	}
	syncd_store_close(store);
	printf("%s%u imported, %u already present, %u failed", dry_run ? "dry run (the store was not looked at): " : "",
		imported, unchanged, failed);
	if (skipped)
		printf(", %u datastore(s) skipped", skipped);
	printf("%s\n",
		undecoded_files ? " (some File objects did not match the expected layout and were kept raw only)" : "");
	return rc != 0 || failed || skipped ? 1 : 0;
}
