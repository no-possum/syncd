/* SPDX-License-Identifier: MIT */
/*
 * test_registry_ops.c — WP4a: fake-device tests for the registry read path.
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

#define TEST_PORT 19905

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

/* --------------------------------------------- request-side assertions */

static void expect_u32(rapi_buffer_t *r, uint32_t want)
{
	uint32_t v = 0xdeadbeef;
	assert(rapi_buffer_read_u32(r, &v));
	if (v != want)
		fprintf(stderr, "request field: got 0x%x, wanted 0x%x\n", v, want);
	assert(v == want);
}

/* [1][size][0]: an "out" parameter reserving `size` bytes, no data sent. */
static void expect_opt_out(rapi_buffer_t *r, uint32_t size)
{
	expect_u32(r, 1);
	expect_u32(r, size);
	expect_u32(r, 0);
}

/* [1][4][1][value]: an in/out u32 carrying its current value. */
static void expect_opt_inout_u32(rapi_buffer_t *r, uint32_t value)
{
	expect_u32(r, 1);
	expect_u32(r, 4);
	expect_u32(r, 1);
	expect_u32(r, value);
}

static void expect_wide(rapi_buffer_t *r, uint32_t units_incl_nul, const char *ascii)
{
	assert(units_incl_nul == strlen(ascii) + 1);
	for (uint32_t i = 0; i < units_incl_nul; i++) {
		uint16_t u;
		assert(rapi_buffer_read_u16(r, &u));
		assert(u == (uint16_t)(unsigned char)ascii[i]);
	}
}

/* write_string shape: [1][units incl NUL][data] (RegOpenKeyEx's subkey). */
static void expect_plain_string(rapi_buffer_t *r, const char *ascii)
{
	expect_u32(r, 1);
	expect_u32(r, (uint32_t)strlen(ascii) + 1);
	expect_wide(r, (uint32_t)strlen(ascii) + 1, ascii);
}

/* write_optional_string shape: [1][bytes incl NUL][1][data] (a value name). */
static void expect_optional_string(rapi_buffer_t *r, const char *ascii)
{
	size_t units = strlen(ascii) + 1;
	expect_u32(r, 1);
	expect_u32(r, (uint32_t)(units * 2));
	expect_u32(r, 1);
	expect_wide(r, (uint32_t)units, ascii);
}

/* --------------------------------------------------- reply-side builders */

static void put_wide(rapi_buffer_t *b, const char *ascii, bool with_nul)
{
	for (const char *p = ascii; *p; p++)
		assert(rapi_buffer_write_u16(b, (uint16_t)(unsigned char)*p));
	if (with_nul)
		assert(rapi_buffer_write_u16(b, 0));
}

/* [1][4][1][v] — what the device returns for an optional u32. */
static void put_opt_u32(rapi_buffer_t *b, uint32_t v)
{
	assert(rapi_buffer_write_u32(b, 1));
	assert(rapi_buffer_write_u32(b, 4));
	assert(rapi_buffer_write_u32(b, 1));
	assert(rapi_buffer_write_u32(b, v));
}

/* [1][size][1][data...] with an explicit declared size (which a hostile
 * device can make differ from what it then sends — callers keep them equal). */
static void put_opt_bytes(rapi_buffer_t *b, const void *data, uint32_t size)
{
	assert(rapi_buffer_write_u32(b, 1));
	assert(rapi_buffer_write_u32(b, size));
	assert(rapi_buffer_write_u32(b, 1));
	assert(rapi_buffer_write_bytes(b, data, size));
}

static void put_opt_wide(rapi_buffer_t *b, const char *ascii)
{
	size_t units = strlen(ascii) + 1;
	assert(rapi_buffer_write_u32(b, 1));
	assert(rapi_buffer_write_u32(b, (uint32_t)(units * 2)));
	assert(rapi_buffer_write_u32(b, 1));
	put_wide(b, ascii, true);
}

static void put_status(rapi_buffer_t *b, uint32_t last_error, int32_t status)
{
	assert(rapi_buffer_write_u32(b, last_error));
	assert(rapi_buffer_write_u32(b, (uint32_t)status));
}

