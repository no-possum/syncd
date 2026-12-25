/* SPDX-License-Identifier: MIT */
/*
 * test_cedb_ops.c — WP5: fake-device tests for the CEDB read path.
 *
 * A scripted fake RAPI device listens on loopback port 19906 (the roadmap's
 * allocation for this suite; the real 990 needs root) and answers each
 * request from a per-test handler. The handlers assert on the REQUEST bytes
 * (so a marshalling regression fails here, not on hardware) and build the
 * reply bytes, including deliberately malformed ones.
 *
 * Wire shapes are those of the original database.c / misc.c. The builders
 * here are OURS: a green run means "matches the original's documented shapes
 * and survives hostile replies". What the device itself has confirmed lives
 * in test_cedb_real_fixtures.c (bytes captured from a Jornada) and in
 * docs/architecture/RAPI.md's ledger.
 */
#define _DEFAULT_SOURCE
#include "../ops/cedb_ops.h"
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

#define TEST_PORT 19906

/* ------------------------------------------------------------ fake device */

/* Fills `reply` (already holding the success header) and returns 0, or
 * returns a nonzero HRESULT to make the server emit a protocol failure
 * instead. `req` is positioned just after the opcode. */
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
		assert(rapi_buffer_write_u32(reply, 0)); /* result_1 == 0: no protocol failure */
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
	rapi_session_close(s); /* server's recv fails -> loop ends */
	pthread_join(d->thread, NULL);
	close(d->listen_fd);
}

/* ------------------------------------------------------- reply builders */

static void put_wide(rapi_buffer_t *b, const char *ascii, bool with_nul)
{
	for (const char *p = ascii; *p; p++)
		assert(rapi_buffer_write_u16(b, (uint16_t)(unsigned char)*p));
	if (with_nul)
		assert(rapi_buffer_write_u16(b, 0));
}

static uint8_t *wide_bytes(const char *ascii, size_t *out_len) /* with NUL */
{
	size_t n = strlen(ascii) + 1;
	uint8_t *p = calloc(n, 2);
	for (size_t i = 0; i < n - 1; i++) {
		p[i * 2] = (uint8_t)ascii[i];
	}
	*out_len = n * 2;
	return p;
}

static void put_sort_specs(rapi_buffer_t *b, const uint32_t specs[4][2])
{
	for (int i = 0; i < 4; i++) {
		assert(rapi_buffer_write_u32(b, specs[i][0]));
		assert(rapi_buffer_write_u32(b, specs[i][1]));
	}
}

/* The PIMUTIL "\Categories Database" known-answer fixture (roadmap WP5). */
static const uint32_t CATEGORIES_SORT[4][2] = {
	{ 0x4001001F, 2 }, { 0x40020002, 2 }, { 0x40030002, 2 }, { 0, 0 },
};
#define CATEGORIES_NAME "\\Categories Database"

/* One FindAll entry in wire order, honoring `f` (see cedb_ops.h). */
static void put_find_all_entry(rapi_buffer_t *b, uint16_t f, uint32_t oid, const char *name, uint32_t type,
	uint16_t nrec, uint16_t nsort, uint32_t size, const uint32_t specs[4][2])
{
	if (f & CEDB_FAD_OID)
		assert(rapi_buffer_write_u32(b, oid));
	if (f & CEDB_FAD_NAME)
		assert(rapi_buffer_write_u32(b, (uint32_t)strlen(name) + 1));
	if (f & CEDB_FAD_FLAGS)
		assert(rapi_buffer_write_u32(b, 0));
	if (f & CEDB_FAD_NAME)
		put_wide(b, name, true); /* NAME DATA comes AFTER the flags word */
	if (f & CEDB_FAD_TYPE)
		assert(rapi_buffer_write_u32(b, type));
	if (f & CEDB_FAD_NUM_RECORDS)
		assert(rapi_buffer_write_u16(b, nrec));
	if (f & CEDB_FAD_NUM_SORT_ORDER)
		assert(rapi_buffer_write_u16(b, nsort));
	if (f & CEDB_FAD_SIZE)
		assert(rapi_buffer_write_u32(b, size));
	if (f & CEDB_FAD_LAST_MODIFIED) {
		assert(rapi_buffer_write_u32(b, 0xAAAA0001));
		assert(rapi_buffer_write_u32(b, 0x01D00000));
	}
	if (f & CEDB_FAD_SORT_SPECS)
		put_sort_specs(b, specs);
}

/* --------------------------------------------- property-buffer builder */

typedef struct {
	uint8_t b[4096];
	uint16_t n, cap;
	size_t len;
} pb_t;

static void pb_init(pb_t *p, uint16_t cap)
{
	memset(p, 0, sizeof(*p));
	p->cap = cap;
	p->len = (size_t)cap * 16;
}

static void pb_entry(pb_t *p, uint32_t propid, uint16_t wflags, const uint8_t v[8])
{
	assert(p->n < p->cap);
	uint8_t *e = p->b + (size_t)p->n * 16;
	uint32_t pid = htole32(propid);
	memcpy(e, &pid, 4);
	/* wLenData left 0 */
	uint16_t wf = htole16(wflags);
	memcpy(e + 6, &wf, 2);
	memcpy(e + 8, v, 8);
	p->n++;
}

static uint32_t pb_data(pb_t *p, const void *data, size_t len)
{
	uint32_t off = (uint32_t)p->len;
	memcpy(p->b + p->len, data, len);
	p->len += (len + 3) & ~(size_t)3; /* the original aligns data to 4 */
	return off;
}

static void v_u32(uint8_t v[8], uint32_t a, uint32_t b)
{
	memset(v, 0, 8);
	a = htole32(a);
	b = htole32(b);
	memcpy(v, &a, 4);
	memcpy(v + 4, &b, 4);
}

static void put_read_reply(rapi_buffer_t *r, uint32_t oid, const pb_t *p, uint32_t declared_size)
{
	assert(rapi_buffer_write_u32(r, 0));          /* last_error */
	assert(rapi_buffer_write_u32(r, oid));
	assert(rapi_buffer_write_u32(r, declared_size));
	assert(rapi_buffer_write_u16(r, p->cap));
	assert(rapi_buffer_write_bytes(r, p->b, p->len));
}

