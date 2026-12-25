/* SPDX-License-Identifier: MIT */
/*
 * Contact -> vCard 3.0. Every record here is SYNTHETIC: built from librra's
 * property table, with made-up people. None is a device capture.
 */
#include "pim_test_util.h"

static void test_full_contact(void)
{
	rb_t b;
	rb_init(&b);
	rb_str(&b, 0x4013, "Dr. Ada M. Example Jr.");
	rb_str(&b, 0x3a11, "Example");
	rb_str(&b, 0x3a06, "Ada");
	rb_str(&b, 0x4024, "M.");
	rb_str(&b, 0x4023, "Dr.");
	rb_str(&b, 0x3a05, "Jr.");
	rb_str(&b, 0x3a16, "Example; Widgets, Inc.");
	rb_str(&b, 0x3a18, "R&D");
	rb_str(&b, 0x3a17, "Chief Tester");
	rb_str(&b, 0x3a19, "Bldg 4");
	rb_str(&b, 0x3a08, "+1 555 0100");
	rb_str(&b, 0x4007, "+1 555 0101");
	rb_str(&b, 0x3a09, "+1 555 0102");
	rb_str(&b, 0x3a2f, "+1 555 0103");
	rb_str(&b, 0x3a1c, "+1 555 0104");
	rb_str(&b, 0x3a24, "+1 555 0105");
	rb_str(&b, 0x3a25, "+1 555 0106");
	rb_str(&b, 0x4009, "+1 555 0107");
	rb_str(&b, 0x3a1e, "+1 555 0108");
	rb_str(&b, 0x3a1d, "+1 555 0109");
	rb_str(&b, 0x4004, "+1 555 0110");
	rb_str(&b, 0x4083, "ada@example.org");
	rb_str(&b, 0x4093, "ada.home@example.org");
	rb_str(&b, 0x40a3, "ada.other@example.org");
	rb_str(&b, 0x4040, "1 Home St\r\nApt 2");
	rb_str(&b, 0x4041, "Hometown");
	rb_str(&b, 0x4042, "HS");
	rb_str(&b, 0x4043, "00001");
	rb_str(&b, 0x4044, "Homeland");
	rb_str(&b, 0x4045, "2 Work Ave");
	rb_str(&b, 0x4046, "Worktown");
	rb_str(&b, 0x404a, "3 Other Rd");
	rb_str(&b, 0x404e, "Otherland");
	rb_str(&b, 0x4008, "http://example.org/~ada");
	rb_str(&b, 0x4005, "Business, Personal");
	rb_filetime(&b, 0x4001, rb_ft(1975, 12, 10, 0, 0, 0));
	rb_filetime(&b, 0x4003, rb_ft(2001, 6, 30, 0, 0, 0));
	rb_str(&b, 0x400a, "Sam Example");
	rb_str(&b, 0x4002, "Pat Helper");
	rb_str(&b, 0x4006, "Kim, Lee");
	rb_blob(&b, 0x0017, "First line\r\nSecond; line\x03", 25);
	rb_finish(&b);

	expect_decode(PIM_KIND_CONTACT, &b, NULL, PIM_DECODE_OK,
		"BEGIN:VCARD\r\n"
		"VERSION:3.0\r\n"
		"PRODID:-//Syncd//pim decoder 1//EN\r\n"
		"UID:" TEST_UID "\r\n"
		"FN:Dr. Ada M. Example Jr.\r\n"
		"N:Example;Ada;M.;Dr.;Jr.\r\n"
		"ORG:Example\\; Widgets\\, Inc.;R&D\r\n"
		"TITLE:Chief Tester\r\n"
		"X-SYNCD-OFFICE:Bldg 4\r\n"
		"TEL;TYPE=WORK,VOICE:+1 555 0100\r\n"
		"TEL;TYPE=WORK,VOICE:+1 555 0101\r\n"
		"TEL;TYPE=HOME,VOICE:+1 555 0102\r\n"
		"TEL;TYPE=HOME,VOICE:+1 555 0103\r\n"
		"TEL;TYPE=CELL:+1 555 0104\r\n"
		"TEL;TYPE=WORK,FAX:+1 555 0105\r\n"
		"TEL;TYPE=HOME,FAX:+1 555 0106\r\n"
		"TEL;TYPE=PAGER:+1 555 0107\r\n"
		"TEL;TYPE=CAR:+1 555 0108\r\n"
		"TEL;TYPE=X-RADIO:+1 555 0109\r\n"
		"TEL;TYPE=X-ASSISTANT:+1 555 0110\r\n"
		"EMAIL;TYPE=INTERNET,PREF:ada@example.org\r\n"
		"EMAIL;TYPE=INTERNET:ada.home@example.org\r\n"
		"EMAIL;TYPE=INTERNET:ada.other@example.org\r\n"
		"ADR;TYPE=HOME:;;1 Home St\\nApt 2;Hometown;HS;00001;Homeland\r\n"
		"ADR;TYPE=WORK:;;2 Work Ave;Worktown;;;\r\n"
		"ADR;TYPE=X-OTHER:;;3 Other Rd;;;;Otherland\r\n"
		"URL:http://example.org/~ada\r\n"
		"CATEGORIES:Business,Personal\r\n"
		"BDAY:1975-12-10\r\n"
		"X-ANNIVERSARY:2001-06-30\r\n"
		"X-SPOUSE:Sam Example\r\n"
		"X-ASSISTANT:Pat Helper\r\n"
		"X-SYNCD-CHILDREN:Kim\\, Lee\r\n"
		"NOTE:First line\\nSecond\\; line\r\n"
		"END:VCARD\r\n",
		NULL, "Dr. Ada M. Example Jr.");
}

