/* SPDX-License-Identifier: MIT */
/*
 * test_cedb_write_ops.c — WP9: the CEDB WRITE family (CeCreateDatabase 0x0d,
 * CeDeleteDatabase 0x0f, CeWriteRecordProps 0x11, CeDeleteRecord 0x12).
 *
 * Where the expected bytes come from — nothing here is invented:
 *
 *   GOLDEN_* property buffers were produced by the ORIGINAL marshaller: the
 *   ALIGN macro, PreparePropValForWriting() and the two passes of
 *   _CeWriteRecordProps(), copied verbatim from librapi2 0.15
 *   src/backend_ops_1/database.c (rev 3807) into a standalone harness
 *   (little-endian host) and run on the value sets named below. Our encoder
 *   must reproduce them byte for byte.
 *
 *   NOTIFY_9 / CONTACT_1 are the REAL Jornada captures already used by
 *   test_cedb_real_fixtures.c (factory HP sample data). They are read-side
 *   bytes; they are used here to show that re-encoding a real record's
 *   decoded values yields the device's own layout (same size, same offsets).
 *
 *   Request/reply framing asserted by the fake device is the field order of
 *   the original's _CeCreateDatabase/_CeDeleteDatabase/_CeWriteRecordProps/
 *   _CeDeleteRecord.
 *
 * Green here means "matches the original's wire shapes and survives hostile
 * replies" — NOT that the device agrees. None of the write family is
 * hardware-confirmed yet. Scripted fake device on loopback port 19909.
 */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "../ops/cedb_ops.h"

#include <arpa/inet.h>
#include <assert.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define TEST_PORT 19909

/* ---------------------------------------------------------------- fixtures */

/* Original marshaller, value set of the original's own
 * tests/rapi/CeCreateDatabase.cpp (blob "Binary Large Object", bool 1,
 * FILETIME, I2 0x1234, I4 0x23456789, string "Some string value", UI2
 * 0xbcde, UI4 0x98765432) with the FILETIME fixed at the Unix epoch
 * (0x019db1de:d53e8000) instead of time(NULL), plus an R8 of 1.5.
 * 9 props, 200 bytes. */
static const char GOLDEN_ALL_TYPES[] =
	"41 00 01 00 00 00 00 00 13 00 00 00 90 00 00 00"
	"0b 00 02 00 00 00 00 00 01 00 00 00 00 00 00 00"
	"40 00 03 00 00 00 00 00 00 80 3e d5 de b1 9d 01"
	"02 00 04 00 00 00 00 00 34 12 00 00 00 00 00 00"
	"03 00 05 00 00 00 00 00 89 67 45 23 00 00 00 00"
	"1f 00 06 00 00 00 00 00 a4 00 00 00 00 00 00 00"
	"12 00 07 00 00 00 00 00 de bc 00 00 00 00 00 00"
	"13 00 08 00 00 00 00 00 32 54 76 98 00 00 00 00"
	"05 00 09 00 00 00 00 00 00 00 00 00 00 00 f8 3f"
	"42 69 6e 61 72 79 20 4c 61 72 67 65 20 4f 62 6a"
	"65 63 74 00 53 00 6f 00 6d 00 65 00 20 00 73 00"
	"74 00 72 00 69 00 6e 00 67 00 20 00 76 00 61 00"
	"6c 00 75 00 65 00 00 00";

/* Original marshaller, fed the decoded values of the real NOTIFY_9 record
 * below (same propids, strings and UI4). 3 props, 112 bytes. */
static const char GOLDEN_NOTIFY_9[] =
	"1f 00 01 00 00 00 00 00 30 00 00 00 00 00 00 00"
	"1f 00 02 00 00 00 00 00 48 00 00 00 00 00 00 00"
	"13 00 03 00 00 00 00 00 09 00 00 00 00 00 00 00"
	"72 00 65 00 70 00 6c 00 6c 00 6f 00 67 00 2e 00"
	"65 00 78 00 65 00 00 00 41 00 70 00 70 00 52 00"
	"75 00 6e 00 41 00 74 00 52 00 73 00 32 00 33 00"
	"32 00 44 00 65 00 74 00 65 00 63 00 74 00 00 00";

/* Original marshaller: I2 -2, I4 -3, an empty string, an empty blob, then two
 * CEDB_PROPDELETE (wFlags 0x0200) entries with zeroed values — a UI4 and a
 * string given as L"". 6 props, 104 bytes. */
static const char GOLDEN_EDGE_AND_DELETE[] =
	"02 00 01 00 00 00 00 00 fe ff 00 00 00 00 00 00"
	"03 00 02 00 00 00 00 00 fd ff ff ff 00 00 00 00"
	"1f 00 03 00 00 00 00 00 60 00 00 00 00 00 00 00"
	"41 00 04 00 00 00 00 00 00 00 00 00 64 00 00 00"
	"13 00 05 00 00 00 00 02 00 00 00 00 00 00 00 00"
	"1f 00 06 00 00 00 00 02 64 00 00 00 00 00 00 00"
	"00 00 00 00 00 00 00 00";

/* REAL device bytes (see test_cedb_real_fixtures.c): DB_notify_events record
 * #9, oid 0x02001127, 112 bytes. */
static const char NOTIFY_9[] =
	"1f 00 01 00 01 00 00 00 30 00 00 00 00 00 00 00"
	"1f 00 02 00 00 00 00 00 48 00 00 00 00 00 30 00"
	"13 00 03 00 00 00 00 00 09 00 00 00 00 00 48 00"
	"72 00 65 00 70 00 6c 00 6c 00 6f 00 67 00 2e 00"
	"65 00 78 00 65 00 00 00 41 00 70 00 70 00 52 00"
	"75 00 6e 00 41 00 74 00 52 00 73 00 32 00 33 00"
	"32 00 44 00 65 00 74 00 65 00 63 00 74 00 00 00";