/* ---------------------------------------------------------- FindAll tests */

typedef struct {
	int variant;
	uint16_t last_flags;
	uint32_t last_dbtype;
} findall_ctx_t;

static int32_t findall_handler(void *vctx, uint32_t opcode, rapi_buffer_t *req, rapi_buffer_t *reply)
{
	findall_ctx_t *c = vctx;
	if (opcode == RAPI_OP_FIND_FIRST_DATABASE) { /* used to prove the stream is still aligned */
		assert(rapi_buffer_write_u32(reply, 0));
		assert(rapi_buffer_write_u32(reply, 0x77));
		return 0;
	}
	assert(opcode == RAPI_OP_FIND_ALL_DATABASES);

	/* Request: raw u32 dbtype, raw u16 flags — no presence wrappers. */
	assert(rapi_buffer_remaining(req) == 6);
	assert(rapi_buffer_read_u32(req, &c->last_dbtype));
	assert(rapi_buffer_read_u16(req, &c->last_flags));
	uint16_t f = c->last_flags;

	switch (c->variant) {
	case 0: /* two good databases */
		assert(rapi_buffer_write_u16(reply, 2)); /* count — NO last_error prefix */
		put_find_all_entry(reply, f, 0x1234, CATEGORIES_NAME, 27, 5, 3, 1000, CATEGORIES_SORT);
		put_find_all_entry(reply, f, 0x2000, "Contacts Db", 99, 12, 0, 4096, (const uint32_t[4][2]){ {0} });
		break;
	case 1: /* zero-length name */
		assert(rapi_buffer_write_u16(reply, 1));
		assert(rapi_buffer_write_u32(reply, 0x1)); /* oid */
		assert(rapi_buffer_write_u32(reply, 0));   /* name length 0 */
		assert(rapi_buffer_write_u32(reply, 0));
		break;
	case 2: /* count claims 100, data for one */
		assert(rapi_buffer_write_u16(reply, 100));
		put_find_all_entry(reply, f, 1, "x", 1, 1, 0, 1, (const uint32_t[4][2]){ {0} });
		break;
	case 3: /* name has no terminator */
		assert(rapi_buffer_write_u16(reply, 1));
		assert(rapi_buffer_write_u32(reply, 1));
		assert(rapi_buffer_write_u32(reply, 3));
		assert(rapi_buffer_write_u32(reply, 0));
		put_wide(reply, "abc", false);
		for (int i = 0; i < 40; i++) /* plenty of trailing bytes so it isn't just "short" */
			assert(rapi_buffer_write_u16(reply, 'z'));
		break;
	case 4: /* absurd name length */
		assert(rapi_buffer_write_u16(reply, 1));
		assert(rapi_buffer_write_u32(reply, 1));
		assert(rapi_buffer_write_u32(reply, 0xFFFFFFFFu));
		assert(rapi_buffer_write_u32(reply, 0));
		break;
	case 5: /* truncated in the middle of an entry */
		assert(rapi_buffer_write_u16(reply, 1));
		assert(rapi_buffer_write_u32(reply, 1));
		assert(rapi_buffer_write_u32(reply, 2));
		assert(rapi_buffer_write_u32(reply, 0));
		put_wide(reply, "a", true);
		assert(rapi_buffer_write_u32(reply, 7)); /* type, then nothing else */
		break;
	case 6: /* empty result */
		assert(rapi_buffer_write_u16(reply, 0));
		break;
	case 7: /* one sort order, three slots of device-memory garbage (seen on hardware) */
		assert(rapi_buffer_write_u16(reply, 1));
		put_find_all_entry(reply, f, 0x1122, "DB_notify_events", 0, 10, 1, 920,
			(const uint32_t[4][2]){ { 0x0001001F, 0 }, { 0, 0x1ff25b4 }, { 0x8005d65c, 0 },
						{ 0x01ff25b4, 0x500ae8 } });
		break;
	}
	return 0;
}

static void test_find_all_unused_sort_slots_zeroed(void)
{
	findall_ctx_t ctx = { .variant = 7 };
	fake_device_t dev;
	start_device(&dev, findall_handler, &ctx);
	rapi_session_t *s = connect_session();

	cedb_dbinfo_t *list = NULL;
	uint16_t count = 0;
	assert(rapi_op_find_all_databases(s, 0, CEDB_FAD_ALL, &list, &count, NULL) == CEDB_OK && count == 1);
	assert(list[0].num_sort_order == 1);
	assert(list[0].sort[0].propid == 0x0001001F);
	for (int j = 1; j < CEDB_MAX_SORT_ORDER; j++)
		assert(list[0].sort[j].propid == 0 && list[0].sort[j].flags == 0);
	cedb_dbinfo_list_free(list, count);

	finish(&dev, s);
	printf("ok: sort slots beyond num_sort_order (device garbage) are zeroed\n");
}

static void test_find_all_oracle_fixture(void)
{
	findall_ctx_t ctx = { .variant = 0 };
	fake_device_t dev;
	start_device(&dev, findall_handler, &ctx);
	rapi_session_t *s = connect_session();

	cedb_dbinfo_t *list = NULL;
	uint16_t count = 0;
	uint32_t le = 0;
	assert(rapi_op_find_all_databases(s, 0, CEDB_FAD_ALL, &list, &count, &le) == CEDB_OK);
	assert(ctx.last_dbtype == 0 && ctx.last_flags == CEDB_FAD_ALL);
	assert(count == 2 && list);

	/* Known-answer: PIMUTIL's \Categories Database. */
	assert(strcmp(list[0].name, CATEGORIES_NAME) == 0);
	assert(list[0].oid == 0x1234);
	assert(list[0].type == 27);
	assert(list[0].num_records == 5);
	assert(list[0].num_sort_order == 3);
	assert(list[0].size == 1000);
	assert(list[0].sort[0].propid == 0x4001001F && list[0].sort[0].flags == 2);
	assert(list[0].sort[1].propid == 0x40020002 && list[0].sort[2].propid == 0x40030002);
	assert(list[0].sort[3].propid == 0 && list[0].sort[3].flags == 0);
	assert(list[0].last_mod_lo == 0xAAAA0001 && list[0].last_mod_hi == 0x01D00000);
	assert(list[0].valid_fields == CEDB_FAD_ALL);
	assert(strcmp(list[1].name, "Contacts Db") == 0 && list[1].type == 99 && list[1].num_records == 12);

	cedb_dbinfo_list_free(list, count);
	finish(&dev, s);
	printf("ok: FindAllDatabases decodes the Categories Database known-answer fixture\n");
}