/* The type + data + cbData triple shared by QueryValueEx and EnumValue replies. */
static void put_value_sz(rapi_buffer_t *b, const char *ascii)
{
	put_opt_u32(b, RAPI_REG_SZ);
	put_opt_wide(b, ascii);
	put_opt_u32(b, (uint32_t)((strlen(ascii) + 1) * 2));
}

/* ------------------------------------------------------------ the tests */

typedef struct {
	int variant;
	int calls;
	uint32_t seen_cap;
} ctx_t;

#define APPT_DB "Appointments Database"

static int32_t handler(void *vctx, uint32_t opcode, rapi_buffer_t *req, rapi_buffer_t *reply)
{
	ctx_t *c = vctx;
	c->calls++;

	switch (opcode) {
	case RAPI_OP_REG_OPEN_KEY: {
		expect_u32(req, RAPI_HKEY_LOCAL_MACHINE);
		expect_plain_string(req, "Explorer\\Database");
		assert(rapi_buffer_remaining(req) == 0);
		if (c->variant == 1) {
			put_status(reply, 2, RAPI_WIN32_ERROR_FILE_NOT_FOUND);
			return 0;
		}
		put_status(reply, 0, 0);
		if (c->variant != 99) /* 99: reply truncated before the handle */
			assert(rapi_buffer_write_u32(reply, 0x1234));
		return 0;
	}

	case RAPI_OP_REG_CLOSE_KEY:
		expect_u32(req, 0x1234);
		assert(rapi_buffer_remaining(req) == 0);
		put_status(reply, 0, 0);
		return 0;

	case RAPI_OP_REG_QUERY_VALUE: {
		expect_u32(req, 0x1234);
		expect_optional_string(req, "AppointmentsDatabase");
		expect_u32(req, 0); /* reserved: absent */
		expect_opt_out(req, 4); /* type is ALWAYS requested (departure #2) */
		/* The data size and cbData are BYTES: the capacity we offered, twice
		 * (departure #1). A factor-of-two slip would show up right here. */
		uint32_t one, size, flag;
		assert(rapi_buffer_read_u32(req, &one) && one == 1);
		assert(rapi_buffer_read_u32(req, &size));
		assert(rapi_buffer_read_u32(req, &flag) && flag == 0);
		c->seen_cap = size;
		expect_opt_inout_u32(req, size);
		assert(rapi_buffer_remaining(req) == 0);

		switch (c->variant) {
		case 0: /* a normal REG_SZ, the shape the PIM apps read */
			put_status(reply, 0, 0);
			put_value_sz(reply, APPT_DB);
			return 0;
		case 1: { /* REG_DWORD */
			put_status(reply, 0, 0);
			put_opt_u32(reply, RAPI_REG_DWORD);
			uint8_t d[4] = { 0x78, 0x56, 0x34, 0x12 };
			put_opt_bytes(reply, d, 4);
			put_opt_u32(reply, 4);
			return 0;
		}
		case 2: /* ERROR_MORE_DATA until the buffer has doubled */
			if (size < 2048) {
				put_status(reply, 0, RAPI_WIN32_ERROR_MORE_DATA);
				return 0;
			}
			put_status(reply, 0, 0);
			put_value_sz(reply, APPT_DB);
			return 0;
		case 3: { /* HOSTILE: device sends twice our capacity and claims it */
			put_status(reply, 0, 0);
			put_opt_u32(reply, RAPI_REG_BINARY);
			uint8_t *big = malloc((size_t)size * 2);
			memset(big, 0xAA, (size_t)size * 2);
			put_opt_bytes(reply, big, size * 2);
			free(big);
			put_opt_u32(reply, size * 2);
			return 0;
		}
		case 4: /* truncated: no cbData */
			put_status(reply, 0, 0);
			put_opt_u32(reply, RAPI_REG_SZ);
			put_opt_wide(reply, "x");
			return 0;
		case 5: { /* REG_BINARY, 3 bytes; cbData is authoritative even if the data field is padded */
			put_status(reply, 0, 0);
			put_opt_u32(reply, RAPI_REG_BINARY);
			uint8_t d[8] = { 1, 2, 3, 0, 0, 0, 0, 0 };
			put_opt_bytes(reply, d, 8);
			put_opt_u32(reply, 3);
			return 0;
		}
		case 6: /* ERROR_MORE_DATA forever: the retry must be bounded */
			put_status(reply, 0, RAPI_WIN32_ERROR_MORE_DATA);
			return 0;
		case 7: /* key doesn't have the value */
			put_status(reply, 2, RAPI_WIN32_ERROR_FILE_NOT_FOUND);
			return 0;
		}
		return 0;
	}

	case RAPI_OP_REG_ENUM_VALUE: {
		expect_u32(req, 0x1234);
		uint32_t index;
		assert(rapi_buffer_read_u32(req, &index));
		expect_opt_out(req, RAPI_REG_NAME_MAX_UNITS * 2);          /* name buffer: BYTES */
		expect_opt_inout_u32(req, RAPI_REG_NAME_MAX_UNITS);        /* cbName: CHARACTERS */
		expect_u32(req, 0);                                         /* reserved: absent */
		expect_opt_out(req, 4);                                     /* type */
		uint32_t one, size, flag;
		assert(rapi_buffer_read_u32(req, &one) && one == 1);
		assert(rapi_buffer_read_u32(req, &size));
		assert(rapi_buffer_read_u32(req, &flag) && flag == 0);
		expect_opt_inout_u32(req, size);
		assert(rapi_buffer_remaining(req) == 0);

		if (c->variant == 1) { /* HOSTILE: a name that fills the whole buffer with no terminator */
			put_status(reply, 0, 0);
			uint8_t *name = malloc(RAPI_REG_NAME_MAX_UNITS * 2);
			for (uint32_t i = 0; i < RAPI_REG_NAME_MAX_UNITS; i++) {
				name[i * 2] = 'a';
				name[i * 2 + 1] = 0;
			}
			put_opt_bytes(reply, name, RAPI_REG_NAME_MAX_UNITS * 2);
			free(name);
			put_opt_u32(reply, RAPI_REG_NAME_MAX_UNITS);
			put_value_sz(reply, "v");
			return 0;
		}
		if (index == 0) {
			put_status(reply, 0, 0);
			put_opt_wide(reply, "Foo");   /* name data... */
			put_opt_u32(reply, 3);        /* ...cbName in characters, excluding the NUL */
			put_value_sz(reply, "bar");   /* type, data, cbData */
		} else if (index == 1) {
			put_status(reply, 0, 0);
			put_opt_wide(reply, "Num");
			put_opt_u32(reply, 3);
			put_opt_u32(reply, RAPI_REG_DWORD);
			uint8_t d[4] = { 7, 0, 0, 0 };
			put_opt_bytes(reply, d, 4);
			put_opt_u32(reply, 4);
		} else {
			put_status(reply, RAPI_WIN32_ERROR_NO_MORE_ITEMS, RAPI_WIN32_ERROR_NO_MORE_ITEMS);
		}
		return 0;
	}

	case RAPI_OP_REG_ENUM_KEY: {
		expect_u32(req, 0x1234);
		uint32_t index;
		assert(rapi_buffer_read_u32(req, &index));
		expect_opt_out(req, RAPI_REG_NAME_MAX_UNITS * 2);
		expect_opt_inout_u32(req, RAPI_REG_NAME_MAX_UNITS);
		expect_u32(req, 0); /* reserved */
		expect_u32(req, 0); /* class: absent */
		expect_u32(req, 0); /* cbClass: absent */
		expect_opt_out(req, 8); /* last-write time */
		assert(rapi_buffer_remaining(req) == 0);

		if (index == 0) {
			put_status(reply, 0, 0);
			put_opt_wide(reply, "Pim");
			put_opt_u32(reply, 3);
			assert(rapi_buffer_write_u32(reply, 0)); /* class: absent */
			assert(rapi_buffer_write_u32(reply, 0)); /* cbClass: absent */
			uint8_t ft[8];
			rapi_buffer_t *tmp = rapi_buffer_new();
			assert(rapi_buffer_write_filetime(tmp, 0xAAAA0001u, 0x01D00000u));
			memcpy(ft, rapi_buffer_data(tmp), 8);
			rapi_buffer_free(tmp);
			put_opt_bytes(reply, ft, 8);
		} else {
			put_status(reply, RAPI_WIN32_ERROR_NO_MORE_ITEMS, RAPI_WIN32_ERROR_NO_MORE_ITEMS);
		}
		return 0;
	}

	case RAPI_OP_REG_QUERY_INFO: {
		expect_u32(req, 0x1234);
		expect_u32(req, 0);
		expect_u32(req, 0);
		expect_u32(req, 0);
		for (int i = 0; i < 7; i++)
			expect_opt_out(req, 4);
		expect_opt_out(req, 8);
		assert(rapi_buffer_remaining(req) == 0);

		put_status(reply, 0, 0);
		assert(rapi_buffer_write_u32(reply, 0)); /* class: absent */
		assert(rapi_buffer_write_u32(reply, 0)); /* cbClass: absent */
		put_opt_u32(reply, 4);    /* subkeys */
		put_opt_u32(reply, 20);   /* longest subkey */
		put_opt_u32(reply, 0);    /* longest class */
		put_opt_u32(reply, 3);    /* values */
		put_opt_u32(reply, 21);   /* longest value name */
		put_opt_u32(reply, 44);   /* longest value, bytes */
		put_opt_u32(reply, 0);    /* security descriptor */
		uint8_t ft[8] = { 1, 0, 0, 0, 2, 0, 0, 0 };
		put_opt_bytes(reply, ft, 8);
		return 0;
	}
	}
	assert(!"unexpected opcode");
	return 0;
}

