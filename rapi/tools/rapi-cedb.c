/* SPDX-License-Identifier: MIT */
/*
 * rapi-cedb — the "database microscope" (roadmap WP5): list a device's CEDB
 * databases, inspect their metadata, and dump their records in text, JSON or
 * raw hex. Those commands are read-only. The WRITE commands further down
 * (create-db, write, delete-record, delete-db, selftest — WP9) change the
 * device and refuse to run without --allow-write / --allow-delete.
 *
 * This is how we learn what the device's real databases look like (property
 * IDs, types, what PIM data lives where) before WP8 builds anything on top
 * of them, and the first thing to run against hardware to confirm the
 * wire shapes in docs/architecture/RAPI.md.
 *
 * Usage:
 *   rapi-cedb <device_ip> ls      [--type N] [--fad FLAGS] [--enum]
 *   rapi-cedb <device_ip> info    <oid>
 *   rapi-cedb <device_ip> records <oid|@name> [--limit N] [--sort PROPID] [--open-flags N]
 *   rapi-cedb <device_ip> dump    <oid|@name> [--format text|json|hex] [same options]
 *   rapi-cedb <device_ip> dump-all --out DIR [--format json|text|hex] [--type N]
 *
 *   <oid|@name>   a database OID (decimal or 0x hex, as `ls` prints it), or
 *                 @NAME to open by name. By-name is EXPERIMENTAL: the original
 *                 SynCE tooling recorded it as not working over RAPI — a
 *                 failure here is a finding worth noting, not a tool bug.
 *   --open-flags  OpenDatabase flags; default 1 (AUTOINCREMENT, so successive
 *                 reads advance). 0 is allowed — you'll then see the same
 *                 record repeatedly, and this tool stops when it notices.
 *   --sort        sort-order property ID to open with (default 0 = physical
 *                 order). Must be one `ls` shows for that database, or the
 *                 open fails.
 *   --read-flags  ReadRecordProps' own flags word (default 1, as the original
 *                 passes). Independent of --open-flags.
 *   --limit       stop after N records (default: all)
 *   --seek SPEC   (records/dump/dump-all) seek before reading (repeatable; applied in order): begin | end |
 *                 oid:N | cur:+N / cur:-N. Prints the seek's result (oid, index).
 *                 Value seeks aren't available over RAPI.
 *   --fad FLAGS   (ls) which fields to request from FindAllDatabases, as a
 *                 CEDB_FAD_* bitmask (default 0x1ff = all; 0x4 = name only).
 *                 Fields not requested print as '-'. Exercises the wire's
 *                 per-flag field ordering.
 *   --enum        (ls) enumerate with FindFirst/FindNext + OidGetInfo instead,
 *                 and cross-check the result against FindAllDatabases.
 *
 * WRITE commands (source-derived wire shapes, NOT hardware-confirmed until
 * `selftest` has passed on a real device):
 *   rapi-cedb <device_ip> selftest  --allow-write --allow-delete [--keep]
 *   rapi-cedb <device_ip> create-db <name> [--type N] [--sortspec PROPID[:FLAGS]]...   --allow-write
 *   rapi-cedb <device_ip> write <oid|@name> [--record OID] [--prop ID:TYPE:VALUE]...
 *                               [--del ID:TYPE]... [--no-verify]                      --allow-write
 *   rapi-cedb <device_ip> delete-record <oid|@name> <record_oid>                       --allow-delete
 *   rapi-cedb <device_ip> delete-db <oid> --confirm-name NAME                          --allow-delete
 *
 *   selftest      creates a scratch database "SyncdSelfTest" (type 31337),
 *                 writes/updates/deletes in it with read-back checks, and
 *                 removes it again. Touches nothing else. --keep leaves the
 *                 database behind for inspection.
 *   --prop        ID is the property id (the high word of the CEPROPID); TYPE
 *                 is i2|i4|ui2|ui4|bool|r8|ft|str|blob; VALUE is a number,
 *                 text (str), hex digits (blob) or a 64-bit FILETIME (ft).
 *                 e.g. --prop 1:str:"hello world" --prop 2:ui4:42 --prop 3:blob:00ff10
 *   --del         remove property ID of TYPE from the record (CEDB_PROPDELETE).
 *   --record      the record to update; without it `write` creates a new one.
 *   --no-verify   skip the seek + read-back comparison after a write.
 *   delete-db     needs --confirm-name with the database's exact name, as a
 *                 guard against deleting the wrong OID.
 *
 * Credentials: --password-fd N / -W / $SYNCD_PASSWORD, plus -k KEY
 * (see tool_creds.h). Never on argv.
 *
 * PRIVACY: databases hold contacts, calendar, mail, tasks. `dump-all` writes
 * into a directory it creates 0700 with files 0600 and refuses a directory
 * that is group/world accessible. `dump` writes to stdout, so mind your
 * umask and redirections.
 */
#define _DEFAULT_SOURCE
#include "../ops/cedb_ops.h"
#include "tool_creds.h"
#include "../../support/version_flag.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

typedef enum { FMT_TEXT, FMT_JSON, FMT_HEX } format_t;

#define MAX_WRITE_PROPS 64

typedef struct {
	uint32_t type;
	uint32_t sort_propid;
	uint32_t open_flags;
	uint32_t read_flags; /* ReadRecordProps' own flags word — independent of open_flags */
	uint32_t limit; /* 0 = unlimited */
	format_t format;
	const char *out_dir;
	uint16_t fad;
	bool use_enum;
	const char *seek_specs[8]; /* applied in order, so e.g. "end" then "cur:-2" works */
	int seek_count;
	/* write commands */
	bool allow_write, allow_delete, no_verify, keep;
	uint32_t record_oid;
	const char *confirm_name;
	const char *prop_specs[MAX_WRITE_PROPS]; /* --prop and --del, in command-line order */
	bool prop_is_del[MAX_WRITE_PROPS];
	int prop_count;
	const char *sort_specs[CEDB_MAX_SORT_ORDER];
	int sort_count;
} opts_t;

#define MAX_RECORDS_SANITY 10000000u
#define MAX_CONSECUTIVE_MALFORMED 16

/* ------------------------------------------------------------ formatting */

static void print_hex(FILE *f, const uint8_t *p, size_t n, size_t max)
{
	size_t shown = n < max ? n : max;
	for (size_t i = 0; i < shown; i++)
		fprintf(f, "%02x", p[i]);
	if (shown < n)
		fprintf(f, "...(+%zu)", n - shown);
}

static void print_text_escaped(FILE *f, const char *s)
{
	fputc('"', f);
	for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
		if (*p == '"' || *p == '\\')
			fprintf(f, "\\%c", *p);
		else if (*p == '\n')
			fputs("\\n", f);
		else if (*p == '\r')
			fputs("\\r", f);
		else if (*p < 0x20)
			fprintf(f, "\\x%02x", *p);
		else
			fputc(*p, f);
	}
	fputc('"', f);
}

static void print_json_string(FILE *f, const char *s)
{
	fputc('"', f);
	for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
		switch (*p) {
		case '"':  fputs("\\\"", f); break;
		case '\\': fputs("\\\\", f); break;
		case '\n': fputs("\\n", f); break;
		case '\r': fputs("\\r", f); break;
		case '\t': fputs("\\t", f); break;
		default:
			if (*p < 0x20)
				fprintf(f, "\\u%04x", *p);
			else
				fputc(*p, f); /* UTF-8 passes through; JSON allows it */
		}
	}
	fputc('"', f);
}

/* FILETIME (100ns since 1601) -> "YYYY-MM-DDTHH:MM:SSZ", or "" if out of range. */
static void filetime_iso(uint32_t lo, uint32_t hi, char *out, size_t out_size)
{
	const uint64_t epoch_diff = 116444736000000000ULL;
	uint64_t ticks = ((uint64_t)hi << 32) | lo;
	out[0] = '\0';
	if (ticks < epoch_diff)
		return;
	time_t secs = (time_t)((ticks - epoch_diff) / 10000000ULL);
	struct tm tmv;
	if (gmtime_r(&secs, &tmv))
		strftime(out, out_size, "%Y-%m-%dT%H:%M:%SZ", &tmv);
}

