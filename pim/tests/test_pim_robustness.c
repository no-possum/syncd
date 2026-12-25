/* SPDX-License-Identifier: MIT */
/*
 * Robustness: the decoders are fed damaged and random input and must neither
 * crash nor read out of bounds (this suite is meant to run under ASan/UBSan),
 * and must keep their contract: text exactly when the status says so.
 *
 * Deterministic: a fixed-seed xorshift generator, so a failure reproduces.
 */
#include "pim_test_util.h"

#include "librra_golden.inc"

static uint32_t rng_state = 0x2026c0deu;

static uint32_t rng(void)
{
	rng_state ^= rng_state << 13;
	rng_state ^= rng_state >> 17;
	rng_state ^= rng_state << 5;
	return rng_state;
}

static pim_tz_t g_tz;

static void decode_checked(pim_kind_t kind, const uint8_t *data, size_t len)
{
	/* exact-size heap copy: any read past `len` is a sanitizer error */
	uint8_t *copy = malloc(len ? len : 1);
	assert(copy);
	memcpy(copy, data, len);
	pim_decode_options_t opt = { .uid = TEST_UID, .tz = (rng() & 1) ? &g_tz : NULL, .dtstamp = TEST_STAMP };
	pim_decoded_t d;
	pim_status_t st = pim_decode(kind, copy, len, &opt, &d);
	assert(st == PIM_OK || st == PIM_ERR_PARSE);
	assert(d.notes && d.summary);
	if (st == PIM_OK) {
		assert(d.text && d.state != PIM_DECODE_FAILED && d.text_len == strlen(d.text));
		assert((d.state == PIM_DECODE_OK) == (d.warnings == 0 && d.unmapped == 0));
		/* output is always well-formed lines, whatever the input was */
		for (const char *p = d.text; *p;) {
			const char *eol = strstr(p, "\r\n");
			assert(eol && eol - p <= 75);
			for (const char *q = p; q < eol; q++)
				assert((unsigned char)*q >= 0x20 || *q == '\t');
			p = eol + 2;
		}
		assert(strstr(d.text, kind == PIM_KIND_CONTACT ? "END:VCARD\r\n" : "END:VCALENDAR\r\n"));
	} else {
		assert(!d.text && d.state == PIM_DECODE_FAILED && d.warnings >= 1);
	}
	pim_decoded_free(&d);
	free(copy);
}

static void build_samples(rb_t out[3])
{
	rb_t *b = &out[0];
	rb_init(b);
	rb_str(b, 0x4013, "Ada Example");
	rb_str(b, 0x3a11, "Example");
	rb_str(b, 0x3a06, "Ada");
	rb_str(b, 0x4083, "ada@example.org");
	rb_str(b, 0x4040, "1 Home St");
	rb_filetime(b, 0x4001, rb_ft(1975, 12, 10, 0, 0, 0));
	rb_blob(b, 0x0017, "some notes", 10);
	rb_finish(b);

	b = &out[1];
	rb_init(b);
	rb_str(b, 0x0037, "Standup");
	rb_filetime(b, 0x420d, rb_ft(2026, 1, 5, 15, 0, 0));
	rb_i4(b, 0x4213, 60);
	rb_i4(b, 0x4215, 2);
	rb_i4(b, 0x4501, 15);
	rb_i2(b, 0x4503, 1);
	rb_blob(b, 0x4015, librra_recur_weekly_with_exceptions, sizeof(librra_recur_weekly_with_exceptions));
	rb_blob(b, 0x0017, "agenda", 6);
	rb_finish(b);

	b = &out[2];
	rb_init(b);
	rb_str(b, 0x0037, "File taxes");
	rb_i4(b, 0x0026, 1);
	rb_filetime(b, 0x4105, rb_ft(2026, 4, 15, 0, 0, 0));
	rb_i2(b, 0x410f, 1);
	rb_filetime(b, 0x410f, rb_ft(2026, 4, 1, 0, 0, 0));
	rb_i4(b, 0x4501, 60);
	rb_i2(b, 0x4503, 1);
	rb_finish(b);
}

int main(void)
{
	test_tz_central(&g_tz);
	rb_t samples[3];
	build_samples(samples);
	static const pim_kind_t kinds[3] = { PIM_KIND_CONTACT, PIM_KIND_APPOINTMENT, PIM_KIND_TASK };
	unsigned long runs = 0;

	for (int k = 0; k < 3; k++) {
		const rb_t *s = &samples[k];
		/* 1. every truncation */
		for (size_t n = 0; n <= s->len; n++, runs++)
			decode_checked(kinds[k], s->data, n);
		/* 2. every single-byte value at every offset would be 256 * len; take 16 values per offset */
		for (size_t off = 0; off < s->len; off++)
			for (int v = 0; v < 16; v++, runs++) {
				uint8_t m[sizeof(s->data)];
				memcpy(m, s->data, s->len);
				m[off] = (uint8_t)rng();
				decode_checked(kinds[k], m, s->len);
			}
		/* 3. several random bytes changed, random truncation */
		for (int i = 0; i < 4000; i++, runs++) {
			uint8_t m[sizeof(s->data)];
			memcpy(m, s->data, s->len);
			int flips = 1 + (int)(rng() % 6);
			for (int f = 0; f < flips; f++)
				m[rng() % s->len] = (uint8_t)rng();
			size_t n = (rng() % 4) ? s->len : rng() % (s->len + 1);
			decode_checked(kinds[k], m, n);
		}
		/* 4. the right record under the wrong kind (a Contact payload filed as a Task, ...) */
		for (int other = 0; other < 3; other++, runs++)
			decode_checked(kinds[other], s->data, s->len);
	}
	/* 5. pure noise of assorted lengths, with a plausible small property count in front */
	for (int i = 0; i < 6000; i++, runs++) {
		uint8_t m[600];
		size_t n = rng() % sizeof(m);
		for (size_t j = 0; j < n; j++)
			m[j] = (uint8_t)rng();
		if (n >= 8 && (i & 1)) {
			m[0] = (uint8_t)(rng() % 12);
			m[1] = m[2] = m[3] = 0;
		}
		decode_checked(kinds[i % 3], m, n);
	}
	printf("pim_robustness: ok (%lu decodes)\n", runs);
	return 0;
}
