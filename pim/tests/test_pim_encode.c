/* SPDX-License-Identifier: MIT */
/*
 * test_pim_encode.c — text -> device record.
 *
 * Uses the REAL device records in device_fixtures.inc wherever a previous
 * payload is needed, plus records built here (SYNTHETIC, marked). What these
 * tests can show is that the encoder is the inverse of this library's decoder
 * and that it leaves everything it was not asked to change byte-identical.
 * They cannot show that the device accepts the result: that is the hardware
 * self-test's job (rra-pim-write selftest).
 */
#include <stdint.h>

#include "pim_test_util.h"
#include "device_fixtures.inc"
#include "../pim_record.h"

static char *decode_text(pim_kind_t kind, const uint8_t *p, size_t n, const pim_tz_t *tz, pim_start_clock_t clock)
{
	pim_decode_options_t o = { .uid = TEST_UID, .tz = tz, .dtstamp = TEST_STAMP, .timed_start_clock = clock };
	pim_decoded_t d;
	assert(pim_decode(kind, p, n, &o, &d) == PIM_OK);
	char *t = strdup(d.text);
	pim_decoded_free(&d);
	return t;
}

/* Replaces the first occurrence of `from` in a malloc'd text. */
static char *sub(char *text, const char *from, const char *to)
{
	char *at = strstr(text, from);
	assert(at);
	size_t n = strlen(text) - strlen(from) + strlen(to);
	char *r = malloc(n + 1);
	size_t head = (size_t)(at - text);
	memcpy(r, text, head);
	strcpy(r + head, to);
	strcat(r, at + strlen(from));
	free(text);
	return r;
}

static pim_prop_t *prop(pim_record_t *r, uint16_t id, uint16_t type)
{
	for (size_t i = 0; i < r->count; i++)
		if (r->props[i].id == id && r->props[i].type == type)
			return &r->props[i];
	return NULL;
}

/* Every property of `before` except those listed must be present in `after`
 * with identical bytes, in the same relative order. */
static void expect_untouched(const uint8_t *b, size_t bn, const uint8_t *a, size_t an, const uint16_t *except, size_t nex)
{
	pim_record_t rb, ra;
	assert(pim_record_parse(b, bn, &rb) == PIM_OK && pim_record_parse(a, an, &ra) == PIM_OK);
	assert(ra.count >= rb.count && ra.trailing == 0);
	for (size_t i = 0; i < rb.count; i++) {
		bool skip = false;
		for (size_t k = 0; k < nex; k++)
			skip = skip || except[k] == rb.props[i].id;
		assert(ra.props[i].id == rb.props[i].id); /* order kept */
		if (skip)
			continue;
		size_t eb = pim_record_prop_extent(&rb, i), ea = pim_record_prop_extent(&ra, i);
		assert(eb == ea && memcmp(b + rb.props[i].offset, a + ra.props[i].offset, eb) == 0);
	}
	pim_record_free(&rb);
	pim_record_free(&ra);
}

static void test_noop_is_identical(void)
{
	static const struct {
		pim_kind_t kind;
		const uint8_t *data;
		size_t len;
	} fx[3] = {
		{ PIM_KIND_CONTACT, dev_contact_0200122f, sizeof(dev_contact_0200122f) },
		{ PIM_KIND_APPOINTMENT, dev_appointment_07000cf4, sizeof(dev_appointment_07000cf4) },
		{ PIM_KIND_TASK, dev_task_090000dc, sizeof(dev_task_090000dc) },
	};
	pim_tz_t tz;
	test_tz_central(&tz);
	for (int i = 0; i < 3; i++) {
		for (int with_tz = 0; with_tz < 2; with_tz++) {
			for (int clock = 0; clock < 2; clock++) {
				const pim_tz_t *z = with_tz ? &tz : NULL;
				char *text = decode_text(fx[i].kind, fx[i].data, fx[i].len, z, (pim_start_clock_t)clock);
				pim_encode_options_t eo = { .tz = z, .timed_start_clock = (pim_start_clock_t)clock };
				pim_encoded_t e;
				assert(pim_encode(fx[i].kind, text, strlen(text), fx[i].data, fx[i].len, &eo, &e) == PIM_OK);
				assert(e.changed == 0 && e.len == fx[i].len && memcmp(e.payload, fx[i].data, e.len) == 0);
				assert(e.state == PIM_DECODE_OK && e.warnings == 0);
				pim_encoded_free(&e);

				/* built from the text alone, the record decodes to the same text */
				assert(pim_encode(fx[i].kind, text, strlen(text), NULL, 0, &eo, &e) == PIM_OK);
				char *again = decode_text(fx[i].kind, e.payload, e.len, z, (pim_start_clock_t)clock);
				assert(strcmp(text, again) == 0);
				free(again);
				pim_encoded_free(&e);
				free(text);
			}
		}
	}
}