static void print_value_text(FILE *f, const cedb_prop_t *p)
{
	if (p->empty) {
		fputs("(empty)", f);
		return;
	}
	char iso[32];
	switch (p->type) {
	case CEDB_V_I2:
	case CEDB_V_I4:
		fprintf(f, "%d", p->i);
		break;
	case CEDB_V_UI2:
	case CEDB_V_UI4:
		fprintf(f, "%u (0x%x)", p->u, p->u);
		break;
	case CEDB_V_BOOL:
		fprintf(f, "%s (%u)", p->u ? "true" : "false", p->u);
		break;
	case CEDB_V_R8:
		fprintf(f, "%.17g", p->r8);
		break;
	case CEDB_V_FILETIME:
		filetime_iso(p->filetime_lo, p->filetime_hi, iso, sizeof(iso));
		fprintf(f, "0x%08x%08x%s%s", p->filetime_hi, p->filetime_lo, iso[0] ? " = " : "", iso);
		break;
	case CEDB_V_LPWSTR:
		print_text_escaped(f, p->str ? p->str : "");
		break;
	case CEDB_V_BLOB:
		fprintf(f, "%u bytes: ", p->blob_len);
		print_hex(f, p->blob, p->blob_len, 48);
		break;
	case CEDB_V_UNKNOWN:
		fputs("raw ", f);
		print_hex(f, p->raw_value, 8, 8);
		break;
	}
}

static void print_record_text(FILE *f, const cedb_record_t *r, uint32_t index)
{
	fprintf(f, "record #%u  oid=0x%08x  props=%u\n", index, r->oid, (unsigned)r->count);
	for (uint16_t i = 0; i < r->count; i++) {
		const cedb_prop_t *p = &r->props[i];
		fprintf(f, "  [%2u] id=0x%04x type=%s%s", (unsigned)i, (unsigned)(p->propid >> 16),
			cedb_value_type_str(p->type), "");
		if (p->type == CEDB_V_UNKNOWN)
			fprintf(f, "(0x%04x)", p->type_raw);
		if (p->flags)
			fprintf(f, " flags=0x%04x%s%s", p->flags,
				(p->flags & CEDB_PROPDELETE) ? " DELETE" : "",
				(p->flags & CEDB_PROPNOTFOUND) ? " NOTFOUND" : "");
		fputs("  ", f);
		print_value_text(f, p);
		fputc('\n', f);
	}
}

static void print_record_hex(FILE *f, const cedb_record_t *r, uint32_t index)
{
	fprintf(f, "record #%u  oid=0x%08x  props=%u  buffer=%u bytes\n", index, r->oid, (unsigned)r->count,
		r->raw_len);
	for (uint32_t off = 0; off < r->raw_len; off += 16) {
		fprintf(f, "  %04x: ", off);
		uint32_t n = r->raw_len - off < 16 ? r->raw_len - off : 16;
		for (uint32_t i = 0; i < 16; i++) {
			if (i < n)
				fprintf(f, "%02x ", r->raw[off + i]);
			else
				fputs("   ", f);
		}
		fputc(' ', f);
		for (uint32_t i = 0; i < n; i++)
			fputc(isprint(r->raw[off + i]) ? r->raw[off + i] : '.', f);
		fputc('\n', f);
	}
}

static void print_record_json(FILE *f, const cedb_record_t *r, bool first)
{
	fprintf(f, "%s  {\"oid\": %u, \"oid_hex\": \"0x%08x\", \"props\": [", first ? "" : ",\n", r->oid, r->oid);
	for (uint16_t i = 0; i < r->count; i++) {
		const cedb_prop_t *p = &r->props[i];
		fprintf(f, "%s\n    {\"id\": %u, \"propid\": %u, \"propid_hex\": \"0x%08x\", \"type\": \"%s\", "
			"\"type_raw\": %u, \"flags\": %u",
			i ? "," : "", (unsigned)(p->propid >> 16), p->propid, p->propid, cedb_value_type_str(p->type),
			(unsigned)p->type_raw, (unsigned)p->flags);
		if (p->empty) {
			fputs(", \"empty\": true", f);
		} else {
			fputs(", \"value\": ", f);
			char iso[32];
			switch (p->type) {
			case CEDB_V_I2:
			case CEDB_V_I4:
				fprintf(f, "%d", p->i);
				break;
			case CEDB_V_UI2:
			case CEDB_V_UI4:
				fprintf(f, "%u", p->u);
				break;
			case CEDB_V_BOOL:
				fputs(p->u ? "true" : "false", f);
				break;
			case CEDB_V_R8:
				fprintf(f, "%.17g", p->r8); /* NaN/Inf aren't valid JSON; CE doesn't store them in practice */
				break;
			case CEDB_V_FILETIME:
				filetime_iso(p->filetime_lo, p->filetime_hi, iso, sizeof(iso));
				fprintf(f, "{\"lo\": %u, \"hi\": %u, \"iso\": \"%s\"}", p->filetime_lo, p->filetime_hi, iso);
				break;
			case CEDB_V_LPWSTR:
				print_json_string(f, p->str ? p->str : "");
				break;
			case CEDB_V_BLOB:
				fputc('"', f);
				print_hex(f, p->blob, p->blob_len, p->blob_len);
				fputc('"', f);
				break;
			case CEDB_V_UNKNOWN:
				fputc('"', f);
				print_hex(f, p->raw_value, 8, 8);
				fputc('"', f);
				break;
			}
		}
		fputc('}', f);
	}
	fputs("\n  ]}", f);
}

/* --------------------------------------------------------------- helpers */

static void report(const char *what, cedb_status_t st, uint32_t last_error)
{
	fprintf(stderr, "%s failed: %s", what, cedb_status_str(st));
	if (st == CEDB_ERR_DEVICE || st == CEDB_ERR_PROTOCOL)
		fprintf(stderr, " (0x%08x)", last_error);
	fputc('\n', stderr);
}

/* "0x1234", "4660", or "@name". */
static bool parse_target(const char *s, uint32_t *oid, const char **name)
{
	*oid = 0;
	*name = NULL;
	if (s[0] == '@') {
		if (s[1] == '\0')
			return false;
		*name = s + 1;
		return true;
	}
	char *end = NULL;
	errno = 0;
	unsigned long v = strtoul(s, &end, 0);
	if (errno || !end || *end != '\0' || v == 0 || v > 0xFFFFFFFFul)
		return false;
	*oid = (uint32_t)v;
	return true;
}

/* begin | end | oid:N | cur:+N | cur:-N */
static bool parse_seek(const char *spec, uint32_t *type, uint32_t *value)
{
	*value = 0;
	if (!strcmp(spec, "begin")) {
		*type = CEDB_SEEK_BEGINNING;
		return true;
	}
	if (!strcmp(spec, "end")) {
		*type = CEDB_SEEK_END;
		return true;
	}
	char *end = NULL;
	if (!strncmp(spec, "oid:", 4)) {
		unsigned long v = strtoul(spec + 4, &end, 0);
		if (!end || *end != '\0' || spec[4] == '\0')
			return false;
		*type = CEDB_SEEK_CEOID;
		*value = (uint32_t)v;
		return true;
	}
	if (!strncmp(spec, "cur:", 4)) {
		long v = strtol(spec + 4, &end, 0);
		if (!end || *end != '\0' || spec[4] == '\0')
			return false;
		*type = CEDB_SEEK_CURRENT;
		*value = (uint32_t)(int32_t)v; /* a signed offset on the wire */
		return true;
	}
	return false;
}

static void sanitize_for_filename(const char *in, char *out, size_t out_size)
{
	size_t i = 0;
	for (; in[i] && i + 1 < out_size; i++) {
		unsigned char c = (unsigned char)in[i];
		out[i] = (isalnum(c) || c == '.' || c == '-') ? (char)c : '_';
	}
	out[i] = '\0';
}

/*
 * Opens one database and writes every record to `out` in the chosen format.
 * Stops at end of data, `limit`, or when it detects the cursor isn't moving
 * (open flags 0). A malformed record is reported and skipped — the handle
 * has advanced, so reading can continue.
 */