/* REAL device bytes: Contacts Database record #1, oid 0x0200122f, 488 bytes. */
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

static void dump_diff(const uint8_t *got, size_t got_len, const uint8_t *want, size_t want_len)
{
	fprintf(stderr, "got %zu bytes, wanted %zu\n", got_len, want_len);
	for (size_t i = 0; i < got_len && i < want_len; i++) {
		if (got[i] != want[i]) {
			fprintf(stderr, "first difference at 0x%zx: got %02x, wanted %02x\n", i, got[i], want[i]);
			break;
		}
	}
}

static void assert_encodes_to(const cedb_write_prop_t *props, uint16_t count, const char *golden_hex)
{
	uint8_t want[1024];
	size_t want_len = hex_to_bytes(golden_hex, want, sizeof(want));
	uint8_t *got = NULL;
	uint32_t got_len = 0;
	assert(cedb_encode_property_buffer(props, count, &got, &got_len) == CEDB_OK);
	if (got_len != want_len || memcmp(got, want, want_len) != 0)
		dump_diff(got, got_len, want, want_len);
	assert(got_len == want_len);
	assert(memcmp(got, want, want_len) == 0);
	free(got);
}

/* The value set behind GOLDEN_ALL_TYPES. */
static const uint8_t ALL_TYPES_BLOB[] = "Binary Large Object"; /* 19 bytes used: odd length on purpose */
static void all_types_props(cedb_write_prop_t p[9])
{
	memset(p, 0, 9 * sizeof(*p));
	p[0].id = 1; p[0].type = CEDB_V_BLOB; p[0].blob = ALL_TYPES_BLOB; p[0].blob_len = 19;
	p[1].id = 2; p[1].type = CEDB_V_BOOL; p[1].u = 1;
	p[2].id = 3; p[2].type = CEDB_V_FILETIME; p[2].filetime_lo = 0xd53e8000u; p[2].filetime_hi = 0x019db1deu;
	p[3].id = 4; p[3].type = CEDB_V_I2; p[3].i = 0x1234;
	p[4].id = 5; p[4].type = CEDB_V_I4; p[4].i = 0x23456789;
	p[5].id = 6; p[5].type = CEDB_V_LPWSTR; p[5].str = "Some string value";
	p[6].id = 7; p[6].type = CEDB_V_UI2; p[6].u = 0xbcde;
	p[7].id = 8; p[7].type = CEDB_V_UI4; p[7].u = 0x98765432u;
	p[8].id = 9; p[8].type = CEDB_V_R8; p[8].r8 = 1.5;
}

/* --------------------------------------------------------- encoder tests */

static void test_encoder_matches_original(void)
{
	cedb_write_prop_t a[9];
	all_types_props(a);
	assert_encodes_to(a, 9, GOLDEN_ALL_TYPES);

	cedb_write_prop_t d[6];
	memset(d, 0, sizeof(d));
	d[0].id = 1; d[0].type = CEDB_V_I2; d[0].i = -2;
	d[1].id = 2; d[1].type = CEDB_V_I4; d[1].i = -3;
	d[2].id = 3; d[2].type = CEDB_V_LPWSTR; d[2].str = "";
	d[3].id = 4; d[3].type = CEDB_V_BLOB; /* empty */
	d[4].id = 5; d[4].type = CEDB_V_UI4; d[4].flags = CEDB_PROPDELETE; d[4].u = 77; /* value ignored on delete */
	d[5].id = 6; d[5].type = CEDB_V_LPWSTR; d[5].flags = CEDB_PROPDELETE; /* NULL str is fine on delete */
	assert_encodes_to(d, 6, GOLDEN_EDGE_AND_DELETE);

	/* BOOL is normalised: any non-zero goes out as 1 (same golden buffer). */
	all_types_props(a);
	a[1].u = 0x00010000u;
	assert_encodes_to(a, 9, GOLDEN_ALL_TYPES);

	printf("ok: encoder reproduces the original marshaller's bytes (all types, negatives, empties, PROPDELETE)\n");
}

/* Turns a decoded record back into write props (borrowing its pointers). */
static void props_from_record(const cedb_record_t *rec, cedb_write_prop_t *out)
{
	memset(out, 0, rec->count * sizeof(*out));
	for (uint16_t i = 0; i < rec->count; i++) {
		const cedb_prop_t *g = &rec->props[i];
		out[i].id = (uint16_t)(g->propid >> 16);
		out[i].type = g->type;
		out[i].i = g->i;
		out[i].u = g->u;
		out[i].r8 = g->r8;
		out[i].filetime_lo = g->filetime_lo;
		out[i].filetime_hi = g->filetime_hi;
		out[i].str = g->str;
		out[i].blob = g->blob;
		out[i].blob_len = g->blob_len;
	}
}

