/* SPDX-License-Identifier: MIT */
/* The iCalendar / vCard reader: classification, index fields, time ranges and text filters. */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "../dav_ical.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static int64_t utc(const char *text)
{
	int64_t t = 0;
	if (!dav_ical_parse_utc(text, &t)) {
		fprintf(stderr, "bad test time %s\n", text);
		abort();
	}
	return t;
}

#define CAL(body) "BEGIN:VCALENDAR\r\nVERSION:2.0\r\nPRODID:-//test//EN\r\n" body "END:VCALENDAR\r\n"

static bool in_range(const char *text, const char *comp, const char *start, const char *end)
{
	return dav_ical_in_range(text, strlen(text), comp, start ? utc(start) : DAV_TIME_MIN, end ? utc(end) : DAV_TIME_MAX);
}

static void test_lines(void)
{
	const char *text = "BEGIN:VCARD\r\nFN:Ada\r\n Lovelace\r\nitem1.EMAIL;TYPE=\"a:b\";X=1:ada@example.org\r\nNOTE:line\n\tfolded with LF\r\n"
					   "garbage without colon\r\n\r\nEND:VCARD";
	dav_lines_t lines;
	dav_line_t l;
	assert(dav_lines_init(&lines, text, strlen(text)));
	assert(dav_lines_next(&lines, &l) && dav_line_is(&l, "begin") && l.value_len == 5);
	assert(dav_lines_next(&lines, &l) && dav_line_is(&l, "FN") && l.value_len == 11 && !memcmp(l.value, "AdaLovelace", 11));
	assert(dav_lines_next(&lines, &l) && dav_line_is(&l, "EMAIL")); /* group prefix dropped */
	assert(l.value_len == 15 && !memcmp(l.value, "ada@example.org", 15)); /* the ':' inside quotes is not the separator */
	assert(l.params_len == 15 && !memcmp(l.params, ";TYPE=\"a:b\";X=1", 15));
	assert(dav_lines_next(&lines, &l) && dav_line_is(&l, "NOTE") && l.value_len == 18);
	assert(dav_lines_next(&lines, &l) && dav_line_is(&l, "END")); /* junk and blank lines skipped */
	assert(!dav_lines_next(&lines, &l));
	dav_lines_free(&lines);
}

