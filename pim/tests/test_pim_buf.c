/* SPDX-License-Identifier: MIT */
/* Text helpers: UTF-16LE and Windows-1252 input, value escaping, line folding. */
#include "../pim_buf.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void test_utf16(void)
{
	pim_buf_t b;
	pim_buf_init(&b);
	/* "A", e-acute, euro sign, U+1F600 (surrogate pair), then a NUL that ends the string */
	const uint8_t in[] = { 0x41, 0x00, 0xe9, 0x00, 0xac, 0x20, 0x3d, 0xd8, 0x00, 0xde, 0x00, 0x00, 0x42, 0x00 };
	assert(pim_buf_add_utf16le(&b, in, sizeof(in) / 2) == 0);
	assert(strcmp(b.data, "A\xc3\xa9\xe2\x82\xac\xf0\x9f\x98\x80") == 0);
	pim_buf_clear(&b);
	/* lone high surrogate, lone low surrogate: replaced, counted */
	const uint8_t bad[] = { 0x3d, 0xd8, 0x41, 0x00, 0x00, 0xde };
	assert(pim_buf_add_utf16le(&b, bad, 3) == 2);
	assert(strcmp(b.data, "\xef\xbf\xbd" "A" "\xef\xbf\xbd") == 0);
	pim_buf_clear(&b);
	/* a high surrogate as the very last unit must not read past the end */
	const uint8_t tail[] = { 0x41, 0x00, 0x3d, 0xd8 };
	assert(pim_buf_add_utf16le(&b, tail, 2) == 1);
	pim_buf_free(&b);
}

static void test_cp1252(void)
{
	pim_buf_t b;
	pim_buf_init(&b);
	const uint8_t in[] = { 'a', 0x80, 0x93, 0xe9, 0x81 };
	assert(pim_buf_add_cp1252(&b, in, sizeof(in)) == 1); /* 0x81 is undefined */
	assert(strcmp(b.data, "a\xe2\x82\xac\xe2\x80\x9c\xc3\xa9\xef\xbf\xbd") == 0);
	pim_buf_free(&b);
}

static void test_escape(void)
{
	pim_buf_t b;
	pim_buf_init(&b);
	pim_buf_add_escaped(&b, "a;b,c\\d\r\ne\nf\rg\x01h\ti");
	assert(strcmp(b.data, "a\\;b\\,c\\\\d\\ne\\nf\\ngh\ti") == 0);
	pim_buf_clear(&b);
	pim_buf_add_escaped_list(&b, "Business, Personal,  Hol;iday");
	assert(strcmp(b.data, "Business,Personal,Hol\\;iday") == 0);
	pim_buf_free(&b);
}

static void test_fold(void)
{
	pim_buf_t b;
	pim_buf_init(&b);
	pim_buf_add_folded_line(&b, "SHORT:x");
	assert(strcmp(b.data, "SHORT:x\r\n") == 0);
	pim_buf_clear(&b);

	/* 75 octets exactly: not folded */
	char line[400];
	memset(line, 'x', 75);
	line[75] = '\0';
	pim_buf_add_folded_line(&b, line);
	assert(b.len == 77 && strstr(b.data, "\r\n ") == NULL);
	pim_buf_clear(&b);

	/* 200 octets: 75, then continuation lines of 1 space + 74 */
	memset(line, 'y', 200);
	line[200] = '\0';
	pim_buf_add_folded_line(&b, line);
	size_t pos = 0, physical = 0, content = 0;
	while (pos < b.len) {
		const char *eol = strstr(b.data + pos, "\r\n");
		assert(eol);
		size_t n = (size_t)(eol - (b.data + pos));
		assert(n <= 75);
		if (physical)
			assert(b.data[pos] == ' ');
		content += physical ? n - 1 : n;
		physical++;
		pos += n + 2;
	}
	assert(physical == 3 && content == 200);
	pim_buf_clear(&b);

	/* a 2-byte UTF-8 sequence straddling octet 75 moves whole to the next line */
	memset(line, 'z', 74);
	strcpy(line + 74, "\xc3\xa9tail");
	pim_buf_add_folded_line(&b, line);
	assert(strncmp(b.data + 74, "\r\n \xc3\xa9tail\r\n", 12) == 0);
	pim_buf_clear(&b);

	pim_buf_add_text_property(&b, "SUMMARY", "Lunch; with, Bob");
	assert(strcmp(b.data, "SUMMARY:Lunch\\; with\\, Bob\r\n") == 0);
	pim_buf_free(&b);
}

static void test_printf_and_steal(void)
{
	pim_buf_t b;
	pim_buf_init(&b);
	char big[900];
	memset(big, 'q', sizeof(big) - 1);
	big[sizeof(big) - 1] = '\0';
	pim_buf_printf(&b, "%d:%s", 7, big); /* longer than the internal scratch buffer */
	assert(b.len == 2 + sizeof(big) - 1 && b.data[0] == '7' && b.data[b.len - 1] == 'q');
	size_t len = 0;
	char *s = pim_buf_steal(&b, &len);
	assert(s && len == 901 && b.data == NULL && b.len == 0);
	free(s);
	s = pim_buf_steal(&b, &len); /* empty buffer -> "" */
	assert(s && !*s && len == 0);
	free(s);
}

int main(void)
{
	test_utf16();
	test_cp1252();
	test_escape();
	test_fold();
	test_printf_and_steal();
	printf("pim_buf: ok\n");
	return 0;
}
