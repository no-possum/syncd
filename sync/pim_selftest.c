/* SPDX-License-Identifier: MIT */
/* pim_selftest.c — see pim_selftest.h. */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "pim_selftest.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SELFTEST_UID "00000000-0000-0000-0000-00005e1f7e57"

const char *pim_selftest_datastore(pim_kind_t kind)
{
	switch (kind) {
	case PIM_KIND_CONTACT: return "Contact";
	case PIM_KIND_APPOINTMENT: return "Appointment";
	case PIM_KIND_TASK: return "Task";
	}
	return "?";
}

struct ctx {
	const pim_selftest_options_t *opt;
	pim_selftest_report_t *rep;
};

/* Version 1 fills a spread of field types; version 2 changes one field of
 * each kind, removes one (the "empty" flag) and adds one. */
static void scratch_texts(pim_kind_t kind, uint32_t nonce, char *v1, char *v2, size_t n)
{
	switch (kind) {
	case PIM_KIND_CONTACT:
		snprintf(v1, n,
			"BEGIN:VCARD\r\nVERSION:3.0\r\nFN:Syncd Selftest %08x\r\nN:Selftest %08x;Syncd;;;\r\nORG:Syncd selftest;\r\n"
			"TEL;TYPE=WORK,VOICE:555-0101\r\nEMAIL;TYPE=INTERNET,PREF:selftest@example.invalid\r\n"
			"CATEGORIES:Syncd selftest\r\nNOTE:Syncd selftest note\\nsecond line\r\nEND:VCARD\r\n", nonce, nonce);
		snprintf(v2, n,
			"BEGIN:VCARD\r\nVERSION:3.0\r\nFN:Syncd Selftest %08x\r\nN:Selftest %08x;Syncd;;;\r\nORG:Syncd selftest;\r\n"
			"TEL;TYPE=WORK,VOICE:555-0102\r\nTEL;TYPE=CELL:555-0103\r\n"
			"CATEGORIES:Syncd selftest\r\nNOTE:Syncd selftest note, edited\r\nEND:VCARD\r\n", nonce, nonce);
		break;
	case PIM_KIND_APPOINTMENT:
		snprintf(v1, n,
			"BEGIN:VCALENDAR\r\nVERSION:2.0\r\nBEGIN:VEVENT\r\nSUMMARY:Syncd selftest %08x\r\nLOCATION:Syncd selftest room\r\n"
			"DESCRIPTION:Syncd selftest note\r\nCLASS:PUBLIC\r\nTRANSP:OPAQUE\r\nDTSTART:20270105T150000Z\r\n"
			"DTEND:20270105T160000Z\r\nBEGIN:VALARM\r\nACTION:DISPLAY\r\nDESCRIPTION:Reminder\r\nTRIGGER:-PT15M\r\nEND:VALARM\r\n"
			"END:VEVENT\r\nEND:VCALENDAR\r\n", nonce);
		snprintf(v2, n,
			"BEGIN:VCALENDAR\r\nVERSION:2.0\r\nBEGIN:VEVENT\r\nSUMMARY:Syncd selftest %08x edited\r\n"
			"DESCRIPTION:Syncd selftest note\r\nCLASS:PRIVATE\r\nTRANSP:TRANSPARENT\r\nDTSTART:20270106T173000Z\r\n"
			"DTEND:20270106T190000Z\r\nEND:VEVENT\r\nEND:VCALENDAR\r\n", nonce);
		break;
	case PIM_KIND_TASK:
		snprintf(v1, n,
			"BEGIN:VCALENDAR\r\nVERSION:2.0\r\nBEGIN:VTODO\r\nSUMMARY:Syncd selftest %08x\r\nDESCRIPTION:Syncd selftest note\r\n"
			"CLASS:PUBLIC\r\nPRIORITY:1\r\nDTSTART;VALUE=DATE:20270108\r\nDUE;VALUE=DATE:20270110\r\nSTATUS:NEEDS-ACTION\r\n"
			"END:VTODO\r\nEND:VCALENDAR\r\n", nonce);
		snprintf(v2, n,
			"BEGIN:VCALENDAR\r\nVERSION:2.0\r\nBEGIN:VTODO\r\nSUMMARY:Syncd selftest %08x edited\r\n"
			"CLASS:PUBLIC\r\nPRIORITY:5\r\nDUE;VALUE=DATE:20270112\r\nSTATUS:COMPLETED\r\nPERCENT-COMPLETE:100\r\n"
			"COMPLETED:20270111T000000Z\r\nEND:VTODO\r\nEND:VCALENDAR\r\n", nonce);
		break;
	}
}