static void test_inspect(void)
{
	dav_object_info_t o;
	const char *ev = CAL("BEGIN:VTIMEZONE\r\nTZID:X\r\nBEGIN:STANDARD\r\nDTSTART:16010101T020000\r\nEND:STANDARD\r\nEND:VTIMEZONE\r\n"
		"BEGIN:VEVENT\r\nUID:abc-1\r\nSUMMARY:Lunch\\, with \\\"A\\\"\\nnext\r\nDTSTART:20261224T180000Z\r\nDTEND:20261224T190000Z\r\n"
		"BEGIN:VALARM\r\nACTION:DISPLAY\r\nTRIGGER:-PT15M\r\nEND:VALARM\r\nEND:VEVENT\r\n");
	dav_object_inspect(ev, strlen(ev), &o);
	assert(o.well_formed && o.is_calendar && !o.is_vcard && o.vevents == 1 && o.vtodos == 0 && o.other_components == 0);
	assert(!strcmp(o.uid, "abc-1") && !strcmp(o.summary, "Lunch, with \"A\" next"));
	assert(o.dt_start == utc("20261224T180000Z") && o.dt_end == utc("20261224T190000Z") && !o.recurring);

	/* recurring with an override first in the file: the master (no RECURRENCE-ID) describes the object */
	const char *rec = CAL("BEGIN:VEVENT\r\nUID:r1\r\nRECURRENCE-ID:20260112T090000Z\r\nSUMMARY:Moved\r\nDTSTART:20260112T100000Z\r\nEND:VEVENT\r\n"
		"BEGIN:VEVENT\r\nUID:r1\r\nSUMMARY:Standup\r\nDTSTART:20260105T090000Z\r\nDURATION:PT30M\r\nRRULE:FREQ=WEEKLY\r\nEND:VEVENT\r\n");
	dav_object_inspect(rec, strlen(rec), &o);
	assert(o.well_formed && o.vevents == 2 && !strcmp(o.summary, "Standup") && o.recurring);
	assert(o.dt_start == utc("20260105T090000Z") && o.dt_end == 0);

	const char *todo = CAL("BEGIN:VTODO\r\nUID:t1\r\nSUMMARY:Buy film\r\nDUE;VALUE=DATE:20261231\r\nEND:VTODO\r\n");
	dav_object_inspect(todo, strlen(todo), &o);
	assert(o.well_formed && o.vtodos == 1 && o.vevents == 0 && !strcmp(o.summary, "Buy film"));
	assert(o.dt_start == utc("20261231T000000Z"));

	const char *mixed = CAL("BEGIN:VEVENT\r\nUID:a\r\nEND:VEVENT\r\nBEGIN:VTODO\r\nUID:b\r\nEND:VTODO\r\nBEGIN:VJOURNAL\r\nUID:c\r\nEND:VJOURNAL\r\n");
	dav_object_inspect(mixed, strlen(mixed), &o);
	assert(o.well_formed && o.vevents == 1 && o.vtodos == 1 && o.other_components == 1);

	const char *card = "BEGIN:VCARD\nVERSION:3.0\nUID:c-1\nFN:Ada Lovelace\nN:Lovelace;Ada;;;\nEND:VCARD\n";
	dav_object_inspect(card, strlen(card), &o);
	assert(o.well_formed && o.is_vcard && o.vcards == 1 && !strcmp(o.uid, "c-1") && !strcmp(o.summary, "Ada Lovelace"));

	/* not well formed */
	const char *bad[] = {
		"",
		"hello",
		"BEGIN:VCALENDAR\r\nBEGIN:VEVENT\r\nEND:VCALENDAR\r\n",                 /* unbalanced */
		"BEGIN:VCALENDAR\r\nBEGIN:VEVENT\r\nEND:VTODO\r\nEND:VCALENDAR\r\n",     /* crossed */
		"BEGIN:VCALENDAR\r\nEND:VCALENDAR\r\nBEGIN:VCALENDAR\r\nEND:VCALENDAR\r\n", /* two objects */
		"BEGIN:VCARD\r\nFN:x\r\nEND:VCARD\r\nBEGIN:VCARD\r\nFN:y\r\nEND:VCARD\r\n",
		"END:VCALENDAR\r\n",
		"BEGIN:VEVENT\r\nEND:VEVENT\r\n", /* no VCALENDAR around it */
		"BEGIN:VCALENDAR\r\nBEGIN:VEVENT\r\nEND:VEVENT\r\n",
	};
	for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		dav_object_inspect(bad[i], strlen(bad[i]), &o);
		if (o.well_formed) {
			fprintf(stderr, "accepted as well formed: %s\n", bad[i]);
			abort();
		}
	}
	/* a summary longer than the field is cut on a character boundary */
	char longcal[1200];
	snprintf(longcal, sizeof(longcal), CAL("BEGIN:VEVENT\r\nUID:l\r\nSUMMARY:%0300d\xC3\xA9\xC3\xA9\r\nEND:VEVENT\r\n"), 0);
	dav_object_inspect(longcal, strlen(longcal), &o);
	assert(o.well_formed && strlen(o.summary) < sizeof(o.summary));
}

