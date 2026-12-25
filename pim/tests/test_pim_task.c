/* SPDX-License-Identifier: MIT */
/* Task -> VTODO. Records are SYNTHETIC (librra's property table, made-up content). */
#include "pim_test_util.h"

#define HEAD "BEGIN:VCALENDAR\r\nVERSION:2.0\r\nPRODID:-//Syncd//pim decoder 1//EN\r\nBEGIN:VTODO\r\nUID:" TEST_UID "\r\nDTSTAMP:" TEST_STAMP "\r\n"
#define TAIL "END:VTODO\r\nEND:VCALENDAR\r\n"

static void test_open_task(void)
{
	rb_t b;
	rb_init(&b);
	rb_i4(&b, 0x0002, 0);
	rb_i2(&b, 0x0003, 0);
	rb_i2(&b, 0x0004, 0);
	rb_i2(&b, 0x0005, 0);
	rb_blob(&b, 0x0017, "two\r\nlines", 10);
	rb_i4(&b, 0x0026, 1);
	rb_str(&b, 0x0037, "File taxes");
	rb_str(&b, 0x4005, "Home, Money");
	rb_filetime(&b, 0x4104, rb_ft(2026, 3, 1, 0, 0, 0));
	rb_filetime(&b, 0x4105, rb_ft(2026, 4, 15, 0, 0, 0));
	rb_i2(&b, 0x410f, 0);
	rb_filetime(&b, 0x410f, PIM_FILETIME_NONE);
	rb_i2(&b, 0x4126, 0);
	rb_i4(&b, 0x4501, 600);
	rb_i2(&b, 0x4503, 1);
	rb_finish(&b);
	expect_decode(PIM_KIND_TASK, &b, NULL, PIM_DECODE_OK,
		HEAD
		"SUMMARY:File taxes\r\n"
		"DESCRIPTION:two\\nlines\r\n"
		"CATEGORIES:Home,Money\r\n"
		"CLASS:PUBLIC\r\n"
		"PRIORITY:1\r\n"
		"DTSTART;VALUE=DATE:20260301\r\n"
		"DUE;VALUE=DATE:20260415\r\n"
		"STATUS:NEEDS-ACTION\r\n"
		"BEGIN:VALARM\r\n"
		"ACTION:DISPLAY\r\n"
		"DESCRIPTION:File taxes\r\n"
		"TRIGGER;RELATED=END:-PT10H\r\n"
		"END:VALARM\r\n" TAIL,
		"note: property 0x0002 I4 (librra: unknown 0002) is known but has no vCard/iCalendar mapping\n"
		"note: property 0x0003 I2 (librra: unknown 0003) is known but has no vCard/iCalendar mapping\n"
		"note: property 0x0005 I2 (librra: unknown 0005) is known but has no vCard/iCalendar mapping\n"
		"note: property 0x4126 I2 (librra: unknown 4126) is known but has no vCard/iCalendar mapping\n",
		"File taxes");
}

static void test_completed_and_sparse(void)
{
	rb_t b;
	/* completed, no dates set (the "none" value), low importance */
	rb_init(&b);
	rb_str(&b, 0x0037, "Buy milk");
	rb_i4(&b, 0x0026, 3);
	rb_filetime(&b, 0x4104, PIM_FILETIME_NONE);
	rb_filetime(&b, 0x4105, PIM_FILETIME_NONE);
	rb_i2(&b, 0x410f, 1);
	rb_filetime(&b, 0x410f, rb_ft(2026, 12, 18, 0, 0, 0));
	rb_finish(&b);
	expect_decode(PIM_KIND_TASK, &b, NULL, PIM_DECODE_OK,
		HEAD "SUMMARY:Buy milk\r\nPRIORITY:9\r\nSTATUS:COMPLETED\r\nPERCENT-COMPLETE:100\r\nCOMPLETED:20261218T000000Z\r\n" TAIL,
		"note: COMPLETED is the stored completion date written as UTC; the device stores a date, not an instant\n",
		"Buy milk");

	/* normal importance; a reminder with nothing to count from; a date that is not at midnight;
	 * an importance outside the table; no completed flag at all */
	rb_init(&b);
	rb_str(&b, 0x0037, "Vague");
	rb_i4(&b, 0x0026, 2);
	rb_filetime(&b, 0x4104, rb_ft(2026, 3, 1, 5, 0, 0));
	rb_i4(&b, 0x4501, 15);
	rb_i2(&b, 0x4503, 1);
	rb_finish(&b);
	expect_decode(PIM_KIND_TASK, &b, NULL, PIM_DECODE_PARTIAL,
		HEAD "SUMMARY:Vague\r\nPRIORITY:5\r\nDTSTART;VALUE=DATE:20260301\r\nSTATUS:NEEDS-ACTION\r\n" TAIL,
		"warning: DTSTART is stored with time of day 05:00:00, not midnight; the date may be off by one\n"
		"note: the record has no completed flag (0x410f I2); written as not completed\n"
		"warning: reminder is enabled but the task has no due date to count from; no alarm written\n",
		"Vague");

	rb_init(&b);
	rb_i4(&b, 0x0026, 7);
	rb_i2(&b, 0x410f, 0);
	rb_blob(&b, 0x4015, "x", 1); /* a recurrence blob on a task: librra has no mapping for it */
	rb_finish(&b);
	expect_decode(PIM_KIND_TASK, &b, NULL, PIM_DECODE_PARTIAL, HEAD "STATUS:NEEDS-ACTION\r\n" TAIL,
		"warning: importance 7 is not 1 (high), 2 (normal) or 3 (low); no PRIORITY written\n"
		"unmapped: property 0x4015 BLOB is not in the id table\n",
		"");
}

int main(void)
{
	test_open_task();
	test_completed_and_sparse();
	printf("pim_task: ok\n");
	return 0;
}