static bool dump_database(rapi_session_t *s, uint32_t oid, const char *name, const opts_t *o, FILE *out,
	uint32_t *out_count, uint32_t *out_malformed)
{
	rapi_handle_t h;
	uint32_t resolved_oid = oid, le = 0;
	cedb_status_t st = rapi_op_open_database(s, oid, name, o->sort_propid, o->open_flags, &h, &resolved_oid, &le);
	if (st != CEDB_OK) {
		report("open database", st, le);
		return false;
	}

	if (name && resolved_oid)
		fprintf(stderr, "opened by name '%s' -> oid=0x%08x\n", name, resolved_oid);

	for (int k = 0; k < o->seek_count; k++) {
		const char *spec = o->seek_specs[k];
		uint32_t seek_type = 0, seek_value = 0, seek_oid = 0, seek_index = 0;
		if (!parse_seek(spec, &seek_type, &seek_value)) {
			fprintf(stderr, "bad --seek '%s' (want begin | end | oid:N | cur:+N | cur:-N)\n", spec);
			rapi_op_close_handle(s, h, NULL);
			return false;
		}
		st = rapi_op_seek_database(s, h, seek_type, seek_value, &seek_oid, &seek_index, &le);
		if (st != CEDB_OK) {
			fprintf(stderr, "seek %s: ", spec);
			report("seek", st, le);
			rapi_op_close_handle(s, h, NULL);
			return false;
		}
		fprintf(stderr, "seek %s -> oid=0x%08x index=%u\n", spec, seek_oid, seek_index);
	}

	if (o->format == FMT_JSON)
		fputs("[\n", out);

	uint32_t index = 0, malformed = 0, consecutive_bad = 0, last_oid = 0;
	bool ok = true;
	for (;;) {
		if (o->limit && index + malformed >= o->limit)
			break;
		if (index + malformed >= MAX_RECORDS_SANITY) {
			fprintf(stderr, "stopping at the %u-record sanity limit\n", MAX_RECORDS_SANITY);
			break;
		}

		cedb_record_t rec;
		st = rapi_op_read_record_props(s, h, o->read_flags, &rec, &le);
		if (st == CEDB_END) {
			/* Surface the end marker: whether the device always uses
			 * ERROR_NO_MORE_ITEMS here is something we're still pinning down. */
			fprintf(stderr, "(end of data, last_error=0x%08x)\n", le);
			break;
		}
		if (st == CEDB_ERR_MALFORMED) {
			malformed++;
			fprintf(stderr, "warning: record %u had a malformed property buffer; skipped\n", index + malformed);
			if (++consecutive_bad >= MAX_CONSECUTIVE_MALFORMED) {
				fprintf(stderr, "too many consecutive malformed records; giving up on this database\n");
				ok = false;
				break;
			}
			continue;
		}
		if (st != CEDB_OK) {
			report("read record", st, le);
			ok = false;
			break;
		}
		consecutive_bad = 0;

		if (index > 0 && rec.oid == last_oid && !(o->open_flags & CEDB_OPEN_AUTOINCREMENT)) {
			fprintf(stderr, "same record returned again — the cursor isn't advancing (open flags 0?); stopping\n");
			cedb_record_free(&rec);
			break;
		}
		last_oid = rec.oid;

		switch (o->format) {
		case FMT_TEXT: print_record_text(out, &rec, index); break;
		case FMT_HEX:  print_record_hex(out, &rec, index); break;
		case FMT_JSON: print_record_json(out, &rec, index == 0); break;
		}
		cedb_record_free(&rec);
		index++;
	}

	if (o->format == FMT_JSON)
		fputs(index ? "\n]\n" : "]\n", out);

	rapi_op_close_handle(s, h, NULL);
	if (out_count)
		*out_count = index;
	if (out_malformed)
		*out_malformed = malformed;
	return ok;
}

/* -------------------------------------------------------------- commands */

static void print_u32_or_dash(uint16_t valid, uint16_t bit, uint32_t v, int width)
{
	if (valid & bit)
		printf("%-*u  ", width, v);
	else
		printf("%-*s  ", width, "-");
}

static int print_database_table(const cedb_dbinfo_t *list, uint16_t count)
{
	printf("%-10s  %-10s  %-8s  %-8s  %-5s  %-20s  %s\n", "OID", "TYPE", "RECORDS", "SIZE", "SORTS", "MODIFIED (UTC)", "NAME");
	for (uint16_t i = 0; i < count; i++) {
		const cedb_dbinfo_t *d = &list[i];
		uint16_t v = d->valid_fields;
		if (v & CEDB_FAD_OID)
			printf("0x%08x  ", d->oid);
		else
			printf("%-10s  ", "-");
		print_u32_or_dash(v, CEDB_FAD_TYPE, d->type, 10);
		print_u32_or_dash(v, CEDB_FAD_NUM_RECORDS, d->num_records, 8);
		print_u32_or_dash(v, CEDB_FAD_SIZE, d->size, 8);
		print_u32_or_dash(v, CEDB_FAD_NUM_SORT_ORDER, d->num_sort_order, 5);
		{
			char iso[32] = "";
			if (v & CEDB_FAD_LAST_MODIFIED)
				filetime_iso(d->last_mod_lo, d->last_mod_hi, iso, sizeof(iso));
			printf("%-20s  ", iso[0] ? iso : "-");
		}
		printf("%s\n", (v & CEDB_FAD_NAME) && d->name ? d->name : "-");
		if (v & CEDB_FAD_SORT_SPECS) {
			unsigned n = (v & CEDB_FAD_NUM_SORT_ORDER) ? d->num_sort_order : 0;
			for (unsigned j = 0; j < n && j < CEDB_MAX_SORT_ORDER; j++)
				printf("            sort[%u]: propid=0x%08x flags=0x%x\n", j, d->sort[j].propid,
					d->sort[j].flags);
		}
	}
	printf("(%u database%s)\n", (unsigned)count, count == 1 ? "" : "s");
	return 0;
}

/*
 * --enum: walk FindFirst/FindNext, look each OID up with OidGetInfo, then
 * cross-check against FindAllDatabases. Two different opcode families
 * describing the same set is the cheapest consistency test available.
 */
static int cmd_ls_enum(rapi_session_t *s, const opts_t *o)
{
	enum { MAX_ENUM = 4096 };
	uint32_t *oids = calloc(MAX_ENUM, sizeof(*oids));
	if (!oids)
		return 1;
	uint32_t n = 0, le = 0;

	rapi_handle_t eh;
	cedb_status_t st = rapi_op_find_first_database(s, o->type, &eh, &le);
	if (st != CEDB_OK) {
		report("FindFirstDatabase", st, le);
		free(oids);
		return 1;
	}
	uint32_t oid;
	while ((st = rapi_op_find_next_database(s, eh, &oid, &le)) == CEDB_OK && n < MAX_ENUM)
		oids[n++] = oid;
	if (st != CEDB_END && st != CEDB_OK)
		report("FindNextDatabase", st, le);
	else if (st == CEDB_END)
		fprintf(stderr, "(enumeration ended with last_error=0x%08x)\n", le);
	rapi_op_close_handle(s, eh, NULL);

	printf("%-10s  %-10s  %-8s  %s\n", "OID", "TYPE", "RECORDS", "NAME (via OidGetInfo)");
	for (uint32_t i = 0; i < n; i++) {
		cedb_oidinfo_t info;
		st = rapi_op_oid_get_info(s, oids[i], &info, &le);
		if (st == CEDB_OK && info.obj_type == CEDB_OBJTYPE_DATABASE)
			printf("0x%08x  %-10u  %-8u  %s\n", oids[i], info.db.type, (unsigned)info.db.num_records,
				info.db.name ? info.db.name : "");
		else
			printf("0x%08x  (OidGetInfo: %s, objtype %u)\n", oids[i], cedb_status_str(st),
				(unsigned)info.obj_type);
		cedb_oidinfo_free(&info);
	}
	printf("(%u database%s via FindFirst/FindNext)\n", n, n == 1 ? "" : "s");

	cedb_dbinfo_t *list = NULL;
	uint16_t count = 0;
	st = rapi_op_find_all_databases(s, o->type, CEDB_FAD_OID | CEDB_FAD_NAME, &list, &count, &le);
	int rc = 0;
	if (st != CEDB_OK) {
		report("cross-check FindAllDatabases", st, le);
		rc = 1;
	} else {
		uint32_t only_enum = 0, only_all = 0;
		for (uint32_t i = 0; i < n; i++) {
			bool found = false;
			for (uint16_t j = 0; j < count; j++)
				if (list[j].oid == oids[i])
					found = true;
			if (!found) {
				printf("  in enumeration but not FindAll: 0x%08x\n", oids[i]);
				only_enum++;
			}
		}
		for (uint16_t j = 0; j < count; j++) {
			bool found = false;
			for (uint32_t i = 0; i < n; i++)
				if (list[j].oid == oids[i])
					found = true;
			if (!found) {
				printf("  in FindAll but not enumeration: 0x%08x %s\n", list[j].oid, list[j].name);
				only_all++;
			}
		}
		printf("cross-check: enumeration %u, FindAll %u, mismatches %u -> %s\n", n, (unsigned)count,
			only_enum + only_all, (only_enum + only_all) ? "DIFFER" : "agree");
		rc = (only_enum + only_all) ? 1 : 0;
	}
	cedb_dbinfo_list_free(list, count);
	free(oids);
	return rc;
}

