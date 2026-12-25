/* SPDX-License-Identifier: MIT */
/*
 * test_system_ops.c — fake-device tests for the system/misc op family.
 *
 * Same pattern as test_registry_ops.c / test_cedb_ops.c: a scripted fake RAPI
 * device on loopback port 19907 answers each request from a handler that
 * ASSERTS ON THE REQUEST BYTES (so a marshalling regression fails here, not
 * on hardware) and builds the reply, including deliberately hostile ones.
 *
 * Wire shapes are those of the original misc.c. Green here means "matches the
 * documented shapes and survives hostile replies" — NOT that the device
 * agrees. Build under ASan/UBSan.
 */
#define _DEFAULT_SOURCE
#include "../ops/system_ops.h"
#include "../../support/byteorder.h"

#include <arpa/inet.h>
#include <assert.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define TEST_PORT 19907

/* ------------------------------------------------------------ fake device */

typedef int32_t (*handler_fn)(void *ctx, uint32_t opcode, rapi_buffer_t *req, rapi_buffer_t *reply);

typedef struct {
	int listen_fd;
	pthread_t thread;
	handler_fn fn;
	void *ctx;
	int request_count;
	uint32_t opcodes[32];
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
		if (d->request_count < 32)
			d->opcodes[d->request_count] = opcode;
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

/* write_optional_string shape: [1][bytes incl NUL][1][data]. */
static void expect_optional_string(rapi_buffer_t *r, const char *ascii)
{
	size_t units = strlen(ascii) + 1;
	expect_u32(r, 1);
	expect_u32(r, (uint32_t)(units * 2));
	expect_u32(r, 1);
	for (size_t i = 0; i < units; i++) {
		uint16_t u;
		assert(rapi_buffer_read_u16(r, &u));
		assert(u == (uint16_t)(unsigned char)ascii[i]);
	}
}

/* --------------------------------------------------- reply-side builders */

static void put_wide(rapi_buffer_t *b, const char *ascii, bool with_nul)
{
	for (const char *p = ascii; *p; p++)
		assert(rapi_buffer_write_u16(b, (uint16_t)(unsigned char)*p));
	if (with_nul)
		assert(rapi_buffer_write_u16(b, 0));
}

static void put_u32(rapi_buffer_t *b, uint32_t v)
{
	assert(rapi_buffer_write_u32(b, v));
}

/* [1][size][1][data...]: what the device returns for an optional out block. */
static void put_blob(rapi_buffer_t *b, const void *data, uint32_t size)
{
	put_u32(b, 1);
	put_u32(b, size);
	put_u32(b, 1);
	assert(rapi_buffer_write_bytes(b, data, size));
}

static void put_opt_u32(rapi_buffer_t *b, uint32_t v)
{
	put_u32(b, 1);
	put_u32(b, 4);
	put_u32(b, 1);
	put_u32(b, v);
}

static void pack32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
	p[2] = (uint8_t)(v >> 16);
	p[3] = (uint8_t)(v >> 24);
}

static void pack16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
}

/* ------------------------------------------------------------ handlers */

#define E_FAIL_HR 0x80004005u

static void put_find_data(rapi_buffer_t *r, uint64_t wtime)
{
	put_u32(r, 44); /* 40 fixed + "z\0" */
	put_u32(r, 0x20);
	put_u32(r, 0); put_u32(r, 0);                                     /* creation */
	put_u32(r, 0); put_u32(r, 0);                                     /* access */
	put_u32(r, (uint32_t)wtime); put_u32(r, (uint32_t)(wtime >> 32)); /* last write */
	put_u32(r, 0); put_u32(r, 0);                                     /* size hi, lo */
	put_u32(r, 0x1234);                                               /* oid */
	assert(rapi_buffer_write_u16(r, 'z'));
	assert(rapi_buffer_write_u16(r, 0));
}


typedef struct {
	int variant;
	uint32_t seen_u32;
	uint32_t closed[4];      /* handles passed to CeCloseHandle */
	int closed_count;
	uint64_t clock_ticks;    /* what the fake device's RTC says (clock probe) */
} ctx_t;

/* --- information reads: store, system info, power, memory division --- */

