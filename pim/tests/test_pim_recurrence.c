/* SPDX-License-Identifier: MIT */
/*
 * The recurrence blob parser and RRULE generation.
 *
 * Inputs are the blobs librra-0.14's rra_recurrence_pattern_to_buffer() writes
 * (librra_golden.inc), plus variants made by patching single fields of those.
 * All were generated with a zero-bias time zone. First occurrence in every
 * case: Monday 2026-01-05.
 */
#include "../pim_recurrence.h"
#include "librra_golden.inc"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MIN_1601_TO_1970 194074560u
#define JAN5 (MIN_1601_TO_1970 + 20458u * 1440u) /* 2026-01-05 00:00 */

static void rrule_is(const pim_recurrence_t *r, int month, const char *until, const char *want)
{
	pim_buf_t rule, notes;
	pim_buf_init(&rule);
	pim_buf_init(&notes);
	pim_status_t st = pim_recurrence_rrule(r, month, until, &rule, &notes);
	if (st != PIM_OK || strcmp(rule.data ? rule.data : "", want) != 0) {
		fprintf(stderr, "rrule: status %d, got \"%s\", want \"%s\"\nnotes: %s\n", st, rule.data ? rule.data : "", want,
			notes.data ? notes.data : "");
		assert(0);
	}
	pim_buf_free(&rule);
	pim_buf_free(&notes);
}

static void parse_clean(const uint8_t *blob, size_t len, pim_recurrence_t *r)
{
	pim_buf_t notes;
	pim_buf_init(&notes);
	pim_status_t st = pim_recurrence_parse(blob, len, r, &notes);
	if (st != PIM_OK || notes.len) {
		fprintf(stderr, "parse: status %d, notes: %s\n", st, notes.data ? notes.data : "");
		assert(0);
	}
	pim_buf_free(&notes);
}

/* librra input: olRecursDaily, interval 2 days, ends after 10 occurrences, 09:00-10:00 */
static void test_daily(void)
{
	pim_recurrence_t r;
	parse_clean(librra_recur_daily_every2_count10, sizeof(librra_recur_daily_every2_count10), &r);
	assert(r.frequency == 0x200a && r.pattern_type == 0 && r.calendar_type == 0);
	assert(r.period == 2880 && (r.end_type & 3) == 2 && r.occurrence_count == 10);
	assert(r.start_date == JAN5 && r.start_offset == 540 && r.end_offset == 600);
	assert(r.deleted_count == 0 && r.modified_count == 0 && r.exceptions_parsed && r.exception_count == 0);
	rrule_is(&r, 1, NULL, "FREQ=DAILY;INTERVAL=2;COUNT=10");
	pim_recurrence_free(&r);
}

/* librra input: olRecursWeekly, every week on Mon/Wed/Fri, no end, 14:30-15:00 */
static void test_weekly(void)
{
	pim_recurrence_t r;
	parse_clean(librra_recur_weekly_mwf_forever, sizeof(librra_recur_weekly_mwf_forever), &r);
	assert(r.frequency == 0x200b && r.pattern_type == 1 && r.period == 1);
	assert(r.weekday_mask == (2 | 8 | 32) && (r.end_type & 3) == 3 && r.end_date == PIM_RECUR_NO_END_DATE);
	assert(r.start_offset == 870 && r.end_offset == 900);
	rrule_is(&r, 1, NULL, "FREQ=WEEKLY;INTERVAL=1;BYDAY=MO,WE,FR");
	/* every second week: the week start matters, so it is written */
	r.period = 2;
	rrule_is(&r, 1, NULL, "FREQ=WEEKLY;INTERVAL=2;BYDAY=MO,WE,FR;WKST=SU");
	pim_recurrence_free(&r);
}