static int cmd_ls(rapi_session_t *s, const opts_t *o)
{
	if (o->use_enum)
		return cmd_ls_enum(s, o);

	cedb_dbinfo_t *list = NULL;
	uint16_t count = 0;
	uint32_t le = 0;
	cedb_status_t st = rapi_op_find_all_databases(s, o->type, o->fad, &list, &count, &le);
	if (st != CEDB_OK) {
		report("FindAllDatabases", st, le);
		return 1;
	}
	print_database_table(list, count);
	cedb_dbinfo_list_free(list, count);
	return 0;
}

static int cmd_info(rapi_session_t *s, uint32_t oid)
{
	cedb_oidinfo_t info;
	uint32_t le = 0;
	cedb_status_t st = rapi_op_oid_get_info(s, oid, &info, &le);
	if (st != CEDB_OK) {
		report("CeOidGetInfo", st, le);
		return 1;
	}

	printf("OID 0x%08x: ", oid);
	switch (info.obj_type) {
	case CEDB_OBJTYPE_DATABASE: {
		const cedb_dbinfo_t *d = &info.db;
		printf("database\n  name:         %s\n  flags:        0x%08x\n  type:         %u\n  records:      %u\n"
		       "  size:         %u\n  sort orders:  %u\n",
			d->name ? d->name : "", d->flags, d->type, (unsigned)d->num_records, d->size,
			(unsigned)d->num_sort_order);
		char iso[32];
		filetime_iso(d->last_mod_lo, d->last_mod_hi, iso, sizeof(iso));
		printf("  modified:     0x%08x%08x %s\n", d->last_mod_hi, d->last_mod_lo, iso);
		for (unsigned j = 0; j < d->num_sort_order && j < CEDB_MAX_SORT_ORDER; j++)
			printf("  sort[%u]:      propid=0x%08x flags=0x%x\n", j, d->sort[j].propid, d->sort[j].flags);
		break;
	}
	case CEDB_OBJTYPE_RECORD:
		printf("record, parent database OID 0x%08x\n", info.record_parent_oid);
		break;
	case CEDB_OBJTYPE_FILE:
		printf("file (use the file tools for details)\n");
		break;
	case CEDB_OBJTYPE_DIRECTORY:
		printf("directory (use the file tools for details)\n");
		break;
	case CEDB_OBJTYPE_DELETED:
		printf("deleted object\n");
		break;
	default:
		printf("object type %u\n", (unsigned)info.obj_type);
		break;
	}
	cedb_oidinfo_free(&info);
	return 0;
}

static int cmd_dump(rapi_session_t *s, const char *target, const opts_t *o)
{
	uint32_t oid;
	const char *name;
	if (!parse_target(target, &oid, &name)) {
		fprintf(stderr, "bad database target '%s' (want an OID like 0x1234, or @name)\n", target);
		return 2;
	}
	uint32_t count = 0, malformed = 0;
	bool ok = dump_database(s, oid, name, o, stdout, &count, &malformed);
	fprintf(stderr, "(%u record%s%s)\n", count, count == 1 ? "" : "s",
		malformed ? ", some skipped as malformed" : "");
	return ok ? 0 : 1;
}

static int ensure_private_dir(const char *dir)
{
	struct stat st;
	if (stat(dir, &st) == 0) {
		if (!S_ISDIR(st.st_mode)) {
			fprintf(stderr, "%s exists and is not a directory\n", dir);
			return -1;
		}
		if (st.st_mode & (S_IRWXG | S_IRWXO)) {
			fprintf(stderr, "refusing to write database dumps into %s: it is accessible to group/other "
				"(mode %04o). Dumps contain personal data; use a 0700 directory.\n",
				dir, (unsigned)(st.st_mode & 07777));
			return -1;
		}
		return 0;
	}
	if (mkdir(dir, 0700) != 0) {
		fprintf(stderr, "cannot create %s: %s\n", dir, strerror(errno));
		return -1;
	}
	return 0;
}

static int cmd_dump_all(rapi_session_t *s, const opts_t *o)
{
	if (!o->out_dir) {
		fprintf(stderr, "dump-all needs --out DIR\n");
		return 2;
	}
	if (ensure_private_dir(o->out_dir) != 0)
		return 1;

	cedb_dbinfo_t *list = NULL;
	uint16_t count = 0;
	uint32_t le = 0;
	cedb_status_t st = rapi_op_find_all_databases(s, o->type, CEDB_FAD_ALL, &list, &count, &le);
	if (st != CEDB_OK) {
		report("FindAllDatabases", st, le);
		return 1;
	}

	const char *ext = o->format == FMT_JSON ? "json" : o->format == FMT_HEX ? "hex" : "txt";
	int failures = 0;
	for (uint16_t i = 0; i < count; i++) {
		const cedb_dbinfo_t *d = &list[i];
		char safe[96], path[1024];
		sanitize_for_filename(d->name ? d->name : "unnamed", safe, sizeof(safe));
		snprintf(path, sizeof(path), "%s/%08x_%s.%s", o->out_dir, d->oid, safe, ext);

		int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
		if (fd < 0) {
			fprintf(stderr, "cannot create %s: %s\n", path, strerror(errno));
			failures++;
			continue;
		}
		fchmod(fd, 0600);
		FILE *f = fdopen(fd, "w");
		if (!f) {
			close(fd);
			failures++;
			continue;
		}

		uint32_t n = 0, bad = 0;
		bool ok = dump_database(s, d->oid, NULL, o, f, &n, &bad);
		fclose(f);
		printf("%-40s %s  %u record%s%s%s\n", d->name ? d->name : "(no name)", ok ? "ok  " : "FAIL", n,
			n == 1 ? "" : "s", bad ? " (+malformed skipped)" : "", ok ? "" : "  -- see errors above");
		if (!ok)
			failures++;
	}
	printf("%u database%s -> %s\n", (unsigned)count, count == 1 ? "" : "s", o->out_dir);
	cedb_dbinfo_list_free(list, count);
	return failures ? 1 : 0;
}

/* ------------------------------------------------- write commands (WP9) */

static bool require_write(const opts_t *o, const char *cmd)
{
	if (o->allow_write)
		return true;
	fprintf(stderr, "%s changes the device; re-run with --allow-write\n", cmd);
	return false;
}

static bool require_delete(const opts_t *o, const char *cmd)
{
	if (o->allow_delete)
		return true;
	fprintf(stderr, "%s deletes data on the device; re-run with --allow-delete\n", cmd);
	return false;
}

static bool hex_nibble(char c, uint8_t *out)
{
	if (c >= '0' && c <= '9') *out = (uint8_t)(c - '0');
	else if (c >= 'a' && c <= 'f') *out = (uint8_t)(c - 'a' + 10);
	else if (c >= 'A' && c <= 'F') *out = (uint8_t)(c - 'A' + 10);
	else return false;
	return true;
}

/* "ID:TYPE:VALUE" (or "ID:TYPE" for a delete). On success a blob's bytes are
 * malloc'd into *out_owned (the caller frees it after the write). */
