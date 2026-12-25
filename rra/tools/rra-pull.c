/* SPDX-License-Identifier: MIT */
/*
 * rra-pull — one complete READ-ONLY RRA replication transaction against a
 * connected device (RRA milestone 1; see docs/design/RRA_M1_DESIGN.md and
 * docs/hardware-tests/RRA_M1_HARDWARE_CHECKLIST.md).
 *
 * What it does, in order:
 *   1. opens a RAPI session to <device_ip> (port 990), like the other rapi-* tools
 *   2. reads the device name, current partnership id and time zone from the
 *      registry (reads only), for labelling the capture and decoding dates
 *   3. listens on <host PPP address>:5678
 *   4. asks the device to start replication (CeStartReplication, RAPI 0x38)
 *   5. accepts the device's command and data connections
 *   6. discovers datastore types, subscribes to the selected stream(s),
 *      collects the object ids the device reports, requests those objects
 *   7. stores every object RAW (payload + metadata + SHA-256) under --store
 *   8. prints a report and writes it next to the capture
 *
 * It never writes to the device: no acknowledgements, no "mark unchanged", no
 * object writes or deletes. The RRA library refuses to send anything outside
 * three read commands (rra/wire/rra_command.h).
 *
 * Usage:  rra-pull <device_ip> [options]
 *
 *   --local-ip IP        host address to listen on (default: this host's end of
 *                        the RAPI connection, i.e. the PPP-local address)
 *   --stream NAME        datastore to read, by the name the device reports;
 *                        repeatable; default: File
 *   --inventory-only     collect object ids but request no objects
 *   --max-objects N      request at most N objects per stream
 *   --batch N            object ids per request (default 64)
 *   --store DIR          capture root (default ./rra-capture)
 *   --no-store           do not persist objects (receive and count only)
 *   --device-name NAME   label for the capture (default: HKLM\Ident\Name)
 *   --idle SECONDS       end notification collection after this much silence (default 3)
 *   --notify-max SECONDS hard cap on notification collection (default 30)
 *   --accept-timeout S   how long to wait for the device to connect back (default 30)
 *   --launch-repllog     if repllog.exe is not running on the device, start it
 *                        (creates a process on the device; off by default)
 *   --port N             listen port (default 5678; the device always dials 5678)
 *   --trace FILE         append a hex log of every protocol unit to FILE
 *   --describe           print a TENTATIVE decode of each stored File object
 *                        (layout inferred from sync-engine, not verified); for
 *                        Contact / Appointment / Task objects, print every
 *                        property of the record and the decoded text
 *   --canon DIR          decode stored Contact / Appointment / Task objects to
 *                        vCard / iCalendar and write them to the (provisional)
 *                        canonical store under DIR. Needs the capture store.
 *                        The decoders are NOT yet verified against a device;
 *                        see docs/design/RRA_PIM_READ.md. Re-run offline any time
 *                        with rra-pim-decode.
 *   --list               list every reported object id in the report
 *   --strict-chunks      treat chunk pad-bit mismatches as errors
 *
 * Credentials: --password-fd N / -W / $SYNCD_PASSWORD, -k KEY
 * (see tool_creds.h). Never on argv.
 *
 * Exit status: 0 every selected stream fully read; 1 transaction failed;
 * 2 usage; 3 completed but something is incomplete (see the report).
 */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "../../rapi/ops/registry_ops.h"
#include "../../rapi/tools/tool_creds.h"
#include "../../sync/pim_ingest.h"
#include "../../sync/rra_pull.h"
#include "../replication/rra_report.h"
#include "../store/rra_store.h"
#include "../wire/rra_io.h"
#include "../../support/version_flag.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>

#define MAX_STREAMS 16

static void usage(const char *argv0)
{
	fprintf(stderr,
		"usage: %s <device_ip> [--local-ip IP] [--stream NAME]... [--inventory-only]\n"
		"       [--max-objects N] [--batch N] [--store DIR | --no-store] [--device-name NAME]\n"
		"       [--idle S] [--notify-max S] [--accept-timeout S] [--launch-repllog] [--port N]\n"
		"       [--trace FILE] [--describe] [--canon DIR] [--list] [--strict-chunks]\n"
		"       %s\n"
		"Read-only: never acknowledges, writes or deletes anything on the device.\n",
		argv0, tool_creds_usage());
}

