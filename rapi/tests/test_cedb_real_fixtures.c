/* SPDX-License-Identifier: MIT */
/*
 * test_cedb_real_fixtures.c — the CEDB property-buffer decoder run against
 * bytes CAPTURED FROM A REAL JORNADA (rapi-cedb dump --format hex,
 * 2026-10-11). Unlike test_cedb_ops.c's builders, none of this was written
 * by us, so it is the closest thing to a ground-truth regression test:
 *
 *   - the unused half of each 8-byte value slot holds device-memory garbage
 *     (e.g. 0x00300000, 0x00610063 — "ca" in UTF-16), which must not leak
 *     into decoded values;
 *   - wLenData is inconsistent (0/1 here, arbitrary elsewhere): ignored;
 *   - there is slack between and after strings (stray 'u', 'A', 'm', ...);
 *   - the record buffer can be longer than its last used byte;
 *   - a BLOB holding 8-bit (not UTF-16) CR-delimited text.
 *
 * All three records are factory-installed HP sample data (system notification
 * registrations and HP's own support contact entries), not personal data.
 * Pure parser test: no network, no ports.
 */
#define _DEFAULT_SOURCE
#include "../ops/cedb_ops.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static size_t hex_to_bytes(const char *hex, uint8_t *out, size_t max)
{
	size_t n = 0;
	while (*hex) {
		while (*hex == ' ' || *hex == '\n')
			hex++;
		if (!*hex)
			break;
		unsigned v;
		assert(sscanf(hex, "%2x", &v) == 1);
		assert(n < max);
		out[n++] = (uint8_t)v;
		hex += 2;
	}
	return n;
}

/* DB_notify_events (OID 0x00001122), record #0, oid 0x06000335, 136 bytes. */
static const char NOTIFY_0[] =
	"1f 00 01 00 01 00 00 00 30 00 00 00 00 00 00 00"
	"1f 00 02 00 00 00 00 00 68 00 00 00 00 00 30 00"
	"13 00 03 00 00 00 00 00 02 00 00 00 00 00 48 00"
	"5c 00 57 00 69 00 6e 00 64 00 6f 00 77 00 73 00"
	"5c 00 4c 00 69 00 73 00 74 00 50 00 72 00 6f 00"
	"41 00 6c 00 61 00 72 00 6d 00 73 00 2e 00 65 00"
	"78 00 65 00 00 00 75 00 41 00 70 00 70 00 52 00"
	"75 00 6e 00 41 00 66 00 74 00 65 00 72 00 53 00"
	"79 00 6e 00 63 00 00 00";

/* DB_notify_events, record #9, oid 0x02001127, 112 bytes. */
static const char NOTIFY_9[] =
	"1f 00 01 00 01 00 00 00 30 00 00 00 00 00 00 00"
	"1f 00 02 00 00 00 00 00 48 00 00 00 00 00 30 00"
	"13 00 03 00 00 00 00 00 09 00 00 00 00 00 48 00"
	"72 00 65 00 70 00 6c 00 6c 00 6f 00 67 00 2e 00"
	"65 00 78 00 65 00 00 00 41 00 70 00 70 00 52 00"
	"75 00 6e 00 41 00 74 00 52 00 73 00 32 00 33 00"
	"32 00 44 00 65 00 74 00 65 00 63 00 74 00 00 00";

/* Contacts Database (OID 0x0200117a), record #1, oid 0x0200122f, 488 bytes. */
static const char CONTACT_1[] =
	"1f 00 09 3a 01 00 00 00 70 00 00 00 00 00 00 00"
	"1f 00 08 3a 00 00 00 00 88 00 00 00 00 00 70 00"
	"1f 00 13 40 00 00 00 00 a8 00 00 00 00 00 88 00"
	"1f 00 16 3a 00 00 00 00 ec 00 00 00 00 00 ec 00"
	"1f 00 06 3a 00 00 00 00 0c 01 00 00 00 00 04 01"
	"1f 00 11 3a 00 00 00 00 48 01 00 00 00 00 24 01"
	"41 00 17 00 61 00 00 00 95 00 00 00 50 01 00 00"
	"2a 00 53 00 65 00 65 00 20 00 4e 00 6f 00 74 00"
	"65 00 73 00 00 00 2a 00 28 00 31 00 29 00 38 00"
	"30 00 30 00 2d 00 34 00 34 00 33 00 2d 00 31 00"
	"32 00 35 00 34 00 00 00 48 00 50 00 2c 00 20 00"
	"41 00 75 00 74 00 6f 00 6d 00 61 00 74 00 65 00"
	"64 00 20 00 49 00 6e 00 66 00 6f 00 72 00 6d 00"
	"61 00 74 00 69 00 6f 00 6e 00 20 00 53 00 65 00"
	"72 00 76 00 69 00 63 00 65 00 00 00 48 00 65 00"
	"77 00 6c 00 65 00 74 00 74 00 2d 00 50 00 61 00"
	"63 00 6b 00 61 00 72 00 64 00 00 00 41 00 75 00"
	"74 00 6f 00 6d 00 61 00 74 00 65 00 64 00 20 00"
	"49 00 6e 00 66 00 6f 00 72 00 6d 00 61 00 74 00"
	"69 00 6f 00 6e 00 20 00 53 00 65 00 72 00 76 00"
	"69 00 63 00 65 00 00 00 48 00 50 00 00 00 00 00"
	"41 6e 20 61 75 74 6f 6d 61 74 65 64 20 73 79 73"
	"74 65 6d 20 6f 66 66 65 72 69 6e 67 20 70 72 65"
	"2d 73 61 6c 65 73 20 68 65 6c 70 20 61 6e 64 20"
	"64 65 61 6c 65 72 20 69 6e 66 6f 72 6d 61 74 69"
	"6f 6e 20 6f 6e 20 48 50 20 50 6f 72 74 61 62 6c"
	"65 20 70 72 6f 64 75 63 74 73 2e 20 41 76 61 69"
	"6c 61 62 6c 65 20 69 6e 20 74 68 65 20 55 53 41"
	"2c 20 32 34 20 68 6f 75 72 73 20 70 65 72 20 64"
	"61 79 2c 20 37 20 64 61 79 73 20 70 65 72 20 77"
	"65 65 6b 2e 00 35 20 32";