static bool parse_prop_spec(const char *spec, bool is_del, cedb_write_prop_t *p, uint8_t **out_owned)
{
	memset(p, 0, sizeof(*p));
	*out_owned = NULL;

	char *end = NULL;
	errno = 0;
	unsigned long id = strtoul(spec, &end, 0);
	if (errno || end == spec || *end != ':' || id > 0xFFFFul)
		return false;
	p->id = (uint16_t)id;

	const char *type = end + 1;
	const char *colon = strchr(type, ':');
	size_t type_len = colon ? (size_t)(colon - type) : strlen(type);
	const char *val = colon ? colon + 1 : NULL;

	static const struct { const char *name; cedb_value_type_t type; } types[] = {
		{ "i2", CEDB_V_I2 }, { "i4", CEDB_V_I4 }, { "ui2", CEDB_V_UI2 }, { "ui4", CEDB_V_UI4 },
		{ "bool", CEDB_V_BOOL }, { "r8", CEDB_V_R8 }, { "ft", CEDB_V_FILETIME },
		{ "str", CEDB_V_LPWSTR }, { "blob", CEDB_V_BLOB },
	};
	p->type = CEDB_V_UNKNOWN;
	for (size_t i = 0; i < sizeof(types) / sizeof(types[0]); i++) {
		if (strlen(types[i].name) == type_len && !strncmp(type, types[i].name, type_len))
			p->type = types[i].type;
	}
	if (p->type == CEDB_V_UNKNOWN)
		return false;

	if (is_del) {
		if (val)
			return false; /* a delete takes no value */
		p->flags = CEDB_PROPDELETE;
		return true;
	}
	if (!val)
		return false;

	errno = 0;
	switch (p->type) {
	case CEDB_V_I2:
	case CEDB_V_I4: {
		long long v = strtoll(val, &end, 0);
		if (errno || end == val || *end != '\0' || v < INT32_MIN || v > INT32_MAX)
			return false;
		p->i = (int32_t)v;
		return true;
	}
	case CEDB_V_UI2:
	case CEDB_V_UI4:
	case CEDB_V_BOOL: {
		unsigned long long v = strtoull(val, &end, 0);
		if (errno || end == val || *end != '\0' || v > 0xFFFFFFFFull || val[0] == '-')
			return false;
		p->u = (uint32_t)v;
		return true;
	}
	case CEDB_V_R8:
		p->r8 = strtod(val, &end);
		return !errno && end != val && *end == '\0';
	case CEDB_V_FILETIME: {
		unsigned long long v = strtoull(val, &end, 0);
		if (errno || end == val || *end != '\0' || val[0] == '-')
			return false;
		p->filetime_lo = (uint32_t)(v & 0xFFFFFFFFull);
		p->filetime_hi = (uint32_t)(v >> 32);
		return true;
	}
	case CEDB_V_LPWSTR:
		p->str = val;
		return true;
	case CEDB_V_BLOB: {
		size_t n = strlen(val);
		if (n % 2)
			return false;
		uint8_t *b = malloc(n / 2 + 1);
		if (!b)
			return false;
		for (size_t i = 0; i < n / 2; i++) {
			uint8_t hi, lo;
			if (!hex_nibble(val[2 * i], &hi) || !hex_nibble(val[2 * i + 1], &lo)) {
				free(b);
				return false;
			}
			b[i] = (uint8_t)((hi << 4) | lo);
		}
		p->blob = b;
		p->blob_len = (uint32_t)(n / 2);
		*out_owned = b;
		return true;
	}
	case CEDB_V_UNKNOWN:
		break;
	}
	return false;
}

/* Seeks `h` to `record_oid`, reads it and prints it to `f` (the stream the
 * diagnostics it explains went to, so the two stay in order). */
static void show_record(FILE *f, rapi_session_t *s, rapi_handle_t h, uint32_t record_oid)
{
	uint32_t le = 0, got = 0;
	cedb_record_t rec;
	if (rapi_op_seek_database(s, h, CEDB_SEEK_CEOID, record_oid, &got, NULL, &le) != CEDB_OK ||
	    rapi_op_read_record_props(s, h, CEDB_READ_ALLOWREALLOC, &rec, &le) != CEDB_OK) {
		fprintf(f, "  (could not read record 0x%08x back, last_error=0x%08x)\n", record_oid, le);
		return;
	}
	print_record_text(f, &rec, 0);
	fflush(f);
	cedb_record_free(&rec);
}

static int cmd_create_db(rapi_session_t *s, const char *name, const opts_t *o)
{
	if (!require_write(o, "create-db"))
		return 2;

	cedb_sortspec_t sort[CEDB_MAX_SORT_ORDER];
	for (int i = 0; i < o->sort_count; i++) {
		char *end = NULL;
		errno = 0;
		unsigned long propid = strtoul(o->sort_specs[i], &end, 0), flags = 0;
		bool ok = !errno && end != o->sort_specs[i] && propid <= 0xFFFFFFFFul;
		if (ok && *end == ':') {
			const char *f = end + 1;
			flags = strtoul(f, &end, 0);
			ok = !errno && end != f && flags <= 0xFFFFFFFFul;
		}
		if (!ok || *end != '\0') {
			fprintf(stderr, "bad --sortspec '%s' (want PROPID or PROPID:FLAGS, e.g. 0x0001001f:2)\n", o->sort_specs[i]);
			return 2;
		}
		sort[i].propid = (uint32_t)propid;
		sort[i].flags = (uint32_t)flags;
	}

	uint32_t oid = 0, le = 0;
	cedb_status_t st = rapi_op_create_database(s, name, o->type, o->sort_count ? sort : NULL,
		(uint16_t)o->sort_count, &oid, &le);
	if (st != CEDB_OK) {
		report("create database", st, le);
		return 1;
	}
	printf("created database '%s' type=%u oid=0x%08x (last_error=0x%08x)\n", name, o->type, oid, le);
	return 0;
}

static int cmd_write(rapi_session_t *s, const char *target, const opts_t *o)
{
	if (!require_write(o, "write"))
		return 2;
	if (o->prop_count == 0) {
		fprintf(stderr, "write needs at least one --prop or --del\n");
		return 2;
	}

	uint32_t oid;
	const char *name;
	if (!parse_target(target, &oid, &name)) {
		fprintf(stderr, "bad database '%s' (want an OID or @name)\n", target);
		return 2;
	}

	cedb_write_prop_t props[MAX_WRITE_PROPS];
	uint8_t *owned[MAX_WRITE_PROPS] = { 0 };
	int rc = 1;
	for (int i = 0; i < o->prop_count; i++) {
		if (!parse_prop_spec(o->prop_specs[i], o->prop_is_del[i], &props[i], &owned[i])) {
			fprintf(stderr, "bad %s '%s' (want %s, TYPE one of i2 i4 ui2 ui4 bool r8 ft str blob)\n",
				o->prop_is_del[i] ? "--del" : "--prop", o->prop_specs[i],
				o->prop_is_del[i] ? "ID:TYPE" : "ID:TYPE:VALUE");
			rc = 2;
			goto out;
		}
	}

	rapi_handle_t h;
	uint32_t le = 0, rec_oid = 0;
	cedb_status_t st = rapi_op_open_database(s, oid, name, 0, CEDB_OPEN_AUTOINCREMENT, &h, NULL, &le);
	if (st != CEDB_OK) {
		report("open database", st, le);
		goto out;
	}

	if (o->no_verify) {
		st = rapi_op_write_record_props(s, h, o->record_oid, props, (uint16_t)o->prop_count, &rec_oid, &le);
		if (st == CEDB_OK)
			printf("wrote record oid=0x%08x (%d properties, not verified, last_error=0x%08x)\n",
				rec_oid, o->prop_count, le);
	} else {
		cedb_verify_result_t vr;
		st = rapi_op_write_record_props_verified(s, h, o->record_oid, props, (uint16_t)o->prop_count,
			&rec_oid, &vr, &le);
		if (st == CEDB_OK) {
			printf("wrote record oid=0x%08x (%d properties, read-back verified)\n", rec_oid, o->prop_count);
		} else if (st == CEDB_ERR_VERIFY) {
			fprintf(stderr, "the device accepted the write (record oid=0x%08x) but read-back says: %s\n"
				"record as the device now has it:\n", rec_oid, cedb_verify_str(vr));
			show_record(stderr, s, h, rec_oid);
		}
	}
	if (st != CEDB_OK && st != CEDB_ERR_VERIFY)
		report("write record", st, le);
	rc = st == CEDB_OK ? 0 : 1;
	rapi_op_close_handle(s, h, NULL);

out:
	for (int i = 0; i < o->prop_count; i++)
		free(owned[i]);
	return rc;
}