static void test_contact_edits(void)
{
	const uint8_t *fx = dev_contact_0200122f;
	size_t fn = sizeof(dev_contact_0200122f);
	char *text = decode_text(PIM_KIND_CONTACT, fx, fn, NULL, 0);
	pim_encoded_t e;
	pim_record_t r;

	/* change one phone number: only 0x3a08 differs */
	char *t1 = sub(strdup(text), "TEL;TYPE=WORK,VOICE:(1)800-443-1254", "TEL;TYPE=WORK,VOICE:+1 555 0100");
	assert(pim_encode(PIM_KIND_CONTACT, t1, strlen(t1), fx, fn, NULL, &e) == PIM_OK);
	assert(e.changed == 1 && e.state == PIM_DECODE_OK);
	static const uint16_t x1[] = { 0x3a08 };
	expect_untouched(fx, fn, e.payload, e.len, x1, 1);
	char *back = decode_text(PIM_KIND_CONTACT, e.payload, e.len, NULL, 0);
	assert(strcmp(back, t1) == 0);
	free(back);
	pim_encoded_free(&e);
	free(t1);

	/* remove a phone number: the property stays, flagged empty */
	t1 = sub(strdup(text), "TEL;TYPE=HOME,VOICE:*See Notes\r\n", "");
	assert(pim_encode(PIM_KIND_CONTACT, t1, strlen(t1), fx, fn, NULL, &e) == PIM_OK && e.changed == 1);
	assert(pim_record_parse(e.payload, e.len, &r) == PIM_OK);
	pim_prop_t *p = prop(&r, 0x3a09, PIM_VT_LPWSTR);
	assert(p && p->empty && r.count == 7);
	pim_record_free(&r);
	back = decode_text(PIM_KIND_CONTACT, e.payload, e.len, NULL, 0);
	assert(strcmp(back, t1) == 0);
	free(back);
	pim_encoded_free(&e);
	free(t1);

	/* add fields the record did not have: appended after the existing ones */
	t1 = sub(strdup(text), "END:VCARD", "TEL;TYPE=CELL:555-0199\r\nEMAIL:info@example.org\r\nBDAY:1975-12-10\r\n"
		"ADR;TYPE=WORK:;;1 Test St;Testville;TS;12345;Testland\r\nTITLE:Tester\r\nEND:VCARD");
	assert(pim_encode(PIM_KIND_CONTACT, t1, strlen(t1), fx, fn, NULL, &e) == PIM_OK && e.changed == 9);
	expect_untouched(fx, fn, e.payload, e.len, NULL, 0);
	assert(pim_record_parse(e.payload, e.len, &r) == PIM_OK);
	p = prop(&r, 0x4001, PIM_VT_FILETIME);
	assert(p && p->filetime == rb_ft(1975, 12, 10, 0, 0, 0));
	assert(prop(&r, 0x3a1c, PIM_VT_LPWSTR) && prop(&r, 0x4083, PIM_VT_LPWSTR) && prop(&r, 0x4045, PIM_VT_LPWSTR) &&
		prop(&r, 0x4049, PIM_VT_LPWSTR) && prop(&r, 0x3a17, PIM_VT_LPWSTR));
	pim_record_free(&r);
	back = decode_text(PIM_KIND_CONTACT, e.payload, e.len, NULL, 0);
	assert(strstr(back, "TEL;TYPE=CELL:555-0199\r\n") && strstr(back, "EMAIL;TYPE=INTERNET,PREF:info@example.org\r\n") &&
		strstr(back, "BDAY:1975-12-10\r\n") && strstr(back, "ADR;TYPE=WORK:;;1 Test St;Testville;TS;12345;Testland\r\n") &&
		strstr(back, "TITLE:Tester\r\n"));
	free(back);
	pim_encoded_free(&e);
	free(t1);

	/* a new note: Windows-1252, CR line ends, even length */
	t1 = sub(strdup(text), "NOTE:An automated", "NOTE:caf\xc3\xa9 \xe2\x82\xac" "5\\nsecond line\r\nX-OLD:An automated");
	assert(pim_encode(PIM_KIND_CONTACT, t1, strlen(t1), fx, fn, NULL, &e) == PIM_OK);
	assert(e.state == PIM_DECODE_PARTIAL && strstr(e.notes, "X-OLD has no device field"));
	assert(pim_record_parse(e.payload, e.len, &r) == PIM_OK);
	p = prop(&r, 0x0017, PIM_VT_BLOB);
	assert(p && p->length == 20 && memcmp(p->data, "caf\xe9 \x80" "5\rsecond line\x03", 20) == 0);
	pim_record_free(&r);
	back = decode_text(PIM_KIND_CONTACT, e.payload, e.len, NULL, 0);
	assert(strstr(back, "NOTE:caf\xc3\xa9 \xe2\x82\xac" "5\\nsecond line\r\n"));
	free(back);
	pim_encoded_free(&e);
	free(t1);

	/* things the device cannot hold are reported, the rest is written */
	t1 = sub(strdup(text), "END:VCARD", "TEL;TYPE=WORK:1\r\nTEL;TYPE=WORK:2\r\nPHOTO;VALUE=URI:http://example.org/p\r\nEND:VCARD");
	assert(pim_encode(PIM_KIND_CONTACT, t1, strlen(t1), fx, fn, NULL, &e) == PIM_OK);
	assert(e.state == PIM_DECODE_PARTIAL && e.warnings == 2 && strstr(e.notes, "no free device field for TEL") &&
		strstr(e.notes, "PHOTO;VALUE=URI has no device field"));
	pim_encoded_free(&e);
	free(t1);
	free(text);

	/* wrong kind of text, unreadable previous payload */
	assert(pim_encode(PIM_KIND_CONTACT, "BEGIN:VCALENDAR\r\nEND:VCALENDAR\r\n", 31, NULL, 0, NULL, &e) == PIM_ERR_PARSE);
	assert(e.state == PIM_DECODE_FAILED && !e.payload && strstr(e.notes, "no VCARD"));
	pim_encoded_free(&e);
	assert(pim_encode(PIM_KIND_CONTACT, "BEGIN:VCARD\r\nFN:x\r\nEND:VCARD\r\n", 30, (const uint8_t *)"junk", 4, NULL, &e) ==
		PIM_ERR_PARSE);
	pim_encoded_free(&e);
	assert(pim_encode(PIM_KIND_CONTACT, NULL, 0, NULL, 0, NULL, &e) == PIM_ERR_ARG);
}