static int32_t info_handler(void *vctx, uint32_t opcode, rapi_buffer_t *req, rapi_buffer_t *reply)
{
	ctx_t *c = vctx;
	uint8_t raw[40];

	switch (opcode) {
	case RAPI_OP_GET_STORE_INFORMATION:
		expect_opt_out(req, 8);
		assert(rapi_buffer_remaining(req) == 0);
		if (c->variant == 1) { put_u32(reply, 5); put_u32(reply, 0); return 0; }
		put_u32(reply, 0);
		put_u32(reply, 1);
		pack32(raw, 0x01000000u);
		pack32(raw + 4, 0x00400000u);
		switch (c->variant) {
		case 0: put_blob(reply, raw, 8); break;
		case 2: put_blob(reply, raw, 4); break;               /* too short */
		case 3: put_u32(reply, 0); break;                     /* block absent */
		case 4:                                                /* claims 1000, sends 4 */
			put_u32(reply, 1); put_u32(reply, 1000); put_u32(reply, 1);
			assert(rapi_buffer_write_bytes(reply, raw, 4));
			break;
		}
		return 0;

	case RAPI_OP_GET_SYSTEM_INFO:
		expect_opt_out(req, 36);
		assert(rapi_buffer_remaining(req) == 0);
		put_u32(reply, 0); /* last_error; NO BOOL on this reply */
		memset(raw, 0, sizeof(raw));
		pack16(raw + 0, 5);        /* ARM */
		pack32(raw + 4, 4096);
		pack32(raw + 8, 0x10000);
		pack32(raw + 12, 0x7fffffff);
		pack32(raw + 16, 1);
		pack32(raw + 20, 1);
		pack32(raw + 24, 2577);    /* StrongARM */
		pack32(raw + 28, 65536);
		pack16(raw + 32, 4);
		pack16(raw + 34, 0x0b01);
		switch (c->variant) {
		case 0: put_blob(reply, raw, 36); break;
		case 1: put_blob(reply, raw, 40); break;              /* longer than expected: fine */
		case 2: put_blob(reply, raw, 20); break;              /* shorter: rejected */
		case 3: put_u32(reply, 0); break;                     /* absent */
		}
		return 0;

	case RAPI_OP_GET_POWER_STATUS_EX:
		expect_opt_out(req, 24);
		c->seen_u32 = 0xdeadbeef;
		assert(rapi_buffer_read_u32(req, &c->seen_u32)); /* refresh flag */
		assert(rapi_buffer_remaining(req) == 0);
		put_u32(reply, 0);
		put_u32(reply, c->variant == 1 ? 0 : 1);
		if (c->variant == 1)
			return 0;
		memset(raw, 0, sizeof(raw));
		raw[0] = RAPI_AC_LINE_ONLINE;
		raw[1] = RAPI_BATTERY_FLAG_CHARGING;
		raw[2] = 77;
		pack32(raw + 4, RAPI_BATTERY_LIFE_UNKNOWN);
		pack32(raw + 8, RAPI_BATTERY_LIFE_UNKNOWN);
		raw[13] = RAPI_BATTERY_FLAG_HIGH;
		raw[14] = 100;
		pack32(raw + 16, 3600);
		pack32(raw + 20, RAPI_BATTERY_LIFE_UNKNOWN);
		put_blob(reply, raw, c->variant == 2 ? 12 : 24);       /* variant 2: truncated */
		return 0;

	case RAPI_OP_GET_MEMORY_DIVISION:
		expect_opt_out(req, 4);
		expect_opt_out(req, 4);
		expect_opt_out(req, 4);
		assert(rapi_buffer_remaining(req) == 0);
		put_u32(reply, 0);
		put_u32(reply, c->variant == 2 ? 0 : 1);
		if (c->variant == 2)
			return 0;
		put_opt_u32(reply, 4096);
		put_opt_u32(reply, 8192);
		if (c->variant == 1)
			put_u32(reply, 0);                                 /* third value absent */
		else
			put_opt_u32(reply, 4096);
		return 0;
	}
	assert(!"unexpected opcode");
	return 0;
}

static void test_store_info(void)
{
	ctx_t ctx = { .variant = 0 };
	fake_device_t dev;
	start_device(&dev, info_handler, &ctx);
	rapi_session_t *s = connect_session();
	sys_store_info_t out;
	uint32_t le = 99;

	assert(rapi_op_get_store_information(s, &out, &le) == SYS_OK);
	assert(out.store_size == 0x01000000u && out.free_size == 0x00400000u && out.wire_size == 8 && le == 0);

	ctx.variant = 1;
	assert(rapi_op_get_store_information(s, &out, &le) == SYS_ERR_DEVICE && le == 5);
	for (int v = 2; v <= 4; v++) {
		ctx.variant = v;
		assert(rapi_op_get_store_information(s, &out, &le) == SYS_ERR_MALFORMED);
	}
	/* The stream is still aligned after every hostile reply. */
	ctx.variant = 0;
	assert(rapi_op_get_store_information(s, &out, &le) == SYS_OK);
	assert(rapi_op_get_store_information(s, NULL, &le) == SYS_ERR_BAD_ARGS);
	finish(&dev, s);
	printf("ok: CeGetStoreInformation marshals and decodes; failure, short, absent and overlong blocks handled\n");
}

static void test_system_info(void)
{
	ctx_t ctx = { .variant = 0 };
	fake_device_t dev;
	start_device(&dev, info_handler, &ctx);
	rapi_session_t *s = connect_session();
	sys_system_info_t out;
	uint32_t le = 99;

	assert(rapi_op_get_system_info(s, &out, &le) == SYS_OK);
	assert(out.processor_architecture == 5 && out.page_size == 4096 && out.min_app_address == 0x10000 &&
	       out.max_app_address == 0x7fffffffu && out.num_processors == 1 && out.processor_type == 2577 &&
	       out.alloc_granularity == 65536 && out.processor_level == 4 && out.processor_revision == 0x0b01 &&
	       out.wire_size == 36 && le == 0);

	ctx.variant = 1;
	assert(rapi_op_get_system_info(s, &out, &le) == SYS_OK && out.wire_size == 40 && out.page_size == 4096);
	ctx.variant = 2;
	assert(rapi_op_get_system_info(s, &out, &le) == SYS_ERR_MALFORMED);
	ctx.variant = 3;
	assert(rapi_op_get_system_info(s, &out, &le) == SYS_ERR_MALFORMED);
	finish(&dev, s);
	printf("ok: CeGetSystemInfo (no BOOL on the reply) decodes 36 bytes, tolerates longer, rejects short/absent\n");
}

