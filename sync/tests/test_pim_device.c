/* SPDX-License-Identifier: MIT */
/*
 * test_pim_device.c — decodes REAL Jornada 720 records (see
 * pim/tests/device_fixtures.inc for where they come from) and checks:
 *   1. each fixture still has the SHA-256 the capture store reported on the Pi;
 *   2. the decoder output is byte-for-byte what the 2026-12-19 hardware run
 *      printed for the same object (same UID and DTSTAMP as in that run).
 *
 * The appointment's DTSTART (17:00Z = noon US Central daylight time) matches
 * what the device's own Calendar shows for it, as reported by the tester on
 * 2026-12-19: the stored start is UTC. The contact and task outputs have not
 * been compared with the device screen field by field. The second appointment
 * check pins what the DEVICE_LOCAL reading (kept for other devices) produces.
 *
 * Lives under sync/ because it needs the capture store's SHA-256; pim/ may
 * not include RRA headers.
 */
#include <stdint.h>

#include "../../pim/tests/pim_test_util.h"
#include "../../pim/tests/device_fixtures.inc"
#include "../../rra/store/rra_sha256.h"

#define RUN_STAMP "20261219T015756Z"

static void check_sha(const uint8_t *data, size_t len, const char *want)
{
	char hex[RRA_SHA256_HEX_SIZE];
	rra_sha256_hex(data, len, hex);
	assert(strcmp(hex, want) == 0);
}

static void decode(pim_kind_t kind, const uint8_t *data, size_t len, const char *uid, const pim_tz_t *tz,
	pim_start_clock_t clock, pim_decoded_t *d)
{
	pim_decode_options_t opt = { .uid = uid, .tz = tz, .dtstamp = RUN_STAMP, .timed_start_clock = clock };
	assert(pim_decode(kind, data, len, &opt, d) == PIM_OK);
}

static void expect_text(const pim_decoded_t *d, const char *want)
{
	if (strcmp(d->text, want) != 0) {
		show_diff(d->text, want);
		assert(0);
	}
}