/* SYNTHETIC: a second e-mail slot occupied while the first is empty. Editing
 * the address must change that slot, not fill the first one as well. */
static void test_contact_slots(void)
{
	rb_t b;
	rb_init(&b);
	rb_str(&b, 0x4013, "Slot Test");
	rb_str(&b, 0x4093, "old@example.org");
	rb_str(&b, 0x4007, "555-2");
	rb_finish(&b);
	char *text = decode_text(PIM_KIND_CONTACT, b.data, b.len, NULL, 0);
	char *t1 = sub(sub(text, "old@example.org", "new@example.org"), "555-2", "555-3");
	pim_encoded_t e;
	pim_record_t r;
	assert(pim_encode(PIM_KIND_CONTACT, t1, strlen(t1), b.data, b.len, NULL, &e) == PIM_OK && e.changed == 2);
	assert(pim_record_parse(e.payload, e.len, &r) == PIM_OK && r.count == 3);
	assert(!prop(&r, 0x4083, PIM_VT_LPWSTR) && !prop(&r, 0x3a08, PIM_VT_LPWSTR));
	char *s = pim_prop_utf8(prop(&r, 0x4093, PIM_VT_LPWSTR));
	assert(strcmp(s, "new@example.org") == 0);
	free(s);
	pim_record_free(&r);
	pim_encoded_free(&e);
	free(t1);
}