static void test_power_status(void)
{
	ctx_t ctx = { .variant = 0 };
	fake_device_t dev;
	start_device(&dev, info_handler, &ctx);
	rapi_session_t *s = connect_session();
	sys_power_status_t p;
	uint32_t le = 99;

	assert(rapi_op_get_power_status(s, true, &p, &le) == SYS_OK && ctx.seen_u32 == 1);
	assert(p.ac_line_status == RAPI_AC_LINE_ONLINE && p.battery_flag == RAPI_BATTERY_FLAG_CHARGING &&
	       p.battery_life_percent == 77 && p.battery_life_time == RAPI_BATTERY_LIFE_UNKNOWN &&
	       p.backup_battery_flag == RAPI_BATTERY_FLAG_HIGH && p.backup_battery_life_percent == 100 &&
	       p.backup_battery_life_time == 3600 && p.backup_battery_full_life_time == RAPI_BATTERY_LIFE_UNKNOWN &&
	       p.wire_size == 24);
	assert(rapi_op_get_power_status(s, false, &p, &le) == SYS_OK && ctx.seen_u32 == 0);

	ctx.variant = 1;
	assert(rapi_op_get_power_status(s, false, &p, &le) == SYS_ERR_DEVICE);
	ctx.variant = 2;
	assert(rapi_op_get_power_status(s, false, &p, &le) == SYS_ERR_MALFORMED);
	/* The original dereferenced a NULL output; so must we not. */
	assert(rapi_op_get_power_status(s, false, NULL, &le) == SYS_ERR_BAD_ARGS);
	finish(&dev, s);
	printf("ok: CeGetSystemPowerStatusEx: 24-byte layout, refresh flag on the wire, NULL out is rejected not dereferenced\n");
}

static void test_memory_division(void)
{
	ctx_t ctx = { .variant = 0 };
	fake_device_t dev;
	start_device(&dev, info_handler, &ctx);
	rapi_session_t *s = connect_session();
	sys_memory_division_t m;
	uint32_t le = 0;

	assert(rapi_op_get_memory_division(s, &m, &le) == SYS_OK);
	assert(m.storage_pages == 4096 && m.ram_pages == 8192 && m.page_size == 4096);
	ctx.variant = 1;
	assert(rapi_op_get_memory_division(s, &m, &le) == SYS_ERR_MALFORMED);
	assert(m.storage_pages == 0 && m.ram_pages == 0); /* never half-filled */
	ctx.variant = 2;
	assert(rapi_op_get_memory_division(s, &m, &le) == SYS_ERR_DEVICE);
	finish(&dev, s);
	printf("ok: CeGetSystemMemoryDivision: three out-params, absent value rejected, caller data untouched\n");
}

/* --- special folder path --- */

static int32_t folder_handler(void *vctx, uint32_t opcode, rapi_buffer_t *req, rapi_buffer_t *reply)
{
	ctx_t *c = vctx;
	assert(opcode == RAPI_OP_GET_SPECIAL_FOLDER_PATH);
	expect_u32(req, RAPI_CSIDL_PERSONAL);
	expect_u32(req, 260);
	assert(rapi_buffer_remaining(req) == 0);
	put_u32(reply, 0);
	switch (c->variant) {
	case 0: put_u32(reply, 13); put_wide(reply, "\\My Documents", false); break;
	case 1: put_u32(reply, 14); put_wide(reply, "\\My Documents", true); break;   /* count includes the NUL */
	case 2: put_u32(reply, 0xFFFFFFF0u); break;                                /* absurd count */
	case 3: put_u32(reply, 0); break;                                          /* empty path */
	case 4: put_u32(reply, 2000); put_wide(reply, "abc", false); break;        /* beyond cap and data */
	}
	return 0;
}

static void test_special_folder(void)
{
	ctx_t ctx = { .variant = 0 };
	fake_device_t dev;
	start_device(&dev, folder_handler, &ctx);
	rapi_session_t *s = connect_session();
	char *path = NULL;
	uint32_t le = 0;

	assert(rapi_op_get_special_folder_path(s, RAPI_CSIDL_PERSONAL, 260, &path, &le) == SYS_OK);
	assert(strcmp(path, "\\My Documents") == 0);
	free(path);
	ctx.variant = 1;
	assert(rapi_op_get_special_folder_path(s, RAPI_CSIDL_PERSONAL, 260, &path, &le) == SYS_OK);
	assert(strcmp(path, "\\My Documents") == 0); /* trimmed at the NUL */
	free(path);
	ctx.variant = 2;
	assert(rapi_op_get_special_folder_path(s, RAPI_CSIDL_PERSONAL, 260, &path, &le) == SYS_ERR_MALFORMED && !path);
	ctx.variant = 3;
	assert(rapi_op_get_special_folder_path(s, RAPI_CSIDL_PERSONAL, 260, &path, &le) == SYS_ERR_DEVICE && !path);
	ctx.variant = 4;
	assert(rapi_op_get_special_folder_path(s, RAPI_CSIDL_PERSONAL, 260, &path, &le) == SYS_ERR_MALFORMED);

	/* caller errors send nothing */
	assert(rapi_op_get_special_folder_path(s, RAPI_CSIDL_PERSONAL, 0, &path, &le) == SYS_ERR_BAD_ARGS);
	assert(rapi_op_get_special_folder_path(s, RAPI_CSIDL_PERSONAL, 5000, &path, &le) == SYS_ERR_BAD_ARGS);
	assert(rapi_op_get_special_folder_path(s, RAPI_CSIDL_PERSONAL, 260, NULL, &le) == SYS_ERR_BAD_ARGS);
	finish(&dev, s);
	assert(dev.request_count == 5);
	printf("ok: CeGetSpecialFolderPath: counted string, NUL-inclusive count trimmed, absurd/empty/overlong rejected\n");
}

