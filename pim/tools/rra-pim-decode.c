/* SPDX-License-Identifier: MIT */
/*
 * rra-pim-decode — decode captured Contact / Appointment / Task objects to
 * vCard 3.0 / iCalendar 2.0, OFFLINE. It never talks to the device: it reads
 * the raw capture store that `rra-pull` filled (or one payload file), so it
 * can be re-run whenever the decoders change.
 *
 * Usage:
 *   rra-pim-decode --store DIR [--device NAME] [--stream NAME]... [options]
 *   rra-pim-decode --file PAYLOAD.bin --kind contact|appointment|task [options]
 *
 *   --store DIR      raw capture root (what rra-pull --store wrote)
 *   --device NAME    device directory inside the store (default: the only one there)
 *   --stream NAME    Contact, Appointment or Task; repeatable; default: all three
 *   --canon DIR      also write the decoded items to the (provisional) canonical
 *                    store under DIR. Without it nothing is written anywhere.
 *   --tz-file FILE   device TIME_ZONE_INFORMATION blob (172 bytes). Default: the
 *                    one rra-pull saved in the store, if any.
 *   --no-tz          decode as if the device time zone were unknown
 *   --print          print each decoded vCard / iCalendar text
 *   --dump           print every property of each record (id, type, value)
 *   --quiet-notes    do not print the decoder's notes for each object
 *   --no-summary     do not print each object's name / subject
 *
 * --print and --dump show the CONTENT of the records. With --no-summary and
 * without --print / --dump the output holds no record content at all (only
 * object ids, statuses, property ids and types), so it can be shared.
 *
 * Exit status: 0 everything decoded cleanly; 3 something is partial or failed
 * (see the listing); 1 the store could not be read or written; 2 usage.
 */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "../../sync/pim_ingest.h"
#include "../../support/version_flag.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

static void usage(const char *argv0)
{
	fprintf(stderr,
		"usage: %s --store DIR [--device NAME] [--stream NAME]... [--canon DIR]\n"
		"          [--tz-file FILE | --no-tz] [--print] [--dump] [--quiet-notes] [--no-summary]\n"
		"       %s --file PAYLOAD.bin --kind contact|appointment|task [--tz-file FILE] [--print] [--dump]\n"
		"Offline: reads captured payloads only, never contacts the device.\n",
		argv0, argv0);
}

struct show {
	bool print, dump, notes, summary;
};

static void show_object(const struct show *sh, pim_kind_t kind, uint32_t object_id, const uint8_t *payload, size_t len,
	const pim_ingest_result_t *res, const pim_decoded_t *d)
{
	printf("  %08x  %-7s  %u warning(s), %u unmapped", object_id, pim_decode_state_str(res->state), res->warnings,
		res->unmapped);
	if (res->uid[0])
		printf("  uid %s%s", res->uid, res->stored ? (res->changed ? " (stored)" : " (unchanged)") : " (STORE FAILED)");
	if (sh->summary)
		printf("  \"%s\"", res->summary);
	printf("\n");
	if (sh->notes && d->notes && *d->notes) {
		for (const char *p = d->notes; *p;) {
			const char *nl = strchr(p, '\n');
			size_t n = nl ? (size_t)(nl - p) : strlen(p);
			printf("      %.*s\n", (int)n, p);
			p += n + (nl ? 1 : 0);
		}
	}
	if (sh->dump) {
		pim_record_t rec;
		pim_record_parse(payload, len, &rec);
		pim_record_dump(stdout, &rec,
			kind == PIM_KIND_CONTACT ? pim_contact_property_name
			: kind == PIM_KIND_APPOINTMENT ? pim_appointment_property_name : pim_task_property_name);
		pim_record_free(&rec);
	}
	if (sh->print && d->text) {
		printf("    ---- %s ----\n", d->media_type);
		for (const char *p = d->text; *p;) {
			const char *nl = strstr(p, "\r\n");
			size_t n = nl ? (size_t)(nl - p) : strlen(p);
			printf("    %.*s\n", (int)n, p);
			p += n + (nl ? 2 : 0);
		}
		printf("    ----\n");
	}
}

static void on_object(void *ctx, const rra_store_entry_t *raw, const uint8_t *payload, size_t len,
	const pim_ingest_result_t *res, const pim_decoded_t *d)
{
	show_object(ctx, res->kind, raw->object_id, payload, len, res, d);
}