static int32_t fail_handler(void *ctx, uint32_t opcode, rapi_buffer_t *req, rapi_buffer_t *reply)
{
	(void)ctx; (void)opcode; (void)req; (void)reply;
	return (int32_t)0x80004005; /* E_FAIL */
}

static void test_value_decoder(void)
{
	reg_value_t v;
	/* "Hi\0" as UTF-16LE */
	const uint8_t sz[6] = { 'H', 0, 'i', 0, 0, 0 };
	assert(reg_value_from_bytes(RAPI_REG_SZ, sz, 6, &v) == REG_OK);
	assert(strcmp(v.str, "Hi") == 0 && v.byte_len == 6 && v.bytes);
	reg_value_free(&v);
	assert(v.str == NULL && v.bytes == NULL && v.byte_len == 0);

	/* unterminated string: decoded to the end of the data, never past it */
	const uint8_t un[4] = { 'a', 0, 'b', 0 };
	assert(reg_value_from_bytes(RAPI_REG_SZ, un, 4, &v) == REG_OK && strcmp(v.str, "ab") == 0);
	reg_value_free(&v);

	/* odd byte count: the dangling byte is ignored */
	const uint8_t odd[3] = { 'a', 0, 'b' };
	assert(reg_value_from_bytes(RAPI_REG_SZ, odd, 3, &v) == REG_OK && strcmp(v.str, "a") == 0);
	reg_value_free(&v);

	/* zero-length string value */
	assert(reg_value_from_bytes(RAPI_REG_SZ, NULL, 0, &v) == REG_OK && strcmp(v.str, "") == 0);
	reg_value_free(&v);

	const uint8_t dw[4] = { 0x78, 0x56, 0x34, 0x12 };
	assert(reg_value_from_bytes(RAPI_REG_DWORD, dw, 4, &v) == REG_OK && v.dword == 0x12345678u);
	reg_value_free(&v);
	assert(reg_value_from_bytes(RAPI_REG_DWORD_BIG_ENDIAN, dw, 4, &v) == REG_OK && v.dword == 0x78563412u);
	reg_value_free(&v);

	/* a DWORD of the wrong length keeps its bytes and doesn't invent a value */
	assert(reg_value_from_bytes(RAPI_REG_DWORD, dw, 2, &v) == REG_OK && v.dword == 0 && v.byte_len == 2);
	reg_value_free(&v);

	/* unknown type preserved */
	assert(reg_value_from_bytes(99, dw, 4, &v) == REG_OK && v.type == 99 && v.byte_len == 4 && !v.str);
	reg_value_free(&v);
	printf("ok: value decoder (SZ incl. unterminated/odd/empty, DWORD LE/BE, unknown types, free)\n");
}

