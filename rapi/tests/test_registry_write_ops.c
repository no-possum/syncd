/* SPDX-License-Identifier: MIT */
/*
 * test_registry_write_ops.c — Track B: fake-device tests for the registry WRITE family (create/set/delete + verify).
 *
 * Same pattern as test_cedb_ops.c: a scripted fake RAPI device on loopback
 * port 19905 answers each request from a per-test handler. The handlers
 * ASSERT ON THE REQUEST BYTES (so a marshalling regression fails here, not on
 * hardware) and build replies, including deliberately hostile ones.
 *
 * The wire shapes are those of the original registry.c. Green here means
 * "matches the documented shapes and survives hostile replies" — not that
 * the device agrees. Build under ASan: the oversized-reply cases exist to
 * catch the original's factor-of-two overflow in QueryValueEx.
 */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "../ops/registry_ops.h"
#include "../../support/byteorder.h"

#include <arpa/inet.h>
#include <assert.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define TEST_PORT 19908

/* ------------------------------------------------------------ fake device */

typedef int32_t (*handler_fn)(void *ctx, uint32_t opcode, rapi_buffer_t *req, rapi_buffer_t *reply);

typedef struct {
	int listen_fd;
	pthread_t thread;
	handler_fn fn;
	void *ctx;
	int request_count;
} fake_device_t;

static void *server_main(void *arg)
{
	fake_device_t *d = arg;
	int fd = accept(d->listen_fd, NULL, NULL);
	assert(fd >= 0);

	rapi_buffer_t *req = rapi_buffer_new();
	rapi_buffer_t *reply = rapi_buffer_new();
	while (rapi_buffer_recv(fd, req, 5)) {
		uint32_t opcode = 0;
		assert(rapi_buffer_read_u32(req, &opcode));
		d->request_count++;

		rapi_buffer_clear(reply);
		assert(rapi_buffer_write_u32(reply, 0)); /* result_1 == 0 */
		int32_t hr = d->fn(d->ctx, opcode, req, reply);
		if (hr != 0) {
			rapi_buffer_clear(reply);
			assert(rapi_buffer_write_u32(reply, 1));
			assert(rapi_buffer_write_u32(reply, (uint32_t)hr));
		}
		assert(rapi_buffer_send(fd, reply));
	}
	rapi_buffer_free(req);
	rapi_buffer_free(reply);
	close(fd);
	return NULL;
}

