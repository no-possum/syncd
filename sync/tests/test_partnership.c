/* SPDX-License-Identifier: MIT */
/*
 * test_partnership.c — the partnership logic against an in-memory registry
 * (the backend vtable), including the write order, the "never overwrite
 * another computer's slot" rule and failure injection. The real backend's
 * wire traffic is covered end to end by cli/tests/test_syncd_cli.c.
 */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "../partnership.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

#define MAX_VALUES 16
typedef struct {
	struct { char key[160], name[32]; bool is_string; uint32_t dword; char str[64]; } v[MAX_VALUES];
	int count;
	int writes;
	int fail_write_at;   /* 1-based index of the write that fails; 0 = never */
	bool fail_reads;
	char log[512];       /* "key|value;" per successful write, to assert ORDER */
} fake_reg_t;

static int find(fake_reg_t *r, const char *key, const char *name)
{
	for (int i = 0; i < r->count; i++)
		if (!strcmp(r->v[i].key, key) && !strcmp(r->v[i].name, name))
			return i;
	return -1;
}

static int f_get_dword(void *ctx, const char *key, const char *name, uint32_t *out)
{
	fake_reg_t *r = ctx;
	if (r->fail_reads)
		return PREG_ERROR;
	int i = find(r, key, name);
	if (i < 0 || r->v[i].is_string)
		return PREG_NOT_FOUND;
	*out = r->v[i].dword;
	return PREG_OK;
}

static int f_get_string(void *ctx, const char *key, const char *name, char *out, size_t out_size)
{
	fake_reg_t *r = ctx;
	if (r->fail_reads)
		return PREG_ERROR;
	int i = find(r, key, name);
	if (i < 0 || !r->v[i].is_string)
		return PREG_NOT_FOUND;
	snprintf(out, out_size, "%s", r->v[i].str);
	return PREG_OK;
}

static int slot_for_write(fake_reg_t *r, const char *key, const char *name)
{
	r->writes++;
	if (r->fail_write_at && r->writes == r->fail_write_at)
		return -1;
	int i = find(r, key, name);
	if (i < 0) {
		assert(r->count < MAX_VALUES);
		i = r->count++;
		snprintf(r->v[i].key, sizeof(r->v[i].key), "%s", key);
		snprintf(r->v[i].name, sizeof(r->v[i].name), "%s", name);
	}
	size_t used = strlen(r->log);
	const char *leaf = strrchr(key, '\\');
	snprintf(r->log + used, sizeof(r->log) - used, "%s|%s;", leaf ? leaf + 1 : key, name);
	return i;
}

static int f_set_dword(void *ctx, const char *key, const char *name, uint32_t v)
{
	fake_reg_t *r = ctx;
	int i = slot_for_write(r, key, name);
	if (i < 0)
		return PREG_ERROR;
	r->v[i].is_string = false;
	r->v[i].dword = v;
	return PREG_OK;
}

static int f_set_string(void *ctx, const char *key, const char *name, const char *v)
{
	fake_reg_t *r = ctx;
	int i = slot_for_write(r, key, name);
	if (i < 0)
		return PREG_ERROR;
	r->v[i].is_string = true;
	snprintf(r->v[i].str, sizeof(r->v[i].str), "%s", v);
	return PREG_OK;
}

static const char *f_describe(void *ctx)
{
	(void)ctx;
	return "injected failure";
}

static partnership_backend_t backend(fake_reg_t *r)
{
	memset(r, 0, sizeof(*r));
	partnership_backend_t be = { r, f_get_dword, f_get_string, f_set_dword, f_set_string, f_describe };
	return be;
}

#define P1 PARTNERSHIP_KEY_PARTNERS "\\P1"
#define P2 PARTNERSHIP_KEY_PARTNERS "\\P2"

static void test_fresh_device(void)
{
	fake_reg_t r;
	partnership_backend_t be = backend(&r);
	partnership_table_t t;
	assert(partnership_read(&be, &t) == PARTNERSHIP_OK);
	assert(!t.current_known && t.slot[1].id == 0 && t.slot[2].id == 0 && !t.slot[1].key_present);
	assert(partnership_first_free_slot(&t) == 1);
	assert(partnership_set_current(&be, 1) == PARTNERSHIP_ERR_SLOT_EMPTY);
	assert(partnership_clear(&be, 1, false, NULL) == PARTNERSHIP_ERR_SLOT_EMPTY);
	assert(r.writes == 0);
	printf("ok: fresh device reads as two empty slots, nothing written\n");
}

static void test_create(void)
{
	fake_reg_t r;
	partnership_backend_t be = backend(&r);
	int slot = 0;
	uint32_t id = 0;
	assert(partnership_create(&be, 0, "pi-host", NULL, NULL, &slot, &id) == PARTNERSHIP_OK);
	assert(slot == 1 && id != 0 && id <= 0x7fffffffu);
	/* librra's order: id, name, then make it current. */
	assert(strcmp(r.log, "P1|PId;P1|PName;Partners|PCur;") == 0);

	partnership_table_t t;
	assert(partnership_read(&be, &t) == PARTNERSHIP_OK);
	assert(t.current_known && t.current == 1 && t.slot[1].id == id && !strcmp(t.slot[1].name, "pi-host"));
	assert(partnership_find_id(&t, id) == 1 && partnership_find_id(&t, 0) == 0);

	/* Second one goes to slot 2 with a different id. */
	uint32_t id2 = 0;
	assert(partnership_create(&be, 0, "other", NULL, NULL, &slot, &id2) == PARTNERSHIP_OK);
	assert(slot == 2 && id2 != id && id2 != 0);

	/* Full: nothing is overwritten. */
	int writes = r.writes;
	assert(partnership_create(&be, 0, "third", NULL, NULL, &slot, &id2) == PARTNERSHIP_ERR_NO_FREE_SLOT);
	assert(partnership_create(&be, 1, "third", NULL, NULL, &slot, &id2) == PARTNERSHIP_ERR_SLOT_IN_USE);
	assert(r.writes == writes);
	assert(partnership_read(&be, &t) == PARTNERSHIP_OK && !strcmp(t.slot[1].name, "pi-host"));

	assert(partnership_create(&be, 3, "x", NULL, NULL, NULL, NULL) == PARTNERSHIP_ERR_ARGS);
	assert(partnership_create(&be, 0, "", NULL, NULL, NULL, NULL) == PARTNERSHIP_ERR_ARGS);
	printf("ok: create fills empty slots only, in librra's write order\n");
}