/* --- process launch --- */

static int32_t process_handler(void *vctx, uint32_t opcode, rapi_buffer_t *req, rapi_buffer_t *reply)
{
	ctx_t *c = vctx;
	uint8_t raw[16];

	if (opcode == 0x08) { /* CeCloseHandle */
		assert(c->closed_count < 4);
		assert(rapi_buffer_read_u32(req, &c->closed[c->closed_count++]));
		put_u32(reply, 0);
		put_u32(reply, 1);
		return 0;
	}
	assert(opcode == RAPI_OP_CREATE_PROCESS);
	expect_optional_string(req, "\\Windows\\notepad.exe");
	if (c->variant == 5)
		expect_u32(req, 0);                                     /* NULL command line: a bare 0 */
	else
		expect_optional_string(req, "\\My Documents\\a.txt");
	for (int i = 0; i < 7; i++)
		expect_u32(req, 0);
	expect_opt_out(req, 16);
	assert(rapi_buffer_remaining(req) == 0);

	put_u32(reply, c->variant == 1 ? 2 : 0);                    /* last_error */
	put_u32(reply, c->variant == 1 ? 0 : 1);                    /* BOOL */
	if (c->variant == 1)
		return 0;
	pack32(raw, 0x11); pack32(raw + 4, 0x22); pack32(raw + 8, 0xABCD); pack32(raw + 12, 0xBEEF);
	switch (c->variant) {
	case 0: case 5: put_blob(reply, raw, 16); break;
	case 2: put_u32(reply, 0); break;                            /* launched, no info block */
	case 3: put_blob(reply, raw, 8); break;                      /* short block: treated as no info */
	case 4: put_u32(reply, 1); put_u32(reply, 1000); put_u32(reply, 1);
		assert(rapi_buffer_write_bytes(reply, raw, 8)); break; /* claims more than it sends */
	}
	return 0;
}

static void test_create_process(void)
{
	ctx_t ctx = { .variant = 0 };
	fake_device_t dev;
	start_device(&dev, process_handler, &ctx);
	rapi_session_t *s = connect_session();
	sys_process_info_t info;
	uint32_t le = 99;

	assert(rapi_op_create_process(s, "\\Windows\\notepad.exe", "\\My Documents\\a.txt", &info, &le) == SYS_OK);
	assert(info.info_present && info.process_handle == 0x11 && info.thread_handle == 0x22 &&
	       info.process_id == 0xABCD && info.thread_id == 0xBEEF);
	sys_process_release(s, &info);
	assert(ctx.closed_count == 2 && ctx.closed[0] == 0x11 && ctx.closed[1] == 0x22);
	assert(info.process_handle == 0 && info.thread_handle == 0);
	sys_process_release(s, &info); /* idempotent: nothing more is closed */
	assert(ctx.closed_count == 2);

	ctx.variant = 5; /* no command line */
	assert(rapi_op_create_process(s, "\\Windows\\notepad.exe", NULL, &info, &le) == SYS_OK);
	sys_process_release(s, &info);

	ctx.variant = 1; /* device refuses */
	assert(rapi_op_create_process(s, "\\Windows\\notepad.exe", "\\My Documents\\a.txt", &info, &le) == SYS_ERR_DEVICE);
	assert(le == 2 && !info.info_present);

	ctx.variant = 2;
	assert(rapi_op_create_process(s, "\\Windows\\notepad.exe", "\\My Documents\\a.txt", &info, &le) == SYS_OK && !info.info_present);
	ctx.variant = 3;
	assert(rapi_op_create_process(s, "\\Windows\\notepad.exe", "\\My Documents\\a.txt", &info, &le) == SYS_OK && !info.info_present);
	ctx.variant = 4;
	assert(rapi_op_create_process(s, "\\Windows\\notepad.exe", "\\My Documents\\a.txt", &info, &le) == SYS_ERR_MALFORMED);

	assert(rapi_op_create_process(s, "", NULL, &info, &le) == SYS_ERR_BAD_ARGS);
	assert(rapi_op_create_process(s, NULL, NULL, &info, &le) == SYS_ERR_BAD_ARGS);
	finish(&dev, s);
	printf("ok: CeCreateProcess: request bytes, handles released exactly once, refusal/short/overlong replies handled\n");
}

/* --- simple BOOL-reply ops, time sync, memory set, config, replication --- */

