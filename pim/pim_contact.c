/* SPDX-License-Identifier: MIT */
/*
 * pim_contact.c — Contact record -> vCard 3.0 (RFC 2426).
 *
 * PROPERTY IDS [from librra-0.14 lib/contact_ids.h and contact.c; UNVERIFIED
 * on CE 3.0]. The ids are MAPI property tags, which is what makes librra's
 * table plausible for an older Pocket Outlook too, but no Jornada record has
 * been compared against it yet.
 *
 * Deliberate differences from librra's rra_contact_to_vcard:
 *   - 0x3a17 is written as TITLE (job title; the MAPI tag is PR_TITLE). librra
 *     writes it as ROLE.
 *   - Office location (0x3a19) is X-SYNCD-OFFICE, not a third ORG component.
 *   - A multi-line street stays in the street component (librra moves the
 *     text after the first line break to "extended address").
 *   - Spouse, assistant, children, anniversary use X-SPOUSE, X-ASSISTANT,
 *     X-SYNCD-CHILDREN, X-ANNIVERSARY rather than X-EVOLUTION-* names.
 *   - librra's 0xd0xx ids are fields librra itself invented and wrote to
 *     devices; a device that never synced with SynCE has none, so they are
 *     not mapped (they would be reported as "unmapped").
 */
#include "pim_internal.h"

#include <stdlib.h>
#include <string.h>

#define C_NOTE 0x0017
#define C_SUFFIX 0x3a05
#define C_FIRST_NAME 0x3a06
#define C_WORK_TEL 0x3a08
#define C_HOME_TEL 0x3a09
#define C_LAST_NAME 0x3a11
#define C_COMPANY 0x3a16
#define C_JOB_TITLE 0x3a17
#define C_DEPARTMENT 0x3a18
#define C_OFFICE_LOC 0x3a19
#define C_MOBILE_TEL 0x3a1c
#define C_RADIO_TEL 0x3a1d
#define C_CAR_TEL 0x3a1e
#define C_WORK_FAX 0x3a24
#define C_HOME_FAX 0x3a25
#define C_HOME2_TEL 0x3a2f
#define C_BIRTHDAY 0x4001
#define C_ASSISTANT 0x4002
#define C_ANNIVERSARY 0x4003
#define C_ASSISTANT_TEL 0x4004
#define C_CATEGORY 0x4005
#define C_CHILDREN 0x4006
#define C_WORK2_TEL 0x4007
#define C_WEB_PAGE 0x4008
#define C_PAGER 0x4009
#define C_SPOUSE 0x400a
#define C_FULL_NAME 0x4013
#define C_NAME_PREFIX 0x4023
#define C_MIDDLE_NAME 0x4024
#define C_HOME_STREET 0x4040
#define C_WORK_STREET 0x4045
#define C_OTHER_STREET 0x404a
#define C_EMAIL 0x4083
#define C_EMAIL2 0x4093
#define C_EMAIL3 0x40a3

static const pim_id_name_t contact_ids[] = {
	{ C_NOTE, "notes", false },
	{ C_SUFFIX, "name suffix", false },
	{ C_FIRST_NAME, "first name", false },
	{ C_WORK_TEL, "work phone", false },
	{ C_HOME_TEL, "home phone", false },
	{ C_LAST_NAME, "last name", false },
	{ C_COMPANY, "company", false },
	{ C_JOB_TITLE, "job title", false },
	{ C_DEPARTMENT, "department", false },
	{ C_OFFICE_LOC, "office location", false },
	{ C_MOBILE_TEL, "mobile phone", false },
	{ C_RADIO_TEL, "radio phone", false },
	{ C_CAR_TEL, "car phone", false },
	{ C_WORK_FAX, "work fax", false },
	{ C_HOME_FAX, "home fax", false },
	{ C_HOME2_TEL, "home phone 2", false },
	{ C_BIRTHDAY, "birthday", false },
	{ C_ASSISTANT, "assistant", false },
	{ C_ANNIVERSARY, "anniversary", false },
	{ C_ASSISTANT_TEL, "assistant phone", false },
	{ C_CATEGORY, "categories", false },
	{ C_CHILDREN, "children", false },
	{ C_WORK2_TEL, "work phone 2", false },
	{ C_WEB_PAGE, "web page", false },
	{ C_PAGER, "pager", false },
	{ C_SPOUSE, "spouse", false },
	{ C_FULL_NAME, "full name", false },
	{ C_NAME_PREFIX, "name prefix", false },
	{ C_MIDDLE_NAME, "middle name", false },
	{ C_HOME_STREET, "home street", false },
	{ C_HOME_STREET + 1, "home city", false },
	{ C_HOME_STREET + 2, "home region", false },
	{ C_HOME_STREET + 3, "home postal code", false },
	{ C_HOME_STREET + 4, "home country", false },
	{ C_WORK_STREET, "work street", false },
	{ C_WORK_STREET + 1, "work city", false },
	{ C_WORK_STREET + 2, "work region", false },
	{ C_WORK_STREET + 3, "work postal code", false },
	{ C_WORK_STREET + 4, "work country", false },
	{ C_OTHER_STREET, "other street", false },
	{ C_OTHER_STREET + 1, "other city", false },
	{ C_OTHER_STREET + 2, "other region", false },
	{ C_OTHER_STREET + 3, "other postal code", false },
	{ C_OTHER_STREET + 4, "other country", false },
	{ C_EMAIL, "e-mail", false },
	{ C_EMAIL2, "e-mail 2", false },
	{ C_EMAIL3, "e-mail 3", false },
};
#define CONTACT_ID_COUNT (sizeof(contact_ids) / sizeof(contact_ids[0]))

