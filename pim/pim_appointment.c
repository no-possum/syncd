/* SPDX-License-Identifier: MIT */
/*
 * pim_appointment.c — Appointment record -> iCalendar 2.0 VEVENT (RFC 5545).
 *
 * PROPERTY IDS AND VALUE MEANINGS [from librra-0.14 lib/appointment_ids.h and
 * appointment.c; UNVERIFIED on CE 3.0]:
 *   0x420d start      FILETIME, UTC
 *   0x4213 duration   minutes. For an all-day event librra writes
 *                     (days - 1) * 1440 + 1 and reads days = duration / 1440 + 1.
 *   0x4215 type       1 = all day, 2 = normal
 *   0x4503 / 0x4501   reminder enabled / minutes before start
 *   0x000f busy       0 free, 1 tentative, 2 busy, 3 out of office
 *   0x0004 sensitivity, 0x0037 subject, 0x4208 location, 0x0017 notes, 0x4005 categories
 *   0x4015 recurrence pattern (see pim_recurrence.h)
 *
 * TIME ZONES. librra emits vCalendar 1.0 and leans on the host's zone; this
 * decoder uses only the device zone passed in:
 *   - a timed, non-recurring event is written in UTC ("...Z"): no assumption needed;
 *   - a timed, recurring event is written in device local time with a TZID and
 *     a VTIMEZONE, because "every Monday at 09:00" must follow the wall clock
 *     across daylight-saving changes. Without a device zone it falls back to
 *     UTC with a warning;
 *   - an all-day event is a DATE. [UNVERIFIED] The start is expected to be
 *     local midnight stored as UTC; if neither the local nor the UTC reading
 *     is midnight a warning says so.
 */
#include "pim_internal.h"
#include "pim_recurrence.h"

#include <stdlib.h>
#include <string.h>

#define A_RECURRENCE_TZ 0x0001
#define A_UNKNOWN_0002 0x0002
#define A_SENSITIVITY 0x0004
#define A_BUSY_STATUS 0x000f
#define A_CATEGORIES_X 0x0016
#define A_NOTES 0x0017
#define A_SUBJECT 0x0037
#define A_UNKNOWN_0042 0x0042
#define A_UNIQUE 0x0067
#define A_CATEGORIES 0x4005
#define A_RECURRENCE 0x4015
#define A_UNKNOWN_4171 0x4171
#define A_LOCATION 0x4208
#define A_START 0x420d
#define A_DURATION 0x4213
#define A_TYPE 0x4215
#define A_OCCURRENCE 0x4223
#define A_REMINDER_MINUTES 0x4501
#define A_REMINDER_ENABLED 0x4503
#define A_REMINDER_SOUND 0x4509
#define A_REMINDER_OPTIONS 0x450a

static const pim_id_name_t appointment_ids[] = {
	{ A_RECURRENCE_TZ, "recurrence time zone", true },
	{ A_UNKNOWN_0002, "librra: unknown 0002", true },
	{ A_SENSITIVITY, "sensitivity", false },
	{ A_BUSY_STATUS, "busy status", false },
	{ A_CATEGORIES_X, "librra: categories x", true },
	{ A_NOTES, "notes", false },
	{ A_SUBJECT, "subject", false },
	{ A_UNKNOWN_0042, "librra: unknown 0042", true },
	{ A_UNIQUE, "unique id blob", true },
	{ A_CATEGORIES, "categories", false },
	{ A_RECURRENCE, "recurrence pattern", false },
	{ A_UNKNOWN_4171, "librra: unknown 4171", true },
	{ A_LOCATION, "location", false },
	{ A_START, "start", false },
	{ A_DURATION, "duration", false },
	{ A_TYPE, "type (1 all day, 2 normal)", false },
	{ A_OCCURRENCE, "occurrence (0 once, 1 repeated)", true },
	{ A_REMINDER_MINUTES, "reminder minutes before", false },
	{ A_REMINDER_ENABLED, "reminder enabled", false },
	{ A_REMINDER_SOUND, "reminder sound file", true },
	{ A_REMINDER_OPTIONS, "reminder options", true },
	{ 0xfffd, "librra: unknown fffd", true },
	{ 0xfffe, "librra: unknown fffe", true },
};
#define APPOINTMENT_ID_COUNT (sizeof(appointment_ids) / sizeof(appointment_ids[0]))

const char *pim_appointment_property_name(uint16_t id)
{
	return pim_lookup_name(appointment_ids, APPOINTMENT_ID_COUNT, id);
}

typedef enum { TIME_UTC, TIME_TZID, TIME_DATE } time_form_t;

typedef struct {
	time_form_t form;
	char tzid[96];
	const pim_tz_t *tz;
} time_style_t;