static void test_open_close(void)
{
	ctx_t ctx = { .variant = 0 };
	fake_device_t dev;
	start_device(&dev, handler, &ctx);
	rapi_session_t *s = connect_session();

	rapi_hkey_t key = 0;
	reg_detail_t d;
	assert(rapi_op_reg_open_key(s, RAPI_HKEY_LOCAL_MACHINE, "Explorer\\Database", &key, &d) == REG_OK);
	assert(key == 0x1234 && d.status == 0);
	assert(rapi_op_reg_close_key(s, key, &d) == REG_OK);

	finish(&dev, s);

	/* missing key: device refusal with the Win32 status reported */
	ctx.variant = 1;
	start_device(&dev, handler, &ctx);
	s = connect_session();
	key = 77;
	assert(rapi_op_reg_open_key(s, RAPI_HKEY_LOCAL_MACHINE, "Explorer\\Database", &key, &d) == REG_ERR_DEVICE);
	assert(key == 0 && d.status == RAPI_WIN32_ERROR_FILE_NOT_FOUND && d.last_error == 2);
	finish(&dev, s);

	/* truncated reply (status but no handle) */
	ctx.variant = 99;
	start_device(&dev, handler, &ctx);
	s = connect_session();
	assert(rapi_op_reg_open_key(s, RAPI_HKEY_LOCAL_MACHINE, "Explorer\\Database", &key, NULL) == REG_ERR_MALFORMED);
	assert(key == 0);
	finish(&dev, s);
	printf("ok: Open/Close marshal as registry.c does; missing key and truncated reply handled\n");
}