static void add_notes(pim_selftest_report_t *rep, const char *which, const char *notes)
{
	if (!notes || !*notes)
		return;
	size_t used = strlen(rep->encode_notes);
	snprintf(rep->encode_notes + used, sizeof(rep->encode_notes) - used, "%s: %s", which, notes);
}

static char *decode_text(const struct ctx *c, const uint8_t *p, size_t n)
{
	pim_decode_options_t o = { .uid = SELFTEST_UID, .tz = c->opt->tz, .dtstamp = "20270101T000000Z",
		.timed_start_clock = c->opt->timed_start_clock };
	pim_decoded_t d;
	char *t = NULL;
	if (pim_decode(c->opt->kind, p, n, &o, &d) == PIM_OK && d.text)
		t = strdup(d.text);
	pim_decoded_free(&d);
	return t;
}

/* Same object = the decoder gives the same text for both payloads. */
static bool equivalent(void *ctx, int version, const uint8_t *got, size_t got_len, const uint8_t *want, size_t want_len,
	char *detail, size_t n)
{
	(void)version;
	struct ctx *c = ctx;
	char *a = decode_text(c, got, got_len), *b = decode_text(c, want, want_len);
	bool same = a && b && strcmp(a, b) == 0;
	if (same) {
		snprintf(detail, n, "not byte-identical, but both decode to the same text: the device re-shaped the record");
	} else if (!a) {
		snprintf(detail, n, "the object read back does not decode as a %s record", pim_kind_name(c->opt->kind));
	} else if (b) {
		/* first differing line of the two texts */
		const char *pa = a, *pb = b;
		while (*pa && *pa == *pb) {
			pa++;
			pb++;
		}
		while (pa > a && pa[-1] != '\n')
			pa--;
		pb = b + (pa - a);
		int la = (int)strcspn(pa, "\r\n"), lb = (int)strcspn(pb, "\r\n");
		snprintf(detail, n, "decoded text differs: device has \"%.*s\", written was \"%.*s\"", la > 60 ? 60 : la, pa,
			lb > 60 ? 60 : lb, pb);
	}
	free(a);
	free(b);
	return same;
}

static void on_readback(void *ctx, int version, const uint8_t *got, size_t len)
{
	struct ctx *c = ctx;
	uint8_t **slot = version == 1 ? &c->rep->back_v1 : &c->rep->back_v2;
	size_t *slot_len = version == 1 ? &c->rep->back_v1_len : &c->rep->back_v2_len;
	free(*slot);
	*slot = malloc(len ? len : 1);
	*slot_len = 0;
	if (*slot) {
		memcpy(*slot, got, len);
		*slot_len = len;
	}
}