static void start_device(fake_device_t *d, handler_fn fn, void *ctx)
{
	memset(d, 0, sizeof(*d));
	d->fn = fn;
	d->ctx = ctx;
	d->listen_fd = socket(AF_INET, SOCK_STREAM, 0);
	assert(d->listen_fd >= 0);
	int one = 1;
	setsockopt(d->listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	struct sockaddr_in a;
	memset(&a, 0, sizeof(a));
	a.sin_family = AF_INET;
	a.sin_port = htons(TEST_PORT);
	inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
	assert(bind(d->listen_fd, (struct sockaddr *)&a, sizeof(a)) == 0);
	assert(listen(d->listen_fd, 1) == 0);
	assert(pthread_create(&d->thread, NULL, server_main, d) == 0);
}

static rapi_session_t *connect_session(void)
{
	rapi_session_t *s = NULL;
	assert(rapi_session_open_at("127.0.0.1", TEST_PORT, NULL, 0, &s) == RAPI_SESSION_OK);
	return s;
}

static void finish(fake_device_t *d, rapi_session_t *s)
{
	rapi_session_close(s);
	pthread_join(d->thread, NULL);
	close(d->listen_fd);
}


/* ------------------------------------------------------ builders / parsers */

static void put_u32(rapi_buffer_t *b, uint32_t v) { assert(rapi_buffer_write_u32(b, v)); }
static void put_status(rapi_buffer_t *b, uint32_t last_error, int32_t status) { put_u32(b, last_error); put_u32(b, (uint32_t)status); }
static void put_opt_u32(rapi_buffer_t *b, uint32_t v) { put_u32(b, 1); put_u32(b, 4); put_u32(b, 1); put_u32(b, v); }
static void put_opt_bytes(rapi_buffer_t *b, const void *d, uint32_t n)
{
	put_u32(b, 1); put_u32(b, n); put_u32(b, 1);
	assert(rapi_buffer_write_bytes(b, d, n));
}

static void expect_u32(rapi_buffer_t *r, uint32_t want)
{
	uint32_t v = 0xdeadbeef;
	assert(rapi_buffer_read_u32(r, &v));
	if (v != want)
		fprintf(stderr, "request field: got 0x%x, wanted 0x%x\n", v, want);
	assert(v == want);
}

/* write_string shape: [1][units incl NUL][data], or [0] when ascii is NULL. */
static void expect_plain_string(rapi_buffer_t *r, const char *ascii)
{
	if (!ascii) { expect_u32(r, 0); return; }
	expect_u32(r, 1);
	expect_u32(r, (uint32_t)strlen(ascii) + 1);
	for (size_t i = 0; i <= strlen(ascii); i++) {
		uint16_t u;
		assert(rapi_buffer_read_u16(r, &u));
		assert(u == (uint16_t)(unsigned char)ascii[i]);
	}
}

/* write_optional_string shape: [1][bytes incl NUL][1][data], or [0]. Returns presence. */
static bool read_opt_string(rapi_buffer_t *r, char *out, size_t cap)
{
	uint32_t p, bytes, flag;
	assert(rapi_buffer_read_u32(r, &p));
	if (p == 0) { out[0] = '\0'; return false; }
	assert(p == 1 && rapi_buffer_read_u32(r, &bytes) && rapi_buffer_read_u32(r, &flag) && flag == 1);
	size_t n = bytes / 2, w = 0;
	for (size_t i = 0; i < n; i++) {
		uint16_t u;
		assert(rapi_buffer_read_u16(r, &u));
		if (u && w + 1 < cap)
			out[w++] = (char)u;
	}
	out[w] = '\0';
	return true;
}

/* ------------------------------------------------------------ the handler */

#define CAP 256
typedef struct {
	int variant;
	int mode;               /* read-back tamper mode for the verify tests */
	/* last captured SET request */
	uint32_t set_key, set_type, cb;
	bool name_present, blk_present;
	char name[64];
	uint32_t blk_size;
	uint8_t blk[CAP];
	/* the fake device's single stored value, for read-back */
	bool st_valid;
	uint32_t st_type, st_len;
	uint8_t st_bytes[CAP];
	int closes;
	uint32_t closed_handle;
	/* last delete request */
	uint32_t del_key;
	char del_name[64];
	bool del_name_present;
} ctx_t;

static int32_t handler(void *vctx, uint32_t opcode, rapi_buffer_t *req, rapi_buffer_t *reply)
{
	ctx_t *c = vctx;
	if (c->variant == 99)
		return (int32_t)0x80004005; /* protocol-level failure */

	switch (opcode) {
	case RAPI_OP_REG_CLOSE_KEY:
		assert(rapi_buffer_read_u32(req, &c->closed_handle));
		c->closes++;
		put_status(reply, 0, 0);
		return 0;

	case RAPI_OP_REG_CREATE_KEY:
		expect_u32(req, RAPI_HKEY_LOCAL_MACHINE);
		expect_plain_string(req, "Software\\Syncd\\P1");
		expect_plain_string(req, c->mode == 7 ? "Partner" : NULL);
		assert(rapi_buffer_remaining(req) == 0);
		switch (c->variant) {
		case 0: put_status(reply, 0, 0); put_u32(reply, 0x55); put_u32(reply, 1); break;
		case 1: put_status(reply, 0, 0); put_u32(reply, 0x55); put_u32(reply, 2); break;
		case 2: put_status(reply, 5, 5); break;                                   /* access denied */
		case 3: put_status(reply, 0, 0); break;                                   /* no handle */
		case 4: put_status(reply, 0, 0); put_u32(reply, 0x66); break;             /* handle, no disposition */
		case 5: put_status(reply, 0, 0); put_u32(reply, 0); put_u32(reply, 1); break; /* zero handle */
		case 6: put_status(reply, 0, 0); put_u32(reply, 0x55); put_u32(reply, 9); break; /* odd disposition */
		}
		return 0;

	case RAPI_OP_REG_SET_VALUE: {
		assert(rapi_buffer_read_u32(req, &c->set_key));
		c->name_present = read_opt_string(req, c->name, sizeof(c->name));
		assert(rapi_buffer_read_u32(req, &c->set_type));
		uint32_t present;
		assert(rapi_buffer_read_u32(req, &present));
		c->blk_present = present == 1;
		c->blk_size = 0;
		if (c->blk_present) {
			uint32_t flag;
			assert(rapi_buffer_read_u32(req, &c->blk_size) && rapi_buffer_read_u32(req, &flag) && flag == 1);
			uint32_t keep = c->blk_size < CAP ? c->blk_size : CAP;
			assert(rapi_buffer_read_bytes(req, c->blk, keep));
			assert(rapi_buffer_skip(req, c->blk_size - keep));
		}
		assert(rapi_buffer_read_u32(req, &c->cb));
		assert(rapi_buffer_remaining(req) == 0);

		if (c->variant == 1) { put_status(reply, 5, 5); return 0; }
		if (c->variant == 2) return 0;                          /* empty reply: truncated */
		c->st_valid = true;
		c->st_type = c->set_type;
		c->st_len = c->blk_size < CAP ? c->blk_size : CAP;
		memcpy(c->st_bytes, c->blk, c->st_len);
		put_status(reply, 0, 0);
		return 0;
	}

	case RAPI_OP_REG_QUERY_VALUE: {
		if (c->mode == 4) { put_status(reply, 5, 5); return 0; }
		if (!c->st_valid) { put_status(reply, 2, 2); return 0; }
		uint8_t out[CAP];
		memcpy(out, c->st_bytes, c->st_len);
		uint32_t type = c->st_type, len = c->st_len;
		if (c->mode == 1) type += 1;
		if (c->mode == 2 && len > 0) len -= 1;
		if (c->mode == 3 && len > 0) out[0] ^= 0xff;
		put_status(reply, 0, 0);
		put_opt_u32(reply, type);
		put_opt_bytes(reply, out, len);
		put_opt_u32(reply, len);
		return 0;
	}

	case RAPI_OP_REG_DELETE_VALUE:
	case RAPI_OP_REG_DELETE_KEY:
		assert(rapi_buffer_read_u32(req, &c->del_key));
		c->del_name_present = read_opt_string(req, c->del_name, sizeof(c->del_name));
		assert(rapi_buffer_remaining(req) == 0);
		put_status(reply, c->variant == 1 ? 5 : 0, c->variant == 1 ? 5 : 0);
		return 0;
	}
	assert(!"unexpected opcode");
	return 0;
}

static void begin(fake_device_t *d, rapi_session_t **s, ctx_t *ctx)
{
	start_device(d, handler, ctx);
	*s = connect_session();
}

/* ---------------------------------------------------------------- tests */

static void test_encoders(void)
{
	uint8_t *b; uint32_t n;
	assert(reg_encode_sz("Hi", &b, &n) == REG_OK && n == 6);
	assert(memcmp(b, "\x48\x00\x69\x00\x00\x00", 6) == 0);
	free(b);
	assert(reg_encode_sz("\xc3\xa9", &b, &n) == REG_OK && n == 4 && memcmp(b, "\xe9\x00\x00\x00", 4) == 0); /* U+00E9 */
	free(b);
	assert(reg_encode_sz("", &b, &n) == REG_OK && n == 2);
	free(b);
	assert(reg_encode_sz(NULL, &b, &n) == REG_ERR_BAD_ARGS);
	assert(reg_encode_sz("\xff\xfe", &b, &n) == REG_ERR_BAD_ARGS && b == NULL); /* invalid UTF-8 */

	const char *two[] = { "a", "bc" };
	assert(reg_encode_multi_sz(two, 2, &b, &n) == REG_OK && n == 12);
	assert(memcmp(b, "\x61\0\0\0\x62\0\x63\0\0\0\0\0", 12) == 0);
	free(b);
	assert(reg_encode_multi_sz(NULL, 0, &b, &n) == REG_OK && n == 2 && b[0] == 0 && b[1] == 0);
	free(b);
	const char *bad[] = { "a", "" };
	assert(reg_encode_multi_sz(bad, 2, &b, &n) == REG_ERR_BAD_ARGS && b == NULL);
	printf("ok: UTF-16LE encoders (SZ with NUL, multi-SZ with terminators, invalid input refused)\n");
}

static void test_create_key(void)
{
	rapi_hkey_t key; uint32_t disp; reg_detail_t d;
	const struct { int variant; reg_status_t st; uint32_t disp; } cases[] = {
		{ 0, REG_OK, RAPI_REG_CREATED_NEW_KEY }, { 1, REG_OK, RAPI_REG_OPENED_EXISTING_KEY },
		{ 6, REG_OK, 9 }, { 2, REG_ERR_DEVICE, 0 }, { 3, REG_ERR_MALFORMED, 0 },
		{ 4, REG_ERR_MALFORMED, 0 }, { 5, REG_ERR_MALFORMED, 0 }, { 99, REG_ERR_PROTOCOL, 0 },
	};
	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		ctx_t ctx = { .variant = cases[i].variant };
		fake_device_t dev; rapi_session_t *s;
		begin(&dev, &s, &ctx);
		key = 77; disp = 77;
		reg_status_t st = rapi_op_reg_create_key(s, RAPI_HKEY_LOCAL_MACHINE, "Software\\Syncd\\P1", NULL, &key, &disp, &d);
		if (st != cases[i].st)
			fprintf(stderr, "create variant %d: got %s\n", cases[i].variant, reg_status_str(st));
		assert(st == cases[i].st);
		if (st == REG_OK) { assert(key == 0x55 && disp == cases[i].disp); }
		else { assert(key == 0 && disp == 0); }
		if (cases[i].variant == 2) assert(d.status == 5 && d.last_error == 5);
		if (cases[i].variant == 4) { /* the device opened a key we couldn't describe: it must be closed */
			assert(ctx.closes == 1 && ctx.closed_handle == 0x66);
		} else {
			assert(ctx.closes == 0);
		}
		finish(&dev, s);
	}
	/* class string, and caller errors that send nothing */
	ctx_t ctx = { .variant = 0, .mode = 7 };
	fake_device_t dev; rapi_session_t *s;
	begin(&dev, &s, &ctx);
	assert(rapi_op_reg_create_key(s, RAPI_HKEY_LOCAL_MACHINE, "Software\\Syncd\\P1", "Partner", &key, NULL, NULL) == REG_OK);
	assert(rapi_op_reg_create_key(s, RAPI_HKEY_LOCAL_MACHINE, "", NULL, &key, NULL, NULL) == REG_ERR_BAD_ARGS);
	assert(rapi_op_reg_create_key(s, RAPI_HKEY_LOCAL_MACHINE, NULL, NULL, &key, NULL, NULL) == REG_ERR_BAD_ARGS);
	assert(rapi_op_reg_create_key(s, RAPI_HKEY_LOCAL_MACHINE, "x", NULL, NULL, NULL, NULL) == REG_ERR_BAD_ARGS);
	finish(&dev, s);
	assert(dev.request_count == 1);
	printf("ok: CreateKeyEx: request bytes, both dispositions, failures, truncation, no handle leak, bad args send nothing\n");
}

