/* SPDX-License-Identifier: MIT */
/* JSON reader/writer and base64: correctness and hostile input. */
#include "../sjson.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static sjson_value_t *P(const char *t)
{
	return sjson_parse(t, strlen(t), NULL, 0);
}

static void rejects(const char *t)
{
	char err[80] = "";
	sjson_value_t *v = sjson_parse(t, strlen(t), err, sizeof(err));
	if (v) {
		fprintf(stderr, "should have been rejected: %s\n", t);
		abort();
	}
	assert(err[0]);
}

static void test_reader(void)
{
	sjson_value_t *v = P(" {\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"store.get\","
						"\"params\":{\"uid\":\"a-b\",\"raw\":true,\"n\":-12,\"f\":1.5e2,\"z\":null,\"list\":[1,[2,3],{}]}} ");
	assert(v && v->type == SJSON_OBJECT);
	assert(strcmp(sjson_get_string(v, "method", ""), "store.get") == 0);
	int64_t id = 0;
	assert(sjson_get_int(v, "id", &id) && id == 7);
	const sjson_value_t *p = sjson_get(v, "params");
	assert(sjson_get_bool(p, "raw", false) && !sjson_get_bool(p, "missing", false) && sjson_get_bool(p, "uid", true));
	assert(sjson_get_int(p, "n", &id) && id == -12);
	assert(!sjson_get_int(p, "f", &id) && sjson_get(p, "f")->number == 150.0);
	assert(sjson_get(p, "z")->type == SJSON_NULL && sjson_get_string(p, "z", "dflt")[0] == 'd');
	const sjson_value_t *list = sjson_get(p, "list");
	assert(sjson_array_length(list) == 3 && list->first_child->integer == 1);
	assert(sjson_array_length(list->first_child->next) == 2 && list->first_child->next->next->type == SJSON_OBJECT);
	assert(sjson_get(p, "nope") == NULL && sjson_get(list, "x") == NULL);
	sjson_free(v);

	/* escapes, surrogate pairs, big integers */
	v = P("[\"a\\n\\t\\\"\\\\\\/\\u00e9\\ud83d\\ude00\", 9007199254740993, 18446744073709551616, -0, 0.25]");
	assert(v && strcmp(v->first_child->string, "a\n\t\"\\/\xC3\xA9\xF0\x9F\x98\x80") == 0);
	const sjson_value_t *n = v->first_child->next;
	assert(n->is_integer && n->integer == 9007199254740993LL);
	assert(!n->next->is_integer); /* does not fit int64 */
	sjson_free(v);

	v = P("\"\"");
	assert(v && v->type == SJSON_STRING && v->string_len == 0);
	sjson_free(v);

	const char *bad[] = {"", "{", "[1,]", "{\"a\":1,}", "{a:1}", "[1 2]", "\"abc", "\"a\nb\"", "\"\\x\"", "\"\\u12\"",
		"\"\\ud800\"", "\"\\ud800\\u0041\"", "\"\\udc00\"", "\"\\u0000\"", "01", "1.", "-", "1e", "tru", "nul", "[1] x",
		"{\"a\" 1}", "{\"a\":}", "'a'", "[", "]"};
	for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
		rejects(bad[i]);

	/* depth bound: 32 levels are fine, 33 are not, 100000 never recurse the stack away */
	char deep[200100];
	memset(deep, '[', 32);
	memset(deep + 32, ']', 32);
	deep[64] = '\0';
	v = P(deep);
	assert(v);
	sjson_free(v);
	memset(deep, '[', 33);
	memset(deep + 33, ']', 33);
	deep[66] = '\0';
	rejects(deep);
	memset(deep, '[', 100000);
	deep[100000] = '\0';
	rejects(deep);
	memset(deep, '{', 100000);
	rejects(deep);

	/* node bound */
	size_t big = SJSON_MAX_NODES * 2 + 10;
	char *wide = malloc(big + 3);
	wide[0] = '[';
	for (size_t i = 0; i < SJSON_MAX_NODES + 4; i++) {
		wide[1 + i * 2] = '1';
		wide[2 + i * 2] = ',';
	}
	wide[1 + (SJSON_MAX_NODES + 4) * 2 - 1] = ']';
	assert(sjson_parse(wide, (SJSON_MAX_NODES + 4) * 2 + 1, NULL, 0) == NULL);
	free(wide);

	/* embedded NUL in the input ends nothing early */
	assert(sjson_parse("[1]\0[2]", 7, NULL, 0) == NULL);
	/* every truncation of a valid document is rejected or parses cleanly, never crashes */
	const char *doc = "{\"a\":[1,2.5,\"x\\u00e9\",true,null,{\"b\":\"c\"}]}";
	for (size_t len = 0; len < strlen(doc); len++) {
		sjson_value_t *t = sjson_parse(doc, len, NULL, 0);
		assert(t == NULL);
	}
}