static void test_appointment_edits(void)
{
	const uint8_t *fx = dev_appointment_07000cf4;
	size_t fn = sizeof(dev_appointment_07000cf4);
	pim_tz_t tz;
	test_tz_central(&tz);
	pim_encode_options_t eo = { .tz = &tz };
	char *text = decode_text(PIM_KIND_APPOINTMENT, fx, fn, &tz, 0);
	pim_encoded_t e;
	pim_record_t r;

	/* rename: only the subject; the id blob, sound file, 0x0002 ... stay */
	char *t1 = sub(strdup(text), "SUMMARY:another test appointment ", "SUMMARY:renamed");
	assert(pim_encode(PIM_KIND_APPOINTMENT, t1, strlen(t1), fx, fn, &eo, &e) == PIM_OK && e.changed == 1);
	static const uint16_t x1[] = { 0x0037 };
	expect_untouched(fx, fn, e.payload, e.len, x1, 1);
	pim_encoded_free(&e);
	free(t1);

	/* move it, in UTC */
	t1 = sub(sub(strdup(text), "DTSTART:20261021T170000Z", "DTSTART:20261022T183000Z"), "DTEND:20261021T190000Z",
		"DTEND:20261022T191500Z");
	assert(pim_encode(PIM_KIND_APPOINTMENT, t1, strlen(t1), fx, fn, &eo, &e) == PIM_OK);
	static const uint16_t x2[] = { 0x420d, 0x4213, 0x4215 };
	expect_untouched(fx, fn, e.payload, e.len, x2, 3);
	assert(pim_record_parse(e.payload, e.len, &r) == PIM_OK);
	assert(prop(&r, 0x420d, PIM_VT_FILETIME)->filetime == rb_ft(2026, 10, 22, 18, 30, 0));
	assert(prop(&r, 0x4213, PIM_VT_I4)->ival == 45 && prop(&r, 0x4215, PIM_VT_I4)->ival == 2);
	pim_record_free(&r);
	pim_encoded_free(&e);
	free(t1);

	/* the same instant three ways: device TZID, a foreign VTIMEZONE, floating */
	char tzid[96];
	pim_tz_id(&tz, tzid, sizeof(tzid));
	char line[200];
	snprintf(line, sizeof(line), "DTSTART;TZID=%s:20261022T133000", tzid); /* CDT = UTC-5 */
	const char *forms[3] = { line, "DTSTART;TZID=Europe/Berlin:20261022T203000", "DTSTART:20261022T133000" };
	for (int i = 0; i < 3; i++) {
		t1 = sub(sub(strdup(text), "DTSTART:20261021T170000Z", forms[i]), "DTEND:20261021T190000Z\r\n", "DURATION:PT45M\r\n");
		if (i == 1)
			t1 = sub(t1, "BEGIN:VEVENT", "BEGIN:VTIMEZONE\r\nTZID:Europe/Berlin\r\nBEGIN:STANDARD\r\nDTSTART:19701025T030000\r\n"
				"TZOFFSETFROM:+0200\r\nTZOFFSETTO:+0100\r\nRRULE:FREQ=YEARLY;BYMONTH=10;BYDAY=-1SU\r\nEND:STANDARD\r\n"
				"BEGIN:DAYLIGHT\r\nDTSTART:19700329T020000\r\nTZOFFSETFROM:+0100\r\nTZOFFSETTO:+0200\r\n"
				"RRULE:FREQ=YEARLY;BYMONTH=3;BYDAY=-1SU\r\nEND:DAYLIGHT\r\nEND:VTIMEZONE\r\nBEGIN:VEVENT");
		assert(pim_encode(PIM_KIND_APPOINTMENT, t1, strlen(t1), fx, fn, &eo, &e) == PIM_OK);
		assert(pim_record_parse(e.payload, e.len, &r) == PIM_OK);
		assert(prop(&r, 0x420d, PIM_VT_FILETIME)->filetime == rb_ft(2026, 10, 22, 18, 30, 0));
		assert(prop(&r, 0x4213, PIM_VT_I4)->ival == 45);
		pim_record_free(&r);
		pim_encoded_free(&e);
		free(t1);
	}
	/* a named zone needs no VTIMEZONE; the parser must keep the name's case */
	t1 = sub(strdup(text), "DTSTART:20261021T170000Z", "DTSTART;TZID=America/Chicago:20261022T133000");
	t1 = sub(t1, "DTEND:20261021T190000Z\r\n", "DURATION:PT45M\r\n");
	assert(pim_encode(PIM_KIND_APPOINTMENT, t1, strlen(t1), fx, fn, &eo, &e) == PIM_OK);
	assert(pim_record_parse(e.payload, e.len, &r) == PIM_OK);
	assert(prop(&r, 0x420d, PIM_VT_FILETIME)->filetime == rb_ft(2026, 10, 22, 18, 30, 0));
	pim_record_free(&r);
	pim_encoded_free(&e);
	free(t1);
	/* an unknown zone is refused, not guessed */
	t1 = sub(strdup(text), "DTSTART:20261021T170000Z", "DTSTART;TZID=Mars/Olympus:20261022T133000");
	assert(pim_encode(PIM_KIND_APPOINTMENT, t1, strlen(t1), fx, fn, &eo, &e) == PIM_ERR_UNSUPPORTED && !e.payload);
	assert(strstr(e.notes, "refusing to guess"));
	pim_encoded_free(&e);
	free(t1);

	/* device-local storage, if that is what the device turns out to use */
	pim_encode_options_t local = { .tz = &tz, .timed_start_clock = PIM_START_CLOCK_DEVICE_LOCAL };
	char *ltext = decode_text(PIM_KIND_APPOINTMENT, fx, fn, &tz, PIM_START_CLOCK_DEVICE_LOCAL);
	assert(strstr(ltext, "DTSTART:20261021T220000Z"));
	t1 = sub(sub(strdup(ltext), "DTSTART:20261021T220000Z", "DTSTART:20261021T230000Z"), "DTEND:20261022T000000Z",
		"DTEND:20261022T010000Z");
	assert(pim_encode(PIM_KIND_APPOINTMENT, t1, strlen(t1), fx, fn, &local, &e) == PIM_OK);
	assert(pim_record_parse(e.payload, e.len, &r) == PIM_OK);
	assert(prop(&r, 0x420d, PIM_VT_FILETIME)->filetime == rb_ft(2026, 10, 21, 18, 0, 0)); /* 18:00 wall clock */
	pim_record_free(&r);
	pim_encoded_free(&e);
	free(t1);
	free(ltext);

	/* becomes an all-day event of two days */
	t1 = sub(sub(strdup(text), "DTSTART:20261021T170000Z", "DTSTART;VALUE=DATE:20261103"), "DTEND:20261021T190000Z",
		"DTEND;VALUE=DATE:20261105");
	assert(pim_encode(PIM_KIND_APPOINTMENT, t1, strlen(t1), fx, fn, &eo, &e) == PIM_OK);
	assert(pim_record_parse(e.payload, e.len, &r) == PIM_OK);
	assert(prop(&r, 0x420d, PIM_VT_FILETIME)->filetime == rb_ft(2026, 11, 3, 6, 0, 0)); /* midnight CST */
	assert(prop(&r, 0x4213, PIM_VT_I4)->ival == 1441 && prop(&r, 0x4215, PIM_VT_I4)->ival == 1);
	pim_record_free(&r);
	char *back = decode_text(PIM_KIND_APPOINTMENT, e.payload, e.len, &tz, 0);
	assert(strstr(back, "DTSTART;VALUE=DATE:20261103\r\nDTEND;VALUE=DATE:20261105\r\n"));
	free(back);
	pim_encoded_free(&e);
	free(t1);

	/* alarm off, free time, private, a location and a note */
	t1 = sub(sub(sub(sub(strdup(text), "BEGIN:VALARM\r\nACTION:DISPLAY\r\nDESCRIPTION:another test appointment \r\nTRIGGER:-PT5M\r\nEND:VALARM\r\n",
		"LOCATION:Room 1\r\nDESCRIPTION:bring\\, this\r\n"), "CLASS:PUBLIC", "CLASS:PRIVATE"), "TRANSP:OPAQUE", "TRANSP:TRANSPARENT"),
		"X-MICROSOFT-CDO-BUSYSTATUS:BUSY\r\n", "");
	assert(pim_encode(PIM_KIND_APPOINTMENT, t1, strlen(t1), fx, fn, &eo, &e) == PIM_OK && e.state == PIM_DECODE_OK);
	assert(pim_record_parse(e.payload, e.len, &r) == PIM_OK);
	assert(prop(&r, 0x4503, PIM_VT_I2)->ival == 0 && prop(&r, 0x4501, PIM_VT_I4)->ival == 5); /* minutes kept */
	assert(prop(&r, 0x000f, PIM_VT_I2)->ival == 0 && prop(&r, 0x0004, PIM_VT_I2)->ival == 1);
	assert(prop(&r, 0x450a, PIM_VT_I4)->ival == 29); /* the device's own options, not librra's default */
	char *s = pim_prop_utf8(prop(&r, 0x4208, PIM_VT_LPWSTR));
	assert(strcmp(s, "Room 1") == 0);
	free(s);
	pim_prop_t *n = prop(&r, 0x0017, PIM_VT_BLOB);
	assert(n->length == 12 && memcmp(n->data, "bring, this\x03", 12) == 0);
	pim_record_free(&r);
	pim_encoded_free(&e);
	free(t1);

	/* recurrence is refused, for an edit and for a new event */
	t1 = sub(strdup(text), "DTEND:", "RRULE:FREQ=WEEKLY\r\nDTEND:");
	assert(pim_encode(PIM_KIND_APPOINTMENT, t1, strlen(t1), fx, fn, &eo, &e) == PIM_ERR_UNSUPPORTED && !e.payload);
	assert(strstr(e.notes, "recurrence is not supported yet"));
	pim_encoded_free(&e);
	assert(pim_encode(PIM_KIND_APPOINTMENT, t1, strlen(t1), NULL, 0, &eo, &e) == PIM_ERR_UNSUPPORTED);
	pim_encoded_free(&e);
	free(t1);

	/* a new event gets librra's defaults */
	const char *fresh = "BEGIN:VCALENDAR\r\nVERSION:2.0\r\nBEGIN:VEVENT\r\nUID:x\r\nSUMMARY:Fresh\r\n"
		"DTSTART:20270105T150000Z\r\nDTEND:20270105T160000Z\r\nEND:VEVENT\r\nEND:VCALENDAR\r\n";
	assert(pim_encode(PIM_KIND_APPOINTMENT, fresh, strlen(fresh), NULL, 0, &eo, &e) == PIM_OK);
	assert(pim_record_parse(e.payload, e.len, &r) == PIM_OK && r.trailing == 0);
	assert(prop(&r, 0x0002, PIM_VT_I4)->ival == 0 && prop(&r, 0x4223, PIM_VT_I2)->ival == 0);
	assert(prop(&r, 0x4503, PIM_VT_I2)->ival == 0 && prop(&r, 0x000f, PIM_VT_I2)->ival == 2 &&
		prop(&r, 0x0004, PIM_VT_I2)->ival == 0 && prop(&r, 0x4213, PIM_VT_I4)->ival == 60);
	pim_record_free(&r);
	pim_encoded_free(&e);
	/* no DTSTART at all */
	assert(pim_encode(PIM_KIND_APPOINTMENT, "BEGIN:VEVENT\r\nSUMMARY:x\r\nEND:VEVENT\r\n", 37, NULL, 0, &eo, &e) == PIM_ERR_PARSE);
	pim_encoded_free(&e);
	free(text);
}