static void test_set_value_wire(void)
{
	ctx_t ctx = { .variant = 0 };
	fake_device_t dev; rapi_session_t *s;
	begin(&dev, &s, &ctx);
	reg_detail_t d;

	uint32_t v = 0x12345678u;
	assert(rapi_op_reg_set_dword(s, 0x42, "PCur", v, &d) == REG_OK);
	assert(v == 0x12345678u); /* caller's variable untouched */
	assert(ctx.set_key == 0x42 && ctx.name_present && strcmp(ctx.name, "PCur") == 0 && ctx.set_type == RAPI_REG_DWORD);
	assert(ctx.blk_present && ctx.blk_size == 4 && ctx.cb == 4 && memcmp(ctx.blk, "\x78\x56\x34\x12", 4) == 0);

	assert(rapi_op_reg_set_string(s, 0x42, "PName", "brain", &d) == REG_OK);
	assert(ctx.set_type == RAPI_REG_SZ && ctx.blk_size == 12 && ctx.cb == 12); /* 6 units incl NUL = 12 BYTES */
	assert(memcmp(ctx.blk, "b\0r\0a\0i\0n\0\0\0", 12) == 0);

	const uint8_t bin[3] = { 1, 2, 3 };
	assert(rapi_op_reg_set_value(s, 0x42, "Blob", RAPI_REG_BINARY, bin, 3, &d) == REG_OK);
	assert(ctx.set_type == RAPI_REG_BINARY && ctx.blk_size == 3 && ctx.cb == 3 && memcmp(ctx.blk, bin, 3) == 0);

	const uint8_t be[4] = { 0x12, 0x34, 0x56, 0x78 }; /* big-endian value bytes, sent exactly as given */
	assert(rapi_op_reg_set_value(s, 0x42, "BE", RAPI_REG_DWORD_BIG_ENDIAN, be, 4, &d) == REG_OK);
	assert(ctx.set_type == RAPI_REG_DWORD_BIG_ENDIAN && memcmp(ctx.blk, be, 4) == 0 && ctx.cb == 4);

	const char *two[] = { "a", "bc" };
	uint8_t *ms; uint32_t mlen;
	assert(reg_encode_multi_sz(two, 2, &ms, &mlen) == REG_OK);
	assert(rapi_op_reg_set_value(s, 0x42, "Multi", RAPI_REG_MULTI_SZ, ms, mlen, &d) == REG_OK);
	assert(ctx.set_type == RAPI_REG_MULTI_SZ && ctx.cb == 12 && memcmp(ctx.blk, ms, 12) == 0);
	free(ms);

	assert(rapi_op_reg_set_value(s, 0x42, NULL, RAPI_REG_BINARY, bin, 3, &d) == REG_OK && !ctx.name_present); /* default value */
	assert(rapi_op_reg_set_value(s, 0x42, "Absent", RAPI_REG_NONE, NULL, 0, &d) == REG_OK && !ctx.blk_present && ctx.cb == 0);
	assert(rapi_op_reg_set_value(s, 0x42, "Empty", RAPI_REG_BINARY, bin, 0, &d) == REG_OK && ctx.blk_present && ctx.blk_size == 0 && ctx.cb == 0);

	/* large but permitted, then one byte too many (refused before sending) */
	uint8_t *big = calloc(1, REG_SET_DATA_MAX + 1);
	assert(rapi_op_reg_set_value(s, 0x42, "Big", RAPI_REG_BINARY, big, REG_SET_DATA_MAX, &d) == REG_OK && ctx.cb == REG_SET_DATA_MAX);
	assert(rapi_op_reg_set_value(s, 0x42, "Big", RAPI_REG_BINARY, big, REG_SET_DATA_MAX + 1, &d) == REG_ERR_BAD_ARGS);
	free(big);

	/* refused locally: nothing reaches the wire */
	assert(rapi_op_reg_set_value(s, 0x42, "x", RAPI_REG_DWORD, bin, 3, &d) == REG_ERR_BAD_ARGS);
	assert(rapi_op_reg_set_value(s, 0x42, "x", RAPI_REG_DWORD_BIG_ENDIAN, be, 2, &d) == REG_ERR_BAD_ARGS);
	assert(rapi_op_reg_set_value(s, 0x42, "x", RAPI_REG_SZ, bin, 3, &d) == REG_ERR_BAD_ARGS);   /* odd byte count */
	assert(rapi_op_reg_set_value(s, 0x42, "x", RAPI_REG_BINARY, NULL, 5, &d) == REG_ERR_BAD_ARGS);
	assert(rapi_op_reg_set_string(s, 0x42, "x", NULL, &d) == REG_ERR_BAD_ARGS);
	finish(&dev, s);
	assert(dev.request_count == 9);
	printf("ok: SetValueEx: DWORD LE untouched, SZ cbData in bytes, BINARY, BE raw, MULTI_SZ, default name, absent/empty blocks, size limits\n");
}

