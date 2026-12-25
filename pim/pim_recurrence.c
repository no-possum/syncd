/* SPDX-License-Identifier: MIT */
#include "pim_recurrence.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
	const uint8_t *p;
	size_t len, pos;
	bool short_read;
} cursor_t;

static uint32_t take(cursor_t *c, size_t n)
{
	if (c->short_read || c->len - c->pos < n) {
		c->short_read = true;
		return 0;
	}
	uint32_t v = 0;
	for (size_t i = 0; i < n; i++)
		v |= (uint32_t)c->p[c->pos + i] << (8 * i);
	c->pos += n;
	return v;
}

static uint32_t u16(cursor_t *c) { return take(c, 2); }
static uint32_t u32(cursor_t *c) { return take(c, 4); }

void pim_recurrence_free(pim_recurrence_t *r)
{
	if (!r)
		return;
	for (uint32_t i = 0; r->exceptions && i < r->exception_count; i++) {
		free(r->exceptions[i].subject);
		free(r->exceptions[i].location);
	}
	free(r->exceptions);
	free(r->deleted);
	free(r->modified);
	memset(r, 0, sizeof(*r));
}

static pim_status_t take_list(cursor_t *c, uint32_t **list, uint32_t *count)
{
	uint32_t n = u32(c);
	if (c->short_read || n > (c->len - c->pos) / 4) {
		c->short_read = true;
		return PIM_ERR_PARSE;
	}
	*count = n;
	if (n) {
		*list = calloc(n, sizeof(**list));
		if (!*list)
			return PIM_ERR_NOMEM;
		for (uint32_t i = 0; i < n; i++)
			(*list)[i] = u32(c);
	}
	return PIM_OK;
}

/* librra rra_exception_read_string: u16 (length + 1, or 0), u16 length, UTF-16LE units */
static bool take_wide(cursor_t *c, char **out)
{
	(void)u16(c);
	uint32_t units = u16(c);
	if (c->short_read || units > (c->len - c->pos) / 2) {
		c->short_read = true;
		return false;
	}
	pim_buf_t b;
	pim_buf_init(&b);
	pim_buf_add_utf16le(&b, c->p + c->pos, units);
	c->pos += (size_t)units * 2;
	free(*out);
	*out = pim_buf_steal(&b, NULL);
	return *out != NULL;
}

/* Bits librra knows how to step over (lib/recurrence_pattern.h RRA_EXCEPTION_*). */
#define EXC_SUBJECT 0x0001
#define EXC_REMINDER_MINUTES 0x0004
#define EXC_UNKNOWN_STRING 0x0008
#define EXC_LOCATION 0x0010
#define EXC_STATUS 0x0020
#define EXC_TYPE 0x0080
#define EXC_NOTES 0x0100
#define EXC_KNOWN (EXC_SUBJECT | EXC_REMINDER_MINUTES | EXC_UNKNOWN_STRING | EXC_LOCATION | EXC_STATUS | EXC_TYPE | EXC_NOTES)

static bool parse_exceptions(cursor_t *c, pim_recurrence_t *r, pim_buf_t *notes)
{
	uint32_t n = u16(c);
	if (c->short_read) {
		pim_buf_add(notes, "warning: recurrence blob ends before the modified-instance details\n");
		return false;
	}
	if (n != r->modified_count)
		pim_buf_printf(notes, "warning: recurrence lists %u modified instance(s) but %u detail record(s)\n",
			r->modified_count, n);
	if (n > (c->len - c->pos) / 14) {
		pim_buf_printf(notes, "warning: recurrence declares %u modified-instance records, more than fit\n", n);
		return false;
	}
	if (!n)
		return true;
	r->exceptions = calloc(n, sizeof(*r->exceptions));
	if (!r->exceptions)
		return false;
	r->exception_count = n;
	for (uint32_t i = 0; i < n; i++) {
		pim_recur_exception_t *e = &r->exceptions[i];
		e->start_minutes = u32(c);
		e->end_minutes = u32(c);
		e->original_minutes = u32(c);
		e->flags = (uint16_t)u16(c);
		if (c->short_read)
			break;
		if (e->flags & ~EXC_KNOWN) {
			pim_buf_printf(notes,
				"warning: modified instance %u has override flags 0x%04x with bits librra never decoded; details not read\n",
				i + 1, e->flags);
			return false;
		}
		char *scratch = NULL;
		if ((e->flags & EXC_SUBJECT) && !take_wide(c, &e->subject))
			break;
		if (e->flags & EXC_REMINDER_MINUTES)
			(void)u32(c);
		if (e->flags & EXC_UNKNOWN_STRING) {
			bool ok = take_wide(c, &scratch);
			free(scratch);
			if (!ok)
				break;
		}
		if ((e->flags & EXC_LOCATION) && !take_wide(c, &e->location))
			break;
		if (e->flags & EXC_STATUS)
			(void)u32(c);
		if (e->flags & EXC_TYPE)
			(void)u32(c);
		if (e->flags & EXC_NOTES) {
			uint32_t size = u32(c);
			if (c->short_read || size > c->len - c->pos) {
				c->short_read = true;
				break;
			}
			c->pos += size;
		}
		if (c->short_read)
			break;
	}
	if (c->short_read) {
		pim_buf_add(notes, "warning: recurrence blob ends inside the modified-instance details\n");
		return false;
	}
	return true;
}

