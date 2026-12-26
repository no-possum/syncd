/* SPDX-License-Identifier: MIT */
/* Calendar arithmetic and the device time zone (TIME_ZONE_INFORMATION). */
#include "../pim_time.h"
#include "record_builder.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static void civil_is(int64_t seconds, int y, int mo, int d, int h, int mi, int s, int wd)
{
	pim_civil_t c;
	pim_seconds_to_civil(seconds, &c);
	if (c.year != y || c.month != mo || c.day != d || c.hour != h || c.minute != mi || c.second != s || c.weekday != wd) {
		fprintf(stderr, "got %04d-%02d-%02d %02d:%02d:%02d wd%d, want %04d-%02d-%02d %02d:%02d:%02d wd%d\n", c.year,
			c.month, c.day, c.hour, c.minute, c.second, c.weekday, y, mo, d, h, mi, s, wd);
		assert(0);
	}
}

static void test_civil(void)
{
	civil_is(0, 1601, 1, 1, 0, 0, 0, 1); /* a Monday */
	/* the Unix epoch as a FILETIME is the well-known constant 116444736000000000 */
	civil_is(pim_filetime_to_seconds(UINT64_C(116444736000000000)), 1970, 1, 1, 0, 0, 0, 4);
	civil_is(pim_filetime_to_seconds(PIM_FILETIME_NONE), 4501, 1, 1, 0, 0, 0, 6);
	civil_is(pim_civil_to_seconds(2000, 2, 29, 23, 59, 59), 2000, 2, 29, 23, 59, 59, 2);
	civil_is(pim_civil_to_seconds(2026, 12, 18, 22, 10, 49), 2026, 12, 18, 22, 10, 49, 5); /* a Friday */
	civil_is(pim_civil_to_seconds(1900, 3, 1, 0, 0, 0) - 1, 1900, 2, 28, 23, 59, 59, 3);    /* 1900 is not a leap year */
	/* against the test builder's independent Julian-day formula, across four centuries */
	for (int y = 1601; y <= 2400; y += 7)
		for (int m = 1; m <= 12; m++)
			assert(pim_civil_to_seconds(y, m, 28, 1, 2, 3) == (int64_t)(rb_ft(y, m, 28, 1, 2, 3) / 10000000));
	assert(pim_days_in_month(2024, 2) == 29 && pim_days_in_month(2026, 2) == 28 && pim_days_in_month(2100, 2) == 28 &&
		pim_days_in_month(2000, 2) == 29 && pim_days_in_month(2026, 4) == 30);
	pim_civil_t c;
	char d[9], dt[16];
	pim_seconds_to_civil(pim_civil_to_seconds(2026, 1, 5, 9, 30, 0), &c);
	pim_format_date(&c, d);
	pim_format_datetime(&c, dt);
	assert(!strcmp(d, "20260105") && !strcmp(dt, "20260105T093000"));
}

static void put16(uint8_t *p, int v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
}

static void put32(uint8_t *p, int32_t v)
{
	put16(p, v & 0xffff);
	put16(p + 2, (v >> 16) & 0xffff);
}

static void put_name(uint8_t *p, const char *s)
{
	for (int i = 0; s[i] && i < 31; i++)
		put16(p + 2 * i, (unsigned char)s[i]);
}

/* A TIME_ZONE_INFORMATION for US Central time under the rule in force since
 * 2007 (second Sunday of March 02:00 -> first Sunday of November 02:00).
 * Built from the documented Win32 structure; NOT read from a device. */
static void central(uint8_t blob[PIM_TZ_BLOB_SIZE])
{
	memset(blob, 0, PIM_TZ_BLOB_SIZE);
	put32(blob, 360);
	put_name(blob + 4, "Central Standard Time");
	put16(blob + 68 + 2, 11); /* StandardDate: month */
	put16(blob + 68 + 4, 0);  /* Sunday */
	put16(blob + 68 + 6, 1);  /* first */
	put16(blob + 68 + 8, 2);  /* 02:00 */
	put32(blob + 84, 0);
	put_name(blob + 88, "Central Daylight Time");
	put16(blob + 152 + 2, 3);
	put16(blob + 152 + 4, 0);
	put16(blob + 152 + 6, 2);
	put16(blob + 152 + 8, 2);
	put32(blob + 168, -60);
}