/* Writes NAME[;params]:value for an instant given as LOCAL seconds (TIME_TZID,
 * TIME_DATE) or UTC seconds (TIME_UTC). */
static void emit_time(pim_ctx_t *c, const char *name, const time_style_t *style, int64_t seconds)
{
	pim_civil_t civil;
	char text[16];
	pim_seconds_to_civil(seconds, &civil);
	if (style->form == TIME_DATE) {
		pim_format_date(&civil, text);
		pim_emit_line(c, "%s;VALUE=DATE:%s", name, text);
	} else if (style->form == TIME_TZID) {
		pim_format_datetime(&civil, text);
		pim_emit_line(c, "%s;TZID=%s:%s", name, style->tzid, text);
	} else {
		pim_format_datetime(&civil, text);
		pim_emit_line(c, "%s:%sZ", name, text);
	}
}

static void emit_common_header(pim_ctx_t *c)
{
	pim_buf_add(&c->out, "BEGIN:VEVENT\r\n");
	pim_buf_add_text_property(&c->out, "UID", c->opt->uid);
	pim_emit_line(c, "DTSTAMP:%s", c->opt->dtstamp && *c->opt->dtstamp ? c->opt->dtstamp : "16010101T000000Z");
}

static bool is_modified_day(const pim_recurrence_t *r, uint32_t day_minutes)
{
	if (!r->exceptions_parsed)
		return false;
	for (uint32_t i = 0; i < r->exception_count; i++)
		if (r->exceptions[i].original_minutes / 1440 == day_minutes / 1440)
			return true;
	return false;
}

