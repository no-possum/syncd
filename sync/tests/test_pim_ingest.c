/* SPDX-License-Identifier: MIT */
/*
 * raw capture store -> pim decode -> canonical store, end to end on disk.
 * The payloads are SYNTHETIC records (see pim/tests/record_builder.h); the
 * device-facing read path is not involved, it is unchanged by this work.
 */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "../../pim/tests/record_builder.h"
#include "../pim_ingest.h"

#include <assert.h>
#include <stdio.h>
#include <unistd.h>

static char g_raw[256], g_canon[256];

struct seen {
	unsigned n;
	uint32_t ids[8];
	pim_decode_state_t states[8];
	char uids[8][CANON_UID_SIZE];
	bool changed[8];
};

static void on_object(void *ctx, const rra_store_entry_t *raw, const uint8_t *payload, size_t len,
	const pim_ingest_result_t *res, const pim_decoded_t *d)
{
	struct seen *s = ctx;
	assert(s->n < 8 && payload && len && d && d->notes);
	s->ids[s->n] = raw->object_id;
	s->states[s->n] = res->state;
	s->changed[s->n] = res->changed;
	snprintf(s->uids[s->n], CANON_UID_SIZE, "%s", res->uid);
	s->n++;
}

int main(void)
{
	snprintf(g_raw, sizeof(g_raw), "/tmp/test_pim_ingest.%d.raw", (int)getpid());
	snprintf(g_canon, sizeof(g_canon), "/tmp/test_pim_ingest.%d.canon", (int)getpid());
	rra_store_t raw;
	assert(rra_store_open(&raw, g_raw, "nada", true, 0x7a04054c) == RRA_OK);
	canon_store_t canon;
	assert(canon_store_open(&canon, g_canon, "nada", false, 0) == CANON_OK);

	/* three captured "Contact" objects: one clean, one with an unknown property, one that is not a record */
	rb_t b;
	rb_init(&b);
	rb_str(&b, 0x4013, "Ada Example");
	rb_str(&b, 0x3a11, "Example");
	rb_finish(&b);
	assert(rra_store_put(&raw, "Contact", 0x2715, 0x02001230, 0, b.data, b.len, 1797631164, NULL) == RRA_OK);
	rb_init(&b);
	rb_str(&b, 0x4013, "Bob Sample");
	rb_i4(&b, 0x7001, 1);
	rb_finish(&b);
	assert(rra_store_put(&raw, "Contact", 0x2715, 0x0200122f, 0, b.data, b.len, 1797631164, NULL) == RRA_OK);
	assert(rra_store_put(&raw, "Contact", 0x2715, 0x060024d7, 0, (const uint8_t *)"garbage!", 8, 1797631164, NULL) == RRA_OK);
	/* and one appointment, to check DTSTAMP = capture time and the kind mapping */
	rb_init(&b);
	rb_str(&b, 0x0037, "Lunch");
	rb_filetime(&b, 0x420d, rb_ft(2026, 1, 5, 18, 0, 0));
	rb_i4(&b, 0x4213, 60);
	rb_i4(&b, 0x4215, 2);
	rb_finish(&b);
	assert(rra_store_put(&raw, "Appointment", 0x2716, 0x07000cf4, 0, b.data, b.len, 1797631164, NULL) == RRA_OK);

	/* no time zone saved yet */
	pim_tz_t tz;
	assert(pim_ingest_load_tz(&raw, &tz) == RRA_ERR_NOT_FOUND);
	uint8_t tzblob[PIM_TZ_BLOB_SIZE];
	memset(tzblob, 0, sizeof(tzblob));
	tzblob[0] = 0x68;
	tzblob[1] = 0x01; /* bias 360, no daylight rule */
	assert(pim_ingest_save_tz(&raw, tzblob, sizeof(tzblob)) == RRA_OK);
	assert(pim_ingest_load_tz(&raw, &tz) == RRA_OK && tz.bias == 360 && !tz.has_dst);
	assert(pim_ingest_save_tz(&raw, tzblob, 10) == RRA_OK); /* a blob of the wrong size is kept but not usable */
	assert(pim_ingest_load_tz(&raw, &tz) == RRA_ERR_STORE);
	assert(pim_ingest_save_tz(&raw, tzblob, sizeof(tzblob)) == RRA_OK);

	/* decode-only pass: nothing may be written to the canonical store */
	struct seen s = { 0 };
	pim_ingest_totals_t t;
	assert(pim_ingest_datastore(&raw, "Contact", NULL, &tz, on_object, &s, &t) == RRA_OK);
	assert(t.objects == 3 && t.ok == 1 && t.partial == 1 && t.failed == 1 && t.store_errors == 0 && t.read_errors == 0);
	assert(s.n == 3 && s.ids[0] == 0x0200122f && s.ids[1] == 0x02001230 && s.ids[2] == 0x060024d7); /* ascending */
	assert(s.states[0] == PIM_DECODE_PARTIAL && s.states[1] == PIM_DECODE_OK && s.states[2] == PIM_DECODE_FAILED);
	assert(!s.uids[0][0]);
	canon_entry_t e;
	canon.have_partner_id = true;
	canon.partner_id = 0x7a04054c;
	assert(canon_store_get(&canon, CANON_KIND_CONTACTS, 0x02001230, &e, NULL, NULL) == CANON_ERR_NOT_FOUND);

	/* real pass */
	memset(&s, 0, sizeof(s));
	assert(pim_ingest_datastore(&raw, "Contact", &canon, &tz, on_object, &s, &t) == RRA_OK);
	assert(t.objects == 3 && t.ok == 1 && t.partial == 1 && t.failed == 1 && t.unchanged == 0 && t.store_errors == 0);
	assert(s.changed[0] && s.changed[1] && s.changed[2] && strlen(s.uids[1]) == 36);
	char *body = NULL;
	size_t len = 0;
	assert(canon_store_get(&canon, CANON_KIND_CONTACTS, 0x02001230, &e, &body, &len) == CANON_OK);
	assert(e.have_partner_id && e.partner_id == 0x7a04054c); /* taken from the raw capture's metadata */
	assert(e.status == CANON_DECODE_OK && !strcmp(e.summary, "Ada Example") && !strcmp(e.uid, s.uids[1]));
	assert(e.decoder_version == PIM_DECODER_VERSION && !strcmp(e.source_datastore, "Contact"));
	char want_uid[64];
	snprintf(want_uid, sizeof(want_uid), "UID:%s\r\n", e.uid);
	assert(strstr(body, want_uid) && strstr(body, "FN:Ada Example\r\n"));
	assert(!strstr(body, "02001230")); /* the device object id is not part of the item */
	rra_store_entry_t re;
	assert(rra_store_verify(&raw, "Contact", 0x02001230, &re) == RRA_OK && !strcmp(re.sha256, e.raw_sha256));
	free(body);
	assert(canon_store_get(&canon, CANON_KIND_CONTACTS, 0x0200122f, &e, NULL, NULL) == CANON_OK && e.status == CANON_DECODE_PARTIAL);
	assert(canon_store_get(&canon, CANON_KIND_CONTACTS, 0x060024d7, &e, &body, NULL) == CANON_OK);
	assert(e.status == CANON_DECODE_FAILED && body == NULL);

	/* running it again is a no-op with the same identities */
	struct seen s2 = { 0 };
	assert(pim_ingest_datastore(&raw, "Contact", &canon, &tz, on_object, &s2, &t) == RRA_OK);
	assert(t.unchanged == 3 && !s2.changed[0] && !s2.changed[1] && !s2.changed[2]);
	for (int i = 0; i < 3; i++)
		assert(!strcmp(s.uids[i], s2.uids[i]));

	/* a re-captured object with new content keeps its identity */
	rb_init(&b);
	rb_str(&b, 0x4013, "Ada Q. Example");
	rb_finish(&b);
	assert(rra_store_put(&raw, "Contact", 0x2715, 0x02001230, 0, b.data, b.len, 1797639000, NULL) == RRA_OK);
	memset(&s2, 0, sizeof(s2));
	assert(pim_ingest_datastore(&raw, "Contact", &canon, &tz, on_object, &s2, &t) == RRA_OK);
	assert(t.unchanged == 2 && s2.changed[1] && !strcmp(s.uids[1], s2.uids[1]));
	assert(canon_store_get(&canon, CANON_KIND_CONTACTS, 0x02001230, &e, NULL, NULL) == CANON_OK && !strcmp(e.summary, "Ada Q. Example"));

	/* appointment: lands under calendar/, DTSTAMP is the capture time (2026-12-18 21:59:24 UTC) */
	assert(pim_ingest_datastore(&raw, "Appointment", &canon, &tz, NULL, NULL, &t) == RRA_OK && t.ok == 1);
	assert(canon_store_get(&canon, CANON_KIND_CALENDAR, 0x07000cf4, &e, &body, NULL) == CANON_OK);
	assert(strstr(body, "DTSTAMP:20261218T215924Z\r\n") && strstr(body, "DTSTART:20260105T180000Z\r\n"));
	assert(!strcmp(e.media_type, "text/calendar") && !strcmp(e.body_file, "p7a04054c-07000cf4.ics"));
	free(body);

	/* datastores this step does not handle, or that were never captured */
	assert(pim_ingest_datastore(&raw, "File", &canon, &tz, NULL, NULL, &t) == RRA_ERR_ARG);
	assert(pim_ingest_datastore(&raw, "Task", &canon, &tz, NULL, NULL, &t) == RRA_ERR_NOT_FOUND);
	rra_store_entry_t fe;
	memset(&fe, 0, sizeof(fe));
	snprintf(fe.datastore, sizeof(fe.datastore), "File");
	assert(pim_ingest_object(&canon, &fe, (const uint8_t *)"x", 1, NULL, NULL, NULL) == RRA_ERR_ARG);

	char cmd[700];
	snprintf(cmd, sizeof(cmd), "rm -rf '%s' '%s'", g_raw, g_canon);
	assert(system(cmd) == 0);
	printf("pim_ingest: ok\n");
	return 0;
}