static void test_find_all_subset_of_fields(void)
{
	/* Asking for only name+type: the reply carries only those, in order. */
	findall_ctx_t ctx = { .variant = 0 };
	fake_device_t dev;
	start_device(&dev, findall_handler, &ctx);
	rapi_session_t *s = connect_session();

	cedb_dbinfo_t *list = NULL;
	uint16_t count = 0;
	assert(rapi_op_find_all_databases(s, 27, CEDB_FAD_NAME | CEDB_FAD_TYPE, &list, &count, NULL) == CEDB_OK);
	assert(ctx.last_dbtype == 27 && ctx.last_flags == (CEDB_FAD_NAME | CEDB_FAD_TYPE));
	assert(count == 2);
	assert(strcmp(list[0].name, CATEGORIES_NAME) == 0 && list[0].type == 27);
	assert(list[0].oid == 0 && list[0].num_records == 0); /* not requested, not invented */
	assert(list[0].valid_fields == (CEDB_FAD_NAME | CEDB_FAD_TYPE));

	cedb_dbinfo_list_free(list, count);
	finish(&dev, s);
	printf("ok: FindAllDatabases honors a partial field selection\n");
}

static void test_find_all_empty(void)
{
	findall_ctx_t ctx = { .variant = 6 };
	fake_device_t dev;
	start_device(&dev, findall_handler, &ctx);
	rapi_session_t *s = connect_session();

	cedb_dbinfo_t *list = (cedb_dbinfo_t *)0x1;
	uint16_t count = 9;
	assert(rapi_op_find_all_databases(s, 0, CEDB_FAD_ALL, &list, &count, NULL) == CEDB_OK);
	assert(list == NULL && count == 0);

	finish(&dev, s);
	printf("ok: FindAllDatabases with zero results is OK/NULL\n");
}

static void test_find_all_malformed(void)
{
	const char *labels[] = { NULL, "zero-length name", "count beyond data", "unterminated name",
		"absurd name length", "truncated entry" };
	for (int variant = 1; variant <= 5; variant++) {
		findall_ctx_t ctx = { .variant = variant };
		fake_device_t dev;
		start_device(&dev, findall_handler, &ctx);
		rapi_session_t *s = connect_session();

		cedb_dbinfo_t *list = (cedb_dbinfo_t *)0x1;
		uint16_t count = 9;
		cedb_status_t st = rapi_op_find_all_databases(s, 0, CEDB_FAD_ALL, &list, &count, NULL);
		if (st != CEDB_ERR_MALFORMED)
			fprintf(stderr, "variant '%s' returned %s\n", labels[variant], cedb_status_str(st));
		assert(st == CEDB_ERR_MALFORMED);
		assert(list == NULL && count == 0); /* nothing leaked to, or half-filled for, the caller */

		/* The session must still be usable afterwards. */
		rapi_handle_t h;
		assert(rapi_op_find_first_database(s, 0, &h, NULL) == CEDB_OK && h == 0x77);

		finish(&dev, s);
	}
	printf("ok: FindAllDatabases rejects zero-length/unterminated/absurd/truncated/overcounted replies cleanly\n");
}

/* -------------------------------------------------- FindFirst/Next/Close */

typedef struct {
	int next_calls;
	uint32_t closed_handle;
} enum_ctx_t;

static int32_t enum_handler(void *vctx, uint32_t opcode, rapi_buffer_t *req, rapi_buffer_t *reply)
{
	enum_ctx_t *c = vctx;
	uint32_t v = 0;
	switch (opcode) {
	case RAPI_OP_FIND_FIRST_DATABASE:
		assert(rapi_buffer_read_u32(req, &v) && v == 27 && rapi_buffer_remaining(req) == 0);
		assert(rapi_buffer_write_u32(reply, 0));
		assert(rapi_buffer_write_u32(reply, 0x55));
		return 0;
	case RAPI_OP_FIND_NEXT_DATABASE:
		assert(rapi_buffer_read_u32(req, &v) && v == 0x55);
		assert(rapi_buffer_write_u32(reply, c->next_calls < 2 ? 0 : CEDB_ERROR_NO_MORE_ITEMS));
		assert(rapi_buffer_write_u32(reply, c->next_calls == 0 ? 0x100 : c->next_calls == 1 ? 0x200 : 0));
		c->next_calls++;
		return 0;
	case 0x08: /* CeCloseHandle */
		assert(rapi_buffer_read_u32(req, &c->closed_handle));
		assert(rapi_buffer_write_u32(reply, 0));
		assert(rapi_buffer_write_u32(reply, 1));
		return 0;
	}
	assert(!"unexpected opcode");
	return 0;
}

static void test_find_first_next_close(void)
{
	enum_ctx_t ctx = { 0 };
	fake_device_t dev;
	start_device(&dev, enum_handler, &ctx);
	rapi_session_t *s = connect_session();

	rapi_handle_t h;
	assert(rapi_op_find_first_database(s, 27, &h, NULL) == CEDB_OK && h == 0x55);

	uint32_t oid = 0, le = 0;
	assert(rapi_op_find_next_database(s, h, &oid, &le) == CEDB_OK && oid == 0x100);
	assert(rapi_op_find_next_database(s, h, &oid, &le) == CEDB_OK && oid == 0x200);
	assert(rapi_op_find_next_database(s, h, &oid, &le) == CEDB_END);
	assert(oid == 0 && le == CEDB_ERROR_NO_MORE_ITEMS);

	assert(rapi_op_close_handle(s, h, NULL));
	finish(&dev, s);
	assert(ctx.closed_handle == 0x55);
	printf("ok: FindFirst/FindNext walk to CEDB_END, handle closes via 0x08\n");
}

