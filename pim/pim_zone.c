/* SPDX-License-Identifier: MIT */
/*
 * Named (IANA) time zones, read from the host's zone database. Calendar clients
 * name zones ("America/Chicago"); the device stores UTC, so the name is all
 * that is needed to convert. The TZif file (RFC 8536) is parsed directly:
 * switching the TZ environment variable is not safe in a threaded daemon.
 */
#include "pim_time.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ZONE_DIR "/usr/share/zoneinfo/"
#define ZONE_MAX_FILE (256 * 1024)

static uint32_t be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static int64_t be64(const uint8_t *p)
{
	return (int64_t)(((uint64_t)be32(p) << 32) | be32(p + 4));
}

typedef struct {
	const uint8_t *times, *index, *types;
	uint32_t timecnt, typecnt;
	bool have_rule;
	pim_tz_t rule; /* from the footer: applies after the last transition */
} zone_t;

/* "[+-]h[h][:mm]" -> minutes, sign as written. */
static bool posix_time(const char **s, int *minutes)
{
	const char *p = *s;
	int sign = 1, h = 0, m = 0;
	if (*p == '+' || *p == '-')
		sign = *p++ == '-' ? -1 : 1;
	if (!isdigit((unsigned char)*p))
		return false;
	while (isdigit((unsigned char)*p) && h < 1000)
		h = h * 10 + (*p++ - '0');
	if (*p == ':') {
		p++;
		while (isdigit((unsigned char)*p) && m < 1000)
			m = m * 10 + (*p++ - '0');
	}
	*s = p;
	*minutes = sign * (h * 60 + m);
	return true;
}

static bool posix_name(const char **s)
{
	const char *p = *s;
	if (*p == '<') {
		while (*p && *p != '>')
			p++;
		if (!*p++)
			return false;
	} else {
		while (isalpha((unsigned char)*p))
			p++;
	}
	bool any = p != *s;
	*s = p;
	return any;
}

/* ",Mm.w.d[/time]". The Julian-day forms are not used by current zones. */
static bool posix_rule(const char **s, pim_tz_rule_t *r)
{
	int month, week, day, used = 0, at = 120;
	if (sscanf(*s, ",M%d.%d.%d%n", &month, &week, &day, &used) != 3 || !used)
		return false;
	*s += used;
	if (**s == '/') {
		(*s)++;
		if (!posix_time(s, &at))
			return false;
	}
	if (month < 1 || month > 12 || week < 1 || week > 5 || day < 0 || day > 6 || at < 0 || at >= 24 * 60)
		return false;
	*r = (pim_tz_rule_t){ .month = month, .weekday = day, .week = week, .hour = at / 60, .minute = at % 60 };
	return true;
}

/* A POSIX TZ string, e.g. "CST6CDT,M3.2.0,M11.1.0". */
static bool posix_tz(const char *s, pim_tz_t *tz)
{
	int std, dst;
	memset(tz, 0, sizeof(*tz));
	if (!posix_name(&s) || !posix_time(&s, &std))
		return false;
	tz->bias = std; /* POSIX counts west of UTC as positive, as Win32 does */
	if (!*s)
		return true;
	if (!posix_name(&s))
		return false;
	dst = std - 60;
	if (*s != ',' && !posix_time(&s, &dst))
		return false;
	tz->daylight_bias = dst - std;
	tz->has_dst = posix_rule(&s, &tz->daylight) && posix_rule(&s, &tz->standard);
	return tz->has_dst && !*s;
}