static bool always_taken(uint32_t id, void *user)
{
	(void)id;
	(*(int *)user)++;
	return true;
}

static void test_create_respects_existing(void)
{
	/* Slot 1 belongs to a Windows PC: explicit slot 2 works, slot 1 is refused. */
	fake_reg_t r;
	partnership_backend_t be = backend(&r);
	f_set_dword(&r, P1, "PId", 0x11111111);
	f_set_string(&r, P1, "PName", "WINPC");
	f_set_dword(&r, PARTNERSHIP_KEY_PARTNERS, "PCur", 1);
	r.log[0] = '\0';

	int slot = 0;
	uint32_t id = 0;
	assert(partnership_create(&be, 0, "pi", NULL, NULL, &slot, &id) == PARTNERSHIP_OK);
	assert(slot == 2 && id != 0x11111111);
	assert(strcmp(r.log, "P2|PId;P2|PName;Partners|PCur;") == 0);
	partnership_table_t t;
	assert(partnership_read(&be, &t) == PARTNERSHIP_OK);
	assert(t.slot[1].id == 0x11111111 && !strcmp(t.slot[1].name, "WINPC") && t.current == 2);

	/* An id source that rejects everything ends in an error, not a loop. */
	assert(partnership_clear(&be, 2, false, NULL) == PARTNERSHIP_OK);
	int asked = 0;
	assert(partnership_create(&be, 0, "pi", always_taken, &asked, NULL, NULL) == PARTNERSHIP_ERR_RANDOM);
	assert(asked > 0);
	printf("ok: another computer's slot is never touched\n");
}

static void test_clear_and_use(void)
{
	fake_reg_t r;
	partnership_backend_t be = backend(&r);
	uint32_t id1, id2, old = 0;
	assert(partnership_create(&be, 0, "a", NULL, NULL, NULL, &id1) == PARTNERSHIP_OK);
	assert(partnership_create(&be, 0, "b", NULL, NULL, NULL, &id2) == PARTNERSHIP_OK);

	assert(partnership_set_current(&be, 1) == PARTNERSHIP_OK);
	assert(partnership_set_current(&be, 0) == PARTNERSHIP_ERR_ARGS);

	r.log[0] = '\0';
	assert(partnership_clear(&be, 1, false, &old) == PARTNERSHIP_OK && old == id1);
	assert(strcmp(r.log, "P1|PId;P1|PName;") == 0); /* values zeroed; PCur untouched; nothing deleted */

	partnership_table_t t;
	assert(partnership_read(&be, &t) == PARTNERSHIP_OK);
	assert(t.slot[1].id == 0 && t.slot[1].name[0] == '\0' && t.slot[1].key_present);
	assert(t.slot[2].id == id2 && t.current == 1);
	assert(partnership_first_free_slot(&t) == 1);
	assert(partnership_set_current(&be, 1) == PARTNERSHIP_ERR_SLOT_EMPTY);
	assert(partnership_clear(&be, 1, false, NULL) == PARTNERSHIP_ERR_SLOT_EMPTY);
	assert(partnership_clear(&be, 1, true, NULL) == PARTNERSHIP_OK); /* force re-zeroes */

	/* Inconsistent slot (id 0, stale name) counts as something to clear. */
	f_set_string(&r, P1, "PName", "ghost");
	assert(partnership_clear(&be, 1, false, NULL) == PARTNERSHIP_OK);
	printf("ok: clear zeroes PId/PName only; use refuses an empty slot\n");
}

static void test_failures(void)
{
	fake_reg_t r;
	partnership_backend_t be = backend(&r);
	r.fail_reads = true;
	partnership_table_t t;
	assert(partnership_read(&be, &t) == PARTNERSHIP_ERR_REGISTRY);
	assert(partnership_create(&be, 0, "x", NULL, NULL, NULL, NULL) == PARTNERSHIP_ERR_REGISTRY);
	assert(r.writes == 0);
	assert(strcmp(partnership_last_error(&be), "injected failure") == 0);

	/* The name write fails after the id went in: reported, and visible on re-read. */
	be = backend(&r);
	r.fail_write_at = 2;
	assert(partnership_create(&be, 0, "x", NULL, NULL, NULL, NULL) == PARTNERSHIP_ERR_REGISTRY);
	assert(partnership_read(&be, &t) == PARTNERSHIP_OK);
	assert(t.slot[1].id != 0 && t.slot[1].name[0] == '\0' && !t.current_known);

	char host[64];
	partnership_default_host_name(host, sizeof(host));
	assert(host[0] != '\0' && !strchr(host, '.'));
	printf("ok: registry failures are reported, never hidden\n");
}

int main(void)
{
	test_fresh_device();
	test_create();
	test_create_respects_existing();
	test_clear_and_use();
	test_failures();
	printf("all partnership tests passed\n");
	return 0;
}