static void test_event_ranges(void)
{
	const char *ev = CAL("BEGIN:VEVENT\r\nUID:e\r\nDTSTART:20261224T180000Z\r\nDTEND:20261224T190000Z\r\nEND:VEVENT\r\n");
	assert(in_range(ev, "VEVENT", "20261224T000000Z", "20261225T000000Z"));
	assert(in_range(ev, "VEVENT", "20261224T183000Z", "20261224T184000Z")); /* inside */
	assert(in_range(ev, "VEVENT", NULL, "20261224T180001Z"));
	assert(in_range(ev, "VEVENT", "20261224T185959Z", NULL));
	assert(!in_range(ev, "VEVENT", "20261224T190000Z", NULL));               /* end is exclusive */
	assert(!in_range(ev, "VEVENT", NULL, "20261224T180000Z"));
	assert(!in_range(ev, "VEVENT", "20261225T000000Z", "20261226T000000Z"));
	assert(!in_range(ev, "VTODO", "20261224T000000Z", "20261225T000000Z")); /* no such component */
	assert(in_range(ev, "VEVENT", NULL, NULL));

	/* duration instead of end; an instant (no end at all) */
	const char *dur = CAL("BEGIN:VEVENT\r\nDTSTART:20261224T180000Z\r\nDURATION:PT2H30M\r\nEND:VEVENT\r\n");
	assert(in_range(dur, "VEVENT", "20261224T200000Z", "20261224T210000Z"));
	assert(!in_range(dur, "VEVENT", "20261224T203000Z", "20261224T210000Z"));
	const char *instant = CAL("BEGIN:VEVENT\r\nDTSTART:20261224T180000Z\r\nEND:VEVENT\r\n");
	assert(in_range(instant, "VEVENT", "20261224T180000Z", "20261224T180001Z"));
	assert(!in_range(instant, "VEVENT", "20261224T180001Z", "20261224T190000Z"));

	/* local times get 14 hours of slack either way, and no more */
	const char *local = CAL("BEGIN:VEVENT\r\nDTSTART;TZID=Syncd-Device/Central:20261224T180000\r\nDTEND;TZID=Syncd-Device/Central:20261224T190000\r\nEND:VEVENT\r\n");
	assert(in_range(local, "VEVENT", "20261225T000000Z", "20261225T010000Z")); /* 18:00 Central = 00:00Z next day */
	assert(in_range(local, "VEVENT", "20261224T050000Z", "20261224T060000Z"));
	assert(!in_range(local, "VEVENT", "20261225T100000Z", "20261225T110000Z"));
	assert(!in_range(local, "VEVENT", "20261224T020000Z", "20261224T030000Z"));

	/* all-day: one day unless DTEND says otherwise */
	const char *allday = CAL("BEGIN:VEVENT\r\nDTSTART;VALUE=DATE:20270301\r\nEND:VEVENT\r\n");
	assert(in_range(allday, "VEVENT", "20270301T120000Z", "20270301T130000Z"));
	assert(!in_range(allday, "VEVENT", "20270303T000000Z", "20270304T000000Z"));
	assert(!in_range(allday, "VEVENT", "20270227T000000Z", "20270228T000000Z"));

	/* a second component in the same object can be the one that matches (an override) */
	const char *two = CAL("BEGIN:VEVENT\r\nUID:x\r\nDTSTART:20260105T090000Z\r\nDTEND:20260105T100000Z\r\nEND:VEVENT\r\n"
		"BEGIN:VEVENT\r\nUID:x\r\nRECURRENCE-ID:20260112T090000Z\r\nDTSTART:20260601T090000Z\r\nDTEND:20260601T100000Z\r\nEND:VEVENT\r\n");
	assert(in_range(two, "VEVENT", "20260601T000000Z", "20260602T000000Z"));
	assert(!in_range(two, "VEVENT", "20260301T000000Z", "20260302T000000Z"));

	/* unparseable or missing DTSTART: never hidden from a client */
	const char *odd = CAL("BEGIN:VEVENT\r\nDTSTART:tomorrow\r\nEND:VEVENT\r\n");
	assert(in_range(odd, "VEVENT", "20260101T000000Z", "20260102T000000Z"));
}

#define REC(rule) CAL("BEGIN:VEVENT\r\nUID:r\r\nDTSTART:20260105T090000Z\r\nDTEND:20260105T093000Z\r\nRRULE:" rule "\r\nEND:VEVENT\r\n")