static bool zone_parse(const uint8_t *d, size_t len, zone_t *z)
{
	memset(z, 0, sizeof(*z));
	size_t off = 0, tsize = 4;
	for (int pass = 0; pass < 2; pass++) {
		if (len - off < 44 || memcmp(d + off, "TZif", 4) != 0)
			return false;
		const uint8_t *h = d + off + 20;
		uint32_t isut = be32(h), isstd = be32(h + 4), leap = be32(h + 8);
		uint32_t times = be32(h + 12), types = be32(h + 16), chars = be32(h + 20);
		if (isut > len || isstd > len || leap > len || times > len || types > 256 || chars > len || !types)
			return false;
		uint64_t body = (uint64_t)times * (tsize + 1) + (uint64_t)types * 6 + chars + (uint64_t)leap * (tsize + 4) +
			isstd + isut;
		if (body > len - off - 44)
			return false;
		if (pass == 1) {
			z->times = d + off + 44;
			z->index = z->times + (size_t)times * 8;
			z->types = z->index + times;
			z->timecnt = times;
			z->typecnt = types;
			const uint8_t *f = d + off + 44 + body, *end = d + len;
			if (f < end && *f == '\n') {
				const uint8_t *nl = memchr(f + 1, '\n', (size_t)(end - f - 1));
				char text[128];
				if (nl && (size_t)(nl - f - 1) < sizeof(text)) {
					memcpy(text, f + 1, (size_t)(nl - f - 1));
					text[nl - f - 1] = '\0';
					z->have_rule = posix_tz(text, &z->rule);
				}
			}
			return true;
		}
		if (d[off + 4] < '2') /* version 1 files (32-bit only) are long obsolete */
			return false;
		off += 44 + (size_t)body;
		tsize = 8;
	}
	return false;
}

/* Seconds to add to UTC at the instant `unix_utc`. False when the file cannot say. */
static bool zone_offset(const zone_t *z, int64_t unix_utc, int64_t *offset)
{
	uint32_t lo = 0, hi = z->timecnt; /* lo = number of transitions <= unix_utc */
	while (lo < hi) {
		uint32_t mid = lo + (hi - lo) / 2;
		if (be64(z->times + (size_t)mid * 8) <= unix_utc)
			lo = mid + 1;
		else
			hi = mid;
	}
	if (lo == z->timecnt) {
		if (z->have_rule) {
			*offset = (int64_t)pim_tz_offset_at_utc(&z->rule, unix_utc + PIM_UNIX_EPOCH_SECONDS) * 60;
			return true;
		}
		if (z->timecnt)
			return false;
	}
	unsigned type = lo ? z->index[lo - 1] : 0;
	if (type >= z->typecnt)
		return false;
	*offset = (int32_t)be32(z->types + (size_t)type * 6);
	return true;
}

static uint8_t *zone_read(const char *name, size_t *len)
{
	if (!*name || *name == '/' || strstr(name, ".."))
		return NULL;
	for (const char *p = name; *p; p++)
		if (!isalnum((unsigned char)*p) && !strchr("_+-/", *p))
			return NULL;
	char path[256];
	if (snprintf(path, sizeof(path), "%s%s", ZONE_DIR, name) >= (int)sizeof(path))
		return NULL;
	FILE *f = fopen(path, "rb");
	if (!f)
		return NULL;
	uint8_t *d = malloc(ZONE_MAX_FILE);
	if (d)
		*len = fread(d, 1, ZONE_MAX_FILE, f);
	fclose(f);
	return d;
}

bool pim_zone_local_to_utc(const char *tzid, int64_t local_seconds, int64_t *utc_seconds)
{
	if (!tzid || !utc_seconds)
		return false;
	/* some clients prefix the name ("/mozilla.org/.../America/Chicago") */
	uint8_t *d = NULL;
	size_t len = 0;
	for (const char *p = tzid; p && !d;) {
		d = zone_read(p, &len);
		p = strchr(p, '/');
		if (p && !strchr(++p, '/'))
			p = NULL; /* never try a bare city name */
	}
	zone_t z;
	bool ok = d && zone_parse(d, len, &z);
	if (ok) {
		int64_t local = local_seconds - PIM_UNIX_EPOCH_SECONDS, before, after, at;
		ok = zone_offset(&z, local - 86400, &before) && zone_offset(&z, local + 86400, &after) &&
			zone_offset(&z, local - before, &at);
		if (ok) {
			/* A repeated (autumn) or skipped (spring) wall time takes the offset in
			 * force beforehand, as pim_tz_local_to_utc does. */
			int64_t offset = before, at_after;
			if (at != before && zone_offset(&z, local - after, &at_after) && at_after == after)
				offset = after;
			*utc_seconds = local_seconds - offset;
		}
	}
	free(d);
	return ok;
}