static reg_status_t query(int variant, reg_value_t *v, reg_detail_t *d, ctx_t *ctx_out, int *requests)
{
	ctx_t ctx = { .variant = variant };
	fake_device_t dev;
	start_device(&dev, handler, &ctx);
	rapi_session_t *s = connect_session();
	reg_status_t st = rapi_op_reg_query_value(s, 0x1234, "AppointmentsDatabase", v, d);
	finish(&dev, s);
	if (ctx_out)
		*ctx_out = ctx;
	if (requests)
		*requests = dev.request_count;
	return st;
}

static void test_query_value(void)
{
	reg_value_t v;
	reg_detail_t d;
	ctx_t c;
	int n;

	/* the discovery command's shape: REG_SZ, size reported in BYTES */
	assert(query(0, &v, &d, &c, &n) == REG_OK);
	assert(v.type == RAPI_REG_SZ && strcmp(v.str, APPT_DB) == 0);
	assert(v.byte_len == (strlen(APPT_DB) + 1) * 2); /* 44: bytes, not characters */
	assert(c.seen_cap == RAPI_REG_DATA_INITIAL && n == 1);
	reg_value_free(&v);

	assert(query(1, &v, &d, NULL, NULL) == REG_OK);
	assert(v.type == RAPI_REG_DWORD && v.dword == 0x12345678u);
	reg_value_free(&v);

	/* MORE_DATA: grows (doubling) and retries on the same session */
	assert(query(2, &v, &d, &c, &n) == REG_OK);
	assert(n == 2 && c.seen_cap == 2048 && strcmp(v.str, APPT_DB) == 0);
	reg_value_free(&v);

	/* HOSTILE: the device sends and claims twice the offered capacity (the
	 * original would have written past the caller's buffer). Rejected, and
	 * clean under ASan. */
	assert(query(3, &v, &d, NULL, NULL) == REG_ERR_MALFORMED);
	assert(v.bytes == NULL && v.str == NULL);

	assert(query(4, &v, &d, NULL, NULL) == REG_ERR_MALFORMED); /* no cbData */

	/* padded data field, authoritative cbData */
	assert(query(5, &v, &d, NULL, NULL) == REG_OK);
	assert(v.type == RAPI_REG_BINARY && v.byte_len == 3 && memcmp(v.bytes, "\1\2\3", 3) == 0);
	reg_value_free(&v);

	/* endless MORE_DATA: bounded, ends as a device error */
	assert(query(6, &v, &d, &c, &n) == REG_ERR_DEVICE);
	assert(d.status == RAPI_WIN32_ERROR_MORE_DATA && c.seen_cap == RAPI_REG_DATA_MAX);
	/* 1024 -> 2048 -> ... -> 1 MiB is 11 requests */
	assert(n == 11);

	printf("ok: QueryValueEx: REG_SZ in bytes, DWORD, MORE_DATA retry (bounded), 2x-overflow reply rejected\n");
}

