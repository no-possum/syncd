/* SPDX-License-Identifier: MIT */
/* The vCard / iCalendar text reader. */
#include "../pim_text.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(void)
{
	pim_text_t t;
	char err[160];
	const char *card = "BEGIN:VCARD\r\nVERSION:3.0\r\nitem1.EMAIL;type=INTERNET,pref:a@example.org\r\n"
		"TEL;WORK;VOICE:555\r\nNOTE:line one\\nline\r\n  two\\, with comma\r\nX-Q;P=\"a:b;c\":v:w\r\nEND:VCARD\r\n";
	assert(pim_text_parse(card, strlen(card), &t, err, sizeof(err)) == PIM_OK);
	assert(t.count == 7);
	size_t f, l;
	assert(pim_text_component(&t, 0, t.count, "vcard", 0, &f, &l) && f == 0 && l == 6);
	pim_line_t *e = pim_text_line(&t, f, l, "EMAIL", 0);
	assert(e && strcmp(e->params, ";TYPE=INTERNET,PREF") == 0 && strcmp(e->value, "a@example.org") == 0);
	assert(pim_param_has(e->params, "TYPE", "pref") && !pim_param_has(e->params, "TYPE", "WORK"));
	pim_line_t *tel = pim_text_line(&t, f, l, "TEL", 0);
	assert(tel && pim_param_has(tel->params, "TYPE", "WORK") && pim_param_has(tel->params, "TYPE", "VOICE"));
	pim_line_t *note = pim_text_line(&t, f, l, "NOTE", 0);
	char *u = pim_text_unescape(note->value);
	assert(strcmp(u, "line one\nline two, with comma") == 0);
	free(u);
	pim_line_t *q = pim_text_line(&t, f, l, "X-Q", 0);
	assert(q && strcmp(q->value, "v:w") == 0);
	char *pv = pim_param_value(q->params, "P");
	assert(pv && strcmp(pv, "A:B;C") == 0);
	free(pv);
	assert(!pim_text_line(&t, f, l, "TEL", 1));
	pim_text_free(&t);

	/* LF only, no final newline, nested components */
	const char *cal = "BEGIN:VCALENDAR\nBEGIN:VEVENT\nSUMMARY:a\\;b;c\nBEGIN:VALARM\nTRIGGER;RELATED=END:-PT5M\nEND:VALARM\n"
		"END:VEVENT\nBEGIN:VEVENT\nSUMMARY:second\nEND:VEVENT\nEND:VCALENDAR";
	assert(pim_text_parse(cal, strlen(cal), &t, err, sizeof(err)) == PIM_OK);
	assert(pim_text_component(&t, 0, t.count, "VEVENT", 1, &f, &l));
	assert(strcmp(pim_text_line(&t, f, l, "SUMMARY", 0)->value, "second") == 0);
	assert(pim_text_component(&t, 0, t.count, "VEVENT", 0, &f, &l));
	assert(!pim_text_line(&t, f, l, "TRIGGER", 0)); /* belongs to the VALARM, not the event */
	size_t n;
	char **parts = pim_text_split(pim_text_line(&t, f, l, "SUMMARY", 0)->value, ';', &n);
	assert(n == 2 && strcmp(parts[0], "a;b") == 0 && strcmp(parts[1], "c") == 0);
	pim_text_free_parts(parts, n);
	size_t af, al;
	assert(pim_text_component(&t, f + 1, l, "VALARM", 0, &af, &al));
	assert(pim_param_has(pim_text_line(&t, af, al, "TRIGGER", 0)->params, "RELATED", "END"));
	pim_text_free(&t);

	/* errors */
	assert(pim_text_parse("BEGIN:VCARD\nFN:x\n", 17, &t, err, sizeof(err)) == PIM_ERR_PARSE && strstr(err, "BEGIN without END"));
	assert(pim_text_parse("END:VCARD\n", 10, &t, err, sizeof(err)) == PIM_ERR_PARSE);
	assert(pim_text_parse("no colon here\n", 14, &t, err, sizeof(err)) == PIM_ERR_PARSE);
	assert(pim_text_parse("", 0, &t, err, sizeof(err)) == PIM_OK && t.count == 0);
	pim_text_free(&t);
	/* every truncation of a valid text either parses or fails cleanly */
	for (size_t k = 0; k <= strlen(card); k++) {
		pim_status_t st = pim_text_parse(card, k, &t, err, sizeof(err));
		assert(st == PIM_OK || st == PIM_ERR_PARSE);
		if (st == PIM_OK)
			pim_text_free(&t);
	}
	printf("test_pim_text: ok\n");
	return 0;
}