static void test_real_records_reencode(void)
{
	uint8_t real[600];
	cedb_record_t rec;
	cedb_write_prop_t w[8];

	/* NOTIFY_9: decode the real bytes, re-encode: identical to what the
	 * ORIGINAL marshaller produces for those values ... */
	size_t n = hex_to_bytes(NOTIFY_9, real, sizeof(real));
	assert(cedb_parse_property_buffer(real, n, 3, &rec) == CEDB_OK);
	props_from_record(&rec, w);
	assert_encodes_to(w, 3, GOLDEN_NOTIFY_9);

	/* ... and the same size and the same string offsets as the DEVICE's own
	 * buffer for that record. The only differing bytes are wLenData and the
	 * unused halves of value slots, which the device fills with leftovers. */
	uint8_t *enc = NULL;
	uint32_t enc_len = 0;
	assert(cedb_encode_property_buffer(w, 3, &enc, &enc_len) == CEDB_OK);
	assert(enc_len == n);
	assert(memcmp(enc + 8, real + 8, 4) == 0);   /* string 1 offset: 0x30 */
	assert(memcmp(enc + 24, real + 24, 4) == 0); /* string 2 offset: 0x48 */
	assert(memcmp(enc + 40, real + 40, 4) == 0); /* the UI4 */
	assert(memcmp(enc + 48, real + 48, n - 48) == 0); /* the whole data area */
	free(enc);
	cedb_record_free(&rec);

	/* CONTACT_1 (strings + an odd-length 8-bit BLOB): decode real -> encode ->
	 * decode again gives the same values. (The device's layout has extra
	 * slack here, so sizes needn't match.) */
	n = hex_to_bytes(CONTACT_1, real, sizeof(real));
	assert(cedb_parse_property_buffer(real, n, 7, &rec) == CEDB_OK);
	props_from_record(&rec, w);
	assert(cedb_encode_property_buffer(w, 7, &enc, &enc_len) == CEDB_OK);
	assert(enc_len % 4 == 0);
	cedb_record_t again;
	assert(cedb_parse_property_buffer(enc, enc_len, 7, &again) == CEDB_OK);
	for (int i = 0; i < 7; i++) {
		assert(again.props[i].propid == rec.props[i].propid);
		assert(again.props[i].flags == 0);
		if (rec.props[i].type == CEDB_V_LPWSTR)
			assert(strcmp(again.props[i].str, rec.props[i].str) == 0);
	}
	assert(again.props[6].blob_len == 149);
	assert(memcmp(again.props[6].blob, rec.props[6].blob, 149) == 0);
	cedb_record_free(&again);
	cedb_record_free(&rec);
	free(enc);

	printf("ok: real Jornada records re-encode to the device's own layout and round-trip\n");
}

static void test_encoder_roundtrip_all_types(void)
{
	cedb_write_prop_t a[9];
	all_types_props(a);
	uint8_t *enc = NULL;
	uint32_t len = 0;
	assert(cedb_encode_property_buffer(a, 9, &enc, &len) == CEDB_OK);
	cedb_record_t rec;
	assert(cedb_parse_property_buffer(enc, len, 9, &rec) == CEDB_OK);
	assert(rec.props[0].type == CEDB_V_BLOB && rec.props[0].blob_len == 19 &&
	       memcmp(rec.props[0].blob, ALL_TYPES_BLOB, 19) == 0);
	assert(rec.props[1].type == CEDB_V_BOOL && rec.props[1].u == 1);
	assert(rec.props[2].filetime_lo == 0xd53e8000u && rec.props[2].filetime_hi == 0x019db1deu);
	assert(rec.props[3].type == CEDB_V_I2 && rec.props[3].i == 0x1234);
	assert(rec.props[4].type == CEDB_V_I4 && rec.props[4].i == 0x23456789);
	assert(strcmp(rec.props[5].str, "Some string value") == 0);
	assert(rec.props[6].type == CEDB_V_UI2 && rec.props[6].u == 0xbcde);
	assert(rec.props[7].type == CEDB_V_UI4 && rec.props[7].u == 0x98765432u);
	assert(rec.props[8].type == CEDB_V_R8 && rec.props[8].r8 == 1.5);
	for (int i = 0; i < 9; i++)
		assert(rec.props[i].propid == cedb_write_prop_propid(&a[i]));
	cedb_record_free(&rec);
	free(enc);

	/* Non-ASCII goes out as UTF-16 and comes back as the same UTF-8. */
	cedb_write_prop_t u;
	memset(&u, 0, sizeof(u));
	u.id = 1; u.type = CEDB_V_LPWSTR; u.str = "Zo\xc3\xab \xe2\x82\xac";
	assert(cedb_encode_property_buffer(&u, 1, &enc, &len) == CEDB_OK);
	assert(len == 16 + 12); /* 5 units + NUL = 12 bytes, already aligned */
	assert(cedb_parse_property_buffer(enc, len, 1, &rec) == CEDB_OK);
	assert(strcmp(rec.props[0].str, u.str) == 0);
	cedb_record_free(&rec);
	free(enc);

	printf("ok: encoder output decodes back to the written values (all nine types, non-ASCII text)\n");
}

static void expect_rejected(const cedb_write_prop_t *p, uint16_t count)
{
	uint8_t *enc = (uint8_t *)0x1;
	uint32_t len = 99;
	assert(cedb_encode_property_buffer(p, count, &enc, &len) == CEDB_ERR_BAD_ARGS);
	assert(enc == NULL && len == 0);
}