const char *pim_contact_property_name(uint16_t id)
{
	return pim_lookup_name(contact_ids, CONTACT_ID_COUNT, id);
}

/* "NAME:c0;c1;...": each component escaped; nothing written when all are absent. */
static void emit_structured(pim_ctx_t *c, const char *name, char *const *parts, size_t n)
{
	bool any = false;
	for (size_t i = 0; i < n; i++)
		any = any || parts[i];
	if (!any)
		return;
	pim_buf_t line;
	pim_buf_init(&line);
	pim_buf_add(&line, name);
	pim_buf_addc(&line, ':');
	for (size_t i = 0; i < n; i++) {
		if (i)
			pim_buf_addc(&line, ';');
		pim_buf_add_escaped(&line, parts[i]);
	}
	if (line.oom)
		c->out.oom = true;
	else
		pim_buf_add_folded_line(&c->out, line.data);
	pim_buf_free(&line);
}

static void free_parts(char **parts, size_t n)
{
	for (size_t i = 0; i < n; i++)
		free(parts[i]);
}

static void emit_typed(pim_ctx_t *c, uint16_t id, const char *name_and_type)
{
	pim_emit_string(c, id, name_and_type);
}

static void emit_address(pim_ctx_t *c, uint16_t first_id, const char *name_and_type)
{
	/* post office box; extended address; street; locality; region; postal code; country */
	char *parts[7] = { NULL, NULL, NULL, NULL, NULL, NULL, NULL };
	for (int i = 0; i < 5; i++)
		parts[2 + i] = pim_take_string(c, (uint16_t)(first_id + i));
	emit_structured(c, name_and_type, parts, 7);
	free_parts(parts, 7);
}

static void emit_date(pim_ctx_t *c, uint16_t id, const char *name)
{
	pim_prop_t *p = pim_take(c, id, PIM_VT_FILETIME);
	if (!p || p->filetime == PIM_FILETIME_NONE)
		return;
	/* [UNVERIFIED] librra prints the FILETIME's own calendar date, i.e. it
	 * assumes the device stores the date at 00:00 without a zone shift. */
	pim_civil_t d;
	pim_seconds_to_civil(pim_filetime_to_seconds(p->filetime), &d);
	if (d.hour || d.minute || d.second)
		pim_buf_printf(&c->notes,
			"warning: %s is stored with time of day %02d:%02d:%02d, not midnight; the date may be off by one\n", name, d.hour,
			d.minute, d.second);
	pim_emit_line(c, "%s:%04d-%02d-%02d", name, d.year, d.month, d.day);
}