/* --------------------------------------------------------- OidGetInfo */

typedef struct { int variant; } oid_ctx_t;

static void put_db_block_n(rapi_buffer_t *r, uint16_t size_field, const char *name, bool name_nul, uint16_t nsort,
	const uint32_t specs[4][2])
{
	assert(rapi_buffer_write_u16(r, size_field));
	assert(rapi_buffer_write_u32(r, 0xF1A6));
	put_wide(r, name, name_nul);
	assert(rapi_buffer_write_u32(r, 27));
	assert(rapi_buffer_write_u16(r, 5));
	assert(rapi_buffer_write_u16(r, nsort));
	assert(rapi_buffer_write_u32(r, 1000));
	assert(rapi_buffer_write_u32(r, 0xAAAA0001));
	assert(rapi_buffer_write_u32(r, 0x01D00000));
	put_sort_specs(r, specs);
}

static void put_db_block(rapi_buffer_t *r, uint16_t size_field, const char *name, bool name_nul)
{
	put_db_block_n(r, size_field, name, name_nul, 3, CATEGORIES_SORT);
}

static int32_t oid_handler(void *vctx, uint32_t opcode, rapi_buffer_t *req, rapi_buffer_t *reply)
{
	oid_ctx_t *c = vctx;
	if (opcode == RAPI_OP_FIND_FIRST_DATABASE) {
		assert(rapi_buffer_write_u32(reply, 0));
		assert(rapi_buffer_write_u32(reply, 0x77));
		return 0;
	}
	assert(opcode == RAPI_OP_OID_GET_INFO);
	uint32_t oid = 0;
	assert(rapi_buffer_read_u32(req, &oid) && rapi_buffer_remaining(req) == 0);

	size_t nbytes = (strlen(CATEGORIES_NAME) + 1) * 2;
	assert(rapi_buffer_write_u32(reply, 0)); /* last_error */
	switch (c->variant) {
	case 0: /* database, good */
		assert(rapi_buffer_write_u32(reply, 1));
		assert(rapi_buffer_write_u16(reply, CEDB_OBJTYPE_DATABASE));
		put_db_block(reply, (uint16_t)(4 + nbytes), CATEGORIES_NAME, true);
		break;
	case 1: /* size field < 4 */
		assert(rapi_buffer_write_u32(reply, 1));
		assert(rapi_buffer_write_u16(reply, CEDB_OBJTYPE_DATABASE));
		put_db_block(reply, 3, CATEGORIES_NAME, true);
		break;
	case 2: /* size field larger than the whole reply */
		assert(rapi_buffer_write_u32(reply, 1));
		assert(rapi_buffer_write_u16(reply, CEDB_OBJTYPE_DATABASE));
		put_db_block(reply, 0xFFF0, CATEGORIES_NAME, true);
		break;
	case 3: /* name with no terminator */
		assert(rapi_buffer_write_u32(reply, 1));
		assert(rapi_buffer_write_u16(reply, CEDB_OBJTYPE_DATABASE));
		put_db_block(reply, (uint16_t)(4 + nbytes - 2), CATEGORIES_NAME, false);
		break;
	case 4: /* record */
		assert(rapi_buffer_write_u32(reply, 1));
		assert(rapi_buffer_write_u16(reply, CEDB_OBJTYPE_RECORD));
		assert(rapi_buffer_write_u32(reply, 0x1234));
		break;
	case 5: /* deleted */
		assert(rapi_buffer_write_u32(reply, 1));
		assert(rapi_buffer_write_u16(reply, CEDB_OBJTYPE_DELETED));
		break;
	case 6: /* file: consumed, not decoded */
		assert(rapi_buffer_write_u32(reply, 1));
		assert(rapi_buffer_write_u16(reply, CEDB_OBJTYPE_FILE));
		assert(rapi_buffer_write_u16(reply, 12));
		for (int i = 0; i < 12; i++)
			assert(rapi_buffer_write_bytes(reply, "x", 1));
		break;
	case 7: /* unknown object type */
		assert(rapi_buffer_write_u32(reply, 1));
		assert(rapi_buffer_write_u16(reply, 99));
		break;
	case 8: /* CE says the call failed */
		assert(rapi_buffer_write_u32(reply, 0));
		break;
	case 10: /* database with one sort order and garbage in the other slots */
		assert(rapi_buffer_write_u32(reply, 1));
		assert(rapi_buffer_write_u16(reply, CEDB_OBJTYPE_DATABASE));
		put_db_block_n(reply, (uint16_t)(4 + nbytes), CATEGORIES_NAME, true, 1,
			(const uint32_t[4][2]){ { 0x0001001F, 0 }, { 0, 0x1ff25b4 }, { 0x8005d65c, 0 },
						{ 0x01ff25b4, 0x500ae8 } });
		break;
	case 9: /* file whose size field overruns the reply */
		assert(rapi_buffer_write_u32(reply, 1));
		assert(rapi_buffer_write_u16(reply, CEDB_OBJTYPE_FILE));
		assert(rapi_buffer_write_u16(reply, 5000));
		break;
	}
	return 0;
}

static cedb_status_t oid_call(int variant, cedb_oidinfo_t *out, uint32_t *le)
{
	oid_ctx_t ctx = { .variant = variant };
	fake_device_t dev;
	start_device(&dev, oid_handler, &ctx);
	rapi_session_t *s = connect_session();
	cedb_status_t st = rapi_op_oid_get_info(s, 0x1234, out, le);
	if (st == CEDB_ERR_MALFORMED) { /* still aligned */
		rapi_handle_t h;
		assert(rapi_op_find_first_database(s, 0, &h, NULL) == CEDB_OK && h == 0x77);
	}
	finish(&dev, s);
	return st;
}

