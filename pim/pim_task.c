/* SPDX-License-Identifier: MIT */
/*
 * pim_task.c — Task record -> iCalendar 2.0 VTODO (RFC 5545).
 *
 * PROPERTY IDS AND VALUE MEANINGS [from librra-0.14 lib/task_ids.h and
 * task.c; UNVERIFIED on CE 3.0]:
 *   0x4104 start, 0x4105 due   FILETIME holding a calendar date; librra prints
 *                              the FILETIME's own date with no zone shift.
 *                              0x0cb34557a3dd4000 (year 4501) means "none".
 *   0x410f completed           appears TWICE: as I2 (0/1 flag) and as FILETIME (when)
 *   0x0026 importance          1 high, 2 normal, 3 low
 *   0x4503 / 0x4501            reminder enabled / minutes before the due date
 *   0x0004 sensitivity, 0x0037 subject, 0x0017 notes, 0x4005 categories
 *
 * Differences from librra: PRIORITY is 1 / 5 / 9 (librra: 3 / 5 / 7); an
 * unfinished task gets STATUS:NEEDS-ACTION; COMPLETED is a UTC date-time as
 * RFC 5545 requires (librra prints a bare date).
 */
#include "pim_internal.h"

#include <stdlib.h>

#define T_UNKNOWN_0002 0x0002
#define T_UNKNOWN_0003 0x0003
#define T_SENSITIVITY 0x0004
#define T_UNKNOWN_0005 0x0005
#define T_NOTES 0x0017
#define T_IMPORTANCE 0x0026
#define T_SUBJECT 0x0037
#define T_CATEGORIES 0x4005
#define T_START 0x4104
#define T_DUE 0x4105
#define T_COMPLETED 0x410f
#define T_UNKNOWN_4126 0x4126
#define T_REMINDER_MINUTES 0x4501
#define T_REMINDER_ENABLED 0x4503
#define T_REMINDER_SOUND 0x4509
#define T_REMINDER_OPTIONS 0x450a

static const pim_id_name_t task_ids[] = {
	{ T_UNKNOWN_0002, "librra: unknown 0002", true },
	{ T_UNKNOWN_0003, "librra: unknown 0003", true },
	{ T_SENSITIVITY, "sensitivity", false },
	{ T_UNKNOWN_0005, "librra: unknown 0005", true },
	{ T_NOTES, "notes", false },
	{ T_IMPORTANCE, "importance", false },
	{ T_SUBJECT, "subject", false },
	{ T_CATEGORIES, "categories", false },
	{ T_START, "start date", false },
	{ T_DUE, "due date", false },
	{ T_COMPLETED, "completed (flag / date)", false },
	{ T_UNKNOWN_4126, "librra: unknown 4126", true },
	{ T_REMINDER_MINUTES, "reminder minutes before due", false },
	{ T_REMINDER_ENABLED, "reminder enabled", false },
	{ T_REMINDER_SOUND, "reminder sound file", true },
	{ T_REMINDER_OPTIONS, "reminder options", true },
};
#define TASK_ID_COUNT (sizeof(task_ids) / sizeof(task_ids[0]))

const char *pim_task_property_name(uint16_t id)
{
	return pim_lookup_name(task_ids, TASK_ID_COUNT, id);
}

/* Returns true when a date was written. */
static bool emit_task_date(pim_ctx_t *c, uint16_t id, const char *name)
{
	pim_prop_t *p = pim_take(c, id, PIM_VT_FILETIME);
	if (!p || p->filetime == PIM_FILETIME_NONE)
		return false;
	{
		const pim_tz_t *tz = c->opt->tz;
		int64_t at = pim_filetime_to_seconds(p->filetime);
		if (tz)
			at = pim_tz_local_to_utc(tz, at);
		if (id == T_START) {
			c->have_dt_start = true;
			c->dt_start = at;
		} else if (id == T_DUE) {
			c->have_dt_end = true;
			c->dt_end = at;
		}
	}
	pim_civil_t d;
	char text[9];
	pim_seconds_to_civil(pim_filetime_to_seconds(p->filetime), &d);
	if (d.hour || d.minute || d.second)
		pim_buf_printf(&c->notes,
			"warning: %s is stored with time of day %02d:%02d:%02d, not midnight; the date may be off by one\n", name, d.hour,
			d.minute, d.second);
	pim_format_date(&d, text);
	pim_emit_line(c, "%s;VALUE=DATE:%s", name, text);
	return true;
}

