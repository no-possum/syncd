/* SPDX-License-Identifier: MIT */
#include "pim_time.h"

#include <stdio.h>
#include <string.h>

#define SECONDS_PER_DAY INT64_C(86400)
/* days from 0000-03-01 (the era origin of the civil algorithms below) to 1601-01-01 */
#define DAYS_TO_1601 INT64_C(584694)

/* Days since 1601-01-01 for a proleptic Gregorian date (H. Hinnant's days_from_civil). */
static int64_t days_from_civil(int64_t y, int m, int d)
{
	y -= m <= 2;
	int64_t era = (y >= 0 ? y : y - 399) / 400;
	int64_t yoe = y - era * 400;
	int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
	int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
	return era * 146097 + doe - DAYS_TO_1601;
}

static void civil_from_days(int64_t days, int *year, int *month, int *day)
{
	int64_t z = days + DAYS_TO_1601;
	int64_t era = (z >= 0 ? z : z - 146096) / 146097;
	int64_t doe = z - era * 146097;
	int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
	int64_t y = yoe + era * 400;
	int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
	int64_t mp = (5 * doy + 2) / 153;
	*day = (int)(doy - (153 * mp + 2) / 5 + 1);
	*month = (int)(mp < 10 ? mp + 3 : mp - 9);
	*year = (int)(y + (*month <= 2));
}

int64_t pim_filetime_to_seconds(uint64_t filetime)
{
	return (int64_t)(filetime / UINT64_C(10000000));
}

void pim_seconds_to_civil(int64_t seconds, pim_civil_t *out)
{
	int64_t days = seconds / SECONDS_PER_DAY, rem = seconds % SECONDS_PER_DAY;
	if (rem < 0) {
		rem += SECONDS_PER_DAY;
		days--;
	}
	civil_from_days(days, &out->year, &out->month, &out->day);
	out->hour = (int)(rem / 3600);
	out->minute = (int)(rem % 3600 / 60);
	out->second = (int)(rem % 60);
	/* 1601-01-01 was a Monday */
	out->weekday = (int)(((days % 7) + 7 + 1) % 7);
}

int64_t pim_civil_to_seconds(int year, int month, int day, int hour, int minute, int second)
{
	return days_from_civil(year, month, day) * SECONDS_PER_DAY + hour * 3600 + minute * 60 + second;
}

int pim_days_in_month(int year, int month)
{
	static const int dim[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
	if (month < 1 || month > 12)
		return 30;
	if (month == 2 && (year % 4 == 0) && (year % 100 != 0 || year % 400 == 0))
		return 29;
	return dim[month - 1];
}

void pim_format_date(const pim_civil_t *c, char out[9])
{
	snprintf(out, 9, "%04u%02u%02u", (unsigned)c->year % 10000u, (unsigned)c->month % 100u, (unsigned)c->day % 100u);
}

void pim_format_datetime(const pim_civil_t *c, char out[16])
{
	snprintf(out, 16, "%04u%02u%02uT%02u%02u%02u", (unsigned)c->year % 10000u, (unsigned)c->month % 100u,
		(unsigned)c->day % 100u, (unsigned)c->hour % 100u, (unsigned)c->minute % 100u, (unsigned)c->second % 100u);
}

/* ---- device time zone ---- */

static uint16_t rd16(const uint8_t *p)
{
	return (uint16_t)(p[0] | (p[1] << 8));
}

static int32_t rd32s(const uint8_t *p)
{
	return (int32_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24));
}

/* SYSTEMTIME: wYear wMonth wDayOfWeek wDay wHour wMinute wSecond wMilliseconds */
static bool parse_rule(const uint8_t *p, pim_tz_rule_t *r)
{
	r->year = rd16(p);
	r->month = rd16(p + 2);
	r->weekday = rd16(p + 4);
	r->week = rd16(p + 6);
	r->hour = rd16(p + 8);
	r->minute = rd16(p + 10);
	r->second = rd16(p + 12);
	if (r->month == 0)
		return true;
	if (r->month > 12 || r->hour > 23 || r->minute > 59 || r->second > 59)
		return false;
	if (r->year == 0)
		return r->weekday <= 6 && r->week >= 1 && r->week <= 5;
	return r->week >= 1 && r->week <= 31;
}

