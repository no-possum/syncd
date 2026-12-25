/* SPDX-License-Identifier: MIT */
/* Shared by the decoder tests: decode a built record and compare exact text. */
#ifndef SYNCD_PIM_TEST_UTIL_H
#define SYNCD_PIM_TEST_UTIL_H

#include "../pim.h"
#include "record_builder.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

#define TEST_UID "5d0c3a52-9b1e-4c7a-8f10-0123456789ab"
#define TEST_STAMP "20261218T215924Z"

static inline void show_diff(const char *got, const char *want)
{
	size_t i = 0;
	while (got[i] && got[i] == want[i])
		i++;
	fprintf(stderr, "---- got ----\n%s\n---- want ----\n%s\n---- first difference at byte %zu ----\n", got, want, i);
}

/* Decodes and checks state, text and notes exactly. `want_notes` NULL = "". */
static inline void expect_decode(pim_kind_t kind, const rb_t *b, const pim_tz_t *tz, pim_decode_state_t want_state,
	const char *want_text, const char *want_notes, const char *want_summary)
{
	pim_decode_options_t opt = { .uid = TEST_UID, .tz = tz, .dtstamp = TEST_STAMP };
	pim_decoded_t d;
	pim_status_t st = pim_decode(kind, b->data, b->len, &opt, &d);
	assert(st == PIM_OK);
	if (strcmp(d.text, want_text) != 0) {
		show_diff(d.text, want_text);
		assert(0);
	}
	if (strcmp(d.notes, want_notes ? want_notes : "") != 0) {
		show_diff(d.notes, want_notes ? want_notes : "");
		assert(0);
	}
	if (d.state != want_state) {
		fprintf(stderr, "state %s, want %s\n", pim_decode_state_str(d.state), pim_decode_state_str(want_state));
		assert(0);
	}
	assert(d.text_len == strlen(d.text));
	if (want_summary)
		assert(strcmp(d.summary, want_summary) == 0);
	/* every physical line is at most 75 octets and ends in CRLF */
	for (const char *p = d.text; *p;) {
		const char *eol = strstr(p, "\r\n");
		assert(eol && eol - p <= 75);
		p = eol + 2;
	}
	pim_decoded_free(&d);
}

static inline void tz_put16(uint8_t *p, int v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
}

/* US Central time, current rule; built from the documented Win32 structure, not read from a device. */
static inline void test_tz_central(pim_tz_t *tz)
{
	uint8_t blob[PIM_TZ_BLOB_SIZE];
	memset(blob, 0, sizeof(blob));
	blob[0] = 0x68; /* bias 360 */
	blob[1] = 0x01;
	const char *std = "Central Standard Time", *dst = "Central Daylight Time";
	for (int i = 0; std[i]; i++)
		blob[4 + 2 * i] = (uint8_t)std[i];
	for (int i = 0; dst[i]; i++)
		blob[88 + 2 * i] = (uint8_t)dst[i];
	tz_put16(blob + 68 + 2, 11);
	tz_put16(blob + 68 + 6, 1);
	tz_put16(blob + 68 + 8, 2);
	tz_put16(blob + 152 + 2, 3);
	tz_put16(blob + 152 + 6, 2);
	tz_put16(blob + 152 + 8, 2);
	blob[168] = 0xc4; /* daylight bias -60 */
	blob[169] = blob[170] = blob[171] = 0xff;
	assert(pim_tz_parse(blob, sizeof(blob), tz) == PIM_OK);
}

#define VTZ_CENTRAL \
	"BEGIN:VTIMEZONE\r\n" \
	"TZID:Syncd-Device/Central_Standard_Time\r\n" \
	"BEGIN:STANDARD\r\n" \
	"DTSTART:19701101T020000\r\n" \
	"RRULE:FREQ=YEARLY;BYMONTH=11;BYDAY=1SU\r\n" \
	"TZOFFSETFROM:-0500\r\n" \
	"TZOFFSETTO:-0600\r\n" \
	"TZNAME:Central Standard Time\r\n" \
	"END:STANDARD\r\n" \
	"BEGIN:DAYLIGHT\r\n" \
	"DTSTART:19700308T020000\r\n" \
	"RRULE:FREQ=YEARLY;BYMONTH=3;BYDAY=2SU\r\n" \
	"TZOFFSETFROM:-0600\r\n" \
	"TZOFFSETTO:-0500\r\n" \
	"TZNAME:Central Daylight Time\r\n" \
	"END:DAYLIGHT\r\n" \
	"END:VTIMEZONE\r\n"

#endif /* SYNCD_PIM_TEST_UTIL_H */