/* The single device directory in a store root, if there is exactly one. */
static bool only_device(const char *root, char *out, size_t out_size)
{
	DIR *d = opendir(root);
	if (!d)
		return false;
	int n = 0;
	struct dirent *de;
	while ((de = readdir(d))) {
		if (de->d_name[0] == '.')
			continue;
		char p[1024];
		struct stat sb;
		snprintf(p, sizeof(p), "%s/%s", root, de->d_name);
		if (stat(p, &sb) == 0 && S_ISDIR(sb.st_mode)) {
			n++;
			snprintf(out, out_size, "%s", de->d_name);
		}
	}
	closedir(d);
	return n == 1;
}

static void print_tz(const pim_tz_t *tz)
{
	printf("device time zone: \"%s\", UTC%+d min standard", tz->standard_name, -(tz->bias + tz->standard_bias));
	if (tz->has_dst)
		printf(", UTC%+d min daylight (\"%s\")", -(tz->bias + tz->daylight_bias), tz->daylight_name);
	printf("\n");
}

int main(int argc, char **argv)
{
	if (version_flag(argc, argv, "rra-pim-decode"))
		return 0;
	const char *store_dir = NULL, *device = NULL, *canon_dir = NULL, *tz_file = NULL, *file = NULL, *kind_name = NULL;
	const char *streams[8];
	size_t stream_count = 0;
	bool no_tz = false;
	struct show sh = { .print = false, .dump = false, .notes = true, .summary = true };

	for (int i = 1; i < argc; i++) {
		const char *a = argv[i];
		const char *val = (i + 1 < argc) ? argv[i + 1] : NULL;
#define NEED_VALUE() do { if (!val) { fprintf(stderr, "%s needs a value\n", a); return 2; } i++; } while (0)
		if (!strcmp(a, "--store")) { NEED_VALUE(); store_dir = val; }
		else if (!strcmp(a, "--device")) { NEED_VALUE(); device = val; }
		else if (!strcmp(a, "--canon")) { NEED_VALUE(); canon_dir = val; }
		else if (!strcmp(a, "--tz-file")) { NEED_VALUE(); tz_file = val; }
		else if (!strcmp(a, "--file")) { NEED_VALUE(); file = val; }
		else if (!strcmp(a, "--kind")) { NEED_VALUE(); kind_name = val; }
		else if (!strcmp(a, "--stream")) {
			NEED_VALUE();
			if (stream_count == 8) { fprintf(stderr, "too many --stream options\n"); return 2; }
			streams[stream_count++] = val;
		}
		else if (!strcmp(a, "--no-tz")) no_tz = true;
		else if (!strcmp(a, "--print")) sh.print = true;
		else if (!strcmp(a, "--dump")) sh.dump = true;
		else if (!strcmp(a, "--quiet-notes")) sh.notes = false;
		else if (!strcmp(a, "--no-summary")) sh.summary = false;
		else { usage(argv[0]); return 2; }
#undef NEED_VALUE
	}
	if ((!store_dir && !file) || (store_dir && file) || (file && !kind_name) || (file && canon_dir)) {
		usage(argv[0]);
		return 2;
	}

	pim_tz_t tz;
	bool have_tz = false;
	if (tz_file && !no_tz) {
		if (pim_ingest_load_tz_file(tz_file, &tz) != RRA_OK) {
			fprintf(stderr, "%s is not a readable %d-byte TIME_ZONE_INFORMATION blob\n", tz_file, PIM_TZ_BLOB_SIZE);
			return 1;
		}
		have_tz = true;
	}

	if (file) {
		static const char *const datastores[3] = { "Contact", "Appointment", "Task" };
		pim_kind_t kind;
		if (!pim_kind_from_datastore(kind_name, &kind)) {
			fprintf(stderr, "--kind must be contact, appointment or task\n");
			return 2;
		}
		FILE *f = fopen(file, "rb");
		if (!f) {
			fprintf(stderr, "cannot open %s: %s\n", file, strerror(errno));
			return 1;
		}
		size_t cap = 1 << 20, len = 0;
		uint8_t *buf = malloc(cap);
		if (!buf) {
			fclose(f);
			return 1;
		}
		len = fread(buf, 1, cap, f);
		bool too_big = len == cap && fgetc(f) != EOF;
		fclose(f);
		if (too_big) {
			fprintf(stderr, "%s is larger than 1 MiB: not a PIM record\n", file);
			free(buf);
			return 1;
		}
		if (have_tz)
			print_tz(&tz);
		else
			printf("device time zone: unknown\n");
		rra_store_entry_t e;
		memset(&e, 0, sizeof(e));
		snprintf(e.datastore, sizeof(e.datastore), "%s", datastores[kind]);
		pim_ingest_result_t res;
		pim_decoded_t d;
		rra_status_t st = pim_ingest_object(NULL, &e, buf, len, have_tz ? &tz : NULL, &res, &d);
		if (st != RRA_OK) {
			fprintf(stderr, "decode failed: %s\n", rra_status_str(st));
			free(buf);
			return 1;
		}
		sh.print = true;
		show_object(&sh, kind, 0, buf, len, &res, &d);
		int rc = res.state == PIM_DECODE_OK ? 0 : 3;
		pim_decoded_free(&d);
		free(buf);
		return rc;
	}

	char device_buf[256];
	if (!device) {
		if (!only_device(store_dir, device_buf, sizeof(device_buf))) {
			fprintf(stderr, "%s does not hold exactly one device directory; pass --device NAME\n", store_dir);
			return 1;
		}
		device = device_buf;
	}
	/* Opening a raw store creates its directory, so check first: this tool must not invent a capture. */
	char probe[1024];
	struct stat sb;
	snprintf(probe, sizeof(probe), "%s/%s", store_dir, device);
	if (stat(probe, &sb) != 0 || !S_ISDIR(sb.st_mode)) {
		fprintf(stderr, "no capture for device \"%s\" under %s\n", device, store_dir);
		return 1;
	}
	rra_store_t raw;
	if (rra_store_open(&raw, store_dir, device, false, 0) != RRA_OK) {
		fprintf(stderr, "cannot open the raw capture store %s\n", store_dir);
		return 1;
	}
	if (!tz_file && !no_tz) {
		rra_status_t ts = pim_ingest_load_tz(&raw, &tz);
		have_tz = ts == RRA_OK;
		if (ts == RRA_ERR_STORE)
			fprintf(stderr, "warning: the saved time zone blob in the store is not valid; decoding without a time zone\n");
	}
	printf("raw capture: %s, device \"%s\"\n", store_dir, device);
	if (have_tz)
		print_tz(&tz);
	else
		printf("device time zone: unknown (recurring events fall back to UTC; all-day dates use the UTC date)\n");

	canon_store_t canon;
	if (canon_dir) {
		if (canon_store_open(&canon, canon_dir, device, false, 0) != CANON_OK) {
			fprintf(stderr, "cannot create the canonical store under %s: %s\n", canon_dir, strerror(errno));
			return 1;
		}
		printf("canonical store (provisional layout): %s\n", canon_dir);
	} else {
		printf("canonical store: none given, nothing is written\n");
	}

	static const char *const all[3] = { "Contact", "Appointment", "Task" };
	if (!stream_count) {
		for (int i = 0; i < 3; i++)
			streams[stream_count++] = all[i];
	}
	int rc = 0;
	for (size_t i = 0; i < stream_count; i++) {
		pim_kind_t kind;
		if (!pim_kind_from_datastore(streams[i], &kind)) {
			fprintf(stderr, "\"%s\" is not a PIM datastore this tool decodes (Contact, Appointment, Task)\n", streams[i]);
			return 2;
		}
		pim_ingest_totals_t t;
		printf("\n%s\n", all[kind]);
		rra_status_t st = pim_ingest_datastore(&raw, all[kind], canon_dir ? &canon : NULL, have_tz ? &tz : NULL, on_object,
			&sh, &t);
		if (st == RRA_ERR_NOT_FOUND) {
			printf("  (no captured objects: run rra-pull with --stream %s first)\n", all[kind]);
			continue;
		}
		if (st != RRA_OK) {
			fprintf(stderr, "reading %s captures failed: %s\n", all[kind], rra_status_str(st));
			return 1;
		}
		printf("  %u object(s): %u ok, %u partial, %u failed", t.objects, t.ok, t.partial, t.failed);
		if (t.read_errors)
			printf(", %u capture(s) UNREADABLE", t.read_errors);
		if (canon_dir)
			printf("; store: %u unchanged, %u error(s)", t.unchanged, t.store_errors);
		printf("\n");
		if (t.read_errors || t.store_errors)
			rc = 1;
		else if ((t.partial || t.failed) && rc == 0)
			rc = 3;
	}
	printf("\nNOTE: these decoders are not yet verified against this device. \"ok\" means the record matched\n"
		"what librra documents, not that the result was compared with what the device shows.\n");
	return rc;
}