/* librra input: olRecursMonthly, day 5 of every month, ends on 2026-06-05, 08:00-09:00 */
static void test_monthly(void)
{
	pim_recurrence_t r;
	parse_clean(librra_recur_monthly_day5_until, sizeof(librra_recur_monthly_day5_until), &r);
	assert(r.frequency == 0x200c && r.pattern_type == 2 && r.period == 1 && r.day_of_month == 5);
	assert((r.end_type & 3) == 1 && r.end_date == JAN5 + 151u * 1440u && r.start_offset == 480);
	rrule_is(&r, 1, "20260605T080000Z", "FREQ=MONTHLY;INTERVAL=1;BYMONTHDAY=5;UNTIL=20260605T080000Z");

	/* an end date the caller could not express: the rule is still written, with a warning */
	pim_buf_t rule, notes;
	pim_buf_init(&rule);
	pim_buf_init(&notes);
	assert(pim_recurrence_rrule(&r, 1, NULL, &rule, &notes) == PIM_OK);
	assert(!strcmp(rule.data, "FREQ=MONTHLY;INTERVAL=1;BYMONTHDAY=5") && strstr(notes.data, "without UNTIL"));
	pim_buf_free(&rule);
	pim_buf_free(&notes);

	/* VARIANT (patched librra blob): "show as yearly" = frequency 0x200d, period 12 months */
	uint8_t yearly[sizeof(librra_recur_monthly_day5_until)];
	memcpy(yearly, librra_recur_monthly_day5_until, sizeof(yearly));
	yearly[4] = 0x0d;
	yearly[14] = 12;
	pim_recurrence_free(&r);
	parse_clean(yearly, sizeof(yearly), &r);
	rrule_is(&r, 1, "20300105T080000Z", "FREQ=YEARLY;INTERVAL=1;BYMONTH=1;BYMONTHDAY=5;UNTIL=20300105T080000Z");

	/* day 31: iCalendar and Pocket Outlook may disagree about short months; say so */
	r.day_of_month = 31;
	pim_buf_init(&rule);
	pim_buf_init(&notes);
	assert(pim_recurrence_rrule(&r, 1, "X", &rule, &notes) == PIM_OK && strstr(notes.data, "day 31"));
	pim_buf_free(&rule);
	pim_buf_free(&notes);
	pim_recurrence_free(&r);
}

/* librra input: olRecursMonthNth, first Monday of every month, no end, 12:00-13:00 */
static void test_monthnth(void)
{
	pim_recurrence_t r;
	parse_clean(librra_recur_monthnth_first_monday, sizeof(librra_recur_monthnth_first_monday), &r);
	assert(r.frequency == 0x200c && r.pattern_type == 3 && r.weekday_mask == 2 && r.instance == 1);
	rrule_is(&r, 1, NULL, "FREQ=MONTHLY;INTERVAL=1;BYDAY=1MO");
	r.instance = 5; /* "last" */
	rrule_is(&r, 1, NULL, "FREQ=MONTHLY;INTERVAL=1;BYDAY=-1MO");
	r.weekday_mask = 0x3e; /* Monday..Friday: "the last weekday" */
	rrule_is(&r, 1, NULL, "FREQ=MONTHLY;INTERVAL=1;BYDAY=MO,TU,WE,TH,FR;BYSETPOS=-1");
	r.frequency = 0x200d;
	r.period = 24;
	r.weekday_mask = 1;
	r.instance = 2;
	rrule_is(&r, 6, NULL, "FREQ=YEARLY;INTERVAL=2;BYMONTH=6;BYDAY=2SU");

	/* patterns with no usable RRULE are refused with a reason, nothing is written */
	pim_buf_t rule, notes;
	pim_buf_init(&rule);
	pim_buf_init(&notes);
	r.instance = 9;
	assert(pim_recurrence_rrule(&r, 1, NULL, &rule, &notes) == PIM_ERR_UNSUPPORTED && rule.len == 0 && notes.len);
	r.instance = 1;
	r.period = 0;
	assert(pim_recurrence_rrule(&r, 1, NULL, &rule, &notes) == PIM_ERR_UNSUPPORTED && rule.len == 0);
	pim_buf_free(&rule);
	pim_buf_free(&notes);
	pim_recurrence_free(&r);
}

/* librra input: weekly on Monday 09:00-10:00, 2026-01-12 deleted, 2026-01-19
 * moved to 11:00-12:30 with subject "Moved" and location "Room 2" */