static int cmd_delete_record(rapi_session_t *s, const char *target, const char *record_arg, const opts_t *o)
{
	if (!require_delete(o, "delete-record"))
		return 2;

	uint32_t oid, rec_oid = 0;
	const char *name;
	char *end = NULL;
	if (!parse_target(target, &oid, &name)) {
		fprintf(stderr, "bad database '%s' (want an OID or @name)\n", target);
		return 2;
	}
	errno = 0;
	unsigned long v = strtoul(record_arg, &end, 0);
	if (errno || end == record_arg || *end != '\0' || v == 0 || v > 0xFFFFFFFFul) {
		fprintf(stderr, "bad record OID '%s'\n", record_arg);
		return 2;
	}
	rec_oid = (uint32_t)v;

	rapi_handle_t h;
	uint32_t le = 0;
	cedb_status_t st = rapi_op_open_database(s, oid, name, 0, CEDB_OPEN_AUTOINCREMENT, &h, NULL, &le);
	if (st != CEDB_OK) {
		report("open database", st, le);
		return 1;
	}
	const cedb_policy_t policy = { CEDB_ALLOW_DELETE_RECORD };
	st = rapi_op_delete_record(s, &policy, h, rec_oid, &le);
	rapi_op_close_handle(s, h, NULL);
	if (st != CEDB_OK) {
		report("delete record", st, le);
		return 1;
	}
	printf("deleted record 0x%08x\n", rec_oid);
	return 0;
}

static int cmd_delete_db(rapi_session_t *s, uint32_t oid, const opts_t *o)
{
	if (!require_delete(o, "delete-db"))
		return 2;
	if (!o->confirm_name) {
		fprintf(stderr, "delete-db removes a whole database; pass --confirm-name with its exact name\n");
		return 2;
	}

	/* Look at what the OID really is before deleting anything. */
	cedb_oidinfo_t info;
	uint32_t le = 0;
	cedb_status_t st = rapi_op_oid_get_info(s, oid, &info, &le);
	if (st != CEDB_OK) {
		report("OidGetInfo", st, le);
		return 1;
	}
	if (info.obj_type != CEDB_OBJTYPE_DATABASE || !info.db.name) {
		fprintf(stderr, "oid 0x%08x is not a database (object type %u); nothing deleted\n", oid, (unsigned)info.obj_type);
		cedb_oidinfo_free(&info);
		return 1;
	}
	if (strcmp(info.db.name, o->confirm_name) != 0) {
		fprintf(stderr, "oid 0x%08x is '%s', not '%s'; nothing deleted\n", oid, info.db.name, o->confirm_name);
		cedb_oidinfo_free(&info);
		return 1;
	}
	unsigned records = info.db.num_records;
	cedb_oidinfo_free(&info);

	const cedb_policy_t policy = { CEDB_ALLOW_DELETE_DATABASE };
	st = rapi_op_delete_database(s, &policy, oid, &le);
	if (st != CEDB_OK) {
		report("delete database", st, le);
		return 1;
	}
	printf("deleted database '%s' (oid 0x%08x, %u records)\n", o->confirm_name, oid, records);
	return 0;
}

/* ------------------------------------------------------------- selftest */

#define SELFTEST_NAME "SyncdSelfTest"
#define SELFTEST_TYPE 31337u /* the type word the original SynCE test database used */

typedef struct {
	int step, passed, failed;
} selftest_t;

static bool st_check(selftest_t *t, bool ok, const char *what, cedb_status_t st, uint32_t le)
{
	t->step++;
	if (ok) {
		t->passed++;
		printf("PASS %2d  %s\n", t->step, what);
	} else {
		t->failed++;
		if (st == CEDB_OK) /* the call worked; what it returned is the problem */
			printf("FAIL %2d  %s\n", t->step, what);
		else
			printf("FAIL %2d  %s  [%s, last_error=0x%08x]\n", t->step, what, cedb_status_str(st), le);
	}
	fflush(stdout);
	return ok;
}

/* The database's record count per OidGetInfo, or -1. */
static int selftest_record_count(rapi_session_t *s, uint32_t db_oid)
{
	cedb_oidinfo_t info;
	uint32_t le = 0;
	if (rapi_op_oid_get_info(s, db_oid, &info, &le) != CEDB_OK)
		return -1;
	int n = info.obj_type == CEDB_OBJTYPE_DATABASE ? (int)info.db.num_records : -1;
	cedb_oidinfo_free(&info);
	return n;
}

/* The number of properties record `oid` has now, or -1. */
static int selftest_prop_count(rapi_session_t *s, rapi_handle_t h, uint32_t oid)
{
	uint32_t le = 0;
	cedb_record_t rec;
	if (rapi_op_seek_database(s, h, CEDB_SEEK_CEOID, oid, NULL, NULL, &le) != CEDB_OK ||
	    rapi_op_read_record_props(s, h, CEDB_READ_ALLOWREALLOC, &rec, &le) != CEDB_OK)
		return -1;
	int n = rec.count;
	cedb_record_free(&rec);
	return n;
}