static void test_oid_get_info(void)
{
	cedb_oidinfo_t info;
	uint32_t le = 0;

	assert(oid_call(0, &info, &le) == CEDB_OK);
	assert(info.obj_type == CEDB_OBJTYPE_DATABASE);
	assert(strcmp(info.db.name, CATEGORIES_NAME) == 0);
	assert(info.db.flags == 0xF1A6 && info.db.type == 27);
	assert(info.db.num_records == 5 && info.db.num_sort_order == 3 && info.db.size == 1000);
	assert(info.db.sort[0].propid == 0x4001001F && info.db.sort[0].flags == 2);
	assert(info.db.sort[3].propid == 0);
	cedb_oidinfo_free(&info);

	assert(oid_call(10, &info, &le) == CEDB_OK && info.db.num_sort_order == 1);
	assert(info.db.sort[0].propid == 0x0001001F);
	for (int j = 1; j < CEDB_MAX_SORT_ORDER; j++)
		assert(info.db.sort[j].propid == 0 && info.db.sort[j].flags == 0);
	cedb_oidinfo_free(&info);

	assert(oid_call(4, &info, &le) == CEDB_OK && info.obj_type == CEDB_OBJTYPE_RECORD &&
	       info.record_parent_oid == 0x1234);
	assert(oid_call(5, &info, &le) == CEDB_OK && info.obj_type == CEDB_OBJTYPE_DELETED);
	assert(oid_call(6, &info, &le) == CEDB_OK && info.obj_type == CEDB_OBJTYPE_FILE);

	const int bad[] = { 1, 2, 3, 7, 9 };
	for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		cedb_status_t st = oid_call(bad[i], &info, &le);
		if (st != CEDB_ERR_MALFORMED)
			fprintf(stderr, "oid variant %d returned %s\n", bad[i], cedb_status_str(st));
		assert(st == CEDB_ERR_MALFORMED);
		assert(info.db.name == NULL); /* nothing owned left behind */
	}

	assert(oid_call(8, &info, &le) == CEDB_ERR_DEVICE);
	printf("ok: OidGetInfo: database/record/deleted/file decode; bad size, unterminated name, unknown type rejected\n");
}

/* ------------------------------------------------------- OpenDatabase */

typedef struct {
	bool by_name;
	uint32_t seen_oid, seen_propid, seen_flags;
	char seen_name[64];
	bool fail;
} open_ctx_t;

static int32_t open_handler(void *vctx, uint32_t opcode, rapi_buffer_t *req, rapi_buffer_t *reply)
{
	open_ctx_t *c = vctx;
	assert(opcode == RAPI_OP_OPEN_DATABASE);
	assert(rapi_buffer_read_u32(req, &c->seen_oid));
	assert(rapi_buffer_read_u32(req, &c->seen_propid));
	assert(rapi_buffer_read_u32(req, &c->seen_flags));

	if (c->seen_oid == 0) {
		/* name travels in write_string shape: presence, length incl NUL, data */
		uint32_t presence = 0, len = 0;
		assert(rapi_buffer_read_u32(req, &presence) && presence == 1);
		assert(rapi_buffer_read_u32(req, &len) && len > 0 && len < 60);
		for (uint32_t i = 0; i < len; i++) {
			uint16_t u;
			assert(rapi_buffer_read_u16(req, &u));
			c->seen_name[i] = (char)u;
		}
		assert(rapi_buffer_remaining(req) == 0);
	} else {
		assert(rapi_buffer_remaining(req) == 0); /* no name when opening by OID */
	}

	if (c->fail) {
		assert(rapi_buffer_write_u32(reply, 2)); /* ERROR_FILE_NOT_FOUND */
		assert(rapi_buffer_write_u32(reply, RAPI_INVALID_HANDLE));
		return 0;
	}
	assert(rapi_buffer_write_u32(reply, 0));
	assert(rapi_buffer_write_u32(reply, 0x4242));
	if (c->seen_oid == 0)
		assert(rapi_buffer_write_u32(reply, 0x4321)); /* the resolved OID */
	return 0;
}

static void test_open_database(void)
{
	open_ctx_t ctx = { 0 };
	fake_device_t dev;
	start_device(&dev, open_handler, &ctx);
	rapi_session_t *s = connect_session();

	rapi_handle_t h;
	uint32_t oid = 0, le = 0;

	/* by OID, sorted, autoincrement */
	assert(rapi_op_open_database(s, 0x1234, NULL, 0x4001001F, CEDB_OPEN_AUTOINCREMENT, &h, &oid, &le) == CEDB_OK);
	assert(h == 0x4242 && oid == 0x1234);
	assert(ctx.seen_oid == 0x1234 && ctx.seen_propid == 0x4001001F && ctx.seen_flags == 1);

	/* by name, physical order, flags 0 — flags are passed through, not forced to 1 */
	assert(rapi_op_open_database(s, 0, CATEGORIES_NAME, 0, 0, &h, &oid, &le) == CEDB_OK);
	assert(h == 0x4242 && oid == 0x4321);
	assert(ctx.seen_flags == 0 && ctx.seen_propid == 0);
	assert(strcmp(ctx.seen_name, CATEGORIES_NAME) == 0);

	/* caller errors send nothing */
	assert(rapi_op_open_database(s, 0, NULL, 0, 0, &h, &oid, NULL) == CEDB_ERR_BAD_ARGS);
	assert(rapi_op_open_database(s, 0, "", 0, 0, &h, &oid, NULL) == CEDB_ERR_BAD_ARGS);

	/* device refusal (e.g. a sort propid the database wasn't created with) */
	ctx.fail = true;
	assert(rapi_op_open_database(s, 0x1234, NULL, 0xDEAD, 0, &h, &oid, &le) == CEDB_ERR_DEVICE);
	assert(le == 2 && h == RAPI_INVALID_HANDLE);

	finish(&dev, s);
	assert(dev.request_count == 3); /* the two BAD_ARGS calls never hit the wire */
	printf("ok: OpenDatabase by OID and by name, flags passed through, refusal reported\n");
}

