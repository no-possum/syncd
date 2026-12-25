/* SPDX-License-Identifier: MIT */
/*
 * dav_ical.h -- just enough iCalendar and vCard reading for a DAV server.
 *
 * The DAV server stores what clients PUT byte for byte, and serves what the
 * PIM decoder wrote. It never rewrites an object. It only needs to look inside
 * one to: check it is the right kind for its collection, pull out a title and
 * the start/end for the store's index, and answer the filters of
 * calendar-query and addressbook-query. This file is that reader. It is not a
 * codec: device records are decoded and encoded in pim/, which this file does
 * not include (and pim/ does not include this).
 *
 * Time handling is deliberately approximate and always errs towards
 * "matches": a time that is not in UTC (a TZID time, a floating time or an
 * all-day date) is compared with 14 hours of slack either way, because this
 * reader does not interpret VTIMEZONE. Recurrence rules with only FREQ,
 * INTERVAL, COUNT, UNTIL and a plain weekly BYDAY are expanded; anything
 * richer is treated as "may occur any time from its start to its UNTIL".
 * A client that gets a few extra objects filters them itself; a client that
 * misses one loses data, so the errors only go one way.
 */
#ifndef SYNCD_DAV_ICAL_H
#define SYNCD_DAV_ICAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ---- content lines (shared by iCalendar and vCard) ---- */

typedef struct {
	const char *name; /* property name without a vCard group prefix; not NUL-terminated */
	size_t name_len;
	const char *params; /* text between the name and the ':' (starts with ';' when present) */
	size_t params_len;
	const char *value;
	size_t value_len;
} dav_line_t;

typedef struct {
	char *text; /* unfolded copy */
	size_t len, pos;
} dav_lines_t;

/* Makes an unfolded copy of the object. False on allocation failure. */
bool dav_lines_init(dav_lines_t *lines, const char *text, size_t len);
bool dav_lines_next(dav_lines_t *lines, dav_line_t *out);
void dav_lines_free(dav_lines_t *lines);
bool dav_line_is(const dav_line_t *line, const char *name);

/* ---- what an object is ---- */

typedef struct {
	bool well_formed; /* BEGIN/END balance and the outer component is VCALENDAR or VCARD */
	bool is_calendar, is_vcard;
	unsigned vevents, vtodos, other_components; /* direct children of VCALENDAR, VTIMEZONE not counted */
	unsigned vcards;
	char uid[256];     /* UID of the first main component, "" if none */
	char summary[160]; /* SUMMARY (calendar) or FN (vCard), unescaped, "" if none */
	int64_t dt_start;  /* unix time, 0 = unknown; approximate for non-UTC times */
	int64_t dt_end;    /* 0 = unknown or open-ended (recurring) */
	bool recurring;
} dav_object_info_t;

void dav_object_inspect(const char *text, size_t len, dav_object_info_t *out);

/* ---- filters ---- */

#define DAV_TIME_MIN INT64_MIN
#define DAV_TIME_MAX INT64_MAX

/* Parses an iCalendar UTC date-time "YYYYMMDDTHHMMSSZ" (as used in time-range). */
bool dav_ical_parse_utc(const char *text, int64_t *out);

/* True if any `component` ("VEVENT" or "VTODO") of the object may overlap
 * [start, end). Use DAV_TIME_MIN / DAV_TIME_MAX for an open side. */
bool dav_ical_in_range(const char *text, size_t len, const char *component, int64_t start, int64_t end);

typedef enum { DAV_MATCH_CONTAINS = 0, DAV_MATCH_EQUALS, DAV_MATCH_STARTS_WITH, DAV_MATCH_ENDS_WITH } dav_match_type_t;
typedef struct {
	const char *needle;
	dav_match_type_t type;
	bool negate;
} dav_text_match_t;

/* True if the object has property `prop` (inside direct `component` children
 * of VCALENDAR; component NULL = anywhere, which is what vCard wants) and,
 * when match is not NULL, one of its values satisfies it. A negated match is
 * also satisfied when the property is absent. Comparison ignores ASCII case. */
bool dav_text_prop_match(const char *text, size_t len, const char *component, const char *prop,
	const dav_text_match_t *match);

#endif /* SYNCD_DAV_ICAL_H */