static void test_writer(void)
{
	sjson_out_t o;
	sjson_out_init(&o);
	sjson_object_begin(&o);
	sjson_kv_string(&o, "name", "na\"da\\\n\x01");
	sjson_kv_int(&o, "n", -5);
	sjson_kv_uint(&o, "u", 18446744073709551615ULL);
	sjson_kv_bool(&o, "ok", true);
	sjson_key(&o, "none");
	sjson_string(&o, NULL);
	sjson_key(&o, "list");
	sjson_array_begin(&o);
	sjson_int(&o, 1);
	sjson_object_begin(&o);
	sjson_object_end(&o);
	sjson_array_begin(&o);
	sjson_array_end(&o);
	sjson_hex32(&o, 0x2715);
	sjson_raw(&o, "{\"pre\":\"made\"}");
	sjson_array_end(&o);
	sjson_kv_string(&o, "bad-utf8", "ok\xC3\xA9 bad\xFF\xC3 end");
	sjson_object_end(&o);
	const char *text = sjson_out_text(&o);
	assert(text);
	assert(strcmp(text, "{\"name\":\"na\\\"da\\\\\\n\\u0001\",\"n\":-5,\"u\":18446744073709551615,\"ok\":true,\"none\":null,"
						"\"list\":[1,{},[],\"0x00002715\",{\"pre\":\"made\"}],"
						"\"bad-utf8\":\"ok\xC3\xA9 bad\xEF\xBF\xBD\xEF\xBF\xBD end\"}") == 0);
	/* and it reads back */
	sjson_value_t *v = P(text);
	assert(v && strcmp(sjson_get_string(v, "name", ""), "na\"da\\\n\x01") == 0);
	sjson_free(v);
	sjson_out_free(&o);

	/* an unbalanced document is not handed out */
	sjson_out_init(&o);
	sjson_array_begin(&o);
	assert(sjson_out_text(&o) == NULL);
	sjson_array_end(&o);
	sjson_array_end(&o);
	assert(sjson_out_text(&o) == NULL);
	sjson_out_free(&o);

	sjson_out_init(&o);
	for (int i = 0; i < SJSON_MAX_DEPTH + 2; i++)
		sjson_array_begin(&o);
	assert(o.failed);
	sjson_out_free(&o);
}

static void test_base64(void)
{
	const char *plain[] = {"", "f", "fo", "foo", "foob", "fooba", "foobar"};
	const char *enc[] = {"", "Zg==", "Zm8=", "Zm9v", "Zm9vYg==", "Zm9vYmE=", "Zm9vYmFy"};
	for (int i = 0; i < 7; i++) {
		char *e = sjson_base64_encode((const uint8_t *)plain[i], strlen(plain[i]));
		assert(strcmp(e, enc[i]) == 0);
		size_t n = 99;
		uint8_t *d = sjson_base64_decode(e, &n);
		assert(d && n == strlen(plain[i]) && memcmp(d, plain[i], n) == 0);
		free(d);
		free(e);
	}
	uint8_t all[256];
	for (int i = 0; i < 256; i++)
		all[i] = (uint8_t)i;
	char *e = sjson_base64_encode(all, sizeof(all));
	size_t n = 0;
	uint8_t *d = sjson_base64_decode(e, &n);
	assert(d && n == 256 && memcmp(d, all, 256) == 0);
	free(d);
	free(e);
	const char *bad[] = {"Zg=", "Zg", "Z===", "Zm9v!A==", "=Zm9", "Zg==Zg==", "Zm=v"};
	for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
		assert(sjson_base64_decode(bad[i], &n) == NULL);
}

int main(void)
{
	test_reader();
	test_writer();
	test_base64();
	printf("json: all tests passed\n");
	return 0;
}