/* ------------------------------------------------------ ReadRecordProps */

typedef struct { int variant; int calls; } read_ctx_t;

static void build_all_types(pb_t *p)
{
	pb_init(p, 12);
	uint8_t v[8];

	/* 0: LPWSTR "Hello" */
	size_t wl;
	uint8_t *w = wide_bytes("Hello", &wl);
	uint32_t off = pb_data(p, w, wl);
	free(w);
	v_u32(v, off, 0);
	pb_entry(p, 0x4001001F, 0, v);

	/* 1: I2 = -5 */
	v_u32(v, 0xFFFB, 0);
	pb_entry(p, 0x40020002, 0, v);
	/* 2: I4 = -100000 */
	v_u32(v, (uint32_t)-100000, 0);
	pb_entry(p, 0x40030003, 0, v);
	/* 3: UI2 */
	v_u32(v, 0xBEEF, 0);
	pb_entry(p, 0x00040012, 0, v);
	/* 4: UI4 */
	v_u32(v, 0xDEADBEEF, 0);
	pb_entry(p, 0x00050013, 0, v);
	/* 5: BOOL (16-bit on this wire) */
	v_u32(v, 1, 0);
	pb_entry(p, 0x0006000B, 0, v);
	/* 6: R8 = 1.5 */
	double d = 1.5;
	uint64_t bits;
	memcpy(&bits, &d, 8);
	v_u32(v, (uint32_t)bits, (uint32_t)(bits >> 32));
	pb_entry(p, 0x00070005, 0, v);
	/* 7: FILETIME */
	v_u32(v, 0x11111111, 0x22222222);
	pb_entry(p, 0x00080040, 0, v);
	/* 8: BLOB {1,2,3} */
	const uint8_t blob[3] = { 1, 2, 3 };
	off = pb_data(p, blob, 3);
	v_u32(v, 3, off);
	pb_entry(p, 0x00090041, 0, v);
	/* 9: LPWSTR flagged EMPTY, with a garbage offset that must be ignored */
	v_u32(v, 0xFFFFFF00, 0);
	pb_entry(p, 0x000a0000 | CEDB_VT_LPWSTR | CEDB_VT_FLAG_EMPTY, 0, v);
	/* 10: unknown type 0x0099 — raw bytes must survive, cursor must advance */
	const uint8_t rawv[8] = { 11, 12, 13, 14, 15, 16, 17, 18 };
	pb_entry(p, 0x000b0099, 0, rawv);
	/* 11: I2 carrying the PROPDELETE wFlags bit */
	v_u32(v, 7, 0);
	pb_entry(p, 0x000c0002, CEDB_PROPDELETE, v);
}

static int32_t read_handler(void *vctx, uint32_t opcode, rapi_buffer_t *req, rapi_buffer_t *reply)
{
	read_ctx_t *c = vctx;
	assert(opcode == RAPI_OP_READ_RECORD_PROPS);

	uint32_t hdb, flags, z1, z2, z3;
	uint16_t z4;
	assert(rapi_buffer_read_u32(req, &hdb) && hdb == 0x4242);
	assert(rapi_buffer_read_u32(req, &flags));
	assert(rapi_buffer_read_u32(req, &z1) && rapi_buffer_read_u32(req, &z2) && rapi_buffer_read_u32(req, &z3));
	assert(rapi_buffer_read_u16(req, &z4));
	assert(z1 == 0 && z2 == 0 && z3 == 0 && z4 == 0 && rapi_buffer_remaining(req) == 0);

	pb_t p;
	c->calls++;
	switch (c->variant) {
	case 0: /* a good record, then end of data */
		if (c->calls == 1) {
			build_all_types(&p);
			put_read_reply(reply, 0xABCD, &p, (uint32_t)p.len);
		} else {
			assert(rapi_buffer_write_u32(reply, CEDB_ERROR_NO_MORE_ITEMS));
			assert(rapi_buffer_write_u32(reply, 0));
		}
		break;
	case 1: /* declared size shorter than the entry array (the original's unsigned underflow) */
		pb_init(&p, 3);
		put_read_reply(reply, 0x10, &p, 20 /* < 3*16 */);
		break;
	case 2: /* declared size larger than what was sent */
		pb_init(&p, 1);
		put_read_reply(reply, 0x10, &p, 5000);
		break;
	case 3: /* declared size past the sanity cap */
		pb_init(&p, 1);
		put_read_reply(reply, 0x10, &p, 0x7FFFFFFF);
		break;
	case 4: /* a bad record followed by a good one: the cursor advanced, caller may continue */
		if (c->calls == 1) {
			uint8_t v[8];
			pb_init(&p, 1);
			v_u32(v, 0x9999, 0); /* string offset way outside */
			pb_entry(&p, 0x4001001F, 0, v);
			put_read_reply(reply, 0x11, &p, (uint32_t)p.len);
		} else {
			build_all_types(&p);
			put_read_reply(reply, 0x12, &p, (uint32_t)p.len);
		}
		break;
	case 5: /* failure with no further fields at all */
		assert(rapi_buffer_write_u32(reply, 6)); /* ERROR_INVALID_HANDLE */
		assert(rapi_buffer_write_u32(reply, 0));
		break;
	}
	return 0;
}