void pim_decode_task(pim_ctx_t *c)
{
	pim_buf_add(&c->out, "BEGIN:VCALENDAR\r\nVERSION:2.0\r\n");
	pim_buf_add_text_property(&c->out, "PRODID", PIM_PRODID);
	pim_buf_add(&c->out, "BEGIN:VTODO\r\n");
	pim_buf_add_text_property(&c->out, "UID", c->opt->uid);
	pim_emit_line(c, "DTSTAMP:%s", c->opt->dtstamp && *c->opt->dtstamp ? c->opt->dtstamp : "16010101T000000Z");

	char *subject = pim_take_string(c, T_SUBJECT);
	if (subject)
		pim_buf_add_text_property(&c->out, "SUMMARY", subject);
	pim_buf_add(&c->summary, subject ? subject : "");
	char *notes = pim_take_notes(c);
	if (notes)
		pim_buf_add_text_property(&c->out, "DESCRIPTION", notes);
	free(notes);
	pim_emit_categories(c, T_CATEGORIES);
	pim_emit_class(c);

	int32_t importance;
	if (pim_take_int(c, T_IMPORTANCE, &importance)) {
		if (importance == 1)
			pim_buf_add(&c->out, "PRIORITY:1\r\n");
		else if (importance == 2)
			pim_buf_add(&c->out, "PRIORITY:5\r\n");
		else if (importance == 3)
			pim_buf_add(&c->out, "PRIORITY:9\r\n");
		else
			pim_buf_printf(&c->notes, "warning: importance %d is not 1 (high), 2 (normal) or 3 (low); no PRIORITY written\n",
				importance);
	}

	emit_task_date(c, T_START, "DTSTART");
	bool have_due = emit_task_date(c, T_DUE, "DUE");

	/* 0x410f: the I2 is the flag, the FILETIME is the completion date */
	pim_prop_t *done_when = pim_take(c, T_COMPLETED, PIM_VT_FILETIME);
	int32_t done = 0;
	bool have_flag = pim_take_int(c, T_COMPLETED, &done);
	if (have_flag && done) {
		pim_buf_add(&c->out, "STATUS:COMPLETED\r\nPERCENT-COMPLETE:100\r\n");
		if (done_when && done_when->filetime != PIM_FILETIME_NONE) {
			pim_civil_t d;
			char text[16];
			pim_seconds_to_civil(pim_filetime_to_seconds(done_when->filetime), &d);
			pim_format_datetime(&d, text);
			pim_emit_line(c, "COMPLETED:%sZ", text);
			pim_buf_add(&c->notes,
				"note: COMPLETED is the stored completion date written as UTC; the device stores a date, not an instant\n");
		}
	} else {
		pim_buf_add(&c->out, "STATUS:NEEDS-ACTION\r\n");
		if (!have_flag)
			pim_buf_add(&c->notes, "note: the record has no completed flag (0x410f I2); written as not completed\n");
	}

	int32_t enabled = 0, minutes = 0;
	bool have_enabled = pim_take_int(c, T_REMINDER_ENABLED, &enabled);
	bool have_minutes = pim_take_int(c, T_REMINDER_MINUTES, &minutes);
	if (have_enabled && enabled) {
		if (!have_minutes)
			pim_buf_add(&c->notes, "warning: reminder is enabled but has no lead time (0x4501); no alarm written\n");
		else if (!have_due)
			pim_buf_add(&c->notes, "warning: reminder is enabled but the task has no due date to count from; no alarm written\n");
		else
			pim_emit_valarm(c, minutes, true, subject);
	}
	free(subject);

	pim_buf_add(&c->out, "END:VTODO\r\nEND:VCALENDAR\r\n");
	pim_report_unused(c, task_ids, TASK_ID_COUNT);
}