static void name_from(const uint8_t *p, char *out, size_t out_size)
{
	pim_buf_t b;
	pim_buf_init(&b);
	pim_buf_add_utf16le(&b, p, 32);
	snprintf(out, out_size, "%s", b.data ? b.data : "");
	pim_buf_free(&b);
}

pim_status_t pim_tz_parse(const uint8_t *blob, size_t len, pim_tz_t *out)
{
	if (!blob || !out)
		return PIM_ERR_ARG;
	if (len != PIM_TZ_BLOB_SIZE)
		return PIM_ERR_PARSE;
	memset(out, 0, sizeof(*out));
	out->bias = rd32s(blob);
	name_from(blob + 4, out->standard_name, sizeof(out->standard_name));
	bool ok = parse_rule(blob + 68, &out->standard);
	out->standard_bias = rd32s(blob + 84);
	name_from(blob + 88, out->daylight_name, sizeof(out->daylight_name));
	ok = parse_rule(blob + 152, &out->daylight) && ok;
	out->daylight_bias = rd32s(blob + 168);
	if (!ok)
		return PIM_ERR_PARSE;
	/* a sane zone is within a day of UTC */
	if (out->bias < -24 * 60 || out->bias > 24 * 60 || out->standard_bias < -24 * 60 || out->standard_bias > 24 * 60 ||
		out->daylight_bias < -24 * 60 || out->daylight_bias > 24 * 60)
		return PIM_ERR_PARSE;
	out->has_dst = out->standard.month != 0 && out->daylight.month != 0;
	return PIM_OK;
}

/* The day of month a rule falls on in `year`. */
static int rule_day(const pim_tz_rule_t *r, int year)
{
	if (r->year != 0)
		return r->week;
	pim_civil_t first;
	pim_seconds_to_civil(pim_civil_to_seconds(year, r->month, 1, 0, 0, 0), &first);
	int day = 1 + (r->weekday - first.weekday + 7) % 7 + (r->week - 1) * 7;
	int dim = pim_days_in_month(year, r->month);
	while (day > dim)
		day -= 7;
	return day;
}

/* The rule's transition in `year`, as LOCAL wall seconds (in the zone that is ending). */
static int64_t rule_local_seconds(const pim_tz_rule_t *r, int year)
{
	return pim_civil_to_seconds(year, r->month, rule_day(r, year), r->hour, r->minute, r->second);
}

static bool rule_applies(const pim_tz_rule_t *r, int year)
{
	return r->year == 0 || r->year == year;
}

static bool in_daylight_utc(const pim_tz_t *tz, int64_t utc)
{
	if (!tz->has_dst)
		return false;
	pim_civil_t c;
	pim_seconds_to_civil(utc - (int64_t)(tz->bias + tz->standard_bias) * 60, &c);
	if (!rule_applies(&tz->daylight, c.year) || !rule_applies(&tz->standard, c.year))
		return false;
	/* daylight begins at a standard-time wall clock, standard at a daylight-time one */
	int64_t dst_start = rule_local_seconds(&tz->daylight, c.year) + (int64_t)(tz->bias + tz->standard_bias) * 60;
	int64_t dst_end = rule_local_seconds(&tz->standard, c.year) + (int64_t)(tz->bias + tz->daylight_bias) * 60;
	if (dst_start < dst_end)
		return utc >= dst_start && utc < dst_end; /* northern hemisphere */
	return utc >= dst_start || utc < dst_end;     /* southern: daylight spans the new year */
}

int pim_tz_offset_at_utc(const pim_tz_t *tz, int64_t utc_seconds)
{
	if (!tz)
		return 0;
	return -(tz->bias + (in_daylight_utc(tz, utc_seconds) ? tz->daylight_bias : tz->standard_bias));
}