static int32_t simple_handler(void *vctx, uint32_t opcode, rapi_buffer_t *req, rapi_buffer_t *reply)
{
	ctx_t *c = vctx;

	switch (opcode) {
	case RAPI_OP_KILL_ALL_APPS:
		assert(rapi_buffer_remaining(req) == 0);
		put_u32(reply, c->variant == 1 ? 5 : 0);
		put_u32(reply, c->variant == 1 ? 0 : 1);
		return 0;

	case RAPI_OP_REG_COPY_FILE:
	case RAPI_OP_REG_RESTORE_FILE:
		expect_optional_string(req, "\\My Documents\\ZZ-SYNCD-TEST-reg.bak");
		assert(rapi_buffer_remaining(req) == 0);
		put_u32(reply, c->variant == 1 ? 3 : 0);
		put_u32(reply, c->variant == 1 ? 0 : 1);
		return 0;

	case RAPI_OP_CREATE_SHORTCUT:
		expect_optional_string(req, "\\My Documents\\zz.lnk");
		expect_optional_string(req, "\"\\Windows\\notepad.exe\"");
		assert(rapi_buffer_remaining(req) == 0);
		put_u32(reply, 0);
		put_u32(reply, 1);
		return 0;

	case RAPI_OP_SYNC_TIME_TO_PC:
		expect_u32(req, 0x6d6d4000u);   /* FILETIME low of the test instant */
		expect_u32(req, 0x01dbd0f5u);   /* ... and high */
		expect_u32(req, 0);
		expect_u32(req, 10000);
		assert(rapi_buffer_remaining(req) == 0);
		put_u32(reply, c->variant == 1 ? 7 : 0);                /* last_error ONLY */
		return 0;

	case RAPI_OP_SET_MEMORY_DIVISION:
		expect_u32(req, 1234);
		assert(rapi_buffer_remaining(req) == 0);
		put_u32(reply, 0);
		put_u32(reply, (uint32_t)c->variant);                   /* the SYSMEM code IS the result */
		return 0;

	case RAPI_OP_START_REPLICATION:
		assert(rapi_buffer_remaining(req) == 0);
		if (c->variant != 2)
			put_u32(reply, (uint32_t)c->variant);               /* the BOOL only, no last_error */
		return 0;                                               /* variant 2: empty reply */

	case RAPI_OP_PROCESS_CONFIG: {
		expect_optional_string(req, "<wap-provisioningdoc/>");
		expect_u32(req, RAPI_CONFIG_RETURN_METADATA);
		assert(rapi_buffer_remaining(req) == 0);
		const char *xml = "<characteristic/>";
		size_t bytes = (strlen(xml) + 1) * 2;
		switch (c->variant) {
		case 0: put_u32(reply, 0); put_u32(reply, 1); put_u32(reply, (uint32_t)bytes); put_u32(reply, 0);
			put_wide(reply, xml, true); break;
		case 1: put_u32(reply, 0); put_u32(reply, 0); break;                        /* no reply data */
		case 2: put_u32(reply, 0x80004005u); put_u32(reply, 0); break;              /* FAILED hresult */
		case 3: put_u32(reply, 0); put_u32(reply, 1); put_u32(reply, 0x7fffffffu); put_u32(reply, 0); break;
		case 4: put_u32(reply, 0); put_u32(reply, 1); put_u32(reply, 6); put_u32(reply, 0);
			assert(rapi_buffer_write_u16(reply, 'a')); break;                       /* 6 claimed, 2 sent */
		case 5: put_u32(reply, 0); break;                                           /* nothing after the HRESULT */
		case 6: put_u32(reply, 0); put_u32(reply, 1); put_u32(reply, 6); put_u32(reply, 0);
			put_wide(reply, "abc", false); break;                                   /* unterminated */
		}
		return 0;
	}
	}
	assert(!"unexpected opcode");
	return 0;
}

static void test_simple_ops(void)
{
	ctx_t ctx = { .variant = 0 };
	fake_device_t dev;
	start_device(&dev, simple_handler, &ctx);
	rapi_session_t *s = connect_session();
	uint32_t le = 99;
	const char *bak = "\\My Documents\\ZZ-SYNCD-TEST-reg.bak";

	assert(rapi_op_kill_all_apps(s, &le) == SYS_OK && le == 0);
	assert(rapi_op_reg_copy_file(s, bak, &le) == SYS_OK);
	assert(rapi_op_reg_restore_file(s, bak, &le) == SYS_OK);
	assert(rapi_op_create_shortcut(s, "\\My Documents\\zz.lnk", "\"\\Windows\\notepad.exe\"", &le) == SYS_OK);

	ctx.variant = 1;
	assert(rapi_op_kill_all_apps(s, &le) == SYS_ERR_DEVICE && le == 5);
	assert(rapi_op_reg_copy_file(s, bak, &le) == SYS_ERR_DEVICE && le == 3);
	assert(rapi_op_reg_restore_file(s, bak, &le) == SYS_ERR_DEVICE && le == 3);

	assert(rapi_op_reg_copy_file(s, "", &le) == SYS_ERR_BAD_ARGS);
	assert(rapi_op_reg_restore_file(s, NULL, &le) == SYS_ERR_BAD_ARGS);
	assert(rapi_op_create_shortcut(s, NULL, "x", &le) == SYS_ERR_BAD_ARGS);
	finish(&dev, s);
	assert(dev.request_count == 7); /* the bad-args calls never hit the wire */
	printf("ok: KillAllApps / RegCopyFile / RegRestoreFile / SHCreateShortcut marshal and report refusals\n");
}

static void test_sync_time(void)
{
	ctx_t ctx = { .variant = 0 };
	fake_device_t dev;
	start_device(&dev, simple_handler, &ctx);
	rapi_session_t *s = connect_session();
	uint32_t le = 99;

	assert(sys_filetime_from_unix(0) == SYS_FILETIME_UNIX_EPOCH_100NS);
	uint64_t ft = sys_filetime_from_unix(1700000000);
	assert(ft == 133444736000000000ULL);
	assert(sys_filetime_from_unix(-99999999999LL) == 0);

	/* FILETIME for the instant the handler expects: split into the two words it asserts on. */
	uint64_t want = ((uint64_t)0x01dbd0f5u << 32) | 0x6d6d4000u;
	assert(rapi_op_sync_time_to_pc(s, want, &le) == SYS_OK && le == 0);
	ctx.variant = 1;
	assert(rapi_op_sync_time_to_pc(s, want, &le) == SYS_OK && le == 7); /* caller inspects last_error */
	assert(rapi_op_sync_time_to_pc(s, 5, &le) == SYS_ERR_BAD_ARGS);       /* pre-1970 refused, nothing sent */
	finish(&dev, s);
	assert(dev.request_count == 2);
	printf("ok: CeSyncTimeToPc sends FILETIME + 0 + 10000, reply is last_error only, pre-1970 refused\n");
}

