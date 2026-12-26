/* SPDX-License-Identifier: MIT */
/*
 * pim_time.h — calendar arithmetic for the PIM decoders, independent of the
 * host's time zone, locale and time_t range.
 *
 * Three clocks appear in device records:
 *   FILETIME            100 ns ticks since 1601-01-01 (appointment start, task dates, birthdays)
 *   "minutes"           minutes since 1601-01-01 (inside the recurrence blob)
 *   TIME_ZONE_INFORMATION  the device's zone, read from HKLM\Time\TimeZoneInformation
 * Everything is converted to pim_civil_t fields with proleptic Gregorian
 * arithmetic, so years outside 1970..2038 are fine.
 */
#ifndef SYNCD_PIM_TIME_H
#define SYNCD_PIM_TIME_H

#include "pim_buf.h"

typedef struct {
	int year;   /* e.g. 2026 */
	int month;  /* 1..12 */
	int day;    /* 1..31 */
	int hour, minute, second;
	int weekday; /* 0 = Sunday */
} pim_civil_t;

/* Seconds since 1601-01-01 00:00:00 ("epoch seconds" below; always >= 0 for a FILETIME). */
int64_t pim_filetime_to_seconds(uint64_t filetime);
void pim_seconds_to_civil(int64_t seconds, pim_civil_t *out);
int64_t pim_civil_to_seconds(int year, int month, int day, int hour, int minute, int second);
int pim_days_in_month(int year, int month);

/* Pocket Outlook's "no date" value in task records (librra task.c
 * invalid_filetime_buffer): 4501-01-01 00:00:00. */
#define PIM_FILETIME_NONE UINT64_C(0x0cb34557a3dd4000)
/* Seconds between 1601-01-01 (the FILETIME epoch used by "seconds" here) and 1970-01-01. */
#define PIM_UNIX_EPOCH_SECONDS INT64_C(11644473600)
/* Seconds since 1601 -> FILETIME (100 ns units). */
#define PIM_SECONDS_TO_FILETIME(s) ((uint64_t)(s) * UINT64_C(10000000))

/* "YYYYMMDD" (9 bytes) / "YYYYMMDDTHHMMSS" (16 bytes), no zone suffix. */
void pim_format_date(const pim_civil_t *c, char out[9]);
void pim_format_datetime(const pim_civil_t *c, char out[16]);

/* ---- device time zone ---- */

#define PIM_TZ_BLOB_SIZE 172 /* sizeof(TIME_ZONE_INFORMATION) */

typedef struct {
	int month;       /* 0 = this transition does not exist (no daylight saving) */
	int weekday;     /* 0 = Sunday */
	int week;        /* 1..4 = that occurrence of weekday in the month, 5 = the last */
	int year;        /* 0 = yearly rule (the normal case); otherwise an absolute date, `week` is the day */
	int hour, minute, second;
} pim_tz_rule_t;

typedef struct {
	int32_t bias;            /* minutes; UTC = local + bias */
	int32_t standard_bias;   /* added to bias in standard time (normally 0) */
	int32_t daylight_bias;   /* added to bias in daylight time (normally -60) */
	pim_tz_rule_t standard;  /* when standard time begins (given in daylight local time) */
	pim_tz_rule_t daylight;  /* when daylight time begins (given in standard local time) */
	char standard_name[100]; /* UTF-8 */
	char daylight_name[100];
	bool has_dst;
} pim_tz_t;

/* Parses the 172-byte Win32 TIME_ZONE_INFORMATION structure, the documented
 * content of HKLM\Time\TimeZoneInformation on Windows CE.
 * [UNVERIFIED on the Jornada: that the value exists and has this size.] */
pim_status_t pim_tz_parse(const uint8_t *blob, size_t len, pim_tz_t *out);

/* Minutes to ADD to a UTC time to get device local time at that instant. */
int pim_tz_offset_at_utc(const pim_tz_t *tz, int64_t utc_seconds);
/* Local wall time -> UTC. A wall time that occurs twice (autumn) resolves to
 * the daylight reading; one that does not exist (spring) to the standard one. */
int64_t pim_tz_local_to_utc(const pim_tz_t *tz, int64_t local_seconds);

/* Wall time in a named zone ("America/Chicago") -> UTC, using the host's zone
 * database. False when the host does not know the name. (pim_zone.c) */
bool pim_zone_local_to_utc(const char *tzid, int64_t local_seconds, int64_t *utc_seconds);

/* A TZID for this zone: "Syncd-Device/<standard name>" with unsafe characters replaced. */
void pim_tz_id(const pim_tz_t *tz, char *out, size_t out_size);
/* Appends a VTIMEZONE component describing the zone's CURRENT rule (CE keeps
 * no rule history). */
void pim_tz_add_vtimezone(pim_buf_t *out, const pim_tz_t *tz);

#endif /* SYNCD_PIM_TIME_H */