int64_t pim_tz_local_to_utc(const pim_tz_t *tz, int64_t local_seconds)
{
	if (!tz)
		return local_seconds;
	int64_t as_daylight = local_seconds + (int64_t)(tz->bias + tz->daylight_bias) * 60;
	int64_t as_standard = local_seconds + (int64_t)(tz->bias + tz->standard_bias) * 60;
	if (tz->has_dst && in_daylight_utc(tz, as_daylight))
		return as_daylight;
	return as_standard;
}

void pim_tz_id(const pim_tz_t *tz, char *out, size_t out_size)
{
	char name[64];
	size_t n = 0;
	for (const char *p = tz->standard_name; *p && n + 1 < sizeof(name); p++) {
		unsigned char c = (unsigned char)*p;
		bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '.';
		name[n++] = ok ? (char)c : '_';
	}
	name[n] = '\0';
	if (n)
		snprintf(out, out_size, "Syncd-Device/%s", name);
	else
		snprintf(out, out_size, "Syncd-Device/UTC%+03d%02d", -(tz->bias + tz->standard_bias) / 60,
			(tz->bias + tz->standard_bias < 0 ? -(tz->bias + tz->standard_bias) : tz->bias + tz->standard_bias) % 60);
}

static void offset_text(int minutes_east, char out[8])
{
	int a = minutes_east < 0 ? -minutes_east : minutes_east;
	snprintf(out, 8, "%c%02d%02d", minutes_east < 0 ? '-' : '+', (a / 60) % 100, a % 60);
}

static void add_observance(pim_buf_t *out, const char *kind, const pim_tz_rule_t *r, int from_east, int to_east,
	const char *name)
{
	static const char *const days[7] = { "SU", "MO", "TU", "WE", "TH", "FR", "SA" };
	char from[8], to[8], line[160];
	offset_text(from_east, from);
	offset_text(to_east, to);
	pim_buf_printf(out, "BEGIN:%s\r\n", kind);
	if (r && r->month) {
		/* DTSTART: the rule's first onset on or after 1970 (or its one absolute date) */
		int year = r->year ? r->year : 1970;
		snprintf(line, sizeof(line), "DTSTART:%04d%02d%02dT%02d%02d%02d", year, r->month, rule_day(r, year), r->hour,
			r->minute, r->second);
		pim_buf_add_folded_line(out, line);
		if (r->year == 0) {
			snprintf(line, sizeof(line), "RRULE:FREQ=YEARLY;BYMONTH=%d;BYDAY=%d%s", r->month, r->week == 5 ? -1 : r->week,
				days[r->weekday % 7]);
			pim_buf_add_folded_line(out, line);
		}
	} else {
		pim_buf_add(out, "DTSTART:19700101T000000\r\n");
	}
	pim_buf_printf(out, "TZOFFSETFROM:%s\r\nTZOFFSETTO:%s\r\n", from, to);
	if (name && *name)
		pim_buf_add_text_property(out, "TZNAME", name);
	pim_buf_printf(out, "END:%s\r\n", kind);
}

void pim_tz_add_vtimezone(pim_buf_t *out, const pim_tz_t *tz)
{
	char id[96];
	pim_tz_id(tz, id, sizeof(id));
	int std_east = -(tz->bias + tz->standard_bias), dst_east = -(tz->bias + tz->daylight_bias);
	pim_buf_add(out, "BEGIN:VTIMEZONE\r\n");
	pim_buf_add_text_property(out, "TZID", id);
	if (tz->has_dst) {
		add_observance(out, "STANDARD", &tz->standard, dst_east, std_east, tz->standard_name);
		add_observance(out, "DAYLIGHT", &tz->daylight, std_east, dst_east, tz->daylight_name);
	} else {
		add_observance(out, "STANDARD", NULL, std_east, std_east, tz->standard_name);
	}
	pim_buf_add(out, "END:VTIMEZONE\r\n");
}