static void test_set_memory_division(void)
{
	ctx_t ctx = { .variant = RAPI_SYSMEM_CHANGED };
	fake_device_t dev;
	start_device(&dev, simple_handler, &ctx);
	rapi_session_t *s = connect_session();
	uint32_t code = 77, le = 0;

	assert(rapi_op_set_memory_division(s, 1234, &code, &le) == SYS_OK && code == RAPI_SYSMEM_CHANGED);
	ctx.variant = RAPI_SYSMEM_MUSTREBOOT;
	assert(rapi_op_set_memory_division(s, 1234, &code, &le) == SYS_OK && code == RAPI_SYSMEM_MUSTREBOOT);
	ctx.variant = RAPI_SYSMEM_REBOOTPENDING;
	assert(rapi_op_set_memory_division(s, 1234, &code, &le) == SYS_OK && code == RAPI_SYSMEM_REBOOTPENDING);
	ctx.variant = RAPI_SYSMEM_FAILED;
	assert(rapi_op_set_memory_division(s, 1234, &code, &le) == SYS_ERR_DEVICE && code == RAPI_SYSMEM_FAILED);
	ctx.variant = 99;
	assert(rapi_op_set_memory_division(s, 1234, &code, &le) == SYS_ERR_DEVICE && code == 99);
	finish(&dev, s);
	printf("ok: CeSetSystemMemoryDivision: SYSMEM code is the result; unknown codes are failures\n");
}

static void test_process_config(void)
{
	ctx_t ctx = { .variant = 0 };
	fake_device_t dev;
	start_device(&dev, simple_handler, &ctx);
	rapi_session_t *s = connect_session();
	const char *doc = "<wap-provisioningdoc/>";
	int32_t hr = 7;
	char *reply = NULL;

	assert(rapi_op_process_config(s, doc, RAPI_CONFIG_RETURN_METADATA, &hr, &reply) == SYS_OK);
	assert(hr == 0 && reply && strcmp(reply, "<characteristic/>") == 0);
	free(reply);

	ctx.variant = 1;
	assert(rapi_op_process_config(s, doc, RAPI_CONFIG_RETURN_METADATA, &hr, &reply) == SYS_OK && !reply);
	ctx.variant = 2;
	assert(rapi_op_process_config(s, doc, RAPI_CONFIG_RETURN_METADATA, &hr, &reply) == SYS_ERR_DEVICE);
	assert((uint32_t)hr == 0x80004005u && !reply);
	ctx.variant = 3;
	assert(rapi_op_process_config(s, doc, RAPI_CONFIG_RETURN_METADATA, &hr, &reply) == SYS_ERR_MALFORMED && !reply);
	ctx.variant = 4;
	assert(rapi_op_process_config(s, doc, RAPI_CONFIG_RETURN_METADATA, &hr, &reply) == SYS_ERR_MALFORMED && !reply);
	ctx.variant = 5;
	assert(rapi_op_process_config(s, doc, RAPI_CONFIG_RETURN_METADATA, &hr, &reply) == SYS_OK && !reply);
	ctx.variant = 6;
	assert(rapi_op_process_config(s, doc, RAPI_CONFIG_RETURN_METADATA, &hr, &reply) == SYS_OK);
	assert(reply && strcmp(reply, "abc") == 0); /* unterminated: decoded to the size, never past it */
	free(reply);
	assert(rapi_op_process_config(s, NULL, 0, &hr, &reply) == SYS_ERR_BAD_ARGS);
	finish(&dev, s);
	printf("ok: CeProcessConfig: HRESULT-first reply, hostile sizes rejected, unterminated reply bounded\n");
}

static void test_start_replication(void)
{
	ctx_t ctx = { .variant = 1 };
	fake_device_t dev;
	start_device(&dev, simple_handler, &ctx);
	rapi_session_t *s = connect_session();
	uint32_t result = 99;

	ctx.variant = 0;                                                  /* S_OK from repllog's handler */
	assert(rapi_op_start_replication(s, &result) == SYS_OK && result == 0);
	ctx.variant = 1;                                                  /* any non-negative value is not FAILED() */
	assert(rapi_op_start_replication(s, &result) == SYS_OK && result == 1);
	ctx.variant = (int)0x8000ffffu;                                   /* repllog tried and failed */
	assert(rapi_op_start_replication(s, &result) == SYS_ERR_DEVICE && result == 0x8000ffffu);
	ctx.variant = (int)SYS_E_FAIL;                                    /* no ReplLog window: NOT a success */
	assert(rapi_op_start_replication(s, &result) == SYS_ERR_DEVICE && result == SYS_E_FAIL);
	ctx.variant = 2;
	assert(rapi_op_start_replication(s, &result) == SYS_ERR_MALFORMED);
	finish(&dev, s);
	printf("ok: CeStartReplication: result 0 (S_OK) is success; E_FAIL (no ReplLog window) and other negative HRESULTs are refusals\n");
}