static void test_recurrence(void)
{
	/* 2026-01-05 is a Monday */
	const char *weekly4 = REC("FREQ=WEEKLY;COUNT=4");
	assert(in_range(weekly4, "VEVENT", "20260105T000000Z", "20260106T000000Z"));
	assert(in_range(weekly4, "VEVENT", "20260126T000000Z", "20260127T000000Z"));  /* 4th */
	assert(!in_range(weekly4, "VEVENT", "20260202T000000Z", "20260203T000000Z")); /* 5th would be */
	assert(!in_range(weekly4, "VEVENT", "20260106T000000Z", "20260112T000000Z")); /* between instances */
	assert(!in_range(weekly4, "VEVENT", "20250101T000000Z", "20260101T000000Z")); /* before the first */
	assert(in_range(weekly4, "VEVENT", "20260120T000000Z", NULL));
	assert(!in_range(weekly4, "VEVENT", "20260127T000000Z", NULL));

	const char *daily_until = REC("FREQ=DAILY;INTERVAL=2;UNTIL=20260111T235959Z");
	assert(in_range(daily_until, "VEVENT", "20260107T000000Z", "20260108T000000Z"));
	assert(!in_range(daily_until, "VEVENT", "20260106T000000Z", "20260107T000000Z")); /* off day */
	assert(in_range(daily_until, "VEVENT", "20260111T000000Z", "20260112T000000Z"));
	assert(!in_range(daily_until, "VEVENT", "20260113T000000Z", "20260114T000000Z"));

	const char *forever = REC("FREQ=DAILY");
	assert(in_range(forever, "VEVENT", "20400101T000000Z", "20400102T000000Z"));
	assert(in_range(forever, "VEVENT", "20400101T000000Z", NULL));
	assert(!in_range(forever, "VEVENT", "20200101T000000Z", "20200102T000000Z"));

	const char *byday = REC("FREQ=WEEKLY;INTERVAL=2;BYDAY=MO,WE,FR;COUNT=6");
	assert(in_range(byday, "VEVENT", "20260107T000000Z", "20260108T000000Z"));  /* Wed, week 1 */
	assert(!in_range(byday, "VEVENT", "20260106T000000Z", "20260107T000000Z")); /* Tue */
	assert(!in_range(byday, "VEVENT", "20260112T000000Z", "20260117T000000Z")); /* off week */
	assert(in_range(byday, "VEVENT", "20260123T000000Z", "20260124T000000Z"));  /* Fri, week 3 = 6th */
	assert(!in_range(byday, "VEVENT", "20260202T000000Z", "20260203T000000Z")); /* count exhausted */

	const char *monthly31 = CAL("BEGIN:VEVENT\r\nDTSTART:20260131T090000Z\r\nDTEND:20260131T100000Z\r\nRRULE:FREQ=MONTHLY\r\nEND:VEVENT\r\n");
	assert(!in_range(monthly31, "VEVENT", "20260201T000000Z", "20260320T000000Z")); /* no 31 Feb; 31 Mar is later */
	assert(in_range(monthly31, "VEVENT", "20260331T000000Z", "20260401T000000Z"));
	assert(!in_range(monthly31, "VEVENT", "20260430T000000Z", "20260501T000000Z")); /* April has 30 days */

	const char *yearly = CAL("BEGIN:VEVENT\r\nDTSTART;VALUE=DATE:20000229\r\nRRULE:FREQ=YEARLY\r\nEND:VEVENT\r\n");
	assert(in_range(yearly, "VEVENT", "20280229T100000Z", "20280229T110000Z"));  /* leap year */
	assert(!in_range(yearly, "VEVENT", "20270227T000000Z", "20270303T000000Z")); /* no 29 Feb 2027 */

	/* rules this reader does not expand: anything from the start to UNTIL may match, nothing outside */
	const char *complex = REC("FREQ=MONTHLY;BYDAY=2TU;UNTIL=20261231T000000Z");
	assert(in_range(complex, "VEVENT", "20260610T000000Z", "20260611T000000Z"));
	assert(!in_range(complex, "VEVENT", "20270301T000000Z", "20270302T000000Z"));
	assert(!in_range(complex, "VEVENT", "20250101T000000Z", "20250102T000000Z"));
	const char *nonsense = REC("WHATEVER");
	assert(in_range(nonsense, "VEVENT", "20300101T000000Z", "20300102T000000Z"));
	const char *minutely = REC("FREQ=MINUTELY");
	assert(in_range(minutely, "VEVENT", "20300101T000000Z", "20300102T000000Z"));

	/* a rule whose instances never land in the window must still terminate quickly */
	const char *far = REC("FREQ=DAILY");
	assert(in_range(far, "VEVENT", "99980101T000000Z", "99980102T000000Z")); /* gives up counting: says "maybe" */
}