static void test_notify_records(void)
{
	uint8_t buf[512];
	cedb_record_t rec;

	size_t n = hex_to_bytes(NOTIFY_0, buf, sizeof(buf));
	assert(n == 136);
	assert(cedb_parse_property_buffer(buf, n, 3, &rec) == CEDB_OK);
	assert(rec.props[0].propid == 0x0001001f && rec.props[0].type == CEDB_V_LPWSTR);
	assert(strcmp(rec.props[0].str, "\\Windows\\ListProAlarms.exe") == 0);
	assert(strcmp(rec.props[1].str, "AppRunAfterSync") == 0);
	assert(rec.props[2].type == CEDB_V_UI4 && rec.props[2].u == 2); /* upper garbage 0x00480000 ignored */
	assert(rec.props[2].raw_value[6] == 0x48); /* ...but it IS there in the raw bytes */
	assert(rec.raw_len == 136);
	for (int i = 0; i < 3; i++)
		assert(!rec.props[i].empty && rec.props[i].flags == 0);
	cedb_record_free(&rec);

	n = hex_to_bytes(NOTIFY_9, buf, sizeof(buf));
	assert(n == 112);
	assert(cedb_parse_property_buffer(buf, n, 3, &rec) == CEDB_OK);
	assert(strcmp(rec.props[0].str, "repllog.exe") == 0);
	assert(strcmp(rec.props[1].str, "AppRunAtRs232Detect") == 0);
	assert(rec.props[2].u == 9);
	cedb_record_free(&rec);

	printf("ok: real DB_notify_events records decode (garbage slot bytes and inter-string slack ignored)\n");
}

static void test_contact_record(void)
{
	uint8_t buf[600];
	cedb_record_t rec;

	size_t n = hex_to_bytes(CONTACT_1, buf, sizeof(buf));
	assert(n == 488);
	assert(cedb_parse_property_buffer(buf, n, 7, &rec) == CEDB_OK);

	/* Property order is NOT sorted and not the sort-list order. */
	static const uint32_t ids[7] = { 0x3a09, 0x3a08, 0x4013, 0x3a16, 0x3a06, 0x3a11, 0x0017 };
	for (int i = 0; i < 7; i++)
		assert((rec.props[i].propid >> 16) == ids[i]);

	assert(strcmp(rec.props[0].str, "*See Notes") == 0);
	assert(strcmp(rec.props[1].str, "(1)800-443-1254") == 0);
	assert(strcmp(rec.props[2].str, "HP, Automated Information Service") == 0);
	assert(strcmp(rec.props[3].str, "Hewlett-Packard") == 0);
	assert(strcmp(rec.props[4].str, "Automated Information Service") == 0);
	assert(strcmp(rec.props[5].str, "HP") == 0);

	/* wLenData is junk on this device (here 0x0001 for the first entry, 0
	 * for most, 0x0095's neighbours arbitrary) — and the decode doesn't care. */

	/* The Notes-like BLOB: 149 bytes of 8-bit text, NUL-terminated, followed
	 * by 3 slack bytes in the buffer ("5 2"). */
	assert(rec.props[6].type == CEDB_V_BLOB && rec.props[6].blob_len == 149);
	assert(memcmp(rec.props[6].blob, "An automated system offering pre-sales help", 43) == 0);
	assert(rec.props[6].blob[148] == 0);

	cedb_record_free(&rec);
	printf("ok: real Contacts record decodes (UTF-16 strings, 8-bit text BLOB, unsorted property order)\n");
}

static void test_truncation_of_real_data_is_rejected(void)
{
	/* Every truncation of a real record must be rejected or decoded without
	 * reading past the end — never crash (run under ASan to be meaningful). */
	uint8_t buf[600];
	size_t n = hex_to_bytes(CONTACT_1, buf, sizeof(buf));
	for (size_t cut = 0; cut < n; cut++) {
		cedb_record_t rec;
		cedb_status_t st = cedb_parse_property_buffer(buf, cut, 7, &rec);
		assert(st == CEDB_OK || st == CEDB_ERR_MALFORMED);
		if (st == CEDB_OK)
			cedb_record_free(&rec);
	}
	printf("ok: all %zu truncations of a real record are safe\n", n);
}

int main(void)
{
	test_notify_records();
	test_contact_record();
	test_truncation_of_real_data_is_rejected();
	printf("All cedb real-fixture tests passed.\n");
	return 0;
}