/* --- replication kick composite: E_FAIL -> launch repllog /remote -> retry --- */

static int32_t kick_handler(void *vctx, uint32_t opcode, rapi_buffer_t *req, rapi_buffer_t *reply)
{
	ctx_t *c = vctx; /* variant = how many 0x38 calls fail before one succeeds */
	uint8_t raw[16];
	switch (opcode) {
	case RAPI_OP_START_REPLICATION:
		put_u32(reply, c->seen_u32++ < (uint32_t)c->variant ? SYS_E_FAIL : 0);
		return 0;
	case RAPI_OP_CREATE_PROCESS:
		expect_optional_string(req, "\\Windows\\repllog.exe");
		expect_optional_string(req, "/remote");
		for (int i = 0; i < 7; i++)
			expect_u32(req, 0);
		expect_opt_out(req, 16);
		put_u32(reply, 0);
		put_u32(reply, 1);
		pack32(raw, 0x11); pack32(raw + 4, 0x22); pack32(raw + 8, 1); pack32(raw + 12, 2);
		put_blob(reply, raw, 16);
		return 0;
	case 0x08:
		put_u32(reply, 0);
		put_u32(reply, 1);
		return 0;
	}
	assert(!"unexpected opcode");
	return 0;
}

static void test_request_replication(void)
{
	ctx_t ctx = { .variant = 0 };
	fake_device_t dev;
	uint32_t result = 0, le = 0;

	/* repllog already running: one call, no launch */
	start_device(&dev, kick_handler, &ctx);
	rapi_session_t *s = connect_session();
	assert(sys_request_replication(s, true, 2, &result, &le) == SYS_OK && result == 0);
	finish(&dev, s);
	assert(dev.request_count == 1);

	/* not running, launching not allowed: refused, nothing launched */
	ctx.variant = 100; ctx.seen_u32 = 0;
	start_device(&dev, kick_handler, &ctx);
	s = connect_session();
	assert(sys_request_replication(s, false, 2, &result, &le) == SYS_ERR_DEVICE && result == SYS_E_FAIL);
	finish(&dev, s);
	assert(dev.request_count == 1);

	/* not running, launch allowed: 0x38 fails, repllog /remote launched (2 handle closes), retry succeeds */
	ctx.variant = 1; ctx.seen_u32 = 0;
	start_device(&dev, kick_handler, &ctx);
	s = connect_session();
	assert(sys_request_replication(s, true, 3, &result, &le) == SYS_OK && result == 0);
	finish(&dev, s);
	assert(dev.request_count == 5 && dev.opcodes[0] == 0x38 && dev.opcodes[1] == 0x19 &&
	       dev.opcodes[2] == 0x08 && dev.opcodes[3] == 0x08 && dev.opcodes[4] == 0x38);

	/* launched but it never gets a window: bounded wait, then a failure */
	ctx.variant = 1000; ctx.seen_u32 = 0;
	start_device(&dev, kick_handler, &ctx);
	s = connect_session();
	assert(sys_request_replication(s, true, 1, &result, &le) == SYS_ERR_DEVICE && result == SYS_E_FAIL);
	finish(&dev, s);
	printf("ok: replication kick: no launch unless asked, repllog /remote launched once, bounded retry\n");
}

/* --- clock probe composite --- */

static int32_t clock_handler(void *vctx, uint32_t opcode, rapi_buffer_t *req, rapi_buffer_t *reply)
{
	ctx_t *c = vctx;
	switch (opcode) {
	case RAPI_OP_GET_SPECIAL_FOLDER_PATH:
		expect_u32(req, RAPI_CSIDL_PERSONAL);
		expect_u32(req, 260);
		put_u32(reply, 0);
		put_u32(reply, 13);
		put_wide(reply, "\\My Documents", false);
		return 0;
	case 0x05: { /* CeCreateFile: access, share, disposition, attrs, template, then the path */
		uint32_t access, share, disposition, attrs, tmpl;
		assert(rapi_buffer_read_u32(req, &access) && access == RAPI_GENERIC_WRITE);
		assert(rapi_buffer_read_u32(req, &share));
		assert(rapi_buffer_read_u32(req, &disposition) && disposition == RAPI_CREATE_ALWAYS);
		assert(rapi_buffer_read_u32(req, &attrs) && rapi_buffer_read_u32(req, &tmpl));
		put_u32(reply, c->variant == 1 ? 5 : 0);
		put_u32(reply, c->variant == 1 ? RAPI_INVALID_HANDLE : 0x77);
		return 0;
	}
	case 0x08:
		put_u32(reply, 0);
		put_u32(reply, 1);
		return 0;
	case 0x00: /* CeFindFirstFile */
		put_u32(reply, c->variant == 2 ? 2 : 0);
		put_u32(reply, c->variant == 2 ? RAPI_INVALID_HANDLE : 0x88);
		if (c->variant == 2) {
			put_u32(reply, 40);
			for (int i = 0; i < 10; i++)
				put_u32(reply, 0);
		} else {
			put_find_data(reply, c->clock_ticks);
		}
		return 0;
	case 0x02:
		put_u32(reply, 0);
		put_u32(reply, 1);
		return 0;
	case 0x1c: /* CeDeleteFile */
		expect_optional_string(req, "\\My Documents\\" "zz-syncd-clock.tmp");
		put_u32(reply, 0);
		put_u32(reply, 1);
		return 0;
	}
	assert(!"unexpected opcode");
	return 0;
}