pim_status_t pim_recurrence_parse(const uint8_t *blob, size_t len, pim_recurrence_t *r, pim_buf_t *notes)
{
	if (!r || !notes || (len && !blob))
		return PIM_ERR_ARG;
	memset(r, 0, sizeof(*r));
	cursor_t c = { .p = blob, .len = len };

	uint32_t reader = u16(&c), writer = u16(&c);
	r->frequency = (uint16_t)u16(&c);
	r->pattern_type = (uint16_t)u16(&c);
	r->calendar_type = (uint16_t)u16(&c);
	if (c.short_read) {
		pim_buf_printf(notes, "warning: recurrence blob is only %zu byte(s)\n", len);
		return PIM_ERR_PARSE;
	}
	if (reader != 0x3004 || writer != 0x3004 || r->frequency < 0x200a || r->frequency > 0x200d) {
		pim_buf_printf(notes,
			"warning: recurrence blob starts %04x %04x %04x, not the 3004 3004 200a..200d layout librra documents\n",
			reader, writer, r->frequency);
		return PIM_ERR_PARSE;
	}
	r->first_datetime = u32(&c);
	r->period = u32(&c);
	r->sliding_flag = u32(&c);
	switch (r->pattern_type) {
	case 0:
		break;
	case 1:
		r->weekday_mask = u32(&c);
		break;
	case 2:
		r->day_of_month = u32(&c);
		break;
	case 3:
		r->weekday_mask = u32(&c);
		r->instance = u32(&c);
		break;
	default:
		pim_buf_printf(notes, "warning: recurrence pattern type %u is not one librra documents (0..3)\n", r->pattern_type);
		return PIM_ERR_PARSE;
	}
	r->end_type = u32(&c);
	r->occurrence_count = u32(&c);
	r->first_day_of_week = u32(&c);
	pim_status_t st = take_list(&c, &r->deleted, &r->deleted_count);
	if (st == PIM_OK)
		st = take_list(&c, &r->modified, &r->modified_count);
	if (st == PIM_ERR_NOMEM) {
		pim_recurrence_free(r);
		return st;
	}
	r->start_date = u32(&c);
	r->end_date = u32(&c);
	uint32_t reader2 = u32(&c), writer2 = u32(&c);
	r->start_offset = u32(&c);
	r->end_offset = u32(&c);
	if (c.short_read) {
		pim_buf_printf(notes, "warning: recurrence blob (%zu bytes) ends before its fixed fields\n", len);
		pim_recurrence_free(r);
		return PIM_ERR_PARSE;
	}
	if (reader2 != 0x3005 || writer2 != 0x3005)
		pim_buf_printf(notes, "warning: recurrence second version pair is %08x %08x, librra expects 3005 3005\n", reader2,
			writer2);
	if (r->calendar_type)
		pim_buf_printf(notes, "warning: recurrence calendar type %u is not Gregorian (0)\n", r->calendar_type);
	if ((r->end_type & ~3u) != 0x2020)
		pim_buf_printf(notes, "warning: recurrence end type 0x%08x lacks the usual 0x2020 bits\n", r->end_type);
	if (r->start_offset >= 1440)
		pim_buf_printf(notes, "warning: recurrence start offset %u is not a time of day\n", r->start_offset);

	r->exceptions_parsed = parse_exceptions(&c, r, notes);
	if (r->exceptions_parsed) {
		for (size_t i = c.pos; i < len; i++)
			if (blob[i])
				r->trailing_nonzero++;
		if (r->trailing_nonzero)
			pim_buf_printf(notes, "warning: %zu non-zero byte(s) after the recurrence fields\n", r->trailing_nonzero);
	}
	return PIM_OK;
}

