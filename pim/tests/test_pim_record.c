/* SPDX-License-Identifier: MIT */
/* The property-stream parser: agreement with librra's writer, and refusal of
 * every malformed input without reading out of bounds. */
#include "../pim_record.h"
#include "librra_golden.inc"
#include "record_builder.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

/* librra_dbstream_all_types = dbstream_from_propvals() of, in this order:
 *   0x0101 I2 -2, 0x0102 I4 -70000, 0x0103 UI2 65000, 0x0104 UI4 4000000000,
 *   0x0105 LPWSTR "Hi", 0x0106 FILETIME lo 0x11223344 hi 0x01c00000,
 *   0x0107 BLOB aa bb cc, 0x0108 LPWSTR with the 0x400 "empty" flag */
static void test_librra_stream(void)
{
	pim_record_t r;
	assert(pim_record_parse(librra_dbstream_all_types, sizeof(librra_dbstream_all_types), &r) == PIM_OK);
	assert(r.declared_count == 8 && r.count == 8 && r.header_word == 0 && r.trailing == 0);
	assert(r.consumed == sizeof(librra_dbstream_all_types));
	assert(r.props[0].id == 0x0101 && r.props[0].type == PIM_VT_I2 && r.props[0].ival == -2);
	assert(r.props[1].id == 0x0102 && r.props[1].type == PIM_VT_I4 && r.props[1].ival == -70000);
	assert(r.props[2].id == 0x0103 && r.props[2].type == PIM_VT_UI2 && r.props[2].uval == 65000);
	assert(r.props[3].id == 0x0104 && r.props[3].type == PIM_VT_UI4 && r.props[3].uval == 4000000000u);
	assert(r.props[4].id == 0x0105 && r.props[4].type == PIM_VT_LPWSTR && r.props[4].length == 2);
	char *s = pim_prop_utf8(&r.props[4]);
	assert(s && !strcmp(s, "Hi"));
	free(s);
	assert(r.props[5].type == PIM_VT_FILETIME && r.props[5].filetime == UINT64_C(0x01c0000011223344));
	assert(r.props[6].type == PIM_VT_BLOB && r.props[6].length == 3 && !memcmp(r.props[6].data, "\xaa\xbb\xcc", 3));
	assert(r.props[7].id == 0x0108 && r.props[7].empty && r.props[7].type == PIM_VT_LPWSTR);
	assert(pim_prop_utf8(&r.props[7]) == NULL);
	assert(pim_record_find(&r, 0x0106) == &r.props[5] && pim_record_find(&r, 0x9999) == NULL);
	assert(pim_record_find_typed(&r, 0x0108, PIM_VT_LPWSTR) == NULL); /* empty ones are not "found" */
	assert(pim_record_find_typed(&r, 0x0101, PIM_VT_I4) == NULL);
	FILE *devnull = fopen("/dev/null", "w");
	assert(devnull);
	pim_record_dump(devnull, &r, NULL);
	fclose(devnull);
	pim_record_free(&r);
}

/* Every proper prefix of a valid record must be refused (or, where a prefix
 * happens to end exactly on a property boundary, refused for the missing
 * properties), never read past its end. Run under ASan this is the check. */
static void test_truncation(void)
{
	size_t full = sizeof(librra_dbstream_all_types);
	for (size_t n = 0; n < full; n++) {
		/* an exact-size heap copy so that any overread is caught by the sanitizer */
		uint8_t *copy = malloc(n ? n : 1);
		assert(copy);
		memcpy(copy, librra_dbstream_all_types, n);
		pim_record_t r;
		pim_status_t st = pim_record_parse(copy, n, &r);
		assert(st == PIM_ERR_PARSE);
		assert(r.error[0] && r.count < 8 && r.consumed <= n);
		pim_record_free(&r);
		free(copy);
	}
}

static void test_malformed(void)
{
	pim_record_t r;
	rb_t b;

	/* unknown value type: cannot be skipped */
	rb_init(&b);
	rb_i2(&b, 0x0004, 1);
	rb_head(&b, 0x7777, 0x0005); /* CEVT_R8, which librra never handled */
	rb_u32(&b, 0);
	rb_u32(&b, 0);
	rb_finish(&b);
	assert(pim_record_parse(b.data, b.len, &r) == PIM_ERR_PARSE);
	assert(r.count == 1 && strstr(r.error, "unknown value type 0x0005"));
	pim_record_free(&r);

	/* count larger than the payload could hold */
	rb_init(&b);
	rb_i2(&b, 0x0004, 1);
	rb_finish(&b);
	b.data[0] = 0xff;
	b.data[1] = 0xff;
	b.data[2] = 0xff;
	b.data[3] = 0x7f;
	assert(pim_record_parse(b.data, b.len, &r) == PIM_ERR_PARSE && r.count == 0 && r.props == NULL);
	pim_record_free(&r);

	/* blob length pointing beyond the payload (including the 0xffffffff overflow case) */
	rb_init(&b);
	rb_blob(&b, 0x0017, "abcd", 4);
	rb_finish(&b);
	b.data[12] = 0x05;
	assert(pim_record_parse(b.data, b.len, &r) == PIM_ERR_PARSE && strstr(r.error, "exceeds"));
	pim_record_free(&r);
	memset(b.data + 12, 0xff, 4);
	assert(pim_record_parse(b.data, b.len, &r) == PIM_ERR_PARSE);
	pim_record_free(&r);

	/* string without a terminator */
	rb_init(&b);
	rb_str(&b, 0x0037, "abc");
	rb_finish(&b);
	assert(pim_record_parse(b.data, b.len - 2, &r) == PIM_ERR_PARSE && strstr(r.error, "terminating NUL"));
	pim_record_free(&r);
	/* odd byte left over inside a string */
	assert(pim_record_parse(b.data, b.len - 1, &r) == PIM_ERR_PARSE);
	pim_record_free(&r);

	/* trailing bytes after the declared properties are reported, not an error */
	rb_init(&b);
	rb_i4(&b, 0x4213, 60);
	rb_finish(&b);
	rb_u32(&b, 0xdeadbeef);
	assert(pim_record_parse(b.data, b.len, &r) == PIM_OK && r.count == 1 && r.trailing == 4);
	pim_record_free(&r);

	/* an empty record and a NULL payload */
	rb_init(&b);
	rb_finish(&b);
	assert(pim_record_parse(b.data, b.len, &r) == PIM_OK && r.count == 0);
	pim_record_free(&r);
	assert(pim_record_parse(NULL, 0, &r) == PIM_ERR_PARSE);
	assert(pim_record_parse(NULL, 4, &r) == PIM_ERR_ARG);
}

int main(void)
{
	test_librra_stream();
	test_truncation();
	test_malformed();
	printf("pim_record: ok\n");
	return 0;
}