static bool saw_opcode(const fake_device_t *d, uint32_t op)
{
	for (int i = 0; i < d->request_count && i < 32; i++)
		if (d->opcodes[i] == op)
			return true;
	return false;
}

static void test_clock_probe(void)
{
	ctx_t ctx = { .variant = 0 };
	sys_clock_probe_t probe;
	uint32_t le = 0;

	/* healthy: the fake RTC runs 3 s ahead of the host */
	ctx.clock_ticks = sys_filetime_from_unix((int64_t)time(NULL) + 3);
	fake_device_t dev;
	start_device(&dev, clock_handler, &ctx);
	rapi_session_t *s = connect_session();
	assert(sys_probe_device_clock(s, &probe, &le) == SYS_OK);
	assert(probe.skew_ms > 2000 && probe.skew_ms < 4100);
	assert(probe.device_filetime == ctx.clock_ticks && strcmp(probe.probe_folder, "\\My Documents") == 0);
	sys_clock_probe_free(&probe);
	assert(probe.probe_folder == NULL);
	finish(&dev, s);
	const uint32_t want[] = { 0x44, 0x05, 0x08, 0x00, 0x02, 0x1c };
	assert(dev.request_count == 6);
	for (int i = 0; i < 6; i++)
		assert(dev.opcodes[i] == want[i]);

	/* create refused: nothing was created, so nothing is deleted */
	ctx.variant = 1;
	start_device(&dev, clock_handler, &ctx);
	s = connect_session();
	assert(sys_probe_device_clock(s, &probe, &le) == SYS_ERR_DEVICE && le == 5);
	finish(&dev, s);
	assert(!saw_opcode(&dev, 0x1c));

	/* the file was created but its timestamp couldn't be read: it is still deleted */
	ctx.variant = 2;
	start_device(&dev, clock_handler, &ctx);
	s = connect_session();
	assert(sys_probe_device_clock(s, &probe, &le) == SYS_ERR_DEVICE);
	finish(&dev, s);
	assert(saw_opcode(&dev, 0x1c));

	/* an implausible (pre-1970) timestamp is rejected, and the file still removed */
	ctx.variant = 0;
	ctx.clock_ticks = 1000;
	start_device(&dev, clock_handler, &ctx);
	s = connect_session();
	assert(sys_probe_device_clock(s, &probe, &le) == SYS_ERR_MALFORMED);
	finish(&dev, s);
	assert(saw_opcode(&dev, 0x1c));
	printf("ok: clock probe reads the RTC through a probe file and always deletes it\n");
}

/* --- protocol-level failure on every op --- */

static int32_t fail_handler(void *ctx, uint32_t opcode, rapi_buffer_t *req, rapi_buffer_t *reply)
{
	(void)ctx; (void)opcode; (void)req; (void)reply;
	return (int32_t)E_FAIL_HR;
}

static void test_protocol_failure(void)
{
	fake_device_t dev;
	start_device(&dev, fail_handler, NULL);
	rapi_session_t *s = connect_session();
	uint32_t le;
	sys_store_info_t st;
	sys_system_info_t si;
	sys_power_status_t ps;
	sys_memory_division_t md;
	sys_process_info_t pi;
	char *path = NULL, *reply = NULL;
	int32_t hr = 0;
	uint32_t code = 0, result = 0;

#define CHECK(call) do { le = 0; assert((call) == SYS_ERR_PROTOCOL); assert(le == E_FAIL_HR); } while (0)
	CHECK(rapi_op_get_store_information(s, &st, &le));
	CHECK(rapi_op_get_system_info(s, &si, &le));
	CHECK(rapi_op_get_power_status(s, false, &ps, &le));
	CHECK(rapi_op_get_memory_division(s, &md, &le));
	CHECK(rapi_op_get_special_folder_path(s, RAPI_CSIDL_PERSONAL, 260, &path, &le));
	CHECK(rapi_op_create_process(s, "\\a.exe", NULL, &pi, &le));
	CHECK(rapi_op_create_shortcut(s, "\\a.lnk", "\\a.exe", &le));
	CHECK(rapi_op_reg_copy_file(s, "\\a.bak", &le));
	CHECK(rapi_op_reg_restore_file(s, "\\a.bak", &le));
	CHECK(rapi_op_kill_all_apps(s, &le));
	CHECK(rapi_op_sync_time_to_pc(s, SYS_FILETIME_UNIX_EPOCH_100NS + 1, &le));
	CHECK(rapi_op_set_memory_division(s, 1, &code, &le));
#undef CHECK
	assert(rapi_op_process_config(s, "<x/>", 0, &hr, &reply) == SYS_ERR_PROTOCOL && (uint32_t)hr == E_FAIL_HR);
	assert(rapi_op_start_replication(s, &result) == SYS_ERR_PROTOCOL && result == E_FAIL_HR);

	finish(&dev, s);
	printf("ok: a RAPI-level failure surfaces as SYS_ERR_PROTOCOL with the HRESULT on every op\n");
}

int main(void)
{
	test_store_info();
	test_system_info();
	test_power_status();
	test_memory_division();
	test_special_folder();
	test_create_process();
	test_simple_ops();
	test_sync_time();
	test_set_memory_division();
	test_process_config();
	test_start_replication();
	test_request_replication();
	test_clock_probe();
	test_protocol_failure();
	printf("All system_ops tests passed.\n");
	return 0;
}