static void test_tz_northern(void)
{
	uint8_t blob[PIM_TZ_BLOB_SIZE];
	central(blob);
	pim_tz_t tz;
	assert(pim_tz_parse(blob, sizeof(blob), &tz) == PIM_OK);
	assert(tz.bias == 360 && tz.daylight_bias == -60 && tz.has_dst);
	assert(!strcmp(tz.standard_name, "Central Standard Time") && !strcmp(tz.daylight_name, "Central Daylight Time"));
	assert(pim_tz_parse(blob, sizeof(blob) - 1, &tz) == PIM_ERR_PARSE);

	assert(pim_tz_offset_at_utc(&tz, pim_civil_to_seconds(2026, 1, 15, 12, 0, 0)) == -360);
	assert(pim_tz_offset_at_utc(&tz, pim_civil_to_seconds(2026, 7, 1, 12, 0, 0)) == -300);
	/* 2026: daylight time begins Sunday 8 March 02:00 CST = 08:00 UTC */
	assert(pim_tz_offset_at_utc(&tz, pim_civil_to_seconds(2026, 3, 8, 7, 59, 59)) == -360);
	assert(pim_tz_offset_at_utc(&tz, pim_civil_to_seconds(2026, 3, 8, 8, 0, 0)) == -300);
	/* and ends Sunday 1 November 02:00 CDT = 07:00 UTC */
	assert(pim_tz_offset_at_utc(&tz, pim_civil_to_seconds(2026, 11, 1, 6, 59, 59)) == -300);
	assert(pim_tz_offset_at_utc(&tz, pim_civil_to_seconds(2026, 11, 1, 7, 0, 0)) == -360);
	/* a different year, so the weekday arithmetic is exercised: 2027 -> 14 March, 7 November */
	assert(pim_tz_offset_at_utc(&tz, pim_civil_to_seconds(2027, 3, 14, 7, 59, 59)) == -360);
	assert(pim_tz_offset_at_utc(&tz, pim_civil_to_seconds(2027, 3, 14, 8, 0, 0)) == -300);
	assert(pim_tz_offset_at_utc(&tz, pim_civil_to_seconds(2027, 11, 7, 7, 0, 0)) == -360);

	/* local -> UTC */
	assert(pim_tz_local_to_utc(&tz, pim_civil_to_seconds(2026, 1, 15, 9, 0, 0)) == pim_civil_to_seconds(2026, 1, 15, 15, 0, 0));
	assert(pim_tz_local_to_utc(&tz, pim_civil_to_seconds(2026, 7, 1, 9, 0, 0)) == pim_civil_to_seconds(2026, 7, 1, 14, 0, 0));
	/* 01:30 on 1 November happens twice: the daylight reading wins */
	assert(pim_tz_local_to_utc(&tz, pim_civil_to_seconds(2026, 11, 1, 1, 30, 0)) == pim_civil_to_seconds(2026, 11, 1, 6, 30, 0));
	/* 02:30 on 8 March does not exist: the standard reading is used */
	assert(pim_tz_local_to_utc(&tz, pim_civil_to_seconds(2026, 3, 8, 2, 30, 0)) == pim_civil_to_seconds(2026, 3, 8, 8, 30, 0));
	assert(pim_tz_local_to_utc(NULL, 1234) == 1234 && pim_tz_offset_at_utc(NULL, 1234) == 0);

	char id[96];
	pim_tz_id(&tz, id, sizeof(id));
	assert(!strcmp(id, "Syncd-Device/Central_Standard_Time"));

	pim_buf_t b;
	pim_buf_init(&b);
	pim_tz_add_vtimezone(&b, &tz);
	const char *want =
		"BEGIN:VTIMEZONE\r\n"
		"TZID:Syncd-Device/Central_Standard_Time\r\n"
		"BEGIN:STANDARD\r\n"
		"DTSTART:19701101T020000\r\n" /* the first Sunday of November 1970 was the 1st */
		"RRULE:FREQ=YEARLY;BYMONTH=11;BYDAY=1SU\r\n"
		"TZOFFSETFROM:-0500\r\n"
		"TZOFFSETTO:-0600\r\n"
		"TZNAME:Central Standard Time\r\n"
		"END:STANDARD\r\n"
		"BEGIN:DAYLIGHT\r\n"
		"DTSTART:19700308T020000\r\n" /* the second Sunday of March 1970 was the 8th */
		"RRULE:FREQ=YEARLY;BYMONTH=3;BYDAY=2SU\r\n"
		"TZOFFSETFROM:-0600\r\n"
		"TZOFFSETTO:-0500\r\n"
		"TZNAME:Central Daylight Time\r\n"
		"END:DAYLIGHT\r\n"
		"END:VTIMEZONE\r\n";
	if (strcmp(b.data, want) != 0) {
		fprintf(stderr, "VTIMEZONE:\n%s", b.data);
		assert(0);
	}
	pim_buf_free(&b);
}

