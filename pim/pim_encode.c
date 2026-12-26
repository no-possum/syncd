/* SPDX-License-Identifier: MIT */
/*
 * pim_encode.c — vCard / iCalendar text -> Pocket Outlook record (the inverse
 * of the decoders). Pure function over bytes: no RRA, no RAPI, no clock.
 *
 * HOW IT WORKS
 *   The device record is never rebuilt from the text alone. With a previous
 *   payload:
 *     1. the previous payload is decoded to text with this library's decoder;
 *     2. every mapped field is extracted from BOTH texts in a canonical form;
 *     3. only fields whose canonical form differs become edits;
 *     4. the new record is the previous one, property by property and byte for
 *        byte, with the edited properties replaced (or flagged empty) and new
 *        ones appended.
 *   So text that was not edited gives back the identical payload, properties
 *   this library does not map (ink notes, the 0x0067 id blob, reminder sound,
 *   0x0002 ...) are carried over untouched, and anything the decoder loses
 *   (a trailing space in a subject, the notes' line-end bytes) is not
 *   "corrected" on the device by an unrelated edit.
 *   Without a previous payload the previous text is empty, every field in the
 *   text becomes an edit, and the defaults librra writes for a new object are
 *   added.
 *
 * VERIFICATION STATUS
 *   The record layout this writes was confirmed by the 2026-12-19 hardware
 *   read (docs/design/RRA_PIM_READ.md section 9). That the DEVICE ACCEPTS a record
 *   written this way is NOT verified: nothing here has been sent to a device.
 *   Marked [LIBRRA] = what librra-0.14 writes; [UNVERIFIED] = a guess.
 *   - clearing a field writes the property with flag 0x0400 and no value
 *     [LIBRRA, contacts]; whether CE 3.0 honours it is unverified;
 *   - notes are written as Windows-1252 bytes with CR line ends (the form the
 *     device's own factory contacts use), padded to an even length with 0x03
 *     [LIBRRA: "Windows CE require that NOTE is pair"];
 *   - a timed start is written as UTC, which the 2026-12-19 run VERIFIED is
 *     what this device stores (the tester compared with the device's Calendar);
 *   - an all-day start is device-local midnight when the zone is known
 *     [UNVERIFIED], duration (days-1)*1440+1 [LIBRRA];
 *   - recurrence is NOT written: a text whose recurrence differs from the
 *     previous record's is refused (PIM_ERR_UNSUPPORTED), as is a new
 *     recurring event. No real recurring record has been seen yet.
 */
#include "pim_internal.h"
#include "pim_text.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---------------- edits ---------------- */

typedef enum { CLS_STRING, CLS_INT, CLS_FILETIME, CLS_BLOB } cls_t;

typedef struct {
	uint16_t id;
	cls_t cls;
	uint16_t type;     /* type to use when the property is new */
	bool clear;
	char *str;         /* CLS_STRING */
	int32_t ival;      /* CLS_INT */
	uint64_t ft;       /* CLS_FILETIME */
	uint8_t *blob;     /* CLS_BLOB */
	size_t blob_len;
	bool only_if_absent; /* a default: applied only when the previous record lacks the property */
	bool done;
} edit_t;

#define MAX_EDITS 96

typedef struct {
	edit_t edits[MAX_EDITS];
	size_t count;
	pim_buf_t notes;
	bool oom;
	bool unsupported;
	bool bad_text;
	const pim_encode_options_t *opt;
	pim_record_t *prev; /* NULL for a new object */
} enc_t;

