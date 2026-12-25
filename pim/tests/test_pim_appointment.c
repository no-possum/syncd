/* SPDX-License-Identifier: MIT */
/*
 * Appointment -> VEVENT. Records are SYNTHETIC (librra's property table, made
 * up content); recurrence blobs are the ones librra's own writer produced
 * (librra_golden.inc). None is a device capture.
 */
#include "pim_test_util.h"

#include "librra_golden.inc"

#define HEAD "BEGIN:VCALENDAR\r\nVERSION:2.0\r\nPRODID:-//Syncd//pim decoder 1//EN\r\n"
#define EVENT "BEGIN:VEVENT\r\nUID:" TEST_UID "\r\nDTSTAMP:" TEST_STAMP "\r\n"
#define TAIL "END:VEVENT\r\nEND:VCALENDAR\r\n"
#define TZID ";TZID=Syncd-Device/Central_Standard_Time"

static void test_timed(void)
{
	rb_t b;
	rb_init(&b);
	rb_i4(&b, 0x0002, 0);
	rb_i2(&b, 0x0004, 1);
	rb_i2(&b, 0x000f, 2);
	rb_blob(&b, 0x0017, "Bring the\r\nreport", 17);
	rb_str(&b, 0x0037, "Lunch, with Bob");
	rb_str(&b, 0x4005, "Business, Food");
	rb_str(&b, 0x4208, "Cafe");
	rb_filetime(&b, 0x420d, rb_ft(2026, 1, 5, 18, 0, 0));
	rb_i4(&b, 0x4213, 90);
	rb_i4(&b, 0x4215, 2);
	rb_i2(&b, 0x4223, 0);
	rb_i4(&b, 0x4501, 15);
	rb_i2(&b, 0x4503, 1);
	rb_str(&b, 0x4509, "Alarm1.wav");
	rb_i4(&b, 0x450a, 13);
	rb_finish(&b);

	const char *want = HEAD EVENT
		"SUMMARY:Lunch\\, with Bob\r\n"
		"LOCATION:Cafe\r\n"
		"DESCRIPTION:Bring the\\nreport\r\n"
		"CATEGORIES:Business,Food\r\n"
		"CLASS:PRIVATE\r\n"
		"TRANSP:OPAQUE\r\n"
		"X-MICROSOFT-CDO-BUSYSTATUS:BUSY\r\n"
		"DTSTART:20260105T180000Z\r\n"
		"DTEND:20260105T193000Z\r\n"
		"BEGIN:VALARM\r\n"
		"ACTION:DISPLAY\r\n"
		"DESCRIPTION:Lunch\\, with Bob\r\n"
		"TRIGGER:-PT15M\r\n"
		"END:VALARM\r\n" TAIL;
	const char *notes =
		"note: property 0x0002 I4 (librra: unknown 0002) is known but has no vCard/iCalendar mapping\n"
		"note: property 0x4223 I2 (occurrence (0 once, 1 repeated)) is known but has no vCard/iCalendar mapping\n"
		"note: property 0x4509 LPWSTR (reminder sound file) is known but has no vCard/iCalendar mapping\n"
		"note: property 0x450a I4 (reminder options) is known but has no vCard/iCalendar mapping\n";
	/* a timed single event is written in UTC whether or not the device zone is known */
	expect_decode(PIM_KIND_APPOINTMENT, &b, NULL, PIM_DECODE_OK, want, notes, "Lunch, with Bob");
	pim_tz_t tz;
	test_tz_central(&tz);
	expect_decode(PIM_KIND_APPOINTMENT, &b, &tz, PIM_DECODE_OK, want, notes, "Lunch, with Bob");

	/* free time, reminder disabled, whole-hour and whole-day lead times */
	rb_init(&b);
	rb_str(&b, 0x0037, "Flight");
	rb_i2(&b, 0x000f, 0);
	rb_filetime(&b, 0x420d, rb_ft(2026, 12, 31, 23, 30, 0));
	rb_i4(&b, 0x4213, 120);
	rb_i4(&b, 0x4215, 2);
	rb_i4(&b, 0x4501, 2880);
	rb_i2(&b, 0x4503, 1);
	rb_finish(&b);
	expect_decode(PIM_KIND_APPOINTMENT, &b, NULL, PIM_DECODE_OK,
		HEAD EVENT "SUMMARY:Flight\r\nTRANSP:TRANSPARENT\r\nX-MICROSOFT-CDO-BUSYSTATUS:FREE\r\n"
		"DTSTART:20261231T233000Z\r\nDTEND:20270101T013000Z\r\n"
		"BEGIN:VALARM\r\nACTION:DISPLAY\r\nDESCRIPTION:Flight\r\nTRIGGER:-P2D\r\nEND:VALARM\r\n" TAIL,
		NULL, "Flight");
}