static void add_byday(pim_buf_t *b, uint32_t mask, int ordinal)
{
	static const char *const days[7] = { "SU", "MO", "TU", "WE", "TH", "FR", "SA" };
	bool first = true;
	for (int i = 0; i < 7; i++) {
		if (!(mask & (1u << i)))
			continue;
		pim_buf_add(b, first ? ";BYDAY=" : ",");
		if (ordinal)
			pim_buf_printf(b, "%d", ordinal);
		pim_buf_add(b, days[i]);
		first = false;
	}
}

static int popcount7(uint32_t mask)
{
	int n = 0;
	for (int i = 0; i < 7; i++)
		n += (mask >> i) & 1;
	return n;
}

pim_status_t pim_recurrence_rrule(const pim_recurrence_t *r, int start_month, const char *until, pim_buf_t *b,
	pim_buf_t *notes)
{
	static const char *const days[7] = { "SU", "MO", "TU", "WE", "TH", "FR", "SA" };
	if (!r || !b || !notes)
		return PIM_ERR_ARG;
	if (!r->period) {
		pim_buf_add(notes, "warning: recurrence period is 0; no RRULE written\n");
		return PIM_ERR_UNSUPPORTED;
	}
	bool yearly = r->frequency == 0x200d && r->period % 12 == 0 && start_month >= 1 && start_month <= 12;
	switch (r->pattern_type) {
	case 0:
		if (r->period % 1440)
			pim_buf_printf(notes, "warning: daily recurrence period %u minutes is not whole days\n", r->period);
		pim_buf_printf(b, "FREQ=DAILY;INTERVAL=%u", r->period / 1440 ? r->period / 1440 : 1);
		break;
	case 1:
		if (!(r->weekday_mask & 0x7f)) {
			pim_buf_add(notes, "warning: weekly recurrence has no weekday selected; no RRULE written\n");
			return PIM_ERR_UNSUPPORTED;
		}
		pim_buf_printf(b, "FREQ=WEEKLY;INTERVAL=%u", r->period);
		add_byday(b, r->weekday_mask, 0);
		if (r->period > 1 && r->first_day_of_week <= 6)
			pim_buf_printf(b, ";WKST=%s", days[r->first_day_of_week]);
		break;
	case 2:
		if (r->day_of_month < 1 || r->day_of_month > 31) {
			pim_buf_printf(notes, "warning: monthly recurrence day %u is out of range; no RRULE written\n", r->day_of_month);
			return PIM_ERR_UNSUPPORTED;
		}
		if (yearly)
			pim_buf_printf(b, "FREQ=YEARLY;INTERVAL=%u;BYMONTH=%d", r->period / 12, start_month);
		else
			pim_buf_printf(b, "FREQ=MONTHLY;INTERVAL=%u", r->period);
		pim_buf_printf(b, ";BYMONTHDAY=%u", r->day_of_month);
		if (r->day_of_month > 28)
			pim_buf_printf(notes,
				"warning: recurrence on day %u of the month: iCalendar skips months without that day, Pocket Outlook may use the last day instead\n",
				r->day_of_month);
		break;
	case 3: {
		if (!(r->weekday_mask & 0x7f) || r->instance < 1 || r->instance > 5) {
			pim_buf_printf(notes, "warning: month-nth recurrence has weekday mask 0x%x, instance %u; no RRULE written\n",
				r->weekday_mask, r->instance);
			return PIM_ERR_UNSUPPORTED;
		}
		int ordinal = r->instance == 5 ? -1 : (int)r->instance;
		if (yearly)
			pim_buf_printf(b, "FREQ=YEARLY;INTERVAL=%u;BYMONTH=%d", r->period / 12, start_month);
		else
			pim_buf_printf(b, "FREQ=MONTHLY;INTERVAL=%u", r->period);
		if (popcount7(r->weekday_mask) == 1) {
			add_byday(b, r->weekday_mask, ordinal);
		} else { /* e.g. "the last weekday": a set of days, pick the Nth of the set */
			add_byday(b, r->weekday_mask, 0);
			pim_buf_printf(b, ";BYSETPOS=%d", ordinal);
		}
		break;
	}
	default:
		return PIM_ERR_UNSUPPORTED;
	}
	switch (r->end_type & 3u) {
	case 1:
		if (until && *until)
			pim_buf_printf(b, ";UNTIL=%s", until);
		else
			pim_buf_add(notes, "warning: recurrence ends on a date that could not be expressed; RRULE written without UNTIL\n");
		break;
	case 2:
		if (r->occurrence_count)
			pim_buf_printf(b, ";COUNT=%u", r->occurrence_count);
		break;
	case 3:
		break;
	default:
		pim_buf_printf(notes, "warning: recurrence end type 0x%08x is not 1, 2 or 3; treated as never ending\n", r->end_type);
	}
	return PIM_OK;
}