static void enc_note(enc_t *e, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void enc_note(enc_t *e, const char *fmt, ...)
{
	char line[400];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	pim_buf_add(&e->notes, line);
	pim_buf_addc(&e->notes, '\n');
}

static cls_t cls_of_type(uint16_t type)
{
	switch (type) {
	case PIM_VT_LPWSTR: return CLS_STRING;
	case PIM_VT_FILETIME: return CLS_FILETIME;
	case PIM_VT_BLOB: return CLS_BLOB;
	default: return CLS_INT;
	}
}

static edit_t *enc_new(enc_t *e, uint16_t id, uint16_t type)
{
	if (e->count == MAX_EDITS) {
		e->oom = true;
		return NULL;
	}
	edit_t *ed = &e->edits[e->count++];
	memset(ed, 0, sizeof(*ed));
	ed->id = id;
	ed->type = type;
	ed->cls = cls_of_type(type);
	return ed;
}

static void enc_clear(enc_t *e, uint16_t id, uint16_t type)
{
	edit_t *ed = enc_new(e, id, type);
	if (ed)
		ed->clear = true;
}

static void enc_string(enc_t *e, uint16_t id, const char *utf8)
{
	if (!utf8 || !*utf8) {
		enc_clear(e, id, PIM_VT_LPWSTR);
		return;
	}
	edit_t *ed = enc_new(e, id, PIM_VT_LPWSTR);
	if (ed && !(ed->str = strdup(utf8)))
		e->oom = true;
}

static edit_t *enc_int(enc_t *e, uint16_t id, uint16_t type, int32_t v)
{
	edit_t *ed = enc_new(e, id, type);
	if (ed)
		ed->ival = v;
	return ed;
}

static void enc_filetime(enc_t *e, uint16_t id, uint64_t ft)
{
	edit_t *ed = enc_new(e, id, PIM_VT_FILETIME);
	if (ed)
		ed->ft = ft;
}

/* Notes: Windows-1252, CR line ends, even length (0x03 pad). */
static void enc_notes(enc_t *e, uint16_t id, const char *utf8)
{
	if (!utf8 || !*utf8) {
		enc_clear(e, id, PIM_VT_BLOB);
		return;
	}
	pim_buf_t cr, b;
	pim_buf_init(&cr);
	pim_buf_init(&b);
	for (const char *p = utf8; *p; p++) {
		if (*p == '\r' && p[1] == '\n')
			continue;
		pim_buf_addc(&cr, *p == '\n' ? '\r' : *p);
	}
	unsigned lost = cr.data ? pim_buf_add_utf8_as_cp1252(&b, cr.data) : 0;
	if (lost)
		enc_note(e, "warning: %u character(s) of the notes have no Windows-1252 form and were written as '?'", lost);
	if (b.len % 2)
		pim_buf_addc(&b, 0x03);
	edit_t *ed = enc_new(e, id, PIM_VT_BLOB);
	if (cr.oom || b.oom || !b.data)
		e->oom = true;
	else if (ed)
		ed->blob = (uint8_t *)pim_buf_steal(&b, &ed->blob_len);
	pim_buf_free(&cr);
	pim_buf_free(&b);
}

static void enc_free(enc_t *e)
{
	for (size_t i = 0; i < e->count; i++) {
		free(e->edits[i].str);
		free(e->edits[i].blob);
	}
	pim_buf_free(&e->notes);
}

static bool prop_is_blank(const pim_prop_t *p)
{
	if (p->empty)
		return true;
	return (p->type == PIM_VT_LPWSTR || p->type == PIM_VT_BLOB) && p->length == 0;
}

static void write_edit(pim_recw_t *w, const edit_t *ed, uint16_t type)
{
	switch (ed->cls) {
	case CLS_STRING: pim_recw_string(w, ed->id, ed->str); break;
	case CLS_INT: pim_recw_int(w, ed->id, type, ed->ival); break;
	case CLS_FILETIME: pim_recw_filetime(w, ed->id, ed->ft); break;
	case CLS_BLOB: pim_recw_blob(w, ed->id, ed->blob, ed->blob_len); break;
	}
}

static bool edit_equals_prop(const edit_t *ed, const pim_prop_t *p)
{
	if (p->empty)
		return false;
	switch (ed->cls) {
	case CLS_INT: return p->ival == ed->ival;
	case CLS_FILETIME: return p->filetime == ed->ft;
	case CLS_BLOB: return p->length == ed->blob_len && (!ed->blob_len || memcmp(p->data, ed->blob, ed->blob_len) == 0);
	case CLS_STRING: {
		char *cur = pim_prop_utf8(p);
		bool eq = cur && ed->str && strcmp(cur, ed->str) == 0;
		free(cur);
		return eq;
	}
	}
	return false;
}

/* The previous record with the edits applied. Returns the number of properties
 * that differ from the previous record. */
static unsigned merge(enc_t *e, const uint8_t *prev_payload, pim_recw_t *w)
{
	unsigned changed = 0;
	if (e->prev) {
		for (size_t i = 0; i < e->prev->count; i++) {
			const pim_prop_t *p = &e->prev->props[i];
			edit_t *hit = NULL;
			for (size_t k = 0; k < e->count && !hit; k++) {
				edit_t *ed = &e->edits[k];
				if (!ed->done && ed->id == p->id && ed->cls == cls_of_type(p->type))
					hit = ed;
			}
			if (!hit || hit->only_if_absent || (hit->clear && prop_is_blank(p)) || (!hit->clear && edit_equals_prop(hit, p))) {
				if (hit)
					hit->done = true;
				pim_recw_raw(w, prev_payload + p->offset, pim_record_prop_extent(e->prev, i));
				continue;
			}
			hit->done = true;
			changed++;
			if (hit->clear)
				pim_recw_empty(w, p->id, p->type);
			else
				write_edit(w, hit, p->type);
		}
	}
	for (size_t k = 0; k < e->count; k++) {
		edit_t *ed = &e->edits[k];
		if (ed->done || ed->clear)
			continue; /* nothing to clear: the property does not exist */
		ed->done = true;
		changed++;
		write_edit(w, ed, ed->type);
	}
	return changed;
}

/* ---------------- text helpers ---------------- */

typedef struct {
	const pim_text_t *t; /* NULL = no text (new object's "previous" side) */
	size_t first, last;  /* the component */
} comp_t;

static pim_line_t *comp_line(const comp_t *c, const char *name, size_t nth)
{
	return c->t ? pim_text_line(c->t, c->first, c->last, name, nth) : NULL;
}

/* Unescaped value of the first `name` line, or NULL when absent or "". Marks it used. */
static char *comp_text(const comp_t *c, const char *name)
{
	pim_line_t *l = comp_line(c, name, 0);
	if (!l)
		return NULL;
	l->used = true;
	char *s = pim_text_unescape(l->value);
	if (s && !*s) {
		free(s);
		s = NULL;
	}
	return s;
}

static bool same(const char *a, const char *b)
{
	if (!a || !b)
		return (!a || !*a) && (!b || !*b);
	return strcmp(a, b) == 0;
}

/* "a,b\, c" -> the device's "a, b, c" (what the decoder splits on). */
static char *comp_categories(const comp_t *c)
{
	pim_line_t *l = comp_line(c, "CATEGORIES", 0);
	if (!l)
		return NULL;
	l->used = true;
	size_t n;
	char **parts = pim_text_split(l->value, ',', &n);
	if (!parts)
		return NULL;
	pim_buf_t b;
	pim_buf_init(&b);
	for (size_t i = 0; i < n; i++) {
		const char *s = parts[i];
		while (*s == ' ')
			s++;
		if (!*s)
			continue;
		if (b.len)
			pim_buf_add(&b, ", ");
		pim_buf_add(&b, s);
	}
	pim_text_free_parts(parts, n);
	return pim_buf_steal(&b, NULL);
}

/* Digits of a DATE or DATE-TIME value. Returns 8 (date), 14 (date-time) or 0. */
static int parse_stamp(const char *v, pim_civil_t *out, bool *utc)
{
	int f[6] = { 0, 0, 0, 0, 0, 0 };
	char digits[15];
	size_t n = 0;
	bool z = false, has_t = false;
	for (const char *p = v; *p; p++) {
		if (isdigit((unsigned char)*p)) {
			if (n == 14)
				return 0;
			digits[n++] = *p;
		} else if (*p == 'T' || *p == 't') {
			has_t = true;
		} else if (*p == 'Z' || *p == 'z') {
			z = true;
		} else if (*p != '-' && *p != ':') {
			return 0;
		}
	}
	digits[n] = '\0';
	if (n != 8 && n != 14)
		return 0;
	if ((n == 14) != has_t && n == 14)
		return 0;
	static const int width[6] = { 4, 2, 2, 2, 2, 2 };
	size_t pos = 0;
	for (int i = 0; i < (n == 8 ? 3 : 6); i++) {
		for (int k = 0; k < width[i]; k++)
			f[i] = f[i] * 10 + (digits[pos++] - '0');
	}
	if (f[0] < 1601 || f[0] > 9999 || f[1] < 1 || f[1] > 12 || f[2] < 1 || f[2] > pim_days_in_month(f[0], f[1]) ||
		f[3] > 23 || f[4] > 59 || f[5] > 60)
		return 0;
	memset(out, 0, sizeof(*out));
	out->year = f[0];
	out->month = f[1];
	out->day = f[2];
	out->hour = f[3];
	out->minute = f[4];
	out->second = f[5] > 59 ? 59 : f[5];
	if (utc)
		*utc = z;
	return (int)n;
}

/* A date-valued line as "YYYYMMDD" (malloc'd), NULL when absent or unreadable. */
static char *comp_date(enc_t *e, const comp_t *c, const char *name, bool report)
{
	pim_line_t *l = comp_line(c, name, 0);
	if (!l)
		return NULL;
	l->used = true;
	pim_civil_t d;
	if (!parse_stamp(l->value, &d, NULL)) {
		if (report)
			enc_note(e, "warning: %s value \"%s\" is not a date; ignored", name, l->value);
		return NULL;
	}
	char *s = malloc(9);
	if (s)
		snprintf(s, 9, "%04u%02u%02u", (unsigned)d.year % 10000u, (unsigned)d.month % 100u, (unsigned)d.day % 100u);
	return s;
}

static uint64_t date_string_filetime(const char *yyyymmdd)
{
	pim_civil_t d;
	parse_stamp(yyyymmdd, &d, NULL);
	return PIM_SECONDS_TO_FILETIME(pim_civil_to_seconds(d.year, d.month, d.day, 0, 0, 0));
}

/* Lines of the new text that no mapping consumed and that the previous text
 * does not also carry: they cannot be stored on the device. */
static void report_unconsumed(enc_t *e, const comp_t *now, const comp_t *old, const char *const *ignore)
{
	int depth = now->t->lines[now->first].depth;
	for (size_t i = now->first + 1; i < now->last; i++) {
		const pim_line_t *l = &now->t->lines[i];
		if (l->depth != depth || l->used)
			continue;
		bool skip = false;
		for (const char *const *g = ignore; *g && !skip; g++)
			skip = strcmp(*g, l->name) == 0;
		if (skip)
			continue;
		bool in_old = false;
		if (old->t)
			for (size_t k = old->first + 1; k < old->last && !in_old; k++) {
				const pim_line_t *o = &old->t->lines[k];
				in_old = strcmp(o->name, l->name) == 0 && strcmp(o->params, l->params) == 0 &&
					strcmp(o->value, l->value) == 0;
			}
		if (!in_old)
			enc_note(e, "warning: %s%s has no device field; it is not written to the device", l->name, l->params);
	}
}

/* ---------------- contact ---------------- */

enum {
	CF_FULL, CF_LAST, CF_FIRST, CF_MIDDLE, CF_PREFIX, CF_SUFFIX, CF_COMPANY, CF_DEPARTMENT, CF_TITLE, CF_OFFICE,
	CF_WORK_TEL, CF_WORK2_TEL, CF_HOME_TEL, CF_HOME2_TEL, CF_MOBILE, CF_WORK_FAX, CF_HOME_FAX, CF_PAGER, CF_CAR,
	CF_RADIO, CF_ASSISTANT_TEL, CF_EMAIL, CF_EMAIL2, CF_EMAIL3,
	CF_HOME_ADR, CF_WORK_ADR = CF_HOME_ADR + 5, CF_OTHER_ADR = CF_WORK_ADR + 5,
	CF_URL = CF_OTHER_ADR + 5, CF_CATEGORIES, CF_SPOUSE, CF_ASSISTANT, CF_CHILDREN,
	CF_BIRTHDAY, CF_ANNIVERSARY, CF_NOTE, CF_COUNT
};

static const uint16_t contact_field_id[CF_COUNT] = {
	[CF_FULL] = 0x4013, [CF_LAST] = 0x3a11, [CF_FIRST] = 0x3a06, [CF_MIDDLE] = 0x4024, [CF_PREFIX] = 0x4023,
	[CF_SUFFIX] = 0x3a05, [CF_COMPANY] = 0x3a16, [CF_DEPARTMENT] = 0x3a18, [CF_TITLE] = 0x3a17, [CF_OFFICE] = 0x3a19,
	[CF_WORK_TEL] = 0x3a08, [CF_WORK2_TEL] = 0x4007, [CF_HOME_TEL] = 0x3a09, [CF_HOME2_TEL] = 0x3a2f,
	[CF_MOBILE] = 0x3a1c, [CF_WORK_FAX] = 0x3a24, [CF_HOME_FAX] = 0x3a25, [CF_PAGER] = 0x4009, [CF_CAR] = 0x3a1e,
	[CF_RADIO] = 0x3a1d, [CF_ASSISTANT_TEL] = 0x4004, [CF_EMAIL] = 0x4083, [CF_EMAIL2] = 0x4093, [CF_EMAIL3] = 0x40a3,
	[CF_HOME_ADR] = 0x4040, 0x4041, 0x4042, 0x4043, 0x4044,
	[CF_WORK_ADR] = 0x4045, 0x4046, 0x4047, 0x4048, 0x4049,
	[CF_OTHER_ADR] = 0x404a, 0x404b, 0x404c, 0x404d, 0x404e,
	[CF_URL] = 0x4008, [CF_CATEGORIES] = 0x4005, [CF_SPOUSE] = 0x400a, [CF_ASSISTANT] = 0x4002, [CF_CHILDREN] = 0x4006,
	[CF_BIRTHDAY] = 0x4001, [CF_ANNIVERSARY] = 0x4003, [CF_NOTE] = 0x0017,
};

static bool prev_has_value(const pim_record_t *prev, uint16_t id)
{
	if (!prev)
		return false;
	for (size_t i = 0; i < prev->count; i++)
		if (prev->props[i].id == id && !prop_is_blank(&prev->props[i]))
			return true;
	return false;
}

/* The decoder prints a group's occupied slots in table order, so the k-th
 * value in a text belongs to the k-th OCCUPIED slot of the previous record;
 * values beyond those go to the free slots, in order. */
static void slot_order(const pim_record_t *prev, const int *slots, int n, int *order)
{
	int k = 0;
	for (int i = 0; i < n; i++)
		if (prev_has_value(prev, contact_field_id[slots[i]]))
			order[k++] = slots[i];
	for (int i = 0; i < n; i++)
		if (!prev_has_value(prev, contact_field_id[slots[i]]))
			order[k++] = slots[i];
}

static void put_field(char **v, int field, char *value)
{
	if (value && !*value) {
		free(value);
		value = NULL;
	}
	free(v[field]);
	v[field] = value;
}

static void contact_extract(enc_t *e, const comp_t *c, char **v, bool report)
{
	memset(v, 0, CF_COUNT * sizeof(*v));
	if (!c->t)
		return;
	put_field(v, CF_FULL, comp_text(c, "FN"));
	put_field(v, CF_TITLE, comp_text(c, "TITLE"));
	put_field(v, CF_OFFICE, comp_text(c, "X-SYNCD-OFFICE"));
	put_field(v, CF_URL, comp_text(c, "URL"));
	put_field(v, CF_SPOUSE, comp_text(c, "X-SPOUSE"));
	put_field(v, CF_ASSISTANT, comp_text(c, "X-ASSISTANT"));
	put_field(v, CF_CHILDREN, comp_text(c, "X-SYNCD-CHILDREN"));
	put_field(v, CF_CATEGORIES, comp_categories(c));
	put_field(v, CF_BIRTHDAY, comp_date(e, c, "BDAY", report));
	put_field(v, CF_ANNIVERSARY, comp_date(e, c, "X-ANNIVERSARY", report));
	put_field(v, CF_NOTE, comp_text(c, "NOTE"));

	pim_line_t *l = comp_line(c, "N", 0);
	if (l) {
		l->used = true;
		static const int map[5] = { CF_LAST, CF_FIRST, CF_MIDDLE, CF_PREFIX, CF_SUFFIX };
		size_t n;
		char **parts = pim_text_split(l->value, ';', &n);
		for (size_t i = 0; parts && i < n; i++) {
			if (i < 5) {
				put_field(v, map[i], parts[i]);
				parts[i] = NULL;
			}
		}
		pim_text_free_parts(parts, n);
	}
	l = comp_line(c, "ORG", 0);
	if (l) {
		l->used = true;
		size_t n;
		char **parts = pim_text_split(l->value, ';', &n);
		for (size_t i = 0; parts && i < n; i++) {
			if (i < 2) {
				put_field(v, i == 0 ? CF_COMPANY : CF_DEPARTMENT, parts[i]);
				parts[i] = NULL;
			} else if (parts[i][0] && report) {
				enc_note(e, "warning: ORG has more than a company and a department; \"%s\" is not written to the device",
					parts[i]);
			}
		}
		pim_text_free_parts(parts, n);
	}

	/* telephones */
	static const int work_slots[2] = { CF_WORK_TEL, CF_WORK2_TEL }, home_slots[2] = { CF_HOME_TEL, CF_HOME2_TEL };
	int work_order[2], home_order[2], work_used = 0, home_used = 0;
	slot_order(e->prev, work_slots, 2, work_order);
	slot_order(e->prev, home_slots, 2, home_order);
	for (size_t i = 0; (l = comp_line(c, "TEL", i)) != NULL; i++) {
		l->used = true;
		const char *p = l->params;
		int field = -1;
		bool fax = pim_param_has(p, "TYPE", "FAX"), home = pim_param_has(p, "TYPE", "HOME");
		if (fax)
			field = home ? CF_HOME_FAX : CF_WORK_FAX;
		else if (pim_param_has(p, "TYPE", "CELL"))
			field = CF_MOBILE;
		else if (pim_param_has(p, "TYPE", "PAGER"))
			field = CF_PAGER;
		else if (pim_param_has(p, "TYPE", "CAR"))
			field = CF_CAR;
		else if (pim_param_has(p, "TYPE", "X-RADIO"))
			field = CF_RADIO;
		else if (pim_param_has(p, "TYPE", "X-ASSISTANT"))
			field = CF_ASSISTANT_TEL;
		else if (home)
			field = home_used < 2 ? home_order[home_used++] : -1;
		else
			field = work_used < 2 ? work_order[work_used++] : -1; /* WORK, or no type at all */
		char *value = pim_text_unescape(l->value);
		if (field < 0 || v[field]) {
			if (report && value && *value)
				enc_note(e, "warning: no free device field for TEL%s \"%s\"; it is not written to the device", p, value);
			free(value);
			continue;
		}
		put_field(v, field, value);
	}

	/* e-mail */
	static const int mail_slots[3] = { CF_EMAIL, CF_EMAIL2, CF_EMAIL3 };
	int mail_order[3], mail_used = 0;
	slot_order(e->prev, mail_slots, 3, mail_order);
	for (size_t i = 0; (l = comp_line(c, "EMAIL", i)) != NULL; i++) {
		l->used = true;
		char *value = pim_text_unescape(l->value);
		if (mail_used == 3) {
			if (report && value && *value)
				enc_note(e, "warning: the device holds three e-mail addresses; \"%s\" is not written to the device", value);
			free(value);
			continue;
		}
		put_field(v, mail_order[mail_used++], value);
	}

	/* addresses: pobox; extended; street; locality; region; postal code; country */
	bool adr_seen[3] = { false, false, false };
	for (size_t i = 0; (l = comp_line(c, "ADR", i)) != NULL; i++) {
		l->used = true;
		int which = pim_param_has(l->params, "TYPE", "HOME") ? 0 : pim_param_has(l->params, "TYPE", "WORK") ? 1 : 2;
		static const int base[3] = { CF_HOME_ADR, CF_WORK_ADR, CF_OTHER_ADR };
		if (adr_seen[which]) {
			if (report)
				enc_note(e, "warning: a second ADR%s; the device holds one address of each kind, it is not written", l->params);
			continue;
		}
		adr_seen[which] = true;
		size_t n;
		char **parts = pim_text_split(l->value, ';', &n);
		for (size_t k = 0; parts && k < n; k++) {
			if (k >= 2 && k < 7) {
				put_field(v, base[which] + (int)k - 2, parts[k]);
				parts[k] = NULL;
			} else if (parts[k][0] && report) {
				enc_note(e, "warning: ADR%s %s \"%s\" has no device field; it is not written to the device", l->params,
					k == 0 ? "post office box" : k == 1 ? "extended address" : "extra component", parts[k]);
			}
		}
		pim_text_free_parts(parts, n);
	}
}

static void encode_contact(enc_t *e, const comp_t *now, const comp_t *old)
{
	char *nv[CF_COUNT], *ov[CF_COUNT];
	contact_extract(e, old, ov, false);
	contact_extract(e, now, nv, true);
	for (int i = 0; i < CF_COUNT; i++) {
		if (same(ov[i], nv[i]))
			continue;
		uint16_t id = contact_field_id[i];
		if (i == CF_BIRTHDAY || i == CF_ANNIVERSARY) {
			if (nv[i])
				enc_filetime(e, id, date_string_filetime(nv[i]));
			else
				enc_clear(e, id, PIM_VT_FILETIME);
		} else if (i == CF_NOTE) {
			enc_notes(e, id, nv[i]);
		} else {
			enc_string(e, id, nv[i]);
		}
	}
	for (int i = 0; i < CF_COUNT; i++) {
		free(nv[i]);
		free(ov[i]);
	}
	static const char *const ignore[] = { "VERSION", "PRODID", "UID", "REV", "BEGIN", "END", NULL };
	report_unconsumed(e, now, old, ignore);
}

/* ---------------- shared by events and tasks ---------------- */

/* CLASS -> sensitivity "0"/"1", or NULL. */
static char *comp_class(const comp_t *c)
{
	char *s = comp_text(c, "CLASS");
	if (!s)
		return NULL;
	char *r = strdup(strcasecmp(s, "PUBLIC") == 0 ? "0" : "1"); /* PRIVATE and CONFIDENTIAL */
	free(s);
	return r;
}

/* "-PT15M" -> minutes before (>= 0). False when not a duration or after the event. */
static bool parse_lead(const char *v, int32_t *minutes)
{
	bool neg = false;
	const char *p = v;
	if (*p == '-') {
		neg = true;
		p++;
	} else if (*p == '+') {
		p++;
	}
	if (*p != 'P' && *p != 'p')
		return false;
	p++;
	long long total = 0;
	bool any = false;
	while (*p) {
		if (*p == 'T' || *p == 't') {
			p++;
			continue;
		}
		if (!isdigit((unsigned char)*p))
			return false;
		long long n = 0;
		while (isdigit((unsigned char)*p)) {
			n = n * 10 + (*p++ - '0');
			if (n > 100000000)
				return false;
		}
		switch (toupper((unsigned char)*p)) {
		case 'W': total += n * 10080; break;
		case 'D': total += n * 1440; break;
		case 'H': total += n * 60; break;
		case 'M': total += n; break;
		case 'S': total += n / 60; break;
		default: return false;
		}
		p++;
		any = true;
	}
	if (!any || (total && !neg) || total > 0x7fffffff)
		return false;
	*minutes = (int32_t)total;
	return true;
}

/* The first VALARM's lead time as a decimal string ("15"), or NULL for no usable alarm. */
static char *comp_alarm(enc_t *e, const comp_t *c, bool related_end, bool report)
{
	if (!c->t)
		return NULL;
	size_t af, al;
	if (!pim_text_component(c->t, c->first + 1, c->last, "VALARM", 0, &af, &al))
		return NULL;
	pim_line_t *trig = pim_text_line(c->t, af, al, "TRIGGER", 0);
	int32_t minutes;
	if (!trig)
		return NULL;
	char *vt = pim_param_value(trig->params, "VALUE");
	bool absolute = vt && strcmp(vt, "DATE-TIME") == 0;
	free(vt);
	bool end = pim_param_has(trig->params, "RELATED", "END");
	if (absolute || !parse_lead(trig->value, &minutes) || end != related_end) {
		if (report)
			enc_note(e,
				"warning: the alarm (TRIGGER%s:%s) is not a lead time before the %s; the device cannot hold it, no reminder is written",
				trig->params, trig->value, related_end ? "due date" : "start");
		return NULL;
	}
	char *s = malloc(16);
	if (s)
		snprintf(s, 16, "%d", minutes);
	return s;
}

/* [LIBRRA] reminder enable + minutes; options and sound only as defaults. */
static void edit_alarm(enc_t *e, const char *minutes)
{
	enc_int(e, 0x4503, PIM_VT_I2, minutes ? 1 : 0);
	if (minutes)
		enc_int(e, 0x4501, PIM_VT_I4, atoi(minutes));
	else {
		edit_t *ed = enc_int(e, 0x4501, PIM_VT_I4, 0);
		if (ed)
			ed->only_if_absent = true;
	}
	edit_t *opt = enc_int(e, 0x450a, PIM_VT_I4, 13); /* LED | dialog | sound */
	if (opt)
		opt->only_if_absent = true;
	edit_t *snd = enc_new(e, 0x4509, PIM_VT_LPWSTR);
	if (snd) {
		snd->only_if_absent = true;
		if (!(snd->str = strdup("Alarm1.wav")))
			e->oom = true;
	}
}

static void add_default_int(enc_t *e, uint16_t id, uint16_t type, int32_t v)
{
	edit_t *ed = enc_int(e, id, type, v);
	if (ed)
		ed->only_if_absent = true;
}

/* ---------------- appointment ---------------- */

/* VTIMEZONE with one STANDARD and at most one DAYLIGHT observance, each a
 * yearly "n-th weekday of a month" rule (or no rule): the Win32 form. */
static bool tz_from_vtimezone(const pim_text_t *t, const char *tzid, pim_tz_t *out)
{
	size_t zf, zl;
	for (size_t n = 0; pim_text_component(t, 0, t->count, "VTIMEZONE", n, &zf, &zl); n++) {
		pim_line_t *id = pim_text_line(t, zf, zl, "TZID", 0);
		if (!id || strcasecmp(id->value, tzid) != 0)
			continue;
		memset(out, 0, sizeof(*out));
		snprintf(out->standard_name, sizeof(out->standard_name), "%.30s", id->value);
		int std_off = 0;
		bool have_std = false;
		for (int pass = 0; pass < 2; pass++) {
			size_t of, ol;
			if (!pim_text_component(t, zf + 1, zl, pass ? "DAYLIGHT" : "STANDARD", 0, &of, &ol))
				continue;
			pim_line_t *to = pim_text_line(t, of, ol, "TZOFFSETTO", 0);
			pim_line_t *start = pim_text_line(t, of, ol, "DTSTART", 0);
			pim_line_t *rule = pim_text_line(t, of, ol, "RRULE", 0);
			if (!to || strlen(to->value) < 5 || (to->value[0] != '+' && to->value[0] != '-'))
				return false;
			int off = ((to->value[1] - '0') * 10 + (to->value[2] - '0')) * 60 + (to->value[3] - '0') * 10 + (to->value[4] - '0');
			if (to->value[0] == '-')
				off = -off;
			pim_civil_t at;
			memset(&at, 0, sizeof(at));
			if (start && !parse_stamp(start->value, &at, NULL))
				return false;
			int month = 0, week = 0, dow = 0;
			if (rule) {
				const char *bm = strstr(rule->value, "BYMONTH="), *bd = strstr(rule->value, "BYDAY=");
				if (!strstr(rule->value, "FREQ=YEARLY") || !bm || !bd)
					return false;
				month = atoi(bm + 8);
				bd += 6;
				int sign = 1;
				if (*bd == '-') {
					sign = -1;
					bd++;
				} else if (*bd == '+') {
					bd++;
				}
				int nth = atoi(bd);
				while (isdigit((unsigned char)*bd))
					bd++;
				static const char days[7][3] = { "SU", "MO", "TU", "WE", "TH", "FR", "SA" };
				dow = -1;
				for (int d = 0; d < 7; d++)
					if (strncasecmp(bd, days[d], 2) == 0)
						dow = d;
				if (dow < 0 || month < 1 || month > 12 || nth < 1 || nth > 5 || (sign < 0 && nth != 1))
					return false;
				week = sign < 0 ? 5 : nth; /* Win32: 5 = last */
			}
			pim_tz_rule_t r = { .month = month, .weekday = dow, .week = week, .hour = at.hour, .minute = at.minute };
			if (pass == 0) {
				std_off = off;
				have_std = true;
				out->bias = -off;
				out->standard = r;
			} else {
				if (!have_std || !rule || !out->standard.month)
					return false;
				out->daylight_bias = std_off - off;
				out->daylight = r;
				out->has_dst = true;
			}
		}
		if (have_std && !out->has_dst)
			memset(&out->standard, 0, sizeof(out->standard));
		return have_std;
	}
	return false;
}

/* A DTSTART/DTEND line -> seconds since 1601 UTC (timed) or the civil date (all day). */
static bool event_time(enc_t *e, const pim_text_t *t, const pim_line_t *l, bool *is_date, int64_t *utc, pim_civil_t *civil)
{
	bool z = false;
	int n = parse_stamp(l->value, civil, &z);
	if (!n) {
		enc_note(e, "warning: %s value \"%s\" is not a date or date-time", l->name, l->value);
		e->bad_text = true;
		return false;
	}
	*is_date = n == 8;
	int64_t wall = pim_civil_to_seconds(civil->year, civil->month, civil->day, civil->hour, civil->minute, civil->second);
	if (*is_date || z) {
		*utc = wall;
		return true;
	}
	const pim_tz_t *tz = e->opt->tz;
	char *tzid = pim_param_value(l->params_raw, "TZID");
	if (tzid) {
		char device_id[96] = "";
		if (tz)
			pim_tz_id(tz, device_id, sizeof(device_id));
		pim_tz_t other;
		if (tz && strcasecmp(tzid, device_id) == 0) {
			*utc = pim_tz_local_to_utc(tz, wall);
		} else if (pim_zone_local_to_utc(tzid, wall, utc)) {
			/* a named (IANA) zone: the host's zone database knows its whole history */
		} else if (tz_from_vtimezone(t, tzid, &other)) {
			*utc = pim_tz_local_to_utc(&other, wall);
		} else {
			enc_note(e,
				"warning: %s uses time zone \"%s\", which is not the device zone, not in the host zone database, and not described by a VTIMEZONE this encoder can read; refusing to guess the time",
				l->name, tzid);
			e->unsupported = true;
			free(tzid);
			return false;
		}
		free(tzid);
		return true;
	}
	if (tz) {
		*utc = pim_tz_local_to_utc(tz, wall); /* floating time = device wall clock */
	} else {
		enc_note(e, "warning: %s is a floating time and the device time zone is unknown; written as if it were UTC", l->name);
		*utc = wall;
	}
	return true;
}

/* Everything that decides WHEN the event happens, as one comparable string. */
static char *event_timing(const comp_t *c, bool *recurring)
{
	*recurring = false;
	if (!c->t)
		return NULL;
	pim_buf_t b;
	pim_buf_init(&b);
	static const char *const names[] = { "DTSTART", "DTEND", "DURATION", "RRULE", "EXDATE", "RDATE", "EXRULE", NULL };
	for (const char *const *n = names; *n; n++) {
		pim_line_t *l;
		for (size_t i = 0; (l = comp_line(c, *n, i)) != NULL; i++) {
			l->used = true;
			pim_buf_printf(&b, "%s%s:%s\n", l->name, l->params, l->value);
			if (n - names >= 3)
				*recurring = true;
		}
	}
	/* other VEVENTs of the same calendar (overrides of single occurrences) */
	size_t f, l2;
	for (size_t n = 0; pim_text_component(c->t, 0, c->t->count, "VEVENT", n, &f, &l2); n++) {
		if (f == c->first)
			continue;
		*recurring = true;
		for (size_t i = f; i <= l2; i++) {
			const pim_line_t *l = &c->t->lines[i];
			if (strcmp(l->name, "DTSTAMP") == 0 || strcmp(l->name, "UID") == 0)
				continue;
			pim_buf_printf(&b, "%s%s:%s\n", l->name, l->params, l->value);
		}
	}
	return pim_buf_steal(&b, NULL);
}

static char *event_busy(enc_t *e, const comp_t *c, bool report)
{
	char *ms = comp_text(c, "X-MICROSOFT-CDO-BUSYSTATUS");
	char *transp = comp_text(c, "TRANSP");
	const char *r = NULL;
	if (ms) {
		if (strcasecmp(ms, "FREE") == 0)
			r = "0";
		else if (strcasecmp(ms, "TENTATIVE") == 0)
			r = "1";
		else if (strcasecmp(ms, "BUSY") == 0)
			r = "2";
		else if (strcasecmp(ms, "OOF") == 0)
			r = "3";
		else if (report)
			enc_note(e, "warning: X-MICROSOFT-CDO-BUSYSTATUS \"%s\" is not FREE, TENTATIVE, BUSY or OOF; ignored", ms);
	}
	/* TRANSP wins when it contradicts the Microsoft property (a client that
	 * only knows TRANSP edited the event). */
	if (transp) {
		bool free_time = strcasecmp(transp, "TRANSPARENT") == 0;
		if (!r || (free_time != (strcmp(r, "0") == 0)))
			r = free_time ? "0" : "2";
	}
	char *out = r ? strdup(r) : NULL;
	free(ms);
	free(transp);
	return out;
}

static void encode_appointment(enc_t *e, const comp_t *now, const comp_t *old)
{
	bool is_new = !old->t;
	char *os, *ns;

#define STRING_FIELD(NAME, ID) \
	os = comp_text(old, NAME); \
	ns = comp_text(now, NAME); \
	if (!same(os, ns)) \
		enc_string(e, ID, ns); \
	free(os); \
	free(ns);

	STRING_FIELD("SUMMARY", 0x0037)
	STRING_FIELD("LOCATION", 0x4208)

	os = comp_text(old, "DESCRIPTION");
	ns = comp_text(now, "DESCRIPTION");
	if (!same(os, ns))
		enc_notes(e, 0x0017, ns);
	free(os);
	free(ns);

	os = comp_categories(old);
	ns = comp_categories(now);
	if (!same(os, ns))
		enc_string(e, 0x4005, ns);
	free(os);
	free(ns);

	os = comp_class(old);
	ns = comp_class(now);
	if (!ns && is_new)
		ns = strdup("0");
	if (ns && !same(os, ns))
		enc_int(e, 0x0004, PIM_VT_I2, atoi(ns));
	free(os);
	free(ns);

	os = event_busy(e, old, false);
	ns = event_busy(e, now, true);
	if (!ns && is_new)
		ns = strdup("2");
	if (ns && !same(os, ns))
		enc_int(e, 0x000f, PIM_VT_I2, atoi(ns));
	free(os);
	free(ns);

	os = comp_alarm(e, old, false, false);
	ns = comp_alarm(e, now, false, true);
	if (!same(os, ns) || is_new)
		edit_alarm(e, ns);
	free(os);
	free(ns);

	bool old_rec, new_rec;
	os = event_timing(old, &old_rec);
	ns = event_timing(now, &new_rec);
	if (is_new && !comp_line(now, "DTSTART", 0)) {
		enc_note(e, "warning: the event has no DTSTART");
		e->bad_text = true;
	} else if (!same(os, ns)) {
		pim_line_t *start = comp_line(now, "DTSTART", 0), *end = comp_line(now, "DTEND", 0);
		pim_line_t *dur = comp_line(now, "DURATION", 0);
		if (old_rec || new_rec) {
			enc_note(e,
				"warning: the event's recurrence or the time of a recurring event differs from the device record; writing recurrence is not supported yet, nothing was encoded");
			e->unsupported = true;
		} else if (!start) {
			enc_note(e, "warning: the event has no DTSTART");
			e->bad_text = true;
		} else {
			bool date_s = false, date_e = false;
			int64_t s_utc = 0, e_utc = 0;
			pim_civil_t cs, ce;
			bool ok = event_time(e, now->t, start, &date_s, &s_utc, &cs);
			bool have_end = false;
			if (ok && end) {
				ok = event_time(e, now->t, end, &date_e, &e_utc, &ce);
				have_end = ok;
				if (ok && date_e != date_s) {
					enc_note(e, "warning: DTSTART and DTEND are not both dates or both date-times");
					e->bad_text = true;
					ok = false;
				}
			} else if (ok && dur) {
				int32_t minutes;
				/* a positive duration: reuse the lead-time parser on its negation */
				char neg[64];
				snprintf(neg, sizeof(neg), "-%.60s", dur->value[0] == '+' ? dur->value + 1 : dur->value);
				if (parse_lead(neg, &minutes)) {
					e_utc = s_utc + (int64_t)minutes * 60;
					have_end = true;
				} else {
					enc_note(e, "warning: DURATION \"%s\" is not understood; the event is written without a length", dur->value);
				}
			}
			if (ok && have_end && e_utc < s_utc) {
				enc_note(e, "warning: the event ends before it starts");
				e->bad_text = true;
				ok = false;
			}
			if (ok && date_s) {
				/* [UNVERIFIED] device-local midnight when the zone is known, else midnight UTC */
				const pim_tz_t *tz = e->opt->tz;
				int64_t stored = tz ? pim_tz_local_to_utc(tz, s_utc) : s_utc;
				int64_t days = have_end ? (e_utc - s_utc) / 86400 : 1;
				if (days < 1)
					days = 1;
				enc_filetime(e, 0x420d, PIM_SECONDS_TO_FILETIME(stored));
				enc_int(e, 0x4213, PIM_VT_I4, (int32_t)((days - 1) * 1440 + 1)); /* [LIBRRA] */
				enc_int(e, 0x4215, PIM_VT_I4, 1);
			} else if (ok) {
				const pim_tz_t *tz = e->opt->tz;
				int64_t stored = s_utc;
				if (e->opt->timed_start_clock == PIM_START_CLOCK_DEVICE_LOCAL) {
					if (tz)
						stored = s_utc + (int64_t)pim_tz_offset_at_utc(tz, s_utc) * 60;
					else
						enc_note(e,
							"warning: device-local start was requested but the device time zone is unknown; the start was written as UTC");
				}
				enc_filetime(e, 0x420d, PIM_SECONDS_TO_FILETIME(stored));
				enc_int(e, 0x4213, PIM_VT_I4, have_end ? (int32_t)((e_utc - s_utc) / 60) : 0);
				enc_int(e, 0x4215, PIM_VT_I4, 2);
				if (!have_end)
					enc_note(e, "note: the event has no DTEND or DURATION; written with a length of 0 minutes");
			}
		}
	}
	free(os);
	free(ns);

	if (is_new) {
		add_default_int(e, 0x4223, PIM_VT_I2, 0); /* [LIBRRA] occurrence: once */
		add_default_int(e, 0x0002, PIM_VT_I4, 0); /* [LIBRRA] "the calendar application on my HP 620LX just hangs without this" */
	}
	static const char *const ignore[] = { "UID", "DTSTAMP", "CREATED", "LAST-MODIFIED", "SEQUENCE", "BEGIN", "END",
		"STATUS", NULL };
	report_unconsumed(e, now, old, ignore);
}

/* ---------------- task ---------------- */

static char *task_importance(enc_t *e, const comp_t *c, bool report)
{
	char *p = comp_text(c, "PRIORITY");
	if (!p)
		return NULL;
	int v = atoi(p);
	const char *r = NULL;
	if (v >= 1 && v <= 4)
		r = "1"; /* high */
	else if (v == 0 || v == 5)
		r = "2";
	else if (v >= 6 && v <= 9)
		r = "3";
	else if (report)
		enc_note(e, "warning: PRIORITY \"%s\" is not 0..9; ignored", p);
	free(p);
	return r ? strdup(r) : NULL;
}

static void encode_task(enc_t *e, const comp_t *now, const comp_t *old)
{
	bool is_new = !old->t;
	char *os, *ns;

	STRING_FIELD("SUMMARY", 0x0037)

	os = comp_text(old, "DESCRIPTION");
	ns = comp_text(now, "DESCRIPTION");
	if (!same(os, ns))
		enc_notes(e, 0x0017, ns);
	free(os);
	free(ns);

	os = comp_categories(old);
	ns = comp_categories(now);
	if (!same(os, ns))
		enc_string(e, 0x4005, ns);
	free(os);
	free(ns);

	os = comp_class(old);
	ns = comp_class(now);
	if (!ns && is_new)
		ns = strdup("0");
	if (ns && !same(os, ns))
		enc_int(e, 0x0004, PIM_VT_I2, atoi(ns));
	free(os);
	free(ns);

	os = task_importance(e, old, false);
	ns = task_importance(e, now, true);
	if (!ns && is_new)
		ns = strdup("2");
	if (ns && !same(os, ns))
		enc_int(e, 0x0026, PIM_VT_I4, atoi(ns));
	free(os);
	free(ns);

	/* dates: a missing date is the "no date" FILETIME, not an empty property [LIBRRA] */
	static const struct {
		const char *name;
		uint16_t id;
	} dates[2] = { { "DTSTART", 0x4104 }, { "DUE", 0x4105 } };
	for (int i = 0; i < 2; i++) {
		os = comp_date(e, old, dates[i].name, false);
		ns = comp_date(e, now, dates[i].name, true);
		if (!same(os, ns) || (is_new && !ns))
			enc_filetime(e, dates[i].id, ns ? date_string_filetime(ns) : PIM_FILETIME_NONE);
		free(os);
		free(ns);
	}

	/* completion: the I2 0x410f is the flag, the FILETIME 0x410f the date */
	char *ost = comp_text(old, "STATUS"), *nst = comp_text(now, "STATUS");
	bool old_done = ost && strcasecmp(ost, "COMPLETED") == 0, new_done = nst && strcasecmp(nst, "COMPLETED") == 0;
	pim_line_t *pc = comp_line(now, "PERCENT-COMPLETE", 0);
	if (pc) {
		pc->used = true;
		if (!nst && atoi(pc->value) >= 100)
			new_done = true;
	}
	if (nst && !new_done && strcasecmp(nst, "NEEDS-ACTION") != 0)
		enc_note(e, "note: STATUS:%s has no device form; the task is written as not completed", nst);
	free(ost);
	free(nst);
	if (old_done != new_done || is_new)
		enc_int(e, 0x410f, PIM_VT_I2, new_done ? 1 : 0);
	os = comp_date(e, old, "COMPLETED", false);
	ns = comp_date(e, now, "COMPLETED", true);
	if (new_done && ns && !same(os, ns))
		enc_filetime(e, 0x410f, date_string_filetime(ns));
	else if (new_done && !ns && !os && !prev_has_value(e->prev, 0x410f))
		enc_note(e, "note: the task is completed but the text has no COMPLETED date; no completion date was written");
	free(os);
	free(ns);

	os = comp_alarm(e, old, true, false);
	ns = comp_alarm(e, now, true, true);
	if (!same(os, ns) || is_new)
		edit_alarm(e, ns);
	free(os);
	free(ns);

	if (is_new) {
		/* [LIBRRA] rra_task_from_vtodo always adds these */
		add_default_int(e, 0x0002, PIM_VT_I4, 0);
		add_default_int(e, 0x0003, PIM_VT_I2, 0);
		add_default_int(e, 0x0005, PIM_VT_I2, 0);
		add_default_int(e, 0x4126, PIM_VT_I2, 0);
	}
	static const char *const ignore[] = { "UID", "DTSTAMP", "CREATED", "LAST-MODIFIED", "SEQUENCE", "BEGIN", "END", NULL };
	report_unconsumed(e, now, old, ignore);
}

/* ---------------- entry point ---------------- */

void pim_encoded_free(pim_encoded_t *out)
{
	if (!out)
		return;
	free(out->payload);
	free(out->notes);
	out->payload = NULL;
	out->notes = NULL;
	out->len = 0;
}

static unsigned count_warnings(const char *notes)
{
	unsigned n = 0;
	for (const char *p = notes; p && *p;) {
		if (strncmp(p, "warning:", 8) == 0)
			n++;
		p = strchr(p, '\n');
		if (p)
			p++;
	}
	return n;
}

/* The component an encoder works on: the VCARD, the first VEVENT that is not
 * an override (no RECURRENCE-ID), or the first VTODO. */
static bool find_component(const pim_text_t *t, pim_kind_t kind, comp_t *c)
{
	const char *name = kind == PIM_KIND_CONTACT ? "VCARD" : kind == PIM_KIND_APPOINTMENT ? "VEVENT" : "VTODO";
	for (size_t n = 0; pim_text_component(t, 0, t->count, name, n, &c->first, &c->last); n++) {
		if (kind == PIM_KIND_APPOINTMENT && pim_text_line(t, c->first, c->last, "RECURRENCE-ID", 0))
			continue;
		c->t = t;
		return true;
	}
	return false;
}

pim_status_t pim_encode(pim_kind_t kind, const char *text, size_t text_len, const uint8_t *prev, size_t prev_len,
	const pim_encode_options_t *options, pim_encoded_t *out)
{
	static const pim_encode_options_t no_options = { 0 };
	if (!out)
		return PIM_ERR_ARG;
	memset(out, 0, sizeof(*out));
	out->state = PIM_DECODE_FAILED;
	if (!text || (prev_len && !prev) ||
		(kind != PIM_KIND_CONTACT && kind != PIM_KIND_APPOINTMENT && kind != PIM_KIND_TASK))
		return PIM_ERR_ARG;
	if (!options)
		options = &no_options;

	enc_t e;
	memset(&e, 0, sizeof(e));
	e.opt = options;
	pim_text_t now_text = { 0 }, old_text = { 0 };
	pim_record_t prev_rec;
	pim_decoded_t prev_dec;
	bool have_prev = prev && prev_len, prev_parsed = false, prev_decoded = false;
	comp_t now = { 0 }, old = { 0 };
	pim_status_t st;
	char err[160];

	st = pim_text_parse(text, text_len, &now_text, err, sizeof(err));
	if (st == PIM_ERR_PARSE)
		enc_note(&e, "warning: the text cannot be read: %s", err);
	if (st == PIM_OK && !find_component(&now_text, kind, &now)) {
		enc_note(&e, "warning: the text has no %s", kind == PIM_KIND_CONTACT ? "VCARD" : kind == PIM_KIND_APPOINTMENT ?
			"VEVENT" : "VTODO");
		st = PIM_ERR_PARSE;
	}
	if (st == PIM_OK && have_prev) {
		st = pim_record_parse(prev, prev_len, &prev_rec);
		prev_parsed = st != PIM_ERR_NOMEM;
		if (st == PIM_ERR_PARSE || (st == PIM_OK && (prev_rec.count == 0 || prev_rec.trailing))) {
			enc_note(&e, "warning: the previous device payload is not a clean property stream; refusing to build on it");
			st = PIM_ERR_PARSE;
		}
		if (st == PIM_OK) {
			e.prev = &prev_rec;
			pim_decode_options_t dopt = { .uid = "previous", .tz = options->tz,
				.timed_start_clock = options->timed_start_clock };
			st = pim_decode(kind, prev, prev_len, &dopt, &prev_dec);
			prev_decoded = true;
			if (st == PIM_OK)
				st = pim_text_parse(prev_dec.text, prev_dec.text_len, &old_text, err, sizeof(err));
			if (st == PIM_OK && !find_component(&old_text, kind, &old))
				st = PIM_ERR_PARSE;
			if (st == PIM_ERR_PARSE)
				enc_note(&e, "warning: the previous device payload could not be decoded for comparison");
		}
	}

	size_t len = 0;
	uint8_t *payload = NULL;
	unsigned changed = 0;
	if (st == PIM_OK) {
		switch (kind) {
		case PIM_KIND_CONTACT: encode_contact(&e, &now, &old); break;
		case PIM_KIND_APPOINTMENT: encode_appointment(&e, &now, &old); break;
		case PIM_KIND_TASK: encode_task(&e, &now, &old); break;
		}
		if (e.oom || e.notes.oom)
			st = PIM_ERR_NOMEM;
		else if (e.bad_text)
			st = PIM_ERR_PARSE;
		else if (e.unsupported)
			st = PIM_ERR_UNSUPPORTED;
	}
	if (st == PIM_OK) {
		pim_recw_t w;
		pim_recw_init(&w);
		changed = merge(&e, prev, &w);
		if (w.count == 0) {
			enc_note(&e, "warning: the text has nothing that can be written to the device");
			pim_recw_free(&w);
			st = PIM_ERR_PARSE;
		} else {
			payload = pim_recw_finish(&w, &len);
			if (!payload)
				st = PIM_ERR_NOMEM;
		}
	}

	out->notes = pim_buf_steal(&e.notes, NULL);
	if (!out->notes)
		out->notes = strdup("");
	if (!out->notes)
		st = PIM_ERR_NOMEM;
	if (st == PIM_OK) {
		out->payload = payload;
		out->len = len;
		out->changed = changed;
		out->warnings = count_warnings(out->notes);
		out->state = out->warnings ? PIM_DECODE_PARTIAL : PIM_DECODE_OK;
	} else {
		free(payload);
		out->warnings = count_warnings(out->notes);
	}

	enc_free(&e);
	pim_text_free(&now_text);
	pim_text_free(&old_text);
	if (prev_parsed)
		pim_record_free(&prev_rec);
	if (prev_decoded)
		pim_decoded_free(&prev_dec);
	return st;
}