static void check_all_types(const cedb_record_t *r)
{
	assert(r->count == 12);
	const cedb_prop_t *p = r->props;

	assert(p[0].type == CEDB_V_LPWSTR && strcmp(p[0].str, "Hello") == 0 && p[0].propid == 0x4001001F);
	assert(p[1].type == CEDB_V_I2 && p[1].i == -5);
	assert(p[2].type == CEDB_V_I4 && p[2].i == -100000);
	assert(p[3].type == CEDB_V_UI2 && p[3].u == 0xBEEF);
	assert(p[4].type == CEDB_V_UI4 && p[4].u == 0xDEADBEEF);
	assert(p[5].type == CEDB_V_BOOL && p[5].u == 1);
	assert(p[6].type == CEDB_V_R8 && p[6].r8 == 1.5);
	assert(p[7].type == CEDB_V_FILETIME && p[7].filetime_lo == 0x11111111 && p[7].filetime_hi == 0x22222222);
	assert(p[8].type == CEDB_V_BLOB && p[8].blob_len == 3 && memcmp(p[8].blob, "\1\2\3", 3) == 0);

	/* flagged-empty: type still known, type_raw keeps the flag, nothing decoded, no desync */
	assert(p[9].empty && p[9].type == CEDB_V_LPWSTR && p[9].str == NULL);
	assert(p[9].type_raw == (CEDB_VT_LPWSTR | CEDB_VT_FLAG_EMPTY));

	/* unknown type: preserved raw, and the NEXT entry still decodes correctly */
	assert(p[10].type == CEDB_V_UNKNOWN && p[10].type_raw == 0x0099);
	assert(memcmp(p[10].raw_value, "\x0b\x0c\x0d\x0e\x0f\x10\x11\x12", 8) == 0);
	assert(p[11].type == CEDB_V_I2 && p[11].i == 7 && (p[11].flags & CEDB_PROPDELETE));

	assert(r->raw && r->raw_len >= 12 * 16);
}

static cedb_status_t read_once(int variant, cedb_record_t *rec, uint32_t *le, int extra_reads)
{
	read_ctx_t ctx = { .variant = variant };
	fake_device_t dev;
	start_device(&dev, read_handler, &ctx);
	rapi_session_t *s = connect_session();
	cedb_status_t st = rapi_op_read_record_props(s, 0x4242, CEDB_READ_ALLOWREALLOC, rec, le);
	for (int i = 0; i < extra_reads; i++) {
		cedb_record_t next;
		cedb_status_t st2 = rapi_op_read_record_props(s, 0x4242, CEDB_READ_ALLOWREALLOC, &next, le);
		assert(st2 == CEDB_OK);
		assert(next.oid == 0x12);
		check_all_types(&next);
		cedb_record_free(&next);
	}
	finish(&dev, s);
	return st;
}

static void test_read_record_all_types_and_end(void)
{
	read_ctx_t ctx = { .variant = 0 };
	fake_device_t dev;
	start_device(&dev, read_handler, &ctx);
	rapi_session_t *s = connect_session();

	cedb_record_t rec;
	uint32_t le = 0;
	assert(rapi_op_read_record_props(s, 0x4242, CEDB_READ_ALLOWREALLOC, &rec, &le) == CEDB_OK);
	assert(rec.oid == 0xABCD);
	check_all_types(&rec);
	cedb_record_free(&rec);
	assert(rec.props == NULL && rec.raw == NULL && rec.count == 0);

	assert(rapi_op_read_record_props(s, 0x4242, CEDB_READ_ALLOWREALLOC, &rec, &le) == CEDB_END);
	assert(le == CEDB_ERROR_NO_MORE_ITEMS && rec.props == NULL);

	finish(&dev, s);
	printf("ok: ReadRecordProps decodes every type (flagged/unknown/PROPDELETE too) and reports end of data\n");
}

static void test_read_record_malformed(void)
{
	cedb_record_t rec;
	uint32_t le = 0;
	for (int v = 1; v <= 3; v++) {
		cedb_status_t st = read_once(v, &rec, &le, 0);
		if (st != CEDB_ERR_MALFORMED)
			fprintf(stderr, "read variant %d returned %s\n", v, cedb_status_str(st));
		assert(st == CEDB_ERR_MALFORMED);
		assert(rec.props == NULL && rec.raw == NULL);
	}

	/* A malformed record doesn't poison the stream: the next read works. */
	assert(read_once(4, &rec, &le, 1) == CEDB_ERR_MALFORMED);

	assert(read_once(5, &rec, &le, 0) == CEDB_ERR_DEVICE);
	assert(le == 6);
	printf("ok: ReadRecordProps rejects short/oversized/over-cap/bad-offset buffers; stream stays aligned\n");
}

static void test_parse_property_buffer_direct(void)
{
	cedb_record_t rec;
	pb_t p;
	uint8_t v[8];

	/* empty buffer, zero properties: fine */
	assert(cedb_parse_property_buffer(NULL, 0, 0, &rec) == CEDB_OK && rec.count == 0);
	cedb_record_free(&rec);

	/* count says 2, buffer holds 1 entry */
	pb_init(&p, 1);
	assert(cedb_parse_property_buffer(p.b, p.len, 2, &rec) == CEDB_ERR_MALFORMED && rec.props == NULL);

	/* string offset pointing INTO the entry array */
	pb_init(&p, 2);
	v_u32(v, 4, 0);
	pb_entry(&p, 0x4001001F, 0, v);
	pb_entry(&p, 0x40020002, 0, v);
	pb_data(&p, "\0\0", 2);
	assert(cedb_parse_property_buffer(p.b, p.len, 2, &rec) == CEDB_ERR_MALFORMED);

	/* string offset exactly at the end of the buffer */
	pb_init(&p, 1);
	v_u32(v, 16, 0);
	pb_entry(&p, 0x4001001F, 0, v);
	assert(cedb_parse_property_buffer(p.b, p.len, 1, &rec) == CEDB_ERR_MALFORMED);

	/* unterminated string running to the end of the buffer */
	pb_init(&p, 1);
	v_u32(v, 16, 0);
	pb_entry(&p, 0x4001001F, 0, v);
	memcpy(p.b + 16, "a\0b\0c\0", 6);
	p.len = 16 + 6;
	assert(cedb_parse_property_buffer(p.b, p.len, 1, &rec) == CEDB_ERR_MALFORMED);

	/* blob running past the end */
	pb_init(&p, 1);
	v_u32(v, 100, 16);
	pb_entry(&p, 0x00010041, 0, v);
	pb_data(&p, "abcd", 4);
	assert(cedb_parse_property_buffer(p.b, p.len, 1, &rec) == CEDB_ERR_MALFORMED);

	/* blob whose offset+len wraps 32 bits */
	pb_init(&p, 1);
	v_u32(v, 0x20, 0xFFFFFFF0u);
	pb_entry(&p, 0x00010041, 0, v);
	assert(cedb_parse_property_buffer(p.b, p.len, 1, &rec) == CEDB_ERR_MALFORMED);

	/* zero-length blob with a junk offset is fine */
	pb_init(&p, 1);
	v_u32(v, 0, 0xFFFFFFF0u);
	pb_entry(&p, 0x00010041, 0, v);
	assert(cedb_parse_property_buffer(p.b, p.len, 1, &rec) == CEDB_OK);
	assert(rec.props[0].blob == NULL && rec.props[0].blob_len == 0);
	cedb_record_free(&rec);

	/* a failure in the SECOND property frees the first one's allocations (checked under valgrind/ASan) */
	pb_init(&p, 2);
	size_t wl;
	uint8_t *w = wide_bytes("ok", &wl);
	uint32_t off = pb_data(&p, w, wl);
	free(w);
	v_u32(v, off, 0);
	pb_entry(&p, 0x4001001F, 0, v);
	v_u32(v, 0xFFFF, 0);
	pb_entry(&p, 0x40020000 | CEDB_VT_LPWSTR, 0, v);
	assert(cedb_parse_property_buffer(p.b, p.len, 2, &rec) == CEDB_ERR_MALFORMED);
	assert(rec.props == NULL && rec.raw == NULL && rec.count == 0);

	printf("ok: property-buffer parser rejects every offset/length/terminator abuse and frees on failure\n");
}