static int cmd_selftest(rapi_session_t *s, const opts_t *o)
{
	if (!require_write(o, "selftest") || !require_delete(o, "selftest"))
		return 2;

	const cedb_policy_t policy = { CEDB_ALLOW_DELETE_RECORD | CEDB_ALLOW_DELETE_DATABASE };
	selftest_t t = { 0, 0, 0 };
	uint32_t le = 0;
	cedb_status_t st;

	printf("CEDB write selftest: scratch database '%s' (type %u). Nothing else is touched.\n",
		SELFTEST_NAME, SELFTEST_TYPE);

	/* A leftover from an interrupted run? Only ever remove a database that
	 * has BOTH our name and our type. */
	cedb_dbinfo_t *list = NULL;
	uint16_t count = 0;
	st = rapi_op_find_all_databases(s, SELFTEST_TYPE, CEDB_FAD_OID | CEDB_FAD_NAME | CEDB_FAD_TYPE, &list, &count, &le);
	if (st != CEDB_OK) {
		report("FindAllDatabases", st, le);
		return 1;
	}
	for (uint16_t i = 0; i < count; i++) {
		if (list[i].name && !strcmp(list[i].name, SELFTEST_NAME) && list[i].type == SELFTEST_TYPE) {
			printf("note: removing a leftover '%s' (oid 0x%08x) from an earlier run\n", SELFTEST_NAME, list[i].oid);
			st = rapi_op_delete_database(s, &policy, list[i].oid, &le);
			if (st != CEDB_OK) {
				report("delete leftover database", st, le);
				cedb_dbinfo_list_free(list, count);
				return 1;
			}
		}
	}
	cedb_dbinfo_list_free(list, count);

	/* 1: create */
	const cedb_sortspec_t sort[1] = { { (1u << 16) | CEDB_VT_LPWSTR, CEDB_SORT_CASEINSENSITIVE } };
	uint32_t db_oid = 0;
	st = rapi_op_create_database(s, SELFTEST_NAME, SELFTEST_TYPE, sort, 1, &db_oid, &le);
	if (!st_check(&t, st == CEDB_OK, "CeCreateDatabase returns an OID", st, le))
		goto summary; /* nothing was created: nothing to clean up */
	printf("         database oid=0x%08x\n", db_oid);

	/* 2: the device agrees about what was created */
	cedb_oidinfo_t info;
	st = rapi_op_oid_get_info(s, db_oid, &info, &le);
	bool meta_ok = st == CEDB_OK && info.obj_type == CEDB_OBJTYPE_DATABASE && info.db.name &&
		       !strcmp(info.db.name, SELFTEST_NAME) && info.db.type == SELFTEST_TYPE &&
		       info.db.num_records == 0 && info.db.num_sort_order == 1 &&
		       info.db.sort[0].propid == sort[0].propid && info.db.sort[0].flags == sort[0].flags;
	st_check(&t, meta_ok, "OidGetInfo shows the new database (name, type, 0 records, 1 sort order)", st, le);
	if (st == CEDB_OK && !meta_ok)
		printf("         got: objtype=%u name='%s' type=%u records=%u sorts=%u sort0=0x%08x/0x%x\n",
			(unsigned)info.obj_type, info.db.name ? info.db.name : "(null)", info.db.type,
			(unsigned)info.db.num_records, (unsigned)info.db.num_sort_order,
			info.db.sort[0].propid, info.db.sort[0].flags);
	if (st == CEDB_OK)
		cedb_oidinfo_free(&info);

	/* 3: open */
	rapi_handle_t h = RAPI_INVALID_HANDLE;
	st = rapi_op_open_database(s, db_oid, NULL, 0, CEDB_OPEN_AUTOINCREMENT, &h, NULL, &le);
	if (!st_check(&t, st == CEDB_OK, "open the new database by OID", st, le))
		goto cleanup;

	/* 4: a new record carrying every type (the original test's values + R8) */
	static const uint8_t blob[] = "Binary Large Object"; /* 19 bytes: odd on purpose */
	cedb_write_prop_t p[9];
	memset(p, 0, sizeof(p));
	p[0].id = 1; p[0].type = CEDB_V_LPWSTR; p[0].str = "Some string value";
	p[1].id = 2; p[1].type = CEDB_V_BLOB; p[1].blob = blob; p[1].blob_len = 19;
	p[2].id = 3; p[2].type = CEDB_V_BOOL; p[2].u = 1;
	p[3].id = 4; p[3].type = CEDB_V_FILETIME; p[3].filetime_lo = 0xd53e8000u; p[3].filetime_hi = 0x019db1deu;
	p[4].id = 5; p[4].type = CEDB_V_I2; p[4].i = -0x1234;
	p[5].id = 6; p[5].type = CEDB_V_I4; p[5].i = 0x23456789;
	p[6].id = 7; p[6].type = CEDB_V_UI2; p[6].u = 0xbcde;
	p[7].id = 8; p[7].type = CEDB_V_UI4; p[7].u = 0x98765432u;
	p[8].id = 9; p[8].type = CEDB_V_R8; p[8].r8 = 1.5;

	uint32_t rec1 = 0;
	cedb_verify_result_t vr = CEDB_VERIFY_NOT_RUN;
	st = rapi_op_write_record_props_verified(s, h, 0, p, 9, &rec1, &vr, &le);
	st_check(&t, st == CEDB_OK || st == CEDB_ERR_VERIFY, "CeWriteRecordProps creates a record (all 9 types)", st, le);
	if (rec1 == 0)
		goto cleanup;
	printf("         record oid=0x%08x\n", rec1);
	if (!st_check(&t, vr == CEDB_VERIFY_OK, "...and every value reads back as written", st, le)) {
		printf("         verify: %s. Record as the device has it:\n", cedb_verify_str(vr));
		show_record(stdout, s, h, rec1);
	}
	int n = selftest_record_count(s, db_oid);
	if (!st_check(&t, n == 1, "database now reports 1 record", CEDB_OK, 0))
		printf("         got %d\n", n);

	/* 5: update two properties in place */
	cedb_write_prop_t u[2];
	memset(u, 0, sizeof(u));
	u[0].id = 1; u[0].type = CEDB_V_LPWSTR; u[0].str = "Changed, and longer than it was before";
	u[1].id = 6; u[1].type = CEDB_V_I4; u[1].i = -7;
	uint32_t rec_again = 0;
	st = rapi_op_write_record_props_verified(s, h, rec1, u, 2, &rec_again, &vr, &le);
	if (!st_check(&t, st == CEDB_OK && rec_again == rec1, "update 2 properties of that record (same OID, verified)", st, le)) {
		printf("         returned oid=0x%08x, verify: %s. Record as the device has it:\n", rec_again, cedb_verify_str(vr));
		show_record(stdout, s, h, rec1);
	}
	n = selftest_prop_count(s, h, rec1);
	if (!st_check(&t, n == 9, "the other 7 properties survived the update (still 9)", CEDB_OK, 0))
		printf("         got %d properties\n", n);

	/* 6: delete one property */
	cedb_write_prop_t del;
	memset(&del, 0, sizeof(del));
	del.id = 8; del.type = CEDB_V_UI4; del.flags = CEDB_PROPDELETE;
	st = rapi_op_write_record_props_verified(s, h, rec1, &del, 1, &rec_again, &vr, &le);
	if (!st_check(&t, st == CEDB_OK, "CEDB_PROPDELETE removes one property (verified gone)", st, le)) {
		printf("         verify: %s. Record as the device has it:\n", cedb_verify_str(vr));
		show_record(stdout, s, h, rec1);
	}
	n = selftest_prop_count(s, h, rec1);
	if (!st_check(&t, n == 8, "record now has 8 properties", CEDB_OK, 0))
		printf("         got %d properties\n", n);

	/* 7: a second record, then delete the first */
	cedb_write_prop_t q[2];
	memset(q, 0, sizeof(q));
	q[0].id = 1; q[0].type = CEDB_V_LPWSTR; q[0].str = "second record";
	q[1].id = 8; q[1].type = CEDB_V_UI4; q[1].u = 2;
	uint32_t rec2 = 0;
	st = rapi_op_write_record_props_verified(s, h, 0, q, 2, &rec2, &vr, &le);
	st_check(&t, st == CEDB_OK && rec2 != 0 && rec2 != rec1, "write a second record (new OID, verified)", st, le);

	st = rapi_op_delete_record(s, &policy, h, rec1, &le);
	st_check(&t, st == CEDB_OK, "CeDeleteRecord deletes the first record", st, le);
	uint32_t seek_le = 0;
	st = rapi_op_seek_database(s, h, CEDB_SEEK_CEOID, rec1, NULL, NULL, &seek_le);
	st_check(&t, st == CEDB_ERR_DEVICE, "seeking to the deleted record now fails", st, seek_le);
	printf("         (seek last_error=0x%08x)\n", seek_le);
	n = selftest_record_count(s, db_oid);
	if (!st_check(&t, n == (rec2 ? 1 : 0), "database record count dropped accordingly", CEDB_OK, 0))
		printf("         got %d\n", n);

cleanup:
	if (h != RAPI_INVALID_HANDLE)
		rapi_op_close_handle(s, h, NULL);
	if (o->keep) {
		printf("--keep: leaving '%s' (oid 0x%08x) on the device; remove it with\n"
		       "  rapi-cedb <ip> delete-db 0x%08x --confirm-name %s --allow-delete\n",
			SELFTEST_NAME, db_oid, db_oid, SELFTEST_NAME);
	} else {
		st = rapi_op_delete_database(s, &policy, db_oid, &le);
		st_check(&t, st == CEDB_OK, "CeDeleteDatabase removes the scratch database", st, le);
		cedb_oidinfo_t gone;
		st = rapi_op_oid_get_info(s, db_oid, &gone, &le);
		bool is_gone = st != CEDB_OK || gone.obj_type != CEDB_OBJTYPE_DATABASE;
		if (st == CEDB_OK) {
			printf("         (OidGetInfo afterwards: object type %u)\n", (unsigned)gone.obj_type);
			cedb_oidinfo_free(&gone);
		} else {
			printf("         (OidGetInfo afterwards: %s, last_error=0x%08x)\n", cedb_status_str(st), le);
		}
		st_check(&t, is_gone, "its OID no longer names a database", st, le);
	}

summary:
	printf("\nselftest: %d passed, %d failed\n", t.passed, t.failed);
	return t.failed ? 1 : 0;
}

/* ------------------------------------------------------------------ main */

static void usage(const char *argv0)
{
	fprintf(stderr,
		"usage: %s <device_ip> <command> [args] [options]\n"
		"  ls       [--type N] [--fad FLAGS] [--enum]\n"
		"  info     <oid>\n"
		"  records  <oid|@name> [--limit N] [--sort PROPID] [--open-flags N] [--seek SPEC]   (text dump)\n"
		"  dump     <oid|@name> [--format text|json|hex] [--limit N] [--sort PROPID] [--open-flags N]\n"
		"  dump-all --out DIR [--format json|text|hex] [--type N] [--sort PROPID] [--open-flags N]\n"
		"write commands (change the device; see the comment at the top of rapi-cedb.c):\n"
		"  selftest                                   --allow-write --allow-delete [--keep]\n"
		"  create-db <name> [--type N] [--sortspec PROPID[:FLAGS]]...          --allow-write\n"
		"  write <oid|@name> [--record OID] [--prop ID:TYPE:VALUE]... [--del ID:TYPE]... [--no-verify]   --allow-write\n"
		"           TYPE: i2 i4 ui2 ui4 bool r8 ft str blob(hex)\n"
		"  delete-record <oid|@name> <record_oid>                              --allow-delete\n"
		"  delete-db <oid> --confirm-name NAME                                 --allow-delete\n"
		"credentials: %s\n"
		"Dumps contain personal data; dump-all writes a 0700 dir of 0600 files.\n",
		argv0, tool_creds_usage());
}