static void test_sparse_and_odd(void)
{
	rb_t b;

	/* only name parts: FN is built, and that is said */
	rb_init(&b);
	rb_str(&b, 0x3a06, "Ada");
	rb_str(&b, 0x3a11, "Example");
	rb_finish(&b);
	expect_decode(PIM_KIND_CONTACT, &b, NULL, PIM_DECODE_OK,
		"BEGIN:VCARD\r\nVERSION:3.0\r\nPRODID:-//Syncd//pim decoder 1//EN\r\nUID:" TEST_UID "\r\n"
		"FN:Ada Example\r\nN:Example;Ada;;;\r\nEND:VCARD\r\n",
		"note: the record has no full-name property (0x4013); FN was built from the name parts\n", "Ada Example");

	/* company only; empty strings and empty-flagged properties add nothing */
	rb_init(&b);
	rb_str(&b, 0x3a16, "Example Widgets");
	rb_str(&b, 0x3a06, "");
	rb_empty(&b, 0x3a11, 0x001f);
	rb_empty(&b, 0x4001, 0x0040);
	rb_finish(&b);
	expect_decode(PIM_KIND_CONTACT, &b, NULL, PIM_DECODE_OK,
		"BEGIN:VCARD\r\nVERSION:3.0\r\nPRODID:-//Syncd//pim decoder 1//EN\r\nUID:" TEST_UID "\r\n"
		"FN:Example Widgets\r\nN:;;;;\r\nORG:Example Widgets;\r\nEND:VCARD\r\n",
		"note: the record has no full-name property (0x4013); FN was built from the name parts\n", "Example Widgets");

	/* nothing identifying at all, an id that is not in the table, a known id with the wrong type,
	 * and a birthday that is not at midnight */
	rb_init(&b);
	rb_str(&b, 0x3a08, "555 0100");
	rb_i4(&b, 0x7001, 42);
	rb_i2(&b, 0x3a16, 7);
	rb_filetime(&b, 0x4001, rb_ft(1975, 12, 10, 6, 0, 0));
	rb_finish(&b);
	expect_decode(PIM_KIND_CONTACT, &b, NULL, PIM_DECODE_PARTIAL,
		"BEGIN:VCARD\r\nVERSION:3.0\r\nPRODID:-//Syncd//pim decoder 1//EN\r\nUID:" TEST_UID "\r\n"
		"FN:\r\nN:;;;;\r\nTEL;TYPE=WORK,VOICE:555 0100\r\nBDAY:1975-12-10\r\nEND:VCARD\r\n",
		"warning: the record has no name and no company; FN is empty\n"
		"warning: BDAY is stored with time of day 06:00:00, not midnight; the date may be off by one\n"
		"unmapped: property 0x7001 I4 is not in the id table\n"
		"unmapped: property 0x3a16 (company) has type I2, which the decoder does not expect for it\n",
		"");

	/* non-ASCII: UTF-16 names, Windows-1252 notes; and a long value that must fold */
	rb_init(&b);
	const uint16_t name[] = { 'Z', 'o', 0x00eb, ' ', 0x65e5, 0x672c };
	rb_wstr(&b, 0x4013, name, 6);
	rb_blob(&b, 0x0017, "caf\xe9 \x80" "5", 7);
	rb_str(&b, 0x4008, "http://example.org/a/very/long/path/that/goes/on/and/on/until/it/passes/the/fold/limit");
	rb_finish(&b);
	expect_decode(PIM_KIND_CONTACT, &b, NULL, PIM_DECODE_OK,
		"BEGIN:VCARD\r\nVERSION:3.0\r\nPRODID:-//Syncd//pim decoder 1//EN\r\nUID:" TEST_UID "\r\n"
		"FN:Zo\xc3\xab \xe6\x97\xa5\xe6\x9c\xac\r\nN:;;;;\r\n"
		"URL:http://example.org/a/very/long/path/that/goes/on/and/on/until/it/passes\r\n /the/fold/limit\r\n"
		"NOTE:caf\xc3\xa9 \xe2\x82\xac" "5\r\n"
		"END:VCARD\r\n",
		"note: notes contain non-ASCII bytes, read as Windows-1252 (assumed code page)\n", NULL);

	/* ink notes are not text: flagged, not emitted */
	rb_init(&b);
	rb_str(&b, 0x4013, "Ink Person");
	rb_blob(&b, 0x0017, "{\\pwi\x01\x02\x03\x00\x04", 10);
	rb_finish(&b);
	expect_decode(PIM_KIND_CONTACT, &b, NULL, PIM_DECODE_PARTIAL,
		"BEGIN:VCARD\r\nVERSION:3.0\r\nPRODID:-//Syncd//pim decoder 1//EN\r\nUID:" TEST_UID "\r\n"
		"FN:Ink Person\r\nN:;;;;\r\nEND:VCARD\r\n",
		"warning: notes are in Pocket Word ink format (10 bytes); not converted, kept only in the raw capture\n", NULL);

	/* notes that turn out to be UTF-16LE */
	rb_init(&b);
	rb_str(&b, 0x4013, "Wide Notes");
	rb_blob(&b, 0x0017, "h\0i\0", 4);
	rb_finish(&b);
	expect_decode(PIM_KIND_CONTACT, &b, NULL, PIM_DECODE_PARTIAL,
		"BEGIN:VCARD\r\nVERSION:3.0\r\nPRODID:-//Syncd//pim decoder 1//EN\r\nUID:" TEST_UID "\r\n"
		"FN:Wide Notes\r\nN:;;;;\r\nNOTE:hi\r\nEND:VCARD\r\n",
		"warning: notes blob looks like UTF-16LE text, not code-page text; decoded as UTF-16LE\n", NULL);
}