/* SYNTHETIC ink note (only the "{\pwi" signature is real): an unrelated edit must not touch it. */
static void test_ink_survives(void)
{
	static const uint8_t ink[12] = { '{', '\\', 'p', 'w', 'i', 0x15, 0, 0, 1, 1, 6, 0 };
	rb_t b;
	rb_init(&b);
	rb_str(&b, 0x0037, "with ink");
	rb_blob(&b, 0x0017, ink, sizeof(ink));
	rb_i4(&b, 0x0026, 2);
	rb_i2(&b, 0x410f, 0);
	rb_finish(&b);
	char *text = decode_text(PIM_KIND_TASK, b.data, b.len, NULL, 0);
	assert(!strstr(text, "DESCRIPTION"));
	char *t1 = sub(text, "SUMMARY:with ink", "SUMMARY:still with ink");
	pim_encoded_t e;
	assert(pim_encode(PIM_KIND_TASK, t1, strlen(t1), b.data, b.len, NULL, &e) == PIM_OK && e.changed == 1);
	static const uint16_t x[] = { 0x0037 };
	expect_untouched(b.data, b.len, e.payload, e.len, x, 1);
	pim_encoded_free(&e);
	/* writing a description replaces the ink, on request only */
	t1 = sub(t1, "END:VTODO", "DESCRIPTION:typed\r\nEND:VTODO");
	assert(pim_encode(PIM_KIND_TASK, t1, strlen(t1), b.data, b.len, NULL, &e) == PIM_OK && e.changed == 2);
	pim_record_t r;
	assert(pim_record_parse(e.payload, e.len, &r) == PIM_OK);
	assert(prop(&r, 0x0017, PIM_VT_BLOB)->length == 6);
	pim_record_free(&r);
	pim_encoded_free(&e);
	free(t1);
}