void pim_decode_appointment(pim_ctx_t *c)
{
	char *subject = pim_take_string(c, A_SUBJECT);
	char *location = pim_take_string(c, A_LOCATION);
	pim_buf_add(&c->summary, subject ? subject : "");

	pim_prop_t *start = pim_take(c, A_START, PIM_VT_FILETIME);
	int32_t duration = 0, type = 0;
	bool have_duration = pim_take_int(c, A_DURATION, &duration);
	bool have_type = pim_take_int(c, A_TYPE, &type);

	/* recurrence first: it decides how times are written */
	pim_recurrence_t rec;
	memset(&rec, 0, sizeof(rec));
	bool recurring = false;
	pim_prop_t *pattern = pim_take(c, A_RECURRENCE, PIM_VT_BLOB);
	if (pattern && pattern->length) {
		pim_status_t rs = pim_recurrence_parse(pattern->data, pattern->length, &rec, &c->notes);
		if (rs == PIM_OK)
			recurring = true;
		else if (rs == PIM_ERR_NOMEM)
			c->out.oom = true;
		else
			pim_buf_add(&c->notes,
				"warning: the recurrence pattern was not understood; the event is written as a single occurrence\n");
	}

	const pim_tz_t *tz = c->opt->tz;
	time_style_t style = { .form = TIME_UTC, .tz = tz };
	bool all_day = have_type && type == 1;
	if (have_type && type != 1 && type != 2)
		pim_buf_printf(&c->notes, "warning: appointment type %d is neither 1 (all day) nor 2 (normal); treated as normal\n",
			type);
	if (!have_type)
		pim_buf_add(&c->notes, "warning: the record has no appointment type (0x4215); treated as a normal timed event\n");

	int64_t start_utc = 0, start_local = 0;
	if (start) {
		int64_t stored = pim_filetime_to_seconds(start->filetime);
		bool want_local = c->opt->timed_start_clock == PIM_START_CLOCK_DEVICE_LOCAL && !all_day;
		if (want_local && tz) {
			start_local = stored;
			start_utc = pim_tz_local_to_utc(tz, stored);
			pim_buf_add(&c->notes,
				"note: the stored start was read as DEVICE-LOCAL time on request (not the default; librra reads it as UTC)\n");
		} else {
			start_utc = stored;
			start_local = start_utc + (tz ? pim_tz_offset_at_utc(tz, start_utc) * 60 : 0);
			if (want_local)
				pim_buf_add(&c->notes,
					"warning: device-local start was requested but the device time zone is unknown; the stored start was written as UTC\n");
		}
	}
	if (all_day) {
		style.form = TIME_DATE;
	} else if (recurring) {
		if (tz) {
			style.form = TIME_TZID;
			pim_tz_id(tz, style.tzid, sizeof(style.tzid));
		} else {
			pim_buf_add(&c->notes,
				"warning: recurring event but the device time zone is unknown: times are written in UTC, so occurrences will drift by an hour across daylight-saving changes, and exception dates (device local) are written unconverted\n");
		}
	}

	pim_buf_add(&c->out, "BEGIN:VCALENDAR\r\nVERSION:2.0\r\n");
	pim_buf_add_text_property(&c->out, "PRODID", PIM_PRODID);
	if (style.form == TIME_TZID)
		pim_tz_add_vtimezone(&c->out, tz);

	emit_common_header(c);
	if (subject)
		pim_buf_add_text_property(&c->out, "SUMMARY", subject);
	if (location)
		pim_buf_add_text_property(&c->out, "LOCATION", location);
	char *notes = pim_take_notes(c);
	if (notes)
		pim_buf_add_text_property(&c->out, "DESCRIPTION", notes);
	free(notes);
	pim_emit_categories(c, A_CATEGORIES);
	pim_emit_class(c);

	int32_t busy;
	if (pim_take_int(c, A_BUSY_STATUS, &busy)) {
		static const char *const names[4] = { "FREE", "TENTATIVE", "BUSY", "OOF" };
		if (busy >= 0 && busy <= 3) {
			pim_emit_line(c, "TRANSP:%s", busy == 0 ? "TRANSPARENT" : "OPAQUE");
			pim_emit_line(c, "X-MICROSOFT-CDO-BUSYSTATUS:%s", names[busy]);
		} else {
			pim_buf_printf(&c->notes, "warning: busy status %d is not 0..3; no TRANSP written\n", busy);
		}
	}

	/* DTSTART / DTEND */
	int64_t dtstart = 0; /* in the clock `style` writes: local for DATE/TZID, UTC otherwise */
	bool have_start = false;
	if (!start) {
		pim_buf_add(&c->notes, "warning: the record has no start time (0x420d FILETIME); no DTSTART written, the event is not valid iCalendar\n");
	} else if (all_day) {
		pim_civil_t loc, utc;
		pim_seconds_to_civil(start_local, &loc);
		pim_seconds_to_civil(start_utc, &utc);
		bool local_midnight = !loc.hour && !loc.minute && !loc.second;
		bool utc_midnight = !utc.hour && !utc.minute && !utc.second;
		int64_t day;
		if (tz && local_midnight) {
			day = start_local;
		} else if (utc_midnight) {
			day = start_utc;
			if (tz && pim_tz_offset_at_utc(tz, start_utc))
				pim_buf_add(&c->notes,
					"note: all-day start is midnight UTC, not device-local midnight; the UTC date was used\n");
		} else {
			day = tz ? start_local : start_utc;
			pim_buf_printf(&c->notes,
				"warning: all-day event starts at %02d:%02d:%02d UTC, which is not midnight%s; the date may be off by one\n",
				utc.hour, utc.minute, utc.second, tz ? " in UTC or in the device zone" : " (device time zone unknown)");
		}
		dtstart = day - (((day % 86400) + 86400) % 86400);
		have_start = true;
		emit_time(c, "DTSTART", &style, dtstart);
		if (have_duration) {
			if (duration < 0) {
				pim_buf_printf(&c->notes, "warning: duration %d is negative; no DTEND written\n", duration);
			} else {
				/* [UNVERIFIED] accept both librra's (days-1)*1440+1 and a plain days*1440 */
				int64_t days = ((int64_t)duration + 1439) / 1440;
				if (days < 1)
					days = 1;
				if (duration % 1440 != 1)
					pim_buf_printf(&c->notes,
						"warning: all-day duration is %d minutes; librra expects (days-1)*1440+1. Read as %lld day(s)\n",
						duration, (long long)days);
				emit_time(c, "DTEND", &style, dtstart + days * 86400);
				if (!recurring) {
					c->have_dt_end = true;
					c->dt_end = tz ? pim_tz_local_to_utc(tz, dtstart + days * 86400) : dtstart + days * 86400;
				}
			}
		}
		c->have_dt_start = true;
		c->dt_start = tz ? pim_tz_local_to_utc(tz, dtstart) : dtstart;
	} else {
		dtstart = style.form == TIME_TZID ? start_local : start_utc;
		have_start = true;
		emit_time(c, "DTSTART", &style, dtstart);
		if (have_duration) {
			if (duration < 0) {
				pim_buf_printf(&c->notes, "warning: duration %d is negative; no DTEND written\n", duration);
			} else {
				int64_t end_utc = start_utc + (int64_t)duration * 60;
				int64_t end = style.form == TIME_TZID ? end_utc + pim_tz_offset_at_utc(tz, end_utc) * 60 : end_utc;
				emit_time(c, "DTEND", &style, end);
				if (!recurring) {
					c->have_dt_end = true;
					c->dt_end = end_utc;
				}
			}
		}
		c->have_dt_start = true;
		c->dt_start = start_utc;
	}
	if (start && !have_duration)
		pim_buf_add(&c->notes, "warning: the record has no duration (0x4213); no DTEND written\n");

	/* RRULE, EXDATE */
	if (recurring && have_start) {
		pim_civil_t first;
		pim_seconds_to_civil(dtstart, &first);
		char until[24] = "";
		if ((rec.end_type & 3u) == 1 && rec.end_date != PIM_RECUR_NO_END_DATE) {
			/* last occurrence: its date, at the pattern's start time, device local */
			int64_t last_local = (int64_t)rec.end_date * 60 + (int64_t)(rec.start_offset % 1440) * 60;
			pim_civil_t u;
			if (style.form == TIME_DATE) {
				pim_seconds_to_civil(last_local, &u);
				pim_format_date(&u, until);
			} else {
				pim_seconds_to_civil(tz ? pim_tz_local_to_utc(tz, last_local) : last_local, &u);
				pim_format_datetime(&u, until);
				strcat(until, "Z");
			}
		}
		pim_buf_t rule;
		pim_buf_init(&rule);
		pim_buf_add(&rule, "RRULE:");
		if (pim_recurrence_rrule(&rec, first.month, until, &rule, &c->notes) == PIM_OK && !rule.oom) {
			pim_buf_add_folded_line(&c->out, rule.data);
			int32_t pattern_first_day = (int32_t)(rec.start_date / 1440);
			if (style.form != TIME_UTC && (int64_t)pattern_first_day != dtstart / 86400)
				pim_buf_add(&c->notes,
					"note: the recurrence pattern's start date differs from the appointment start date; DTSTART uses the appointment start\n");
			for (uint32_t i = 0; i < rec.deleted_count; i++) {
				if (is_modified_day(&rec, rec.deleted[i]))
					continue; /* written below as an override, not a deletion */
				int64_t day_local = (int64_t)(rec.deleted[i] / 1440) * 86400;
				if (style.form == TIME_DATE)
					emit_time(c, "EXDATE", &style, day_local);
				else
					emit_time(c, "EXDATE", &style, day_local + (int64_t)(rec.start_offset % 1440) * 60);
			}
			if (rec.modified_count && !rec.exceptions_parsed)
				pim_buf_printf(&c->notes,
					"warning: %u modified occurrence(s) could not be read; they are written as deleted occurrences (EXDATE)\n",
					rec.modified_count);
		} else if (rule.oom) {
			c->out.oom = true;
		} else {
			pim_buf_add(&c->notes, "warning: no RRULE could be written; the event appears as a single occurrence\n");
			recurring = false;
		}
		pim_buf_free(&rule);
	}

	/* alarm */
	int32_t enabled = 0, minutes = 0;
	bool have_enabled = pim_take_int(c, A_REMINDER_ENABLED, &enabled);
	bool have_minutes = pim_take_int(c, A_REMINDER_MINUTES, &minutes);
	if (have_enabled && enabled) {
		if (have_minutes)
			pim_emit_valarm(c, minutes, false, subject);
		else
			pim_buf_add(&c->notes, "warning: reminder is enabled but has no lead time (0x4501); no alarm written\n");
	}
	pim_buf_add(&c->out, "END:VEVENT\r\n");

	/* modified occurrences: one override VEVENT each */
	if (recurring && have_start && rec.exceptions_parsed) {
		for (uint32_t i = 0; i < rec.exception_count; i++) {
			const pim_recur_exception_t *e = &rec.exceptions[i];
			emit_common_header(c);
			int64_t orig = (int64_t)e->original_minutes * 60, s = (int64_t)e->start_minutes * 60,
				en = (int64_t)e->end_minutes * 60;
			if (style.form == TIME_DATE) {
				orig -= orig % 86400;
			} else if (style.form == TIME_UTC && tz) {
				orig = pim_tz_local_to_utc(tz, orig);
				s = pim_tz_local_to_utc(tz, s);
				en = pim_tz_local_to_utc(tz, en);
			}
			emit_time(c, "RECURRENCE-ID", &style, orig);
			emit_time(c, "DTSTART", &style, s);
			if (en >= s)
				emit_time(c, "DTEND", &style, en);
			const char *sum = e->subject ? e->subject : subject;
			const char *loc = e->location ? e->location : location;
			if (sum)
				pim_buf_add_text_property(&c->out, "SUMMARY", sum);
			if (loc)
				pim_buf_add_text_property(&c->out, "LOCATION", loc);
			pim_buf_add(&c->out, "END:VEVENT\r\n");
			if (e->flags & ~0x0011u)
				pim_buf_printf(&c->notes,
					"note: modified occurrence %u overrides more than subject and location (flags 0x%04x); only times, subject and location are carried\n",
					i + 1, e->flags);
		}
	}
	pim_buf_add(&c->out, "END:VCALENDAR\r\n");

	pim_recurrence_free(&rec);
	free(subject);
	free(location);
	pim_report_unused(c, appointment_ids, APPOINTMENT_ID_COUNT);
}