static bool parse_uint(const char *s, unsigned long max, unsigned long *out)
{
	char *end = NULL;
	errno = 0;
	unsigned long v = strtoul(s, &end, 0);
	if (errno || !end || end == s || *end || v > max)
		return false;
	*out = v;
	return true;
}

/* ---- trace ---- */

struct trace_ctx {
	FILE *f;
	int64_t start_ms;
};

static void trace_cb(void *ctx, rra_direction_t dir, rra_channel_t ch, const char *what, const uint8_t *bytes, size_t len)
{
	struct trace_ctx *t = ctx;
	fprintf(t->f, "+%07lldms %s %s %s len=%zu\n", (long long)(rra_now_ms() - t->start_ms),
		dir == RRA_DIR_SENT ? "host->dev" : "dev->host", ch == RRA_CH_COMMAND ? "CMD " : "DATA", what, len);
	for (size_t i = 0; i < len; i += 16) {
		fprintf(t->f, "  %04zx:", i);
		for (size_t j = i; j < i + 16 && j < len; j++)
			fprintf(t->f, " %02x", bytes[j]);
		fputc('\n', t->f);
	}
	fflush(t->f);
}

/* ---- device labelling (registry reads only) ---- */

static bool reg_read_string(rapi_session_t *s, const char *key_path, const char *value, char *out, size_t out_size)
{
	rapi_hkey_t key = 0;
	reg_detail_t d;
	if (rapi_op_reg_open_key(s, RAPI_HKEY_LOCAL_MACHINE, key_path, &key, &d) != REG_OK)
		return false;
	reg_value_t v;
	memset(&v, 0, sizeof(v));
	bool ok = rapi_op_reg_query_value(s, key, value, &v, &d) == REG_OK && v.str && v.str[0];
	if (ok)
		snprintf(out, out_size, "%s", v.str);
	reg_value_free(&v);
	rapi_op_reg_close_key(s, key, &d);
	return ok;
}

static bool reg_read_dword(rapi_session_t *s, const char *key_path, const char *value, uint32_t *out)
{
	rapi_hkey_t key = 0;
	reg_detail_t d;
	if (rapi_op_reg_open_key(s, RAPI_HKEY_LOCAL_MACHINE, key_path, &key, &d) != REG_OK)
		return false;
	reg_value_t v;
	memset(&v, 0, sizeof(v));
	bool ok = rapi_op_reg_query_value(s, key, value, &v, &d) == REG_OK && v.byte_len >= 4;
	if (ok)
		*out = v.dword;
	reg_value_free(&v);
	rapi_op_reg_close_key(s, key, &d);
	return ok;
}

/* HKLM\Time\TimeZoneInformation: the device's TIME_ZONE_INFORMATION (a read). */
static bool reg_read_timezone(rapi_session_t *s, uint8_t *out, size_t out_size, size_t *len)
{
	rapi_hkey_t key = 0;
	reg_detail_t d;
	if (rapi_op_reg_open_key(s, RAPI_HKEY_LOCAL_MACHINE, "Time", &key, &d) != REG_OK)
		return false;
	reg_value_t v;
	memset(&v, 0, sizeof(v));
	bool ok = rapi_op_reg_query_value(s, key, "TimeZoneInformation", &v, &d) == REG_OK && v.bytes && v.byte_len &&
		v.byte_len <= out_size;
	if (ok) {
		memcpy(out, v.bytes, v.byte_len);
		*len = v.byte_len;
	}
	reg_value_free(&v);
	rapi_op_reg_close_key(s, key, &d);
	return ok;
}

static void print_indented(const char *text, const char *eol, const char *indent)
{
	size_t el = strlen(eol);
	for (const char *p = text; p && *p;) {
		const char *nl = strstr(p, eol);
		size_t n = nl ? (size_t)(nl - p) : strlen(p);
		printf("%s%.*s\n", indent, (int)n, p);
		p += n + (nl ? el : 0);
	}
}