static void test_set_value_failures(void)
{
	reg_detail_t d;
	const struct { int variant; reg_status_t st; } cases[] = { { 1, REG_ERR_DEVICE }, { 2, REG_ERR_MALFORMED }, { 99, REG_ERR_PROTOCOL } };
	for (size_t i = 0; i < 3; i++) {
		ctx_t ctx = { .variant = cases[i].variant };
		fake_device_t dev; rapi_session_t *s;
		begin(&dev, &s, &ctx);
		assert(rapi_op_reg_set_dword(s, 1, "PId", 7, &d) == cases[i].st);
		if (cases[i].variant == 1) assert(d.status == 5 && d.last_error == 5);
		if (cases[i].variant == 99) assert((uint32_t)d.status == 0x80004005u);
		finish(&dev, s);
	}
	printf("ok: SetValueEx: device failure (status/last_error reported), truncated reply, protocol failure\n");
}

static void test_verified_write(void)
{
	reg_verify_result_t vr; reg_detail_t d;
	const struct { int mode; reg_status_t st; reg_verify_result_t vr; } cases[] = {
		{ 0, REG_OK, REG_VERIFY_OK }, { 1, REG_ERR_VERIFY, REG_VERIFY_TYPE_MISMATCH },
		{ 2, REG_ERR_VERIFY, REG_VERIFY_LENGTH_MISMATCH }, { 3, REG_ERR_VERIFY, REG_VERIFY_BYTES_MISMATCH },
		{ 4, REG_ERR_VERIFY, REG_VERIFY_READ_FAILED },
	};
	uint8_t *sz; uint32_t szlen;
	assert(reg_encode_sz("brain", &sz, &szlen) == REG_OK);
	for (size_t i = 0; i < 5; i++) {
		ctx_t ctx = { .variant = 0, .mode = cases[i].mode };
		fake_device_t dev; rapi_session_t *s;
		begin(&dev, &s, &ctx);
		assert(rapi_op_reg_set_value_verified(s, 9, "PName", RAPI_REG_SZ, sz, szlen, &vr, &d) == cases[i].st);
		if (vr != cases[i].vr)
			fprintf(stderr, "mode %d: verify=%s\n", cases[i].mode, reg_verify_str(vr));
		assert(vr == cases[i].vr);
		finish(&dev, s);
	}
	/* a failed write never reaches verification */
	ctx_t ctx = { .variant = 1 };
	fake_device_t dev; rapi_session_t *s;
	begin(&dev, &s, &ctx);
	assert(rapi_op_reg_set_value_verified(s, 9, "PName", RAPI_REG_SZ, sz, szlen, &vr, &d) == REG_ERR_DEVICE && vr == REG_VERIFY_NOT_RUN);
	finish(&dev, s);
	assert(dev.request_count == 1);
	free(sz);
	printf("ok: verified write: type, length and byte mismatches and read failures reported separately from write failure\n");
}

