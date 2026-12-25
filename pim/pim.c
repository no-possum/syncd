/* SPDX-License-Identifier: MIT */
#include "pim_internal.h"

#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

bool pim_kind_from_datastore(const char *datastore, pim_kind_t *kind)
{
	if (!datastore || !kind)
		return false;
	if (!strcasecmp(datastore, "Contact"))
		*kind = PIM_KIND_CONTACT;
	else if (!strcasecmp(datastore, "Appointment"))
		*kind = PIM_KIND_APPOINTMENT;
	else if (!strcasecmp(datastore, "Task"))
		*kind = PIM_KIND_TASK;
	else
		return false;
	return true;
}

const char *pim_kind_name(pim_kind_t kind)
{
	switch (kind) {
	case PIM_KIND_CONTACT: return "contact";
	case PIM_KIND_APPOINTMENT: return "appointment";
	case PIM_KIND_TASK: return "task";
	}
	return "?";
}

const char *pim_decode_state_str(pim_decode_state_t state)
{
	switch (state) {
	case PIM_DECODE_OK: return "ok";
	case PIM_DECODE_PARTIAL: return "partial";
	case PIM_DECODE_FAILED: return "failed";
	}
	return "?";
}

const char *pim_property_name(pim_kind_t kind, uint16_t id)
{
	switch (kind) {
	case PIM_KIND_CONTACT: return pim_contact_property_name(id);
	case PIM_KIND_APPOINTMENT: return pim_appointment_property_name(id);
	case PIM_KIND_TASK: return pim_task_property_name(id);
	}
	return NULL;
}

const char *pim_lookup_name(const pim_id_name_t *table, size_t n, uint16_t id)
{
	for (size_t i = 0; i < n; i++)
		if (table[i].id == id)
			return table[i].name;
	return NULL;
}

pim_prop_t *pim_take(pim_ctx_t *c, uint16_t id, uint16_t type)
{
	for (size_t i = 0; i < c->rec->count; i++) {
		pim_prop_t *p = &c->rec->props[i];
		if (p->id != id || p->used)
			continue;
		if (p->empty) { /* present without a value: nothing to map, nothing lost */
			p->used = true;
			continue;
		}
		if (type && p->type != type)
			continue; /* left unused: reported by pim_report_unused with its real type */
		p->used = true;
		return p;
	}
	return NULL;
}

bool pim_take_int(pim_ctx_t *c, uint16_t id, int32_t *value)
{
	static const uint16_t types[4] = { PIM_VT_I2, PIM_VT_I4, PIM_VT_UI2, PIM_VT_UI4 };
	for (size_t t = 0; t < 4; t++) {
		pim_prop_t *p = pim_take(c, id, types[t]);
		if (p) {
			*value = p->ival;
			return true;
		}
	}
	return false;
}

char *pim_take_string(pim_ctx_t *c, uint16_t id)
{
	pim_prop_t *p = pim_take(c, id, PIM_VT_LPWSTR);
	if (!p || !p->length)
		return NULL;
	pim_buf_t b;
	pim_buf_init(&b);
	if (pim_buf_add_utf16le(&b, p->data, p->length))
		pim_buf_printf(&c->notes, "warning: property 0x%04x contains an unpaired UTF-16 surrogate\n", id);
	char *s = pim_buf_steal(&b, NULL);
	if (!s)
		c->out.oom = true;
	return s;
}

/*
 * Notes (0x0017, BLOB). [From librra common_handlers.c process_propval_notes;
 * UNVERIFIED on CE 3.0.] librra treats the blob as text in the device's ANSI
 * code page, drops one trailing 0x03 (which it adds itself to make the length
 * even) and refuses Pocket Word ink notes, which start with "{\pwi".
 * Beyond librra: a blob that is plainly UTF-16LE (even length, every second
 * byte zero) is decoded as such, with a warning, rather than emitted as
 * NUL-riddled text.
 */