static bool parse_u32(const char *s, uint32_t *out)
{
	char *end = NULL;
	errno = 0;
	unsigned long v = strtoul(s, &end, 0);
	if (errno || !end || *end != '\0' || v > 0xFFFFFFFFul)
		return false;
	*out = (uint32_t)v;
	return true;
}

int main(int argc, char **argv)
{
	if (version_flag(argc, argv, "rapi-cedb"))
		return 0;
	tool_creds_t creds;
	tool_creds_init(&creds);

	opts_t o = { .type = 0, .sort_propid = 0, .open_flags = CEDB_OPEN_AUTOINCREMENT,
		     .read_flags = CEDB_READ_ALLOWREALLOC, .limit = 0,
		     .format = FMT_TEXT, .out_dir = NULL, .fad = CEDB_FAD_ALL, .use_enum = false,
		     .seek_count = 0 };
	const char *pos[4];
	int npos = 0;

	for (int i = 1; i < argc; i++) {
		int r = tool_creds_parse_option(&creds, argc, argv, &i);
		if (r < 0)
			return 2;
		if (r > 0)
			continue;

		const char *a = argv[i];
		bool has_val = i + 1 < argc;
		if (!strcmp(a, "--type") && has_val) {
			if (!parse_u32(argv[++i], &o.type)) { fprintf(stderr, "bad --type\n"); return 2; }
		} else if (!strcmp(a, "--sort") && has_val) {
			if (!parse_u32(argv[++i], &o.sort_propid)) { fprintf(stderr, "bad --sort\n"); return 2; }
		} else if (!strcmp(a, "--open-flags") && has_val) {
			if (!parse_u32(argv[++i], &o.open_flags)) { fprintf(stderr, "bad --open-flags\n"); return 2; }
		} else if (!strcmp(a, "--read-flags") && has_val) {
			if (!parse_u32(argv[++i], &o.read_flags)) { fprintf(stderr, "bad --read-flags\n"); return 2; }
		} else if (!strcmp(a, "--limit") && has_val) {
			if (!parse_u32(argv[++i], &o.limit)) { fprintf(stderr, "bad --limit\n"); return 2; }
		} else if (!strcmp(a, "--fad") && has_val) {
			uint32_t f;
			if (!parse_u32(argv[++i], &f) || f > 0xFFFF) { fprintf(stderr, "bad --fad\n"); return 2; }
			o.fad = (uint16_t)f;
		} else if (!strcmp(a, "--enum")) {
			o.use_enum = true;
		} else if (!strcmp(a, "--seek") && has_val) {
			if (o.seek_count >= 8) { fprintf(stderr, "at most 8 --seek options\n"); return 2; }
			o.seek_specs[o.seek_count++] = argv[++i];
		} else if (!strcmp(a, "--allow-write")) {
			o.allow_write = true;
		} else if (!strcmp(a, "--allow-delete")) {
			o.allow_delete = true;
		} else if (!strcmp(a, "--no-verify")) {
			o.no_verify = true;
		} else if (!strcmp(a, "--keep")) {
			o.keep = true;
		} else if (!strcmp(a, "--record") && has_val) {
			if (!parse_u32(argv[++i], &o.record_oid) || !o.record_oid) { fprintf(stderr, "bad --record\n"); return 2; }
		} else if (!strcmp(a, "--confirm-name") && has_val) {
			o.confirm_name = argv[++i];
		} else if ((!strcmp(a, "--prop") || !strcmp(a, "--del")) && has_val) {
			if (o.prop_count >= MAX_WRITE_PROPS) { fprintf(stderr, "at most %d --prop/--del options\n", MAX_WRITE_PROPS); return 2; }
			o.prop_is_del[o.prop_count] = a[2] == 'd';
			o.prop_specs[o.prop_count++] = argv[++i];
		} else if (!strcmp(a, "--sortspec") && has_val) {
			if (o.sort_count >= CEDB_MAX_SORT_ORDER) { fprintf(stderr, "at most %d --sortspec options\n", CEDB_MAX_SORT_ORDER); return 2; }
			o.sort_specs[o.sort_count++] = argv[++i];
		} else if (!strcmp(a, "--out") && has_val) {
			o.out_dir = argv[++i];
		} else if (!strcmp(a, "--format") && has_val) {
			const char *f = argv[++i];
			if (!strcmp(f, "text")) o.format = FMT_TEXT;
			else if (!strcmp(f, "json")) o.format = FMT_JSON;
			else if (!strcmp(f, "hex")) o.format = FMT_HEX;
			else { fprintf(stderr, "unknown --format '%s'\n", f); return 2; }
		} else if (a[0] == '-' && a[1] != '\0') {
			fprintf(stderr, "unknown option '%s'\n", a);
			usage(argv[0]);
			return 2;
		} else if (npos < 4) {
			pos[npos++] = a;
		} else {
			usage(argv[0]);
			return 2;
		}
	}

	if (npos < 2) {
		usage(argv[0]);
		return 2;
	}
	const char *device_ip = pos[0], *cmd = pos[1], *arg = npos > 2 ? pos[2] : NULL;
	const char *arg2 = npos > 3 ? pos[3] : NULL;

	bool needs_arg = !strcmp(cmd, "info") || !strcmp(cmd, "records") || !strcmp(cmd, "dump") ||
			 !strcmp(cmd, "create-db") || !strcmp(cmd, "write") || !strcmp(cmd, "delete-record") ||
			 !strcmp(cmd, "delete-db");
	bool needs_arg2 = !strcmp(cmd, "delete-record");
	bool known = needs_arg || !strcmp(cmd, "ls") || !strcmp(cmd, "dump-all") || !strcmp(cmd, "selftest");
	if (!known || (needs_arg && !arg) || (needs_arg2 != (arg2 != NULL))) {
		usage(argv[0]);
		return 2;
	}
	/* Refuse the write commands BEFORE connecting if their gate is missing. */
	if ((!strcmp(cmd, "create-db") || !strcmp(cmd, "write") || !strcmp(cmd, "selftest")) && !require_write(&o, cmd))
		return 2;
	if ((!strcmp(cmd, "delete-record") || !strcmp(cmd, "delete-db") || !strcmp(cmd, "selftest")) &&
	    !require_delete(&o, cmd))
		return 2;
	if (!strcmp(cmd, "dump-all") && !o.out_dir) {
		fprintf(stderr, "dump-all needs --out DIR\n");
		return 2;
	}

	if (!tool_creds_resolve(&creds))
		return 1;

	rapi_session_t *session = NULL;
	rapi_session_open_result_t r = rapi_session_open(device_ip, tool_creds_password(&creds), creds.key, &session);
	tool_creds_wipe(&creds);
	if (r == RAPI_SESSION_ACCESS_DENIED) {
		fprintf(stderr, "device rejected the password (or requires one: see --password-fd / -W)\n");
		return 1;
	}
	if (r != RAPI_SESSION_OK) {
		fprintf(stderr, "failed to open RAPI session to %s:%d (result=%d) — is the PPP link up and is "
			"something else already holding a RAPI connection open?\n", device_ip, RAPI_PORT, r);
		return 1;
	}

	int rc;
	if (!strcmp(cmd, "ls")) {
		rc = cmd_ls(session, &o);
	} else if (!strcmp(cmd, "info")) {
		uint32_t oid;
		rc = parse_u32(arg, &oid) && oid ? cmd_info(session, oid) : (fprintf(stderr, "bad OID '%s'\n", arg), 2);
	} else if (!strcmp(cmd, "records")) {
		o.format = FMT_TEXT;
		rc = cmd_dump(session, arg, &o);
	} else if (!strcmp(cmd, "dump")) {
		rc = cmd_dump(session, arg, &o);
	} else if (!strcmp(cmd, "create-db")) {
		rc = cmd_create_db(session, arg, &o);
	} else if (!strcmp(cmd, "write")) {
		rc = cmd_write(session, arg, &o);
	} else if (!strcmp(cmd, "delete-record")) {
		rc = cmd_delete_record(session, arg, arg2, &o);
	} else if (!strcmp(cmd, "delete-db")) {
		uint32_t oid;
		rc = parse_u32(arg, &oid) && oid ? cmd_delete_db(session, oid, &o) : (fprintf(stderr, "bad OID '%s'\n", arg), 2);
	} else if (!strcmp(cmd, "selftest")) {
		rc = cmd_selftest(session, &o);
	} else {
		rc = cmd_dump_all(session, &o);
	}

	rapi_session_close(session);
	return rc;
}