/* The update is an EDIT of what the device now holds, as a real sync would do. */
static rra_status_t make_update(void *ctx, const uint8_t *readback, size_t len, uint8_t **v2, size_t *v2_len)
{
	struct ctx *c = ctx;
	pim_encode_options_t eo = { .tz = c->opt->tz, .timed_start_clock = c->opt->timed_start_clock };
	pim_encoded_t e;
	pim_status_t st = pim_encode(c->opt->kind, c->rep->text_v2, strlen(c->rep->text_v2), readback, len, &eo, &e);
	add_notes(c->rep, "update", e.notes);
	if (st != PIM_OK) {
		pim_encoded_free(&e);
		return st == PIM_ERR_NOMEM ? RRA_ERR_NOMEM : RRA_ERR_ARG;
	}
	c->rep->sent_v2 = malloc(e.len);
	if (c->rep->sent_v2) {
		memcpy(c->rep->sent_v2, e.payload, e.len);
		c->rep->sent_v2_len = e.len;
	}
	*v2 = e.payload;
	*v2_len = e.len;
	e.payload = NULL;
	pim_encoded_free(&e);
	return RRA_OK;
}

void pim_selftest_report_free(pim_selftest_report_t *rep)
{
	if (!rep)
		return;
	free(rep->text_v1);
	free(rep->text_v2);
	free(rep->sent_v1);
	free(rep->sent_v2);
	free(rep->back_v1);
	free(rep->back_v2);
	rep->text_v1 = rep->text_v2 = NULL;
	rep->sent_v1 = rep->sent_v2 = rep->back_v1 = rep->back_v2 = NULL;
}

rra_status_t pim_write_selftest(rra_tx_runner_fn run, void *runner_ctx, const pim_selftest_options_t *opt,
	pim_selftest_report_t *rep)
{
	if (!rep)
		return RRA_ERR_ARG;
	memset(rep, 0, sizeof(*rep));
	if (!run || !opt ||
		(opt->kind != PIM_KIND_CONTACT && opt->kind != PIM_KIND_APPOINTMENT && opt->kind != PIM_KIND_TASK))
		return rep->rra.status = RRA_ERR_ARG;

	struct ctx c = { .opt = opt, .rep = rep };
	rep->text_v1 = malloc(1024);
	rep->text_v2 = malloc(1024);
	if (!rep->text_v1 || !rep->text_v2) {
		pim_selftest_report_free(rep);
		return rep->rra.status = RRA_ERR_NOMEM;
	}
	scratch_texts(opt->kind, opt->nonce, rep->text_v1, rep->text_v2, 1024);

	pim_encode_options_t eo = { .tz = opt->tz, .timed_start_clock = opt->timed_start_clock };
	pim_encoded_t e;
	pim_status_t ps = pim_encode(opt->kind, rep->text_v1, strlen(rep->text_v1), NULL, 0, &eo, &e);
	add_notes(rep, "create", e.notes);
	if (ps != PIM_OK || e.state != PIM_DECODE_OK) {
		snprintf(rep->rra.error, sizeof(rep->rra.error), "the scratch %s record could not be encoded cleanly; nothing was sent",
			pim_kind_name(opt->kind));
		pim_encoded_free(&e);
		return rep->rra.status = ps == PIM_ERR_NOMEM ? RRA_ERR_NOMEM : RRA_ERR_ARG;
	}
	rep->sent_v1 = e.payload;
	rep->sent_v1_len = e.len;
	e.payload = NULL;
	pim_encoded_free(&e);

	char label[64];
	snprintf(label, sizeof(label), "Syncd selftest %08x (%s)", opt->nonce, pim_kind_name(opt->kind));
	rra_selftest_object_t obj = { .label = label, .v1 = rep->sent_v1, .v1_len = rep->sent_v1_len, .make_update = make_update,
		.equivalent = equivalent, .on_readback = on_readback, .ctx = &c };
	rra_selftest_options_t ro = { .datastore = pim_selftest_datastore(opt->kind), .object = &obj, .nonce = opt->nonce,
		.notify_idle_ms = opt->notify_idle_ms, .settle_ms = opt->settle_ms, .pause_ms = opt->pause_ms,
		.on_object = opt->on_object, .on_object_ctx = opt->on_object_ctx, .cancel = opt->cancel };
	return rra_write_selftest(run, runner_ctx, &ro, &rep->rra);
}