char *pim_take_notes(pim_ctx_t *c)
{
	pim_prop_t *p = pim_take(c, 0x0017, PIM_VT_BLOB);
	if (!p || !p->length)
		return NULL;
	if (p->length >= 5 && memcmp(p->data, "{\\pwi", 5) == 0) {
		pim_buf_printf(&c->notes,
			"warning: notes are in Pocket Word ink format (%zu bytes); not converted, kept only in the raw capture\n",
			p->length);
		return NULL;
	}
	size_t len = p->length;
	while (len && (p->data[len - 1] == 0x00 || p->data[len - 1] == 0x03))
		len--;
	if (!len)
		return NULL;
	len = p->length;
	pim_buf_t b;
	pim_buf_init(&b);
	bool wide = len >= 2 && len % 2 == 0;
	for (size_t i = 1; wide && i < len; i += 2)
		if (p->data[i])
			wide = false;
	if (wide) {
		pim_buf_add(&c->notes, "warning: notes blob looks like UTF-16LE text, not code-page text; decoded as UTF-16LE\n");
		pim_buf_add_utf16le(&b, p->data, len / 2);
	} else {
		while (len && (p->data[len - 1] == 0x00 || p->data[len - 1] == 0x03))
			len--;
		if (memchr(p->data, 0, len)) {
			pim_buf_printf(&c->notes,
				"warning: notes blob (%zu bytes) has embedded NUL bytes: not plain text; not converted, kept only in the raw capture\n",
				p->length);
			pim_buf_free(&b);
			return NULL;
		}
		if (pim_buf_add_cp1252(&b, p->data, len))
			pim_buf_add(&c->notes, "warning: notes contain bytes that are undefined in Windows-1252\n");
		for (size_t i = 0; i < len; i++)
			if (p->data[i] >= 0x80) {
				pim_buf_add(&c->notes, "note: notes contain non-ASCII bytes, read as Windows-1252 (assumed code page)\n");
				break;
			}
	}
	char *s = pim_buf_steal(&b, NULL);
	if (!s)
		c->out.oom = true;
	else if (!*s) {
		free(s);
		s = NULL;
	}
	return s;
}

void pim_emit_string(pim_ctx_t *c, uint16_t id, const char *name)
{
	char *s = pim_take_string(c, id);
	if (s)
		pim_buf_add_text_property(&c->out, name, s);
	free(s);
}

void pim_emit_categories(pim_ctx_t *c, uint16_t id)
{
	char *s = pim_take_string(c, id);
	if (!s)
		return;
	pim_buf_t line;
	pim_buf_init(&line);
	pim_buf_add(&line, "CATEGORIES:");
	pim_buf_add_escaped_list(&line, s);
	if (line.oom)
		c->out.oom = true;
	else
		pim_buf_add_folded_line(&c->out, line.data);
	pim_buf_free(&line);
	free(s);
}

void pim_emit_class(pim_ctx_t *c)
{
	int32_t v;
	if (!pim_take_int(c, 0x0004, &v))
		return;
	if (v == 0)
		pim_buf_add(&c->out, "CLASS:PUBLIC\r\n");
	else if (v == 1)
		pim_buf_add(&c->out, "CLASS:PRIVATE\r\n");
	else
		pim_buf_printf(&c->notes, "warning: sensitivity value %d is neither 0 (public) nor 1 (private); no CLASS written\n", v);
}

void pim_emit_line(pim_ctx_t *c, const char *fmt, ...)
{
	char line[512];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	pim_buf_add_folded_line(&c->out, line);
}

void pim_emit_valarm(pim_ctx_t *c, int32_t minutes, bool related_to_end, const char *description)
{
	char dur[32];
	if (minutes < 0) {
		pim_buf_printf(&c->notes, "warning: reminder lead time %d minutes is negative; no alarm written\n", minutes);
		return;
	}
	if (minutes && minutes % 1440 == 0)
		snprintf(dur, sizeof(dur), "-P%dD", minutes / 1440);
	else if (minutes && minutes % 60 == 0)
		snprintf(dur, sizeof(dur), "-PT%dH", minutes / 60);
	else
		snprintf(dur, sizeof(dur), "-PT%dM", minutes);
	pim_buf_add(&c->out, "BEGIN:VALARM\r\nACTION:DISPLAY\r\n");
	pim_buf_add_text_property(&c->out, "DESCRIPTION", description && *description ? description : "Reminder");
	pim_emit_line(c, "TRIGGER%s:%s", related_to_end ? ";RELATED=END" : "", dur);
	pim_buf_add(&c->out, "END:VALARM\r\n");
}