static void test_todo_ranges(void)
{
	const char *due = CAL("BEGIN:VTODO\r\nUID:t\r\nDUE:20261231T170000Z\r\nEND:VTODO\r\n");
	assert(in_range(due, "VTODO", "20261231T000000Z", "20270101T000000Z"));
	assert(!in_range(due, "VTODO", "20270101T000000Z", "20270102T000000Z"));
	assert(!in_range(due, "VTODO", "20261201T000000Z", "20261202T000000Z"));
	const char *span = CAL("BEGIN:VTODO\r\nDTSTART:20261201T090000Z\r\nDUE:20261231T170000Z\r\nEND:VTODO\r\n");
	assert(in_range(span, "VTODO", "20261215T000000Z", "20261216T000000Z"));
	assert(!in_range(span, "VTODO", "20270101T000000Z", "20270102T000000Z"));
	const char *undated = CAL("BEGIN:VTODO\r\nUID:t\r\nSUMMARY:someday\r\nEND:VTODO\r\n");
	assert(in_range(undated, "VTODO", "20200101T000000Z", "20200102T000000Z")); /* RFC 4791: always matches */
	assert(!in_range(undated, "VEVENT", "20200101T000000Z", "20200102T000000Z"));
}

static bool match(const char *text, const char *comp, const char *prop, const char *needle, dav_match_type_t type, bool negate)
{
	dav_text_match_t m = {.needle = needle, .type = type, .negate = negate};
	return dav_text_prop_match(text, strlen(text), comp, prop, needle ? &m : NULL);
}

static void test_text_filters(void)
{
	const char *card = "BEGIN:VCARD\r\nVERSION:3.0\r\nFN:Ada Lovelace\r\nEMAIL;TYPE=WORK:ada@example.org\r\nEMAIL;TYPE=HOME:countess@home.example\r\n"
					   "item1.TEL:+44 20 7946 0000\r\nEND:VCARD\r\n";
	assert(match(card, NULL, "FN", NULL, 0, false));
	assert(match(card, NULL, "fn", NULL, 0, false));
	assert(!match(card, NULL, "NICKNAME", NULL, 0, false));
	assert(match(card, NULL, "TEL", NULL, 0, false)); /* grouped property */
	assert(match(card, NULL, "FN", "lovelace", DAV_MATCH_CONTAINS, false));
	assert(match(card, NULL, "FN", "ada", DAV_MATCH_STARTS_WITH, false));
	assert(!match(card, NULL, "FN", "lovelace", DAV_MATCH_STARTS_WITH, false));
	assert(match(card, NULL, "FN", "LOVELACE", DAV_MATCH_ENDS_WITH, false));
	assert(match(card, NULL, "FN", "ada lovelace", DAV_MATCH_EQUALS, false));
	assert(!match(card, NULL, "FN", "ada", DAV_MATCH_EQUALS, false));
	assert(match(card, NULL, "EMAIL", "home.example", DAV_MATCH_CONTAINS, false)); /* any instance */
	assert(!match(card, NULL, "EMAIL", "nowhere", DAV_MATCH_CONTAINS, false));
	assert(match(card, NULL, "EMAIL", "home.example", DAV_MATCH_CONTAINS, true)); /* one instance does not contain it */
	assert(!match(card, NULL, "FN", "ada", DAV_MATCH_CONTAINS, true));
	assert(!match(card, NULL, "NICKNAME", "x", DAV_MATCH_CONTAINS, false)); /* absent property never matches text */
	assert(match(card, NULL, "NICKNAME", "x", DAV_MATCH_CONTAINS, true));   /* ...but satisfies "does not contain" */
	assert(match(card, NULL, "FN", "", DAV_MATCH_CONTAINS, false));

	const char *ev = CAL("BEGIN:VEVENT\r\nUID:e\r\nSUMMARY:Board meeting\r\nBEGIN:VALARM\r\nDESCRIPTION:alarm text\r\nEND:VALARM\r\nEND:VEVENT\r\n");
	assert(match(ev, "VEVENT", "SUMMARY", "board", DAV_MATCH_CONTAINS, false));
	assert(!match(ev, "VTODO", "SUMMARY", "board", DAV_MATCH_CONTAINS, false));
	assert(!match(ev, "VEVENT", "DESCRIPTION", NULL, 0, false)); /* the alarm's property is not the event's */
}

int main(void)
{
	test_lines();
	test_inspect();
	test_event_ranges();
	test_recurrence();
	test_todo_ranges();
	test_text_filters();
	printf("dav_ical: all tests passed\n");
	return 0;
}