/* ---- tentative File object decode ----
 * [I] from sync-engine rrasyncmanager.py _unpack_file (written for later
 * devices): u32 type (bit 0x10 = directory), NUL-terminated UTF-16LE relative
 * path, then the file's bytes. NOT verified for this device; shown only as a
 * hint for reading the raw capture. */
static void describe_file_object(const uint8_t *p, size_t len)
{
	if (len < 6) {
		printf("      (tentative decode: too short)\n");
		return;
	}
	uint32_t ftype = rra_get_u32(p);
	char name[260];
	size_t n = 0, pos = 4;
	bool terminated = false, printable = true;
	while (pos + 1 < len && n + 1 < sizeof(name)) {
		uint16_t u = rra_get_u16(p + pos);
		pos += 2;
		if (!u) {
			terminated = true;
			break;
		}
		if (u < 0x20 || u >= 0x7f)
			printable = false;
		name[n++] = (u >= 0x20 && u < 0x7f) ? (char)u : '?';
	}
	name[n] = '\0';
	if (!terminated || !n) {
		printf("      tentative decode: no NUL-terminated UTF-16 name after the first 4 bytes; the inferred layout does NOT fit this object\n");
		return;
	}
	printf("      TENTATIVE decode (unverified layout): type=0x%08x%s path=\"%s\"%s content=%zu byte(s)\n", ftype,
		(ftype & 0x10) ? " [directory?]" : "", name, printable ? "" : " [non-ASCII shown as ?]", len - pos);
}