void pim_report_unused(pim_ctx_t *c, const pim_id_name_t *table, size_t n)
{
	for (size_t i = 0; i < c->rec->count; i++) {
		const pim_prop_t *p = &c->rec->props[i];
		if (p->used)
			continue;
		const pim_id_name_t *t = NULL;
		for (size_t k = 0; k < n; k++)
			if (table[k].id == p->id)
				t = &table[k];
		if (p->empty)
			continue; /* carries no value */
		if (t && t->known_unmapped)
			pim_buf_printf(&c->notes, "note: property 0x%04x %s (%s) is known but has no vCard/iCalendar mapping\n", p->id,
				pim_vt_name(p->type), t->name);
		else if (t)
			pim_buf_printf(&c->notes, "unmapped: property 0x%04x (%s) has type %s, which the decoder does not expect for it\n",
				p->id, t->name, pim_vt_name(p->type));
		else
			pim_buf_printf(&c->notes, "unmapped: property 0x%04x %s is not in the id table\n", p->id, pim_vt_name(p->type));
	}
}

static unsigned count_prefix(const char *notes, const char *prefix)
{
	unsigned n = 0;
	size_t pl = strlen(prefix);
	for (const char *p = notes; p && *p;) {
		if (strncmp(p, prefix, pl) == 0)
			n++;
		p = strchr(p, '\n');
		if (p)
			p++;
	}
	return n;
}

void pim_decoded_free(pim_decoded_t *out)
{
	if (!out)
		return;
	free(out->text);
	free(out->summary);
	free(out->notes);
	memset(out, 0, sizeof(*out));
}

pim_status_t pim_decode(pim_kind_t kind, const uint8_t *payload, size_t len, const pim_decode_options_t *options,
	pim_decoded_t *out)
{
	if (!out)
		return PIM_ERR_ARG;
	memset(out, 0, sizeof(*out));
	out->state = PIM_DECODE_FAILED;
	out->media_type = kind == PIM_KIND_CONTACT ? "text/vcard" : "text/calendar";
	out->extension = kind == PIM_KIND_CONTACT ? "vcf" : "ics";
	if (!options || !options->uid || !*options->uid || (len && !payload) ||
		(kind != PIM_KIND_CONTACT && kind != PIM_KIND_APPOINTMENT && kind != PIM_KIND_TASK))
		return PIM_ERR_ARG;

	pim_record_t rec;
	pim_ctx_t c;
	memset(&c, 0, sizeof(c));
	c.rec = &rec;
	c.opt = options;
	pim_status_t st = pim_record_parse(payload, len, &rec);
	if (st == PIM_ERR_NOMEM)
		return st;
	if (st != PIM_OK) {
		pim_buf_printf(&c.notes, "warning: not a property stream: %s\n", rec.error);
	} else if (rec.count == 0) {
		pim_buf_add(&c.notes, "warning: the record has no properties\n");
		st = PIM_ERR_PARSE;
	} else {
		if (rec.header_word)
			pim_buf_printf(&c.notes, "warning: second header word is 0x%08x, librra expects 0\n", rec.header_word);
		if (rec.trailing)
			pim_buf_printf(&c.notes, "warning: %zu byte(s) follow the last declared property\n", rec.trailing);
		switch (kind) {
		case PIM_KIND_CONTACT: pim_decode_contact(&c); break;
		case PIM_KIND_APPOINTMENT: pim_decode_appointment(&c); break;
		case PIM_KIND_TASK: pim_decode_task(&c); break;
		}
	}
	pim_record_free(&rec);

	bool oom = c.out.oom || c.notes.oom || c.summary.oom;
	out->notes = pim_buf_steal(&c.notes, NULL);
	out->summary = pim_buf_steal(&c.summary, NULL);
	if (st == PIM_OK && !oom)
		out->text = pim_buf_steal(&c.out, &out->text_len);
	pim_buf_free(&c.out);
	if (oom || !out->notes || !out->summary || (st == PIM_OK && !out->text)) {
		pim_decoded_free(out);
		out->state = PIM_DECODE_FAILED;
		return PIM_ERR_NOMEM;
	}
	/* a summary is one line */
	for (char *p = out->summary; *p; p++)
		if (*p == '\r' || *p == '\n')
			*p = ' ';
	if (st == PIM_OK) {
		if (c.have_dt_start)
			out->dt_start = c.dt_start - PIM_UNIX_EPOCH_SECONDS;
		if (c.have_dt_end)
			out->dt_end = c.dt_end - PIM_UNIX_EPOCH_SECONDS;
	}
	out->warnings = count_prefix(out->notes, "warning:");
	out->unmapped = count_prefix(out->notes, "unmapped:");
	if (st != PIM_OK)
		return st;
	out->state = (out->warnings || out->unmapped) ? PIM_DECODE_PARTIAL : PIM_DECODE_OK;
	return PIM_OK;
}