static void test_enum_value(void)
{
	ctx_t ctx = { .variant = 0 };
	fake_device_t dev;
	start_device(&dev, handler, &ctx);
	rapi_session_t *s = connect_session();

	char *name = NULL;
	reg_value_t v;
	reg_detail_t d;
	assert(rapi_op_reg_enum_value(s, 0x1234, 0, &name, &v, &d) == REG_OK);
	assert(strcmp(name, "Foo") == 0 && strcmp(v.str, "bar") == 0);
	free(name);
	reg_value_free(&v);

	assert(rapi_op_reg_enum_value(s, 0x1234, 1, &name, &v, &d) == REG_OK);
	assert(strcmp(name, "Num") == 0 && v.type == RAPI_REG_DWORD && v.dword == 7);
	free(name);
	reg_value_free(&v);

	assert(rapi_op_reg_enum_value(s, 0x1234, 2, &name, &v, &d) == REG_END);
	assert(name == NULL && d.status == RAPI_WIN32_ERROR_NO_MORE_ITEMS);
	finish(&dev, s);

	/* HOSTILE: unterminated name filling the buffer */
	ctx.variant = 1;
	start_device(&dev, handler, &ctx);
	s = connect_session();
	assert(rapi_op_reg_enum_value(s, 0x1234, 0, &name, &v, &d) == REG_ERR_MALFORMED);
	assert(name == NULL && v.str == NULL && v.bytes == NULL);
	finish(&dev, s);
	printf("ok: EnumValue: name in characters / data in bytes, walks to REG_END, unterminated name rejected\n");
}

static void test_enum_key_and_info(void)
{
	ctx_t ctx = { 0 };
	fake_device_t dev;
	start_device(&dev, handler, &ctx);
	rapi_session_t *s = connect_session();

	char *name = NULL;
	uint32_t lo = 0, hi = 0;
	reg_detail_t d;
	assert(rapi_op_reg_enum_key(s, 0x1234, 0, &name, &lo, &hi, &d) == REG_OK);
	assert(strcmp(name, "Pim") == 0 && lo == 0xAAAA0001u && hi == 0x01D00000u);
	free(name);
	assert(rapi_op_reg_enum_key(s, 0x1234, 1, &name, &lo, &hi, &d) == REG_END && name == NULL);
	assert(rapi_op_reg_enum_key(s, 0x1234, 1, &name, NULL, NULL, NULL) == REG_END); /* NULL out-params are fine */

	reg_keyinfo_t info;
	assert(rapi_op_reg_query_info(s, 0x1234, &info, &d) == REG_OK);
	assert(info.subkey_count == 4 && info.max_subkey_len == 20 && info.value_count == 3);
	assert(info.max_value_name_len == 21 && info.max_value_len == 44 && info.security_desc_len == 0);
	assert(info.last_write_lo == 1 && info.last_write_hi == 2);

	finish(&dev, s);
	printf("ok: EnumKeyEx walks to REG_END with the last-write time; QueryInfoKey decodes all seven counts\n");
}

static void test_protocol_failure_and_bad_args(void)
{
	fake_device_t dev;
	start_device(&dev, fail_handler, NULL);
	rapi_session_t *s = connect_session();

	reg_detail_t d;
	rapi_hkey_t key;
	reg_value_t v;
	assert(rapi_op_reg_open_key(s, RAPI_HKEY_LOCAL_MACHINE, "x", &key, &d) == REG_ERR_PROTOCOL);
	assert((uint32_t)d.status == 0x80004005u);
	assert(rapi_op_reg_query_value(s, 1, "x", &v, &d) == REG_ERR_PROTOCOL);

	assert(rapi_op_reg_open_key(s, 1, "x", NULL, NULL) == REG_ERR_BAD_ARGS);
	assert(rapi_op_reg_query_value(s, 1, "x", NULL, NULL) == REG_ERR_BAD_ARGS);

	finish(&dev, s);
	assert(dev.request_count == 2); /* the bad-args calls never hit the wire */
	printf("ok: a RAPI-level failure surfaces as REG_ERR_PROTOCOL with the HRESULT; bad args send nothing\n");
}

int main(void)
{
	test_value_decoder();
	test_open_close();
	test_query_value();
	test_enum_value();
	test_enum_key_and_info();
	test_protocol_failure_and_bad_args();
	printf("All registry_ops tests passed.\n");
	return 0;
}