static void test_task_edits(void)
{
	const uint8_t *fx = dev_task_090000dc;
	size_t fn = sizeof(dev_task_090000dc);
	char *text = decode_text(PIM_KIND_TASK, fx, fn, NULL, 0);
	pim_encoded_t e;
	pim_record_t r;

	/* name it, complete it, raise the priority, move the due date, drop the start date */
	char *t1 = sub(sub(sub(sub(strdup(text), "CLASS:PUBLIC", "SUMMARY:Named now\r\nCLASS:PUBLIC"), "PRIORITY:5", "PRIORITY:1"),
		"DTSTART;VALUE=DATE:20261018\r\nDUE;VALUE=DATE:20261022", "DUE;VALUE=DATE:20261101"), "STATUS:NEEDS-ACTION",
		"STATUS:COMPLETED\r\nPERCENT-COMPLETE:100\r\nCOMPLETED:20261030T120000Z");
	assert(pim_encode(PIM_KIND_TASK, t1, strlen(t1), fx, fn, NULL, &e) == PIM_OK && e.state == PIM_DECODE_OK);
	static const uint16_t x[] = { 0x0037, 0x0026, 0x4104, 0x4105, 0x410f };
	expect_untouched(fx, fn, e.payload, e.len, x, 5);
	assert(pim_record_parse(e.payload, e.len, &r) == PIM_OK && r.count == 16);
	assert(prop(&r, 0x0026, PIM_VT_I4)->ival == 1 && prop(&r, 0x410f, PIM_VT_I2)->ival == 1);
	assert(prop(&r, 0x4104, PIM_VT_FILETIME)->filetime == PIM_FILETIME_NONE);
	assert(prop(&r, 0x4105, PIM_VT_FILETIME)->filetime == rb_ft(2026, 11, 1, 0, 0, 0));
	assert(prop(&r, 0x410f, PIM_VT_FILETIME)->filetime == rb_ft(2026, 10, 30, 0, 0, 0));
	pim_record_free(&r);
	char *back = decode_text(PIM_KIND_TASK, e.payload, e.len, NULL, 0);
	assert(strstr(back, "SUMMARY:Named now\r\n") && strstr(back, "PRIORITY:1\r\n") && !strstr(back, "DTSTART") &&
		strstr(back, "DUE;VALUE=DATE:20261101\r\n") && strstr(back, "STATUS:COMPLETED\r\n") &&
		strstr(back, "COMPLETED:20261030T000000Z\r\n"));
	/* and back to "not done": the flag goes, the stored date stays as the device keeps it */
	char *t2 = sub(sub(strdup(back), "STATUS:COMPLETED\r\nPERCENT-COMPLETE:100\r\n", "STATUS:NEEDS-ACTION\r\n"),
		"COMPLETED:20261030T000000Z\r\n", "");
	pim_encoded_t e2;
	assert(pim_encode(PIM_KIND_TASK, t2, strlen(t2), e.payload, e.len, NULL, &e2) == PIM_OK && e2.changed == 1);
	assert(pim_record_parse(e2.payload, e2.len, &r) == PIM_OK);
	assert(prop(&r, 0x410f, PIM_VT_I2)->ival == 0 && prop(&r, 0x410f, PIM_VT_FILETIME)->filetime == rb_ft(2026, 10, 30, 0, 0, 0));
	pim_record_free(&r);
	pim_encoded_free(&e2);
	free(t2);
	free(back);
	pim_encoded_free(&e);
	free(t1);

	/* the alarm: off, then on with a new lead time */
	t1 = sub(strdup(text), "BEGIN:VALARM\r\nACTION:DISPLAY\r\nDESCRIPTION:Reminder\r\nTRIGGER;RELATED=END:-PT0M\r\nEND:VALARM\r\n", "");
	assert(pim_encode(PIM_KIND_TASK, t1, strlen(t1), fx, fn, NULL, &e) == PIM_OK && e.changed == 1);
	assert(pim_record_parse(e.payload, e.len, &r) == PIM_OK && prop(&r, 0x4503, PIM_VT_I2)->ival == 0);
	pim_record_free(&r);
	pim_encoded_free(&e);
	free(t1);
	t1 = sub(strdup(text), "TRIGGER;RELATED=END:-PT0M", "TRIGGER;RELATED=END:-P1D");
	assert(pim_encode(PIM_KIND_TASK, t1, strlen(t1), fx, fn, NULL, &e) == PIM_OK && e.changed == 1);
	assert(pim_record_parse(e.payload, e.len, &r) == PIM_OK && prop(&r, 0x4501, PIM_VT_I4)->ival == 1440 &&
		prop(&r, 0x4503, PIM_VT_I2)->ival == 1);
	pim_record_free(&r);
	pim_encoded_free(&e);
	free(t1);
	/* an alarm the device cannot hold is dropped with a warning */
	t1 = sub(strdup(text), "TRIGGER;RELATED=END:-PT0M", "TRIGGER;VALUE=DATE-TIME:20261020T080000Z");
	assert(pim_encode(PIM_KIND_TASK, t1, strlen(t1), fx, fn, NULL, &e) == PIM_OK && e.state == PIM_DECODE_PARTIAL);
	assert(strstr(e.notes, "no reminder is written"));
	pim_encoded_free(&e);
	free(t1);
	free(text);

	/* a new task: librra's defaults, "no date" for missing dates */
	const char *fresh = "BEGIN:VCALENDAR\r\nBEGIN:VTODO\r\nSUMMARY:Buy milk\r\nDUE;VALUE=DATE:20270110\r\nEND:VTODO\r\nEND:VCALENDAR\r\n";
	assert(pim_encode(PIM_KIND_TASK, fresh, strlen(fresh), NULL, 0, NULL, &e) == PIM_OK && e.state == PIM_DECODE_OK);
	assert(pim_record_parse(e.payload, e.len, &r) == PIM_OK && r.trailing == 0);
	assert(prop(&r, 0x0026, PIM_VT_I4)->ival == 2 && prop(&r, 0x410f, PIM_VT_I2)->ival == 0 &&
		prop(&r, 0x4104, PIM_VT_FILETIME)->filetime == PIM_FILETIME_NONE && prop(&r, 0x0002, PIM_VT_I4) &&
		prop(&r, 0x0003, PIM_VT_I2) && prop(&r, 0x0005, PIM_VT_I2) && prop(&r, 0x4126, PIM_VT_I2) &&
		prop(&r, 0x4503, PIM_VT_I2)->ival == 0);
	pim_record_free(&r);
	back = decode_text(PIM_KIND_TASK, e.payload, e.len, NULL, 0);
	assert(strstr(back, "SUMMARY:Buy milk\r\n") && strstr(back, "DUE;VALUE=DATE:20270110\r\n") && !strstr(back, "VALARM"));
	free(back);
	pim_encoded_free(&e);
}