int main(int argc, char **argv)
{
	if (version_flag(argc, argv, "rra-pull"))
		return 0;
	tool_creds_t creds;
	tool_creds_init(&creds);

	const char *device_ip = NULL, *local_ip_opt = NULL, *store_dir = "rra-capture", *device_name_opt = NULL;
	const char *trace_path = NULL, *canon_dir = NULL;
	const char *stream_names[MAX_STREAMS];
	size_t stream_count = 0;
	bool inventory_only = false, no_store = false, launch = false, describe = false, list = false, strict = false;
	unsigned long max_objects = 0, batch = 64, idle_s = 3, notify_max_s = 30, accept_s = 30, port = 0;

	for (int i = 1; i < argc; i++) {
		int r = tool_creds_parse_option(&creds, argc, argv, &i);
		if (r < 0)
			return 2;
		if (r > 0)
			continue;
		const char *a = argv[i];
		const char *val = (i + 1 < argc) ? argv[i + 1] : NULL;
#define NEED_VALUE() do { if (!val) { fprintf(stderr, "%s needs a value\n", a); return 2; } i++; } while (0)
		if (!strcmp(a, "--local-ip")) { NEED_VALUE(); local_ip_opt = val; }
		else if (!strcmp(a, "--stream")) {
			NEED_VALUE();
			if (stream_count == MAX_STREAMS) { fprintf(stderr, "too many --stream options\n"); return 2; }
			stream_names[stream_count++] = val;
		}
		else if (!strcmp(a, "--inventory-only")) inventory_only = true;
		else if (!strcmp(a, "--max-objects")) { NEED_VALUE(); if (!parse_uint(val, 0xfffffffful, &max_objects)) { usage(argv[0]); return 2; } }
		else if (!strcmp(a, "--batch")) { NEED_VALUE(); if (!parse_uint(val, RRA_GET_OBJECTS_MAX_IDS, &batch) || !batch) { usage(argv[0]); return 2; } }
		else if (!strcmp(a, "--store")) { NEED_VALUE(); store_dir = val; }
		else if (!strcmp(a, "--no-store")) no_store = true;
		else if (!strcmp(a, "--device-name")) { NEED_VALUE(); device_name_opt = val; }
		else if (!strcmp(a, "--idle")) { NEED_VALUE(); if (!parse_uint(val, 600, &idle_s) || !idle_s) { usage(argv[0]); return 2; } }
		else if (!strcmp(a, "--notify-max")) { NEED_VALUE(); if (!parse_uint(val, 3600, &notify_max_s) || !notify_max_s) { usage(argv[0]); return 2; } }
		else if (!strcmp(a, "--accept-timeout")) { NEED_VALUE(); if (!parse_uint(val, 600, &accept_s) || !accept_s) { usage(argv[0]); return 2; } }
		else if (!strcmp(a, "--launch-repllog")) launch = true;
		else if (!strcmp(a, "--port")) { NEED_VALUE(); if (!parse_uint(val, 65535, &port) || !port) { usage(argv[0]); return 2; } }
		else if (!strcmp(a, "--trace")) { NEED_VALUE(); trace_path = val; }
		else if (!strcmp(a, "--describe")) describe = true;
		else if (!strcmp(a, "--canon")) { NEED_VALUE(); canon_dir = val; }
		else if (!strcmp(a, "--list")) list = true;
		else if (!strcmp(a, "--strict-chunks")) strict = true;
		else if (a[0] == '-') { fprintf(stderr, "unknown option %s\n", a); usage(argv[0]); return 2; }
		else if (!device_ip) device_ip = a;
		else { usage(argv[0]); return 2; }
#undef NEED_VALUE
	}
	if (!device_ip) {
		usage(argv[0]);
		return 2;
	}
	if (stream_count == 0)
		stream_names[stream_count++] = RRA_TYPE_NAME_FILE;
	if (canon_dir && no_store) {
		fprintf(stderr, "--canon needs the capture store (decoding works from the stored raw objects); drop --no-store\n");
		return 2;
	}
	if (!tool_creds_resolve(&creds))
		return 1;

	rapi_session_t *rapi = NULL;
	rapi_session_open_result_t orr = rapi_session_open(device_ip, tool_creds_password(&creds), creds.key, &rapi);
	tool_creds_wipe(&creds);
	if (orr != RAPI_SESSION_OK) {
		fprintf(stderr, "cannot open a RAPI session to %s (result %d)\n", device_ip, (int)orr);
		return 1;
	}

	char local_ip[46] = "", peer_ip[46] = "";
	if (local_ip_opt)
		snprintf(local_ip, sizeof(local_ip), "%s", local_ip_opt);
	else if (!rra_pull_addresses_from_rapi(rapi, local_ip, sizeof(local_ip), peer_ip, sizeof(peer_ip))) {
		fprintf(stderr, "cannot determine the host's address on the device link; pass --local-ip\n");
		rapi_session_close(rapi);
		return 1;
	}

	/* Capture labels. Registry READS only. */
	char device_name[128] = "";
	if (device_name_opt)
		snprintf(device_name, sizeof(device_name), "%s", device_name_opt);
	else if (!reg_read_string(rapi, "Ident", "Name", device_name, sizeof(device_name)))
		snprintf(device_name, sizeof(device_name), "device-%s", device_ip);
	uint32_t pcur = 0, partner_id = 0;
	bool have_partner = false;
	if (reg_read_dword(rapi, "Software\\Microsoft\\Windows CE Services\\Partners", "PCur", &pcur) && (pcur == 1 || pcur == 2)) {
		char key[96];
		snprintf(key, sizeof(key), "Software\\Microsoft\\Windows CE Services\\Partners\\P%u", pcur);
		have_partner = reg_read_dword(rapi, key, "PId", &partner_id);
	}

	printf("device: \"%s\" at %s; listening on %s:%lu\n", device_name, device_ip, local_ip, port ? port : (unsigned long)RRA_PORT);
	if (have_partner)
		printf("current partnership (registry): P%u, id 0x%08x\n", pcur, partner_id);
	else
		printf("current partnership (registry): none readable (PCur=%u)\n", pcur);

	bool canon_failed = false;
	rra_store_t store;
	if (!no_store && rra_store_open(&store, store_dir, device_name, have_partner, partner_id) != RRA_OK) {
		fprintf(stderr, "cannot create the capture store under %s: %s\n", store_dir, strerror(errno));
		rapi_session_close(rapi);
		return 1;
	}

	/* Device time zone, for decoding appointment dates. A registry READ. Kept
	 * with the capture so rra-pim-decode can repeat the decode offline. */
	uint8_t tz_blob[512];
	size_t tz_len = 0;
	pim_tz_t tz;
	bool have_tz = false;
	if (reg_read_timezone(rapi, tz_blob, sizeof(tz_blob), &tz_len)) {
		have_tz = pim_tz_parse(tz_blob, tz_len, &tz) == PIM_OK;
		if (have_tz)
			printf("device time zone (registry): \"%s\", UTC%+d min standard%s\n", tz.standard_name,
				-(tz.bias + tz.standard_bias), tz.has_dst ? ", observes daylight saving" : "");
		else
			printf("device time zone (registry): HKLM\\Time\\TimeZoneInformation is %zu byte(s) and does not parse as TIME_ZONE_INFORMATION (%d expected)\n",
				tz_len, PIM_TZ_BLOB_SIZE);
		if (!no_store && pim_ingest_save_tz(&store, tz_blob, tz_len) != RRA_OK)
			fprintf(stderr, "warning: could not save the time zone blob next to the capture\n");
	} else {
		printf("device time zone (registry): HKLM\\Time\\TimeZoneInformation not readable\n");
	}

	canon_store_t canon;
	if (canon_dir && canon_store_open(&canon, canon_dir, device_name, have_partner, partner_id) != CANON_OK) {
		fprintf(stderr, "cannot create the canonical store under %s: %s\n", canon_dir, strerror(errno));
		rapi_session_close(rapi);
		return 1;
	}

	struct trace_ctx tctx = { .f = NULL, .start_ms = rra_now_ms() };
	if (trace_path) {
		tctx.f = fopen(trace_path, "a");
		if (!tctx.f) {
			fprintf(stderr, "cannot open trace file %s: %s\n", trace_path, strerror(errno));
			rapi_session_close(rapi);
			return 1;
		}
		time_t now = time(NULL);
		fprintf(tctx.f, "# rra-pull trace, device \"%s\" %s, started %s", device_name, device_ip, ctime(&now));
	}

	rra_stream_request_t streams[MAX_STREAMS];
	for (size_t i = 0; i < stream_count; i++) {
		streams[i].datastore = stream_names[i];
		streams[i].fetch_objects = !inventory_only;
		streams[i].max_objects = (uint32_t)max_objects;
	}
	rra_read_plan_t plan;
	rra_read_plan_default(&plan);
	plan.streams = streams;
	plan.stream_count = stream_count;
	plan.notify_idle_ms = (int)idle_s * 1000;
	plan.notify_max_ms = (int)notify_max_s * 1000;
	plan.batch_size = (uint32_t)batch;
	if (!no_store) {
		plan.sink = rra_store_sink;
		plan.sink_ctx = &store;
	}

	rra_limits_t limits;
	rra_limits_default(&limits);
	limits.strict_chunk_padding = strict;

	rra_pull_options_t opt;
	memset(&opt, 0, sizeof(opt));
	opt.endpoint.local_ip = local_ip;
	opt.endpoint.device_ip = device_ip;
	opt.endpoint.port = (uint16_t)port;
	opt.endpoint.accept_timeout_ms = (int)accept_s * 1000;
	opt.endpoint.limits = &limits;
	if (tctx.f) {
		opt.endpoint.trace = trace_cb;
		opt.endpoint.trace_ctx = &tctx;
	}
	opt.launch_repllog = launch;
	opt.plan = &plan;

	rra_pull_report_t report;
	rra_status_t st = rra_pull_run(rapi, &opt, &report);
	rapi_session_close(rapi);

	printf("\nActivation: CeStartReplication %s, result 0x%08x (%s)\n",
		report.activation_attempted ? "called" : "NOT called", report.start_replication_result,
		report.activation_attempted ? sys_status_str(report.activation_status) : "listener failed first");
	if (report.activation_attempted && report.start_replication_result == SYS_E_FAIL)
		printf("  0x80004005 = no ReplLog window: repllog.exe is not running on the device (try --launch-repllog)\n");
	printf("\n");
	rra_report_print(stdout, &report.tx, list);

	if (!no_store) {
		printf("\nCapture store: %s (device \"%s\"), %llu object(s), %llu byte(s) written this run\n", store_dir, device_name,
			(unsigned long long)store.objects_written, (unsigned long long)store.bytes_written);
		for (size_t i = 0; i < report.tx.read.stream_count; i++) {
			const rra_stream_report_t *sr = &report.tx.read.streams[i];
			if (!sr->type_found)
				continue;
			const char *ds = sr->type.name1[0] ? sr->type.name1 : sr->type.name2;
			for (size_t k = 0; k < sr->object_count; k++) {
				if (sr->objects[k].result != RRA_OBJ_PERSISTED)
					continue;
				rra_store_entry_t e;
				uint8_t *payload = NULL;
				size_t plen = 0;
				rra_status_t vs = rra_store_read(&store, ds, sr->objects[k].object_id, &payload, &plen, &e);
				printf("  %s/%08x: %s, %llu byte(s), sha256 %s\n", ds, sr->objects[k].object_id,
					vs == RRA_OK ? "verified" : "VERIFY FAILED", (unsigned long long)e.length, e.sha256);
				if (vs == RRA_OK && describe && strcasecmp(ds, RRA_TYPE_NAME_FILE) == 0)
					describe_file_object(payload, plen);
				pim_kind_t pkind;
				if (vs == RRA_OK && (describe || canon_dir) && pim_kind_from_datastore(ds, &pkind)) {
					/* UNVERIFIED decoders: see docs/design/RRA_PIM_READ.md */
					pim_ingest_result_t pres;
					pim_decoded_t pdec;
					snprintf(e.datastore, sizeof(e.datastore), "%.*s", (int)sizeof(e.datastore) - 1, ds);
					rra_status_t is = pim_ingest_object(canon_dir ? &canon : NULL, &e, payload, plen, have_tz ? &tz : NULL,
						&pres, &pdec);
					printf("      UNVERIFIED decode: %s, %u warning(s), %u unmapped propert%s", pim_decode_state_str(pres.state),
						pres.warnings, pres.unmapped, pres.unmapped == 1 ? "y" : "ies");
					if (canon_dir)
						printf("; canonical item %s%s", pres.uid,
							pres.stored ? (pres.changed ? " stored" : " unchanged") : " NOT STORED");
					printf("\n");
					if (is == RRA_OK || is == RRA_ERR_STORE) {
						print_indented(pdec.notes, "\n", "        ");
						if (describe) {
							pim_record_t rec;
							pim_record_parse(payload, plen, &rec);
							pim_record_dump(stdout, &rec,
								pkind == PIM_KIND_CONTACT ? pim_contact_property_name
								: pkind == PIM_KIND_APPOINTMENT ? pim_appointment_property_name : pim_task_property_name);
							pim_record_free(&rec);
							print_indented(pdec.text, "\r\n", "        | ");
						}
					}
					if (is == RRA_ERR_STORE)
						canon_failed = true;
					pim_decoded_free(&pdec);
				}
				free(payload);
			}
		}

		/* Keep the report with the capture. */
		char dir[900], path[1024], stamp[32];
		rra_store_datastore_dir(&store, "_reports", dir, sizeof(dir));
		time_t now = time(NULL);
		struct tm tmv;
		gmtime_r(&now, &tmv);
		strftime(stamp, sizeof(stamp), "%Y%m%dT%H%M%SZ", &tmv);
		char mk[1024];
		snprintf(mk, sizeof(mk), "%s", dir);
		for (char *p = mk + 1; *p; p++)
			if (*p == '/') { *p = '\0'; mkdir(mk, 0700); *p = '/'; }
		mkdir(mk, 0700);
		snprintf(path, sizeof(path), "%s/%s.txt", dir, stamp);
		FILE *rf = fopen(path, "w");
		if (rf) {
			fprintf(rf, "device: \"%s\" at %s, host %s\nCeStartReplication result: 0x%08x\n\n", device_name, device_ip, local_ip,
				report.start_replication_result);
			rra_report_print(rf, &report.tx, true);
			fclose(rf);
			printf("report saved: %s\n", path);
		}
	}
	if (tctx.f)
		fclose(tctx.f);

	if (canon_dir && !no_store)
		printf("canonical store (provisional layout): %s, %llu item(s) written, %llu unchanged%s\n", canon_dir,
			(unsigned long long)canon.items_written, (unsigned long long)canon.items_unchanged,
			canon_failed ? ", SOME ITEMS NOT STORED" : "");
	int rc = (st != RRA_OK) ? 1 : (rra_report_all_ok(&report.tx) && !canon_failed ? 0 : 3);
	rra_pull_report_free(&report);
	return rc;
}