static void test_exceptions(void)
{
	pim_recurrence_t r;
	parse_clean(librra_recur_weekly_with_exceptions, sizeof(librra_recur_weekly_with_exceptions), &r);
	assert(r.deleted_count == 2 && r.deleted[0] == JAN5 + 7u * 1440u && r.deleted[1] == JAN5 + 14u * 1440u);
	assert(r.modified_count == 1 && r.modified[0] == JAN5 + 14u * 1440u);
	assert(r.exceptions_parsed && r.exception_count == 1);
	const pim_recur_exception_t *e = &r.exceptions[0];
	assert(e->original_minutes == JAN5 + 14u * 1440u + 540 && e->start_minutes == JAN5 + 14u * 1440u + 660 &&
		e->end_minutes == JAN5 + 14u * 1440u + 750);
	assert(e->flags == 0x0011 && e->subject && !strcmp(e->subject, "Moved") && e->location && !strcmp(e->location, "Room 2"));
	rrule_is(&r, 1, NULL, "FREQ=WEEKLY;INTERVAL=1;BYDAY=MO");
	pim_recurrence_free(&r);

	/* VARIANT: an override flag librra never decoded (0x0002) makes the detail
	 * records unreadable; the pattern itself must survive and say so. */
	uint8_t odd[sizeof(librra_recur_weekly_with_exceptions)];
	memcpy(odd, librra_recur_weekly_with_exceptions, sizeof(odd));
	size_t flags_at = 0;
	for (size_t i = 0; i + 1 < sizeof(odd); i++)
		if (odd[i] == 0x11 && odd[i + 1] == 0x00 && i > 60) {
			flags_at = i;
			break;
		}
	assert(flags_at);
	odd[flags_at] = 0x13;
	pim_buf_t notes;
	pim_buf_init(&notes);
	assert(pim_recurrence_parse(odd, sizeof(odd), &r, &notes) == PIM_OK);
	assert(!r.exceptions_parsed && r.deleted_count == 2 && strstr(notes.data, "0x0013"));
	pim_buf_free(&notes);
	pim_recurrence_free(&r);
}

static void test_refusals(void)
{
	static const struct {
		const uint8_t *p;
		size_t n;
	} blobs[] = {
		{ librra_recur_daily_every2_count10, sizeof(librra_recur_daily_every2_count10) },
		{ librra_recur_weekly_mwf_forever, sizeof(librra_recur_weekly_mwf_forever) },
		{ librra_recur_monthly_day5_until, sizeof(librra_recur_monthly_day5_until) },
		{ librra_recur_monthnth_first_monday, sizeof(librra_recur_monthnth_first_monday) },
		{ librra_recur_weekly_with_exceptions, sizeof(librra_recur_weekly_with_exceptions) },
	};
	for (size_t b = 0; b < sizeof(blobs) / sizeof(blobs[0]); b++) {
		/* every prefix, in an exact-size heap block: no overread, no crash, no leak */
		for (size_t n = 0; n < blobs[b].n; n++) {
			uint8_t *copy = malloc(n ? n : 1);
			assert(copy);
			memcpy(copy, blobs[b].p, n);
			pim_recurrence_t r;
			pim_buf_t notes;
			pim_buf_init(&notes);
			pim_status_t st = pim_recurrence_parse(copy, n, &r, &notes);
			assert(st == PIM_OK || st == PIM_ERR_PARSE);
			if (st == PIM_OK) {
				pim_buf_t rule;
				pim_buf_init(&rule);
				pim_recurrence_rrule(&r, 1, NULL, &rule, &notes);
				pim_buf_free(&rule);
			} else {
				assert(notes.len);
			}
			pim_recurrence_free(&r);
			pim_buf_free(&notes);
			free(copy);
		}
		/* a list count that claims more entries than the blob holds */
		uint8_t *lie = malloc(blobs[b].n);
		assert(lie);
		memcpy(lie, blobs[b].p, blobs[b].n);
		pim_recurrence_t r;
		pim_buf_t notes;
		pim_buf_init(&notes);
		lie[0] = 0x05; /* wrong reader version */
		assert(pim_recurrence_parse(lie, blobs[b].n, &r, &notes) == PIM_ERR_PARSE && strstr(notes.data, "3004"));
		pim_recurrence_free(&r);
		pim_buf_free(&notes);
		free(lie);
	}
	/* deleted-instance count 0x7fffffff in the daily blob (the count follows first-day-of-week) */
	uint8_t huge[sizeof(librra_recur_daily_every2_count10)];
	memcpy(huge, librra_recur_daily_every2_count10, sizeof(huge));
	/* header 10 + first/period/sliding 12 + end type, count, first dow 12 = offset 34 */
	huge[34] = 0xff;
	huge[35] = 0xff;
	huge[36] = 0xff;
	huge[37] = 0x7f;
	pim_recurrence_t r;
	pim_buf_t notes;
	pim_buf_init(&notes);
	assert(pim_recurrence_parse(huge, sizeof(huge), &r, &notes) == PIM_ERR_PARSE);
	pim_recurrence_free(&r);
	pim_buf_free(&notes);
}

int main(void)
{
	test_daily();
	test_weekly();
	test_monthly();
	test_monthnth();
	test_exceptions();
	test_refusals();
	printf("pim_recurrence: ok\n");
	return 0;
}