static void test_all_day(void)
{
	pim_tz_t tz;
	test_tz_central(&tz);
	rb_t b;

	/* 4 July 2026, one day: local midnight CDT = 05:00 UTC; librra's duration for 1 day is 1 */
	rb_init(&b);
	rb_str(&b, 0x0037, "Holiday");
	rb_filetime(&b, 0x420d, rb_ft(2026, 7, 4, 5, 0, 0));
	rb_i4(&b, 0x4213, 1);
	rb_i4(&b, 0x4215, 1);
	rb_finish(&b);
	expect_decode(PIM_KIND_APPOINTMENT, &b, &tz, PIM_DECODE_OK,
		HEAD EVENT "SUMMARY:Holiday\r\nDTSTART;VALUE=DATE:20260704\r\nDTEND;VALUE=DATE:20260705\r\n" TAIL, NULL, NULL);
	/* the same record without a device zone: 05:00 UTC is not midnight anywhere we know of */
	expect_decode(PIM_KIND_APPOINTMENT, &b, NULL, PIM_DECODE_PARTIAL,
		HEAD EVENT "SUMMARY:Holiday\r\nDTSTART;VALUE=DATE:20260704\r\nDTEND;VALUE=DATE:20260705\r\n" TAIL,
		"warning: all-day event starts at 05:00:00 UTC, which is not midnight (device time zone unknown); the date may be off by one\n",
		NULL);

	/* three days (librra: (3-1)*1440+1), stored as midnight UTC although the device zone is not UTC */
	rb_init(&b);
	rb_str(&b, 0x0037, "Trip");
	rb_filetime(&b, 0x420d, rb_ft(2026, 2, 27, 0, 0, 0));
	rb_i4(&b, 0x4213, 2881);
	rb_i4(&b, 0x4215, 1);
	rb_finish(&b);
	expect_decode(PIM_KIND_APPOINTMENT, &b, &tz, PIM_DECODE_OK,
		HEAD EVENT "SUMMARY:Trip\r\nDTSTART;VALUE=DATE:20260227\r\nDTEND;VALUE=DATE:20260302\r\n" TAIL,
		"note: all-day start is midnight UTC, not device-local midnight; the UTC date was used\n", NULL);

	/* a duration in the other plausible encoding (whole days) is read, and flagged */
	rb_init(&b);
	rb_str(&b, 0x0037, "Odd");
	rb_filetime(&b, 0x420d, rb_ft(2026, 2, 27, 0, 0, 0));
	rb_i4(&b, 0x4213, 1440);
	rb_i4(&b, 0x4215, 1);
	rb_finish(&b);
	expect_decode(PIM_KIND_APPOINTMENT, &b, NULL, PIM_DECODE_PARTIAL,
		HEAD EVENT "SUMMARY:Odd\r\nDTSTART;VALUE=DATE:20260227\r\nDTEND;VALUE=DATE:20260228\r\n" TAIL,
		"warning: all-day duration is 1440 minutes; librra expects (days-1)*1440+1. Read as 1 day(s)\n", NULL);
}