/* Truncated and damaged text never crashes and never yields a payload with a bad status. */
static void test_robustness(void)
{
	pim_tz_t tz;
	test_tz_central(&tz);
	pim_encode_options_t eo = { .tz = &tz };
	static const struct {
		pim_kind_t kind;
		const uint8_t *data;
		size_t len;
	} fx[3] = {
		{ PIM_KIND_CONTACT, dev_contact_0200122f, sizeof(dev_contact_0200122f) },
		{ PIM_KIND_APPOINTMENT, dev_appointment_07000cf4, sizeof(dev_appointment_07000cf4) },
		{ PIM_KIND_TASK, dev_task_090000dc, sizeof(dev_task_090000dc) },
	};
	unsigned runs = 0;
	for (int i = 0; i < 3; i++) {
		char *text = decode_text(fx[i].kind, fx[i].data, fx[i].len, &tz, 0);
		size_t n = strlen(text);
		char *copy = malloc(n + 1);
		for (size_t cut = 0; cut <= n; cut++) {
			for (int with_prev = 0; with_prev < 2; with_prev++) {
				memcpy(copy, text, n + 1);
				pim_encoded_t e;
				pim_status_t st = pim_encode(fx[i].kind, copy, cut, with_prev ? fx[i].data : NULL, with_prev ? fx[i].len : 0, &eo, &e);
				assert((st == PIM_OK) == (e.payload != NULL));
				if (st == PIM_OK) {
					pim_record_t r;
					assert(pim_record_parse(e.payload, e.len, &r) == PIM_OK && r.trailing == 0);
					pim_record_free(&r);
				}
				pim_encoded_free(&e);
				runs++;
			}
			/* flip one byte */
			memcpy(copy, text, n + 1);
			if (cut < n) {
				copy[cut] = (char)(copy[cut] ^ 0x5a);
				pim_encoded_t e;
				pim_status_t st = pim_encode(fx[i].kind, copy, n, fx[i].data, fx[i].len, &eo, &e);
				assert((st == PIM_OK) == (e.payload != NULL));
				pim_encoded_free(&e);
				runs++;
			}
		}
		free(copy);
		free(text);
	}
	printf("  %u damaged-text encodes\n", runs);
}

int main(void)
{
	test_noop_is_identical();
	test_contact_edits();
	test_contact_slots();
	test_appointment_edits();
	test_ink_survives();
	test_task_edits();
	test_robustness();
	printf("test_pim_encode: ok\n");
	return 0;
}