int main(void)
{
	pim_tz_t tz; /* synthetic US Central: the device's own blob was not uploaded */
	test_tz_central(&tz);
	pim_decoded_t d;

	check_sha(dev_contact_0200122f, sizeof(dev_contact_0200122f), dev_contact_0200122f_sha256);
	check_sha(dev_appointment_07000cf4, sizeof(dev_appointment_07000cf4), dev_appointment_07000cf4_sha256);
	check_sha(dev_task_090000dc, sizeof(dev_task_090000dc), dev_task_090000dc_sha256);

	/* Contact: plain-text (single-byte, NUL-terminated) notes blob. */
	decode(PIM_KIND_CONTACT, dev_contact_0200122f, sizeof(dev_contact_0200122f), "3b9dbbf0-78fb-488d-9b43-994abcf0b326", &tz,
		PIM_START_CLOCK_UTC, &d);
	assert(d.state == PIM_DECODE_OK && d.warnings == 0 && d.unmapped == 0);
	expect_text(&d,
		"BEGIN:VCARD\r\n"
		"VERSION:3.0\r\n"
		"PRODID:-//Syncd//pim decoder 1//EN\r\n"
		"UID:3b9dbbf0-78fb-488d-9b43-994abcf0b326\r\n"
		"FN:HP\\, Automated Information Service\r\n"
		"N:HP;Automated Information Service;;;\r\n"
		"ORG:Hewlett-Packard;\r\n"
		"TEL;TYPE=WORK,VOICE:(1)800-443-1254\r\n"
		"TEL;TYPE=HOME,VOICE:*See Notes\r\n"
		"NOTE:An automated system offering pre-sales help and dealer information on \r\n"
		" HP Portable products. Available in the USA\\, 24 hours per day\\, 7 days per\r\n"
		"  week.\r\n"
		"END:VCARD\r\n");
	assert(strcmp(d.summary, "HP, Automated Information Service") == 0);
	assert(d.dt_start == 0 && d.dt_end == 0);
	pim_decoded_free(&d);

	/* Appointment, default (UTC) reading: exactly what the hardware run printed. */
	decode(PIM_KIND_APPOINTMENT, dev_appointment_07000cf4, sizeof(dev_appointment_07000cf4),
		"22cf8ee2-f1f6-48ad-b330-2d160414d7a2", &tz, PIM_START_CLOCK_UTC, &d);
	assert(d.state == PIM_DECODE_OK && d.warnings == 0 && d.unmapped == 0);
	expect_text(&d,
		"BEGIN:VCALENDAR\r\n"
		"VERSION:2.0\r\n"
		"PRODID:-//Syncd//pim decoder 1//EN\r\n"
		"BEGIN:VEVENT\r\n"
		"UID:22cf8ee2-f1f6-48ad-b330-2d160414d7a2\r\n"
		"DTSTAMP:20261219T015756Z\r\n"
		"SUMMARY:another test appointment \r\n" /* the device stored the trailing space */
		"CLASS:PUBLIC\r\n"
		"TRANSP:OPAQUE\r\n"
		"X-MICROSOFT-CDO-BUSYSTATUS:BUSY\r\n"
		"DTSTART:20261021T170000Z\r\n"
		"DTEND:20261021T190000Z\r\n"
		"BEGIN:VALARM\r\n"
		"ACTION:DISPLAY\r\n"
		"DESCRIPTION:another test appointment \r\n"
		"TRIGGER:-PT5M\r\n"
		"END:VALARM\r\n"
		"END:VEVENT\r\n"
		"END:VCALENDAR\r\n");
	assert(d.dt_start == 1792602000 && d.dt_end == 1792609200); /* 17:00Z to 19:00Z, for the store's time index */
	/* 17:00Z is noon US Central daylight time, which is what the device's Calendar shows
	 * for this appointment (tester, 2026-12-19): the stored start is UTC. */
	pim_decoded_free(&d);

	/* Same record, the other reading: 17:00 Central daylight time = 22:00 UTC. */
	decode(PIM_KIND_APPOINTMENT, dev_appointment_07000cf4, sizeof(dev_appointment_07000cf4),
		"22cf8ee2-f1f6-48ad-b330-2d160414d7a2", &tz, PIM_START_CLOCK_DEVICE_LOCAL, &d);
	assert(strstr(d.text, "DTSTART:20261021T220000Z\r\nDTEND:20261022T000000Z\r\n"));
	assert(strstr(d.notes, "read as DEVICE-LOCAL time on request"));
	pim_decoded_free(&d);
	/* ... and without a time zone it cannot be honoured: UTC plus a warning. */
	decode(PIM_KIND_APPOINTMENT, dev_appointment_07000cf4, sizeof(dev_appointment_07000cf4),
		"22cf8ee2-f1f6-48ad-b330-2d160414d7a2", NULL, PIM_START_CLOCK_DEVICE_LOCAL, &d);
	assert(strstr(d.text, "DTSTART:20261021T170000Z\r\n") && d.warnings == 1 && d.state == PIM_DECODE_PARTIAL);
	pim_decoded_free(&d);

	/* Task: empty subject, dates stored as exact midnights, "completed" date present with flag 0. */
	decode(PIM_KIND_TASK, dev_task_090000dc, sizeof(dev_task_090000dc), "efed50e8-a47d-4df2-8d6f-aae0e8577cc8", &tz,
		PIM_START_CLOCK_UTC, &d);
	assert(d.state == PIM_DECODE_OK && d.warnings == 0 && d.unmapped == 0);
	expect_text(&d,
		"BEGIN:VCALENDAR\r\n"
		"VERSION:2.0\r\n"
		"PRODID:-//Syncd//pim decoder 1//EN\r\n"
		"BEGIN:VTODO\r\n"
		"UID:efed50e8-a47d-4df2-8d6f-aae0e8577cc8\r\n"
		"DTSTAMP:20261219T015756Z\r\n"
		"CLASS:PUBLIC\r\n"
		"PRIORITY:5\r\n"
		"DTSTART;VALUE=DATE:20261018\r\n"
		"DUE;VALUE=DATE:20261022\r\n"
		"STATUS:NEEDS-ACTION\r\n"
		"BEGIN:VALARM\r\n"
		"ACTION:DISPLAY\r\n"
		"DESCRIPTION:Reminder\r\n"
		"TRIGGER;RELATED=END:-PT0M\r\n"
		"END:VALARM\r\n"
		"END:VTODO\r\n"
		"END:VCALENDAR\r\n");
	assert(d.dt_start == 1792299600 && d.dt_end == 1792645200); /* the two dates at 00:00 Central daylight time */
	pim_decoded_free(&d);

	printf("test_pim_device: ok\n");
	return 0;
}