static void add_weekly_base(rb_t *b, const uint8_t *pattern, size_t pattern_len, int utc_hour)
{
	rb_init(b);
	rb_str(b, 0x0037, "Standup");
	rb_str(b, 0x4208, "Room 1");
	rb_filetime(b, 0x420d, rb_ft(2026, 1, 5, utc_hour, 0, 0));
	rb_i4(b, 0x4213, 60);
	rb_i4(b, 0x4215, 2);
	rb_blob(b, 0x4015, pattern, pattern_len);
	rb_i2(b, 0x4223, 1);
	rb_finish(b);
}

static void test_recurring(void)
{
	pim_tz_t tz;
	test_tz_central(&tz);
	rb_t b;
	const char *occ_note =
		"note: property 0x4223 I2 (occurrence (0 once, 1 repeated)) is known but has no vCard/iCalendar mapping\n";

	/* Weekly on Monday 09:00-10:00 device time (= 15:00 UTC in January), 12 January deleted,
	 * 19 January moved to 11:00-12:30 with its own subject and location. */
	add_weekly_base(&b, librra_recur_weekly_with_exceptions, sizeof(librra_recur_weekly_with_exceptions), 15);
	expect_decode(PIM_KIND_APPOINTMENT, &b, &tz, PIM_DECODE_OK,
		HEAD VTZ_CENTRAL EVENT
		"SUMMARY:Standup\r\n"
		"LOCATION:Room 1\r\n"
		"DTSTART" TZID ":20260105T090000\r\n"
		"DTEND" TZID ":20260105T100000\r\n"
		"RRULE:FREQ=WEEKLY;INTERVAL=1;BYDAY=MO\r\n"
		"EXDATE" TZID ":20260112T090000\r\n"
		"END:VEVENT\r\n"
		EVENT
		"RECURRENCE-ID" TZID ":20260119T090000\r\n"
		"DTSTART" TZID ":20260119T110000\r\n"
		"DTEND" TZID ":20260119T123000\r\n"
		"SUMMARY:Moved\r\n"
		"LOCATION:Room 2\r\n" TAIL,
		occ_note, "Standup");

	/* The same record with no device zone: UTC, and the device-local exception dates cannot be converted. */
	expect_decode(PIM_KIND_APPOINTMENT, &b, NULL, PIM_DECODE_PARTIAL,
		HEAD EVENT
		"SUMMARY:Standup\r\n"
		"LOCATION:Room 1\r\n"
		"DTSTART:20260105T150000Z\r\n"
		"DTEND:20260105T160000Z\r\n"
		"RRULE:FREQ=WEEKLY;INTERVAL=1;BYDAY=MO\r\n"
		"EXDATE:20260112T090000Z\r\n"
		"END:VEVENT\r\n"
		EVENT
		"RECURRENCE-ID:20260119T090000Z\r\n"
		"DTSTART:20260119T110000Z\r\n"
		"DTEND:20260119T123000Z\r\n"
		"SUMMARY:Moved\r\n"
		"LOCATION:Room 2\r\n" TAIL,
		"warning: recurring event but the device time zone is unknown: times are written in UTC, so occurrences will drift by an hour across daylight-saving changes, and exception dates (device local) are written unconverted\n"
		"note: property 0x4223 I2 (occurrence (0 once, 1 repeated)) is known but has no vCard/iCalendar mapping\n",
		NULL);

	/* Monthly on day 5 at 08:00 device time until 5 June 2026: the last occurrence is in
	 * daylight time, so UNTIL is 13:00 UTC while the first occurrence is 14:00 UTC. */
	add_weekly_base(&b, librra_recur_monthly_day5_until, sizeof(librra_recur_monthly_day5_until), 14);
	expect_decode(PIM_KIND_APPOINTMENT, &b, &tz, PIM_DECODE_OK,
		HEAD VTZ_CENTRAL EVENT
		"SUMMARY:Standup\r\n"
		"LOCATION:Room 1\r\n"
		"DTSTART" TZID ":20260105T080000\r\n"
		"DTEND" TZID ":20260105T090000\r\n"
		"RRULE:FREQ=MONTHLY;INTERVAL=1;BYMONTHDAY=5;UNTIL=20260605T130000Z\r\n" TAIL,
		occ_note, NULL);

	/* All-day, every second day, ten times */
	rb_init(&b);
	rb_str(&b, 0x0037, "Medication");
	rb_filetime(&b, 0x420d, rb_ft(2026, 1, 5, 6, 0, 0)); /* local midnight CST */
	rb_i4(&b, 0x4213, 1);
	rb_i4(&b, 0x4215, 1);
	rb_blob(&b, 0x4015, librra_recur_daily_every2_count10, sizeof(librra_recur_daily_every2_count10));
	rb_finish(&b);
	expect_decode(PIM_KIND_APPOINTMENT, &b, &tz, PIM_DECODE_OK,
		HEAD EVENT "SUMMARY:Medication\r\nDTSTART;VALUE=DATE:20260105\r\nDTEND;VALUE=DATE:20260106\r\n"
		"RRULE:FREQ=DAILY;INTERVAL=2;COUNT=10\r\n" TAIL,
		NULL, NULL);

	/* A recurrence blob in some other layout: the event survives as a single occurrence, loudly. */
	uint8_t alien[40];
	memset(alien, 0x5a, sizeof(alien));
	add_weekly_base(&b, alien, sizeof(alien), 15);
	expect_decode(PIM_KIND_APPOINTMENT, &b, &tz, PIM_DECODE_PARTIAL,
		HEAD EVENT "SUMMARY:Standup\r\nLOCATION:Room 1\r\nDTSTART:20260105T150000Z\r\nDTEND:20260105T160000Z\r\n" TAIL,
		"warning: recurrence blob starts 5a5a 5a5a 5a5a, not the 3004 3004 200a..200d layout librra documents\n"
		"warning: the recurrence pattern was not understood; the event is written as a single occurrence\n"
		"note: property 0x4223 I2 (occurrence (0 once, 1 repeated)) is known but has no vCard/iCalendar mapping\n",
		NULL);
}