static void test_failures(void)
{
	pim_decode_options_t opt = { .uid = TEST_UID };
	pim_decoded_t d;
	/* not a property stream at all */
	const uint8_t junk[] = { 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x99, 0x00, 0x01, 0x00, 0xaa };
	assert(pim_decode(PIM_KIND_CONTACT, junk, sizeof(junk), &opt, &d) == PIM_ERR_PARSE);
	assert(d.state == PIM_DECODE_FAILED && d.text == NULL && d.warnings == 1 && strstr(d.notes, "not a property stream"));
	assert(!strcmp(d.media_type, "text/vcard") && !strcmp(d.extension, "vcf"));
	pim_decoded_free(&d);
	/* an empty record */
	const uint8_t empty[8] = { 0 };
	assert(pim_decode(PIM_KIND_CONTACT, empty, sizeof(empty), &opt, &d) == PIM_ERR_PARSE && d.state == PIM_DECODE_FAILED);
	pim_decoded_free(&d);
	/* the UID is the caller's to give */
	pim_decode_options_t no_uid = { .uid = NULL };
	assert(pim_decode(PIM_KIND_CONTACT, empty, sizeof(empty), &no_uid, &d) == PIM_ERR_ARG);
	pim_decoded_free(&d);
	assert(pim_decode(PIM_KIND_CONTACT, empty, sizeof(empty), NULL, &d) == PIM_ERR_ARG);

	pim_kind_t k;
	assert(pim_kind_from_datastore("Contact", &k) && k == PIM_KIND_CONTACT);
	assert(pim_kind_from_datastore("appointment", &k) && k == PIM_KIND_APPOINTMENT);
	assert(pim_kind_from_datastore("Task", &k) && k == PIM_KIND_TASK);
	assert(!pim_kind_from_datastore("File", &k) && !pim_kind_from_datastore("Inbox", &k) && !pim_kind_from_datastore(NULL, &k));
	assert(!strcmp(pim_property_name(PIM_KIND_CONTACT, 0x3a11), "last name") && !pim_property_name(PIM_KIND_CONTACT, 0x7001));
}

int main(void)
{
	test_full_contact();
	test_sparse_and_odd();
	test_failures();
	printf("pim_contact: ok\n");
	return 0;
}