static void test_encoder_rejects_bad_input(void)
{
	cedb_write_prop_t p;

	memset(&p, 0, sizeof(p)); p.id = 1; p.type = CEDB_V_I4;
	expect_rejected(&p, 0);    /* nothing to write */
	expect_rejected(NULL, 1);

	memset(&p, 0, sizeof(p)); p.id = 1; p.type = CEDB_V_LPWSTR; /* str NULL, not a delete */
	expect_rejected(&p, 1);
	p.str = "\xff\xfe broken";  /* not UTF-8 */
	expect_rejected(&p, 1);

	memset(&p, 0, sizeof(p)); p.id = 1; p.type = CEDB_V_BLOB; p.blob_len = 4; /* blob NULL */
	expect_rejected(&p, 1);

	memset(&p, 0, sizeof(p)); p.id = 1; p.type = CEDB_V_I2; p.i = 40000;
	expect_rejected(&p, 1);
	p.i = -32769;
	expect_rejected(&p, 1);
	memset(&p, 0, sizeof(p)); p.id = 1; p.type = CEDB_V_UI2; p.u = 0x10000;
	expect_rejected(&p, 1);

	memset(&p, 0, sizeof(p)); p.id = 1; p.type = CEDB_V_UNKNOWN;
	expect_rejected(&p, 1);

	memset(&p, 0, sizeof(p)); p.id = 1; p.type = CEDB_V_I4; p.flags = CEDB_PROPNOTFOUND; /* output-only flag */
	expect_rejected(&p, 1);

	/* One value over CEDB_MAXPROPDATASIZE. */
	static uint8_t big[CEDB_WRITE_MAX_PROP_DATA + 1];
	memset(&p, 0, sizeof(p)); p.id = 1; p.type = CEDB_V_BLOB; p.blob = big; p.blob_len = sizeof(big);
	expect_rejected(&p, 1);
	p.blob_len = CEDB_WRITE_MAX_PROP_DATA; /* exactly at the limit is fine */
	uint8_t *enc = NULL;
	uint32_t len = 0;
	assert(cedb_encode_property_buffer(&p, 1, &enc, &len) == CEDB_OK);
	assert(len == 16 + CEDB_WRITE_MAX_PROP_DATA);
	free(enc);

	/* Each value legal, but the record over CEDB_MAXRECORDSIZE. */
	cedb_write_prop_t many[3];
	memset(many, 0, sizeof(many));
	for (int i = 0; i < 3; i++) {
		many[i].id = (uint16_t)(i + 1); many[i].type = CEDB_V_BLOB;
		many[i].blob = big; many[i].blob_len = CEDB_WRITE_MAX_PROP_DATA;
	}
	expect_rejected(many, 3);

	printf("ok: encoder rejects empty/NULL/out-of-range/oversized input without producing anything\n");
}

/* ------------------------------------------------------------ fake device */

typedef int32_t (*handler_fn)(void *ctx, uint32_t opcode, rapi_buffer_t *req, rapi_buffer_t *reply);

typedef struct {
	int listen_fd;
	pthread_t thread;
	handler_fn fn;
	void *ctx;
	int request_count;
} fake_device_t;

static void *server_main(void *arg)
{
	fake_device_t *d = arg;
	int fd = accept(d->listen_fd, NULL, NULL);
	assert(fd >= 0);

	rapi_buffer_t *req = rapi_buffer_new();
	rapi_buffer_t *reply = rapi_buffer_new();
	while (rapi_buffer_recv(fd, req, 5)) {
		uint32_t opcode = 0;
		assert(rapi_buffer_read_u32(req, &opcode));
		d->request_count++;

		rapi_buffer_clear(reply);
		assert(rapi_buffer_write_u32(reply, 0)); /* result_1 == 0 */
		int32_t hr = d->fn(d->ctx, opcode, req, reply);
		if (hr != 0) {
			rapi_buffer_clear(reply);
			assert(rapi_buffer_write_u32(reply, 1));
			assert(rapi_buffer_write_u32(reply, (uint32_t)hr));
		}
		assert(rapi_buffer_send(fd, reply));
	}
	rapi_buffer_free(req);
	rapi_buffer_free(reply);
	close(fd);
	return NULL;
}