static void test_incomplete(void)
{
	rb_t b;
	/* no start, no type, odd enumerations */
	rb_init(&b);
	rb_str(&b, 0x0037, "Ghost");
	rb_i2(&b, 0x0004, 5);
	rb_i2(&b, 0x000f, 9);
	rb_i4(&b, 0x4213, 30);
	rb_i2(&b, 0x4503, 1);
	rb_finish(&b);
	expect_decode(PIM_KIND_APPOINTMENT, &b, NULL, PIM_DECODE_PARTIAL,
		HEAD EVENT "SUMMARY:Ghost\r\n" TAIL,
		"warning: the record has no appointment type (0x4215); treated as a normal timed event\n"
		"warning: sensitivity value 5 is neither 0 (public) nor 1 (private); no CLASS written\n"
		"warning: busy status 9 is not 0..3; no TRANSP written\n"
		"warning: the record has no start time (0x420d FILETIME); no DTSTART written, the event is not valid iCalendar\n"
		"warning: reminder is enabled but has no lead time (0x4501); no alarm written\n",
		"Ghost");

	/* start present, duration missing or negative */
	rb_init(&b);
	rb_filetime(&b, 0x420d, rb_ft(2026, 1, 5, 18, 0, 0));
	rb_i4(&b, 0x4215, 2);
	rb_finish(&b);
	expect_decode(PIM_KIND_APPOINTMENT, &b, NULL, PIM_DECODE_PARTIAL, HEAD EVENT "DTSTART:20260105T180000Z\r\n" TAIL,
		"warning: the record has no duration (0x4213); no DTEND written\n", "");
	rb_init(&b);
	rb_filetime(&b, 0x420d, rb_ft(2026, 1, 5, 18, 0, 0));
	rb_i4(&b, 0x4215, 2);
	rb_i4(&b, 0x4213, -5);
	rb_finish(&b);
	expect_decode(PIM_KIND_APPOINTMENT, &b, NULL, PIM_DECODE_PARTIAL, HEAD EVENT "DTSTART:20260105T180000Z\r\n" TAIL,
		"warning: duration -5 is negative; no DTEND written\n", "");
}

int main(void)
{
	test_timed();
	test_all_day();
	test_recurring();
	test_incomplete();
	printf("pim_appointment: ok\n");
	return 0;
}