static void test_tz_southern_and_fixed(void)
{
	/* Sydney-like rule: daylight from the first Sunday of October 02:00 to the
	 * first Sunday of April 03:00; daylight spans the new year. */
	uint8_t blob[PIM_TZ_BLOB_SIZE];
	memset(blob, 0, sizeof(blob));
	put32(blob, -600);
	put_name(blob + 4, "AUS Eastern");
	put16(blob + 68 + 2, 4);
	put16(blob + 68 + 6, 1);
	put16(blob + 68 + 8, 3);
	put16(blob + 152 + 2, 10);
	put16(blob + 152 + 6, 1);
	put16(blob + 152 + 8, 2);
	put32(blob + 168, -60);
	pim_tz_t tz;
	assert(pim_tz_parse(blob, sizeof(blob), &tz) == PIM_OK && tz.has_dst);
	assert(pim_tz_offset_at_utc(&tz, pim_civil_to_seconds(2026, 1, 15, 0, 0, 0)) == 660);
	assert(pim_tz_offset_at_utc(&tz, pim_civil_to_seconds(2026, 7, 15, 0, 0, 0)) == 600);
	assert(pim_tz_offset_at_utc(&tz, pim_civil_to_seconds(2026, 12, 31, 23, 0, 0)) == 660);
	/* last-week rule (week 5) in a month whose 5th Sunday does not exist */
	put16(blob + 152 + 6, 5); /* last Sunday of October 2026 = the 25th */
	assert(pim_tz_parse(blob, sizeof(blob), &tz) == PIM_OK);
	assert(pim_tz_offset_at_utc(&tz, pim_civil_to_seconds(2026, 10, 24, 15, 59, 0)) == 600);
	assert(pim_tz_offset_at_utc(&tz, pim_civil_to_seconds(2026, 10, 24, 16, 0, 0)) == 660); /* 02:00 local on the 25th */

	/* no daylight saving: both months 0 */
	memset(blob, 0, sizeof(blob));
	put32(blob, -330);
	put_name(blob + 4, "India");
	assert(pim_tz_parse(blob, sizeof(blob), &tz) == PIM_OK && !tz.has_dst);
	assert(pim_tz_offset_at_utc(&tz, pim_civil_to_seconds(2026, 7, 1, 0, 0, 0)) == 330);
	pim_buf_t b;
	pim_buf_init(&b);
	pim_tz_add_vtimezone(&b, &tz);
	assert(strstr(b.data, "TZOFFSETFROM:+0530\r\nTZOFFSETTO:+0530\r\n") && !strstr(b.data, "DAYLIGHT"));
	pim_buf_free(&b);

	/* garbage is refused, not interpreted */
	memset(blob, 0xff, sizeof(blob));
	assert(pim_tz_parse(blob, sizeof(blob), &tz) == PIM_ERR_PARSE);
	memset(blob, 0, sizeof(blob));
	put16(blob + 68 + 2, 13);
	assert(pim_tz_parse(blob, sizeof(blob), &tz) == PIM_ERR_PARSE);
}

static void test_named_zones(void)
{
	static const struct { const char *zone; int y, mo, d, h, mi, uy, umo, ud, uh, umi; } c[] = {
		{ "America/Chicago", 2026, 12, 25, 19, 0, 2026, 12, 26, 1, 0 },
		{ "America/Chicago", 2026, 7, 4, 12, 0, 2026, 7, 4, 17, 0 },
		{ "America/Chicago", 2045, 7, 4, 12, 0, 2045, 7, 4, 17, 0 },   /* past the transition table */
		{ "America/Chicago", 2000, 3, 20, 12, 0, 2000, 3, 20, 18, 0 }, /* the rules before 2007 */
		{ "America/Chicago", 2026, 3, 8, 2, 30, 2026, 3, 8, 8, 30 },   /* skipped hour */
		{ "America/Chicago", 2026, 11, 1, 1, 30, 2026, 11, 1, 6, 30 }, /* repeated hour */
		{ "Australia/Sydney", 2026, 1, 15, 12, 0, 2026, 1, 15, 1, 0 },
		{ "Asia/Kolkata", 2026, 1, 15, 12, 0, 2026, 1, 15, 6, 30 },
		{ "/mozilla.org/20070129_1/Europe/Berlin", 2026, 7, 1, 12, 0, 2026, 7, 1, 10, 0 },
	};
	for (size_t i = 0; i < sizeof(c) / sizeof(c[0]); i++) {
		int64_t utc = 0;
		assert(pim_zone_local_to_utc(c[i].zone, pim_civil_to_seconds(c[i].y, c[i].mo, c[i].d, c[i].h, c[i].mi, 0), &utc));
		assert(utc == pim_civil_to_seconds(c[i].uy, c[i].umo, c[i].ud, c[i].uh, c[i].umi, 0));
	}
	int64_t utc;
	assert(!pim_zone_local_to_utc("Mars/Olympus", 0, &utc));
	assert(!pim_zone_local_to_utc("../../etc/passwd", 0, &utc));
}

int main(void)
{
	test_named_zones();
	test_civil();
	test_tz_northern();
	test_tz_southern_and_fixed();
	printf("pim_time: ok\n");
	return 0;
}