static void start_device(fake_device_t *d, handler_fn fn, void *ctx)
{
	memset(d, 0, sizeof(*d));
	d->fn = fn;
	d->ctx = ctx;
	d->listen_fd = socket(AF_INET, SOCK_STREAM, 0);
	assert(d->listen_fd >= 0);
	int one = 1;
	setsockopt(d->listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	struct sockaddr_in a;
	memset(&a, 0, sizeof(a));
	a.sin_family = AF_INET;
	a.sin_port = htons(TEST_PORT);
	inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
	assert(bind(d->listen_fd, (struct sockaddr *)&a, sizeof(a)) == 0);
	assert(listen(d->listen_fd, 1) == 0);
	assert(pthread_create(&d->thread, NULL, server_main, d) == 0);
}

static rapi_session_t *connect_session(void)
{
	rapi_session_t *s = NULL;
	assert(rapi_session_open_at("127.0.0.1", TEST_PORT, NULL, 0, &s) == RAPI_SESSION_OK);
	return s;
}

/* Closes the session, joins the device, and returns how many requests it saw. */
static int finish(fake_device_t *d, rapi_session_t *s)
{
	rapi_session_close(s);
	pthread_join(d->thread, NULL);
	close(d->listen_fd);
	return d->request_count;
}

static void put_u32(rapi_buffer_t *b, uint32_t v) { assert(rapi_buffer_write_u32(b, v)); }
static void put_u16(rapi_buffer_t *b, uint16_t v) { assert(rapi_buffer_write_u16(b, v)); }

static void expect_u32(rapi_buffer_t *r, uint32_t want)
{
	uint32_t v = 0xdeadbeef;
	assert(rapi_buffer_read_u32(r, &v));
	if (v != want)
		fprintf(stderr, "request field: got 0x%x, wanted 0x%x\n", v, want);
	assert(v == want);
}

static void expect_u16(rapi_buffer_t *r, uint16_t want)
{
	uint16_t v = 0xdead;
	assert(rapi_buffer_read_u16(r, &v));
	assert(v == want);
}

static void expect_end(rapi_buffer_t *r)
{
	if (rapi_buffer_remaining(r) != 0)
		fprintf(stderr, "request has %zu unexpected trailing bytes\n", rapi_buffer_remaining(r));
	assert(rapi_buffer_remaining(r) == 0);
}

/* write_string shape: [1][units incl NUL][UTF-16LE data]. */
static void expect_plain_string(rapi_buffer_t *r, const char *ascii)
{
	expect_u32(r, 1);
	expect_u32(r, (uint32_t)strlen(ascii) + 1);
	for (size_t i = 0; i <= strlen(ascii); i++)
		expect_u16(r, (uint16_t)(unsigned char)ascii[i]);
}

/* -------------------------------------------------------- CreateDatabase */

typedef struct {
	uint32_t reply_last_error, reply_oid;
	int32_t hresult;
	bool truncate_reply;
} simple_ctx_t;

static int32_t create_db_handler(void *vctx, uint32_t opcode, rapi_buffer_t *req, rapi_buffer_t *reply)
{
	simple_ctx_t *c = vctx;
	assert(opcode == 0x0d);
	/* _CeCreateDatabase: dwDbaseType, wNumSortOrder (u16), the sort specs,
	 * then the name. */
	expect_u32(req, 31337);
	expect_u16(req, 2);
	expect_u32(req, 0x0001001f); expect_u32(req, CEDB_SORT_CASEINSENSITIVE);
	expect_u32(req, 0x00020013); expect_u32(req, CEDB_SORT_DESCENDING);
	expect_plain_string(req, "TestDatabase");
	expect_end(req);
	if (c->hresult)
		return c->hresult;
	put_u32(reply, c->reply_last_error);
	if (!c->truncate_reply)
		put_u32(reply, c->reply_oid);
	return 0;
}

static int32_t create_db_nosort_handler(void *vctx, uint32_t opcode, rapi_buffer_t *req, rapi_buffer_t *reply)
{
	(void)vctx;
	assert(opcode == 0x0d);
	expect_u32(req, 31337);
	expect_u16(req, 0);
	expect_plain_string(req, "TestDatabase");
	expect_end(req);
	put_u32(reply, 0);
	put_u32(reply, 0x01000042);
	return 0;
}

static const cedb_sortspec_t TWO_SORTS[2] = {
	{ 0x0001001f, CEDB_SORT_CASEINSENSITIVE },
	{ 0x00020013, CEDB_SORT_DESCENDING },
};

static void test_create_database(void)
{
	fake_device_t d;
	uint32_t oid = 0, le = 99;

	/* The original's own test call: CeCreateDatabase("TestDatabase", 31337, 0, NULL). */
	start_device(&d, create_db_nosort_handler, NULL);
	rapi_session_t *s = connect_session();
	assert(rapi_op_create_database(s, "TestDatabase", 31337, NULL, 0, &oid, &le) == CEDB_OK);
	assert(oid == 0x01000042 && le == 0);
	assert(finish(&d, s) == 1);

	simple_ctx_t c = { .reply_last_error = 0, .reply_oid = 0x01000043 };
	start_device(&d, create_db_handler, &c);
	s = connect_session();
	assert(rapi_op_create_database(s, "TestDatabase", 31337, TWO_SORTS, 2, &oid, &le) == CEDB_OK);
	assert(oid == 0x01000043);
	assert(finish(&d, s) == 1);

	/* Device refuses (OID 0 + ERROR_ALREADY_EXISTS). */
	c = (simple_ctx_t){ .reply_last_error = 0xb7, .reply_oid = 0 };
	start_device(&d, create_db_handler, &c);
	s = connect_session();
	oid = 5;
	assert(rapi_op_create_database(s, "TestDatabase", 31337, TWO_SORTS, 2, &oid, &le) == CEDB_ERR_DEVICE);
	assert(oid == 0 && le == 0xb7);
	assert(finish(&d, s) == 1);

	/* RAPI-level failure and a truncated reply. */
	c = (simple_ctx_t){ .hresult = (int32_t)0x80004005 };
	start_device(&d, create_db_handler, &c);
	s = connect_session();
	assert(rapi_op_create_database(s, "TestDatabase", 31337, TWO_SORTS, 2, &oid, &le) == CEDB_ERR_PROTOCOL);
	assert(le == 0x80004005u);
	assert(finish(&d, s) == 1);

	c = (simple_ctx_t){ .truncate_reply = true };
	start_device(&d, create_db_handler, &c);
	s = connect_session();
	assert(rapi_op_create_database(s, "TestDatabase", 31337, TWO_SORTS, 2, &oid, &le) == CEDB_ERR_MALFORMED);
	assert(finish(&d, s) == 1);

	/* Caller errors send NOTHING. */
	start_device(&d, create_db_handler, &c);
	s = connect_session();
	assert(rapi_op_create_database(s, NULL, 1, NULL, 0, &oid, &le) == CEDB_ERR_BAD_ARGS);
	assert(rapi_op_create_database(s, "", 1, NULL, 0, &oid, &le) == CEDB_ERR_BAD_ARGS);
	assert(rapi_op_create_database(s, "x", 1, NULL, 1, &oid, &le) == CEDB_ERR_BAD_ARGS);       /* count without specs */
	assert(rapi_op_create_database(s, "x", 1, TWO_SORTS, 5, &oid, &le) == CEDB_ERR_BAD_ARGS);  /* > CEDB_MAXSORTORDER */
	assert(rapi_op_create_database(s, "12345678901234567890123456789012", 1, NULL, 0, &oid, &le)
	       == CEDB_ERR_BAD_ARGS); /* 32 chars: one over CEDB_MAXDBASENAMELEN - 1 */
	assert(finish(&d, s) == 0);

	printf("ok: CreateDatabase marshals type/sort specs/name in the original's order; failures map cleanly\n");
}

/* ------------------------------------------- DeleteDatabase/DeleteRecord */

typedef struct {
	uint32_t want_opcode;
	uint32_t want_a, want_b; /* want_b used for DeleteRecord only */
	uint32_t reply_last_error, reply_bool;
} delete_ctx_t;

static int32_t delete_handler(void *vctx, uint32_t opcode, rapi_buffer_t *req, rapi_buffer_t *reply)
{
	delete_ctx_t *c = vctx;
	assert(opcode == c->want_opcode);
	expect_u32(req, c->want_a);
	if (opcode == 0x12)
		expect_u32(req, c->want_b);
	expect_end(req);
	put_u32(reply, c->reply_last_error);
	put_u32(reply, c->reply_bool);
	return 0;
}

static void test_deletes(void)
{
	fake_device_t d;
	uint32_t le = 99;
	const cedb_policy_t none = { 0 };
	const cedb_policy_t rec_only = { CEDB_ALLOW_DELETE_RECORD };
	const cedb_policy_t db_only = { CEDB_ALLOW_DELETE_DATABASE };

	/* Without the matching policy bit nothing reaches the device. */
	delete_ctx_t c = { 0 };
	start_device(&d, delete_handler, &c);
	rapi_session_t *s = connect_session();
	assert(rapi_op_delete_database(s, NULL, 0x01000042, &le) == CEDB_ERR_DENIED);
	assert(rapi_op_delete_database(s, &none, 0x01000042, &le) == CEDB_ERR_DENIED);
	assert(rapi_op_delete_database(s, &rec_only, 0x01000042, &le) == CEDB_ERR_DENIED);
	assert(rapi_op_delete_record(s, NULL, 0x55, 0x02000007, &le) == CEDB_ERR_DENIED);
	assert(rapi_op_delete_record(s, &db_only, 0x55, 0x02000007, &le) == CEDB_ERR_DENIED);
	assert(rapi_op_delete_database(s, &db_only, 0, &le) == CEDB_ERR_BAD_ARGS);
	assert(rapi_op_delete_record(s, &rec_only, 0x55, 0, &le) == CEDB_ERR_BAD_ARGS);
	assert(finish(&d, s) == 0);

	/* _CeDeleteDatabase: oid -> last_error, BOOL. */
	c = (delete_ctx_t){ .want_opcode = 0x0f, .want_a = 0x01000042, .reply_bool = 1 };
	start_device(&d, delete_handler, &c);
	s = connect_session();
	assert(rapi_op_delete_database(s, &db_only, 0x01000042, &le) == CEDB_OK);
	assert(le == 0);
	assert(finish(&d, s) == 1);

	c = (delete_ctx_t){ .want_opcode = 0x0f, .want_a = 0x01000042, .reply_last_error = 0x20, .reply_bool = 0 };
	start_device(&d, delete_handler, &c);
	s = connect_session();
	assert(rapi_op_delete_database(s, &db_only, 0x01000042, &le) == CEDB_ERR_DEVICE);
	assert(le == 0x20);
	assert(finish(&d, s) == 1);

	/* _CeDeleteRecord: hDatabase, oidRecord -> last_error, BOOL. */
	c = (delete_ctx_t){ .want_opcode = 0x12, .want_a = 0x55, .want_b = 0x02000007, .reply_bool = 1 };
	start_device(&d, delete_handler, &c);
	s = connect_session();
	assert(rapi_op_delete_record(s, &rec_only, 0x55, 0x02000007, &le) == CEDB_OK);
	assert(finish(&d, s) == 1);

	c = (delete_ctx_t){ .want_opcode = 0x12, .want_a = 0x55, .want_b = 0x02000007, .reply_last_error = 0x57 };
	start_device(&d, delete_handler, &c);
	s = connect_session();
	assert(rapi_op_delete_record(s, &rec_only, 0x55, 0x02000007, &le) == CEDB_ERR_DEVICE);
	assert(le == 0x57);
	assert(finish(&d, s) == 1);

	printf("ok: DeleteDatabase/DeleteRecord are policy-gated (nothing sent when denied) and marshal correctly\n");
}

/* ------------------------------------------------------ WriteRecordProps */

/*
 * A small stateful fake: it checks the WriteRecordProps request against a
 * golden buffer, keeps what was written, and serves it back through
 * Seek + ReadRecordProps — optionally tampered with, to exercise verify.
 */
typedef enum { TAMPER_NONE, TAMPER_VALUE, TAMPER_KEEP_DELETED, TAMPER_DROP_PROP, TAMPER_WRONG_OID, TAMPER_READ_FAILS } tamper_t;

typedef struct {
	uint32_t want_hdb, want_record_oid;
	uint16_t want_count;
	const char *want_hex;
	uint32_t reply_last_error, reply_oid;
	bool truncate_reply;
	tamper_t tamper;
	uint8_t stored[1024];
	uint32_t stored_len;
	uint16_t stored_count;
	int writes, seeks, reads;
} write_ctx_t;

static int32_t write_handler(void *vctx, uint32_t opcode, rapi_buffer_t *req, rapi_buffer_t *reply)
{
	write_ctx_t *c = vctx;

	if (opcode == 0x11) {
		/* _CeWriteRecordProps: hDbase u32, oidRecord u32, cPropID u16,
		 * total size u32, then the property buffer. */
		uint8_t want[1024];
		size_t want_len = hex_to_bytes(c->want_hex, want, sizeof(want));
		expect_u32(req, c->want_hdb);
		expect_u32(req, c->want_record_oid);
		expect_u16(req, c->want_count);
		expect_u32(req, (uint32_t)want_len);
		assert(rapi_buffer_remaining(req) == want_len);
		assert(rapi_buffer_read_bytes(req, c->stored, want_len));
		if (memcmp(c->stored, want, want_len) != 0)
			dump_diff(c->stored, want_len, want, want_len);
		assert(memcmp(c->stored, want, want_len) == 0);
		c->stored_len = (uint32_t)want_len;
		c->stored_count = c->want_count;
		c->writes++;
		put_u32(reply, c->reply_last_error);
		if (!c->truncate_reply)
			put_u32(reply, c->reply_oid);
		return 0;
	}

	if (opcode == 0x13) { /* Seek: hdb, type, value -> last_error, oid, index */
		expect_u32(req, c->want_hdb);
		expect_u32(req, CEDB_SEEK_CEOID);
		expect_u32(req, c->reply_oid);
		c->seeks++;
		put_u32(reply, 0);
		put_u32(reply, c->reply_oid);
		put_u32(reply, 3);
		return 0;
	}

	assert(opcode == 0x10); /* ReadRecordProps -> last_error, oid, size, count u16, buffer */
	c->reads++;
	if (c->tamper == TAMPER_READ_FAILS) {
		put_u32(reply, 0x57);
		put_u32(reply, 0);
		return 0;
	}
	uint8_t out[1024];
	uint32_t out_len = c->stored_len;
	uint16_t out_count = c->stored_count;
	memcpy(out, c->stored, out_len);
	switch (c->tamper) {
	case TAMPER_VALUE:
		out[4 * 16 + 8] ^= 0x01; /* flip a bit in entry 4's value (the I4 in GOLDEN_ALL_TYPES) */
		break;
	case TAMPER_KEEP_DELETED:
		break; /* echo as written, but the PROPDELETE flag cleared below: the property "survived" */
	case TAMPER_DROP_PROP:
		/* Pretend entry 0 was never stored: overwrite its propid with an unrelated one. */
		out[2] = 0x77; out[3] = 0x77;
		break;
	default:
		break;
	}
	for (uint16_t i = 0; i < out_count; i++) {
		uint8_t *flags = out + (size_t)i * 16 + 6;
		if (c->tamper == TAMPER_KEEP_DELETED) {
			flags[0] = flags[1] = 0; /* comes back as an ordinary, present property */
		} else if (flags[1] & 0x02) {
			/* A real device would not return a deleted property at all;
			 * model that by turning the entry into an unrelated propid. */
			out[(size_t)i * 16 + 2] = 0x66; out[(size_t)i * 16 + 3] = 0x66;
			flags[0] = flags[1] = 0;
		}
	}
	put_u32(reply, 0);
	put_u32(reply, c->tamper == TAMPER_WRONG_OID ? c->reply_oid + 1 : c->reply_oid);
	put_u32(reply, out_len);
	put_u16(reply, out_count);
	assert(rapi_buffer_write_bytes(reply, out, out_len));
	return 0;
}

static void test_write_record_props(void)
{
	fake_device_t d;
	cedb_write_prop_t a[9];
	all_types_props(a);
	uint32_t oid = 0, le = 99;

	/* New record (oidRecord 0): the request carries the original's bytes. */
	write_ctx_t c = { .want_hdb = 0x55, .want_record_oid = 0, .want_count = 9,
			  .want_hex = GOLDEN_ALL_TYPES, .reply_oid = 0x02000123 };
	start_device(&d, write_handler, &c);
	rapi_session_t *s = connect_session();
	assert(rapi_op_write_record_props(s, 0x55, 0, a, 9, &oid, &le) == CEDB_OK);
	assert(oid == 0x02000123 && le == 0);
	assert(finish(&d, s) == 1 && c.writes == 1);

	/* Update of an existing record, with deletes. */
	cedb_write_prop_t e[6];
	memset(e, 0, sizeof(e));
	e[0].id = 1; e[0].type = CEDB_V_I2; e[0].i = -2;
	e[1].id = 2; e[1].type = CEDB_V_I4; e[1].i = -3;
	e[2].id = 3; e[2].type = CEDB_V_LPWSTR; e[2].str = "";
	e[3].id = 4; e[3].type = CEDB_V_BLOB;
	e[4].id = 5; e[4].type = CEDB_V_UI4; e[4].flags = CEDB_PROPDELETE;
	e[5].id = 6; e[5].type = CEDB_V_LPWSTR; e[5].flags = CEDB_PROPDELETE;
	c = (write_ctx_t){ .want_hdb = 0x55, .want_record_oid = 0x02000123, .want_count = 6,
			   .want_hex = GOLDEN_EDGE_AND_DELETE, .reply_oid = 0x02000123 };
	start_device(&d, write_handler, &c);
	s = connect_session();
	assert(rapi_op_write_record_props(s, 0x55, 0x02000123, e, 6, &oid, &le) == CEDB_OK);
	assert(oid == 0x02000123);
	assert(finish(&d, s) == 1);

	/* Device refuses: OID 0 + last_error. */
	c = (write_ctx_t){ .want_hdb = 0x55, .want_count = 9, .want_hex = GOLDEN_ALL_TYPES,
			   .reply_last_error = 0x57, .reply_oid = 0 };
	start_device(&d, write_handler, &c);
	s = connect_session();
	oid = 7;
	assert(rapi_op_write_record_props(s, 0x55, 0, a, 9, &oid, &le) == CEDB_ERR_DEVICE);
	assert(oid == 0 && le == 0x57);
	assert(finish(&d, s) == 1);

	/* Truncated reply. */
	c = (write_ctx_t){ .want_hdb = 0x55, .want_count = 9, .want_hex = GOLDEN_ALL_TYPES, .truncate_reply = true };
	start_device(&d, write_handler, &c);
	s = connect_session();
	assert(rapi_op_write_record_props(s, 0x55, 0, a, 9, &oid, &le) == CEDB_ERR_MALFORMED);
	assert(finish(&d, s) == 1);

	/* A bad property sends NOTHING, and the session is still usable after. */
	c = (write_ctx_t){ .want_hdb = 0x55, .want_count = 9, .want_hex = GOLDEN_ALL_TYPES, .reply_oid = 0x02000124 };
	start_device(&d, write_handler, &c);
	s = connect_session();
	cedb_write_prop_t bad[9];
	all_types_props(bad);
	bad[5].str = NULL;
	assert(rapi_op_write_record_props(s, 0x55, 0, bad, 9, &oid, &le) == CEDB_ERR_BAD_ARGS);
	assert(rapi_op_write_record_props(s, 0x55, 0, a, 0, &oid, &le) == CEDB_ERR_BAD_ARGS);
	assert(rapi_op_write_record_props(s, 0x55, 0, a, 9, &oid, &le) == CEDB_OK);
	assert(oid == 0x02000124);
	assert(finish(&d, s) == 1);

	printf("ok: WriteRecordProps sends [hdb][oid][count:u16][size][original-format buffer]; failures map cleanly\n");
}

static cedb_status_t run_verified(tamper_t tamper, const cedb_write_prop_t *props, uint16_t count, const char *hex,
	cedb_verify_result_t *vr, write_ctx_t *out_ctx)
{
	fake_device_t d;
	write_ctx_t c = { .want_hdb = 0x55, .want_record_oid = 0, .want_count = count, .want_hex = hex,
			  .reply_oid = 0x02000200, .tamper = tamper };
	uint32_t oid = 0, le = 0;
	start_device(&d, write_handler, &c);
	rapi_session_t *s = connect_session();
	cedb_status_t st = rapi_op_write_record_props_verified(s, 0x55, 0, props, count, &oid, vr, &le);
	assert(oid == 0x02000200);
	finish(&d, s);
	*out_ctx = c;
	return st;
}

static void test_write_verified(void)
{
	cedb_write_prop_t a[9];
	all_types_props(a);
	cedb_verify_result_t vr;
	write_ctx_t c;

	assert(run_verified(TAMPER_NONE, a, 9, GOLDEN_ALL_TYPES, &vr, &c) == CEDB_OK);
	assert(vr == CEDB_VERIFY_OK && c.writes == 1 && c.seeks == 1 && c.reads == 1);

	assert(run_verified(TAMPER_VALUE, a, 9, GOLDEN_ALL_TYPES, &vr, &c) == CEDB_ERR_VERIFY);
	assert(vr == CEDB_VERIFY_VALUE_MISMATCH);

	assert(run_verified(TAMPER_DROP_PROP, a, 9, GOLDEN_ALL_TYPES, &vr, &c) == CEDB_ERR_VERIFY);
	assert(vr == CEDB_VERIFY_PROP_MISSING);

	assert(run_verified(TAMPER_WRONG_OID, a, 9, GOLDEN_ALL_TYPES, &vr, &c) == CEDB_ERR_VERIFY);
	assert(vr == CEDB_VERIFY_OID_MISMATCH);

	assert(run_verified(TAMPER_READ_FAILS, a, 9, GOLDEN_ALL_TYPES, &vr, &c) == CEDB_ERR_VERIFY);
	assert(vr == CEDB_VERIFY_READ_FAILED);

	/* Deletes: verified when the property is gone, flagged when it survives. */
	cedb_write_prop_t e[6];
	memset(e, 0, sizeof(e));
	e[0].id = 1; e[0].type = CEDB_V_I2; e[0].i = -2;
	e[1].id = 2; e[1].type = CEDB_V_I4; e[1].i = -3;
	e[2].id = 3; e[2].type = CEDB_V_LPWSTR; e[2].str = "";
	e[3].id = 4; e[3].type = CEDB_V_BLOB;
	e[4].id = 5; e[4].type = CEDB_V_UI4; e[4].flags = CEDB_PROPDELETE;
	e[5].id = 6; e[5].type = CEDB_V_LPWSTR; e[5].flags = CEDB_PROPDELETE;
	assert(run_verified(TAMPER_NONE, e, 6, GOLDEN_EDGE_AND_DELETE, &vr, &c) == CEDB_OK);
	assert(vr == CEDB_VERIFY_OK);
	assert(run_verified(TAMPER_KEEP_DELETED, e, 6, GOLDEN_EDGE_AND_DELETE, &vr, &c) == CEDB_ERR_VERIFY);
	assert(vr == CEDB_VERIFY_PROP_NOT_DELETED);

	/* A failed write is reported as the write's failure; verify never runs. */
	fake_device_t d;
	write_ctx_t f = { .want_hdb = 0x55, .want_count = 9, .want_hex = GOLDEN_ALL_TYPES,
			  .reply_last_error = 0x57, .reply_oid = 0 };
	uint32_t oid = 9, le = 0;
	start_device(&d, write_handler, &f);
	rapi_session_t *s = connect_session();
	vr = CEDB_VERIFY_OK;
	assert(rapi_op_write_record_props_verified(s, 0x55, 0, a, 9, &oid, &vr, &le) == CEDB_ERR_DEVICE);
	assert(vr == CEDB_VERIFY_NOT_RUN && oid == 0 && le == 0x57);
	assert(finish(&d, s) == 1 && f.seeks == 0 && f.reads == 0);

	printf("ok: verified write reads back and catches a changed value, a missing property, a surviving delete\n");
}

int main(void)
{
	test_encoder_matches_original();
	test_real_records_reencode();
	test_encoder_roundtrip_all_types();
	test_encoder_rejects_bad_input();
	test_create_database();
	test_deletes();
	test_write_record_props();
	test_write_verified();
	printf("All cedb write-family tests passed.\n");
	return 0;
}