/* ------------------------------------------------------------- Seek */

typedef struct { uint32_t seen_type, seen_value; bool fail; } seek_ctx_t;

static int32_t seek_handler(void *vctx, uint32_t opcode, rapi_buffer_t *req, rapi_buffer_t *reply)
{
	seek_ctx_t *c = vctx;
	assert(opcode == RAPI_OP_SEEK_DATABASE);
	uint32_t h;
	assert(rapi_buffer_read_u32(req, &h) && h == 0x4242);
	assert(rapi_buffer_read_u32(req, &c->seen_type));
	assert(rapi_buffer_read_u32(req, &c->seen_value));
	assert(rapi_buffer_remaining(req) == 0);

	assert(rapi_buffer_write_u32(reply, c->fail ? 0x103 : 0));
	assert(rapi_buffer_write_u32(reply, c->fail ? 0 : 0x99));
	assert(rapi_buffer_write_u32(reply, c->fail ? 0 : 3));
	return 0;
}

static void test_seek(void)
{
	seek_ctx_t ctx = { 0 };
	fake_device_t dev;
	start_device(&dev, seek_handler, &ctx);
	rapi_session_t *s = connect_session();

	uint32_t oid = 0, index = 0, le = 0;
	assert(rapi_op_seek_database(s, 0x4242, CEDB_SEEK_BEGINNING, 0, &oid, &index, &le) == CEDB_OK);
	assert(oid == 0x99 && index == 3);
	assert(ctx.seen_type == CEDB_SEEK_BEGINNING);

	assert(rapi_op_seek_database(s, 0x4242, CEDB_SEEK_CEOID, 0xABCD, &oid, &index, &le) == CEDB_OK);
	assert(ctx.seen_type == CEDB_SEEK_CEOID && ctx.seen_value == 0xABCD);

	/* value seeks: explicit error, and NOTHING reaches the wire */
	const uint32_t value_seeks[] = { CEDB_SEEK_VALUESMALLER, CEDB_SEEK_VALUEFIRSTEQUAL,
		CEDB_SEEK_VALUEGREATER, CEDB_SEEK_VALUENEXTEQUAL };
	for (size_t i = 0; i < 4; i++)
		assert(rapi_op_seek_database(s, 0x4242, value_seeks[i], 0, &oid, &index, &le) ==
		       CEDB_ERR_UNSUPPORTED_SEEK);
	assert(rapi_op_seek_database(s, 0x4242, 0x03, 0, &oid, &index, &le) == CEDB_ERR_BAD_ARGS);

	ctx.fail = true;
	assert(rapi_op_seek_database(s, 0x4242, CEDB_SEEK_END, 0, &oid, &index, &le) == CEDB_ERR_DEVICE);
	assert(le == 0x103);

	finish(&dev, s);
	assert(dev.request_count == 3); /* the 5 refused calls were never sent */
	printf("ok: SeekDatabase marshals the four simple seeks; value seeks refused without sending\n");
}

/* ------------------------------------------------- protocol-level failure */

static int32_t fail_handler(void *ctx, uint32_t opcode, rapi_buffer_t *req, rapi_buffer_t *reply)
{
	(void)ctx; (void)opcode; (void)req; (void)reply;
	return (int32_t)0x80004005; /* E_FAIL */
}

static void test_protocol_failure(void)
{
	fake_device_t dev;
	start_device(&dev, fail_handler, NULL);
	rapi_session_t *s = connect_session();

	uint32_t le = 0;
	cedb_dbinfo_t *list;
	uint16_t count;
	assert(rapi_op_find_all_databases(s, 0, CEDB_FAD_ALL, &list, &count, &le) == CEDB_ERR_PROTOCOL);
	assert(le == 0x80004005);
	cedb_oidinfo_t info;
	assert(rapi_op_oid_get_info(s, 1, &info, &le) == CEDB_ERR_PROTOCOL);
	cedb_record_t rec;
	assert(rapi_op_read_record_props(s, 1, 0, &rec, &le) == CEDB_ERR_PROTOCOL);

	finish(&dev, s);
	printf("ok: a RAPI-level failure surfaces as CEDB_ERR_PROTOCOL with the HRESULT\n");
}

int main(void)
{
	test_find_all_oracle_fixture();
	test_find_all_subset_of_fields();
	test_find_all_empty();
	test_find_all_unused_sort_slots_zeroed();
	test_find_all_malformed();
	test_find_first_next_close();
	test_oid_get_info();
	test_open_database();
	test_read_record_all_types_and_end();
	test_read_record_malformed();
	test_parse_property_buffer_direct();
	test_seek();
	test_protocol_failure();
	printf("All cedb_ops tests passed.\n");
	return 0;
}