void pim_decode_contact(pim_ctx_t *c)
{
	pim_buf_add(&c->out, "BEGIN:VCARD\r\nVERSION:3.0\r\n");
	pim_buf_add_text_property(&c->out, "PRODID", PIM_PRODID);
	pim_buf_add_text_property(&c->out, "UID", c->opt->uid);

	/* N: family; given; additional; prefixes; suffixes */
	char *n[5];
	n[0] = pim_take_string(c, C_LAST_NAME);
	n[1] = pim_take_string(c, C_FIRST_NAME);
	n[2] = pim_take_string(c, C_MIDDLE_NAME);
	n[3] = pim_take_string(c, C_NAME_PREFIX);
	n[4] = pim_take_string(c, C_SUFFIX);
	char *company = pim_take_string(c, C_COMPANY);
	char *department = pim_take_string(c, C_DEPARTMENT);
	char *full = pim_take_string(c, C_FULL_NAME);

	/* FN is mandatory in a vCard. Use the device's own full name when it has
	 * one; otherwise build one and say so. */
	pim_buf_t fn;
	pim_buf_init(&fn);
	if (full) {
		pim_buf_add(&fn, full);
	} else {
		static const int order[5] = { 3, 1, 2, 0, 4 };
		for (int i = 0; i < 5; i++)
			if (n[order[i]]) {
				if (fn.len)
					pim_buf_addc(&fn, ' ');
				pim_buf_add(&fn, n[order[i]]);
			}
		if (!fn.len && company)
			pim_buf_add(&fn, company);
		if (fn.len)
			pim_buf_add(&c->notes, "note: the record has no full-name property (0x4013); FN was built from the name parts\n");
		else
			pim_buf_add(&c->notes, "warning: the record has no name and no company; FN is empty\n");
	}
	pim_buf_add_text_property(&c->out, "FN", fn.data ? fn.data : "");
	pim_buf_add(&c->summary, fn.data ? fn.data : "");
	pim_buf_free(&fn);
	free(full);

	if (n[0] || n[1] || n[2] || n[3] || n[4])
		emit_structured(c, "N", n, 5);
	else
		pim_buf_add(&c->out, "N:;;;;\r\n"); /* N is mandatory in vCard 3.0 */
	free_parts(n, 5);

	char *org[2] = { company, department };
	emit_structured(c, "ORG", org, 2);
	free_parts(org, 2);
	pim_emit_string(c, C_JOB_TITLE, "TITLE");
	pim_emit_string(c, C_OFFICE_LOC, "X-SYNCD-OFFICE");

	emit_typed(c, C_WORK_TEL, "TEL;TYPE=WORK,VOICE");
	emit_typed(c, C_WORK2_TEL, "TEL;TYPE=WORK,VOICE");
	emit_typed(c, C_HOME_TEL, "TEL;TYPE=HOME,VOICE");
	emit_typed(c, C_HOME2_TEL, "TEL;TYPE=HOME,VOICE");
	emit_typed(c, C_MOBILE_TEL, "TEL;TYPE=CELL");
	emit_typed(c, C_WORK_FAX, "TEL;TYPE=WORK,FAX");
	emit_typed(c, C_HOME_FAX, "TEL;TYPE=HOME,FAX");
	emit_typed(c, C_PAGER, "TEL;TYPE=PAGER");
	emit_typed(c, C_CAR_TEL, "TEL;TYPE=CAR");
	emit_typed(c, C_RADIO_TEL, "TEL;TYPE=X-RADIO");
	emit_typed(c, C_ASSISTANT_TEL, "TEL;TYPE=X-ASSISTANT");

	emit_typed(c, C_EMAIL, "EMAIL;TYPE=INTERNET,PREF");
	emit_typed(c, C_EMAIL2, "EMAIL;TYPE=INTERNET");
	emit_typed(c, C_EMAIL3, "EMAIL;TYPE=INTERNET");

	emit_address(c, C_HOME_STREET, "ADR;TYPE=HOME");
	emit_address(c, C_WORK_STREET, "ADR;TYPE=WORK");
	emit_address(c, C_OTHER_STREET, "ADR;TYPE=X-OTHER");

	pim_emit_string(c, C_WEB_PAGE, "URL");
	pim_emit_categories(c, C_CATEGORY);
	emit_date(c, C_BIRTHDAY, "BDAY");
	emit_date(c, C_ANNIVERSARY, "X-ANNIVERSARY");
	pim_emit_string(c, C_SPOUSE, "X-SPOUSE");
	pim_emit_string(c, C_ASSISTANT, "X-ASSISTANT");
	pim_emit_string(c, C_CHILDREN, "X-SYNCD-CHILDREN");

	char *note = pim_take_notes(c);
	if (note)
		pim_buf_add_text_property(&c->out, "NOTE", note);
	free(note);

	pim_report_unused(c, contact_ids, CONTACT_ID_COUNT);
	pim_buf_add(&c->out, "END:VCARD\r\n");
}