static void test_deletes_policy_gated(void)
{
	ctx_t ctx = { .variant = 0 };
	fake_device_t dev; rapi_session_t *s;
	begin(&dev, &s, &ctx);
	reg_detail_t d;
	reg_policy_t none = { 0 }, val_only = { REG_ALLOW_DELETE_VALUE }, key_only = { REG_ALLOW_DELETE_KEY };

	/* refused without authorization: NOTHING is sent */
	assert(rapi_op_reg_delete_value(s, NULL, 3, "PId", &d) == REG_ERR_DENIED);
	assert(rapi_op_reg_delete_value(s, &none, 3, "PId", &d) == REG_ERR_DENIED);
	assert(rapi_op_reg_delete_value(s, &key_only, 3, "PId", &d) == REG_ERR_DENIED);
	assert(rapi_op_reg_delete_key(s, NULL, 3, "P1", &d) == REG_ERR_DENIED);
	assert(rapi_op_reg_delete_key(s, &val_only, 3, "P1", &d) == REG_ERR_DENIED);

	assert(rapi_op_reg_delete_value(s, &val_only, 3, "PId", &d) == REG_OK);
	assert(ctx.del_key == 3 && ctx.del_name_present && strcmp(ctx.del_name, "PId") == 0);
	assert(rapi_op_reg_delete_value(s, &val_only, 3, NULL, &d) == REG_OK && !ctx.del_name_present);
	assert(rapi_op_reg_delete_key(s, &key_only, 3, "P1", &d) == REG_OK && strcmp(ctx.del_name, "P1") == 0);
	assert(rapi_op_reg_delete_key(s, &key_only, 3, "", &d) == REG_ERR_BAD_ARGS);
	ctx.variant = 1;
	assert(rapi_op_reg_delete_key(s, &key_only, 3, "P1", &d) == REG_ERR_DEVICE && d.status == 5);
	finish(&dev, s);
	assert(dev.request_count == 4);
	printf("ok: deletes are refused without an explicit policy (nothing sent) and marshal correctly when authorized\n");
}

int main(void)
{
	test_encoders();
	test_create_key();
	test_set_value_wire();
	test_set_value_failures();
	test_verified_write();
	test_deletes_policy_gated();
	printf("All registry write-op tests passed.\n");
	return 0;
}
