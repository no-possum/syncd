/* SPDX-License-Identifier: MIT */
/* test_store_import.c -- runs syncd-store-import (argv[1]) on a capture made here: an empty store takes it, a store
 * that already has the device's data is left alone. */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "../../rra/store/rra_store.h"
#include "../syncd_store.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static char g_root[64], g_cmd[900];

static int import(const char *extra)
{
	char cmd[1000];
	snprintf(cmd, sizeof(cmd), "%s %s", g_cmd, extra);
	fflush(stdout);
	int rc = system(cmd);
	assert(WIFEXITED(rc));
	return WEXITSTATUS(rc);
}

static uint64_t seq(store_kind_t kind, uint64_t *items)
{
	char path[100];
	snprintf(path, sizeof(path), "%s/store", g_root);
	syncd_store_t *store = NULL;
	assert(syncd_store_open(path, &store) == STORE_OK);
	int64_t c = 0;
	store_collection_info_t info = {0};
	if (syncd_store_collection_find(store, "nada", kind, NULL, &c) == STORE_OK)
		assert(syncd_store_collection_info(store, c, &info) == STORE_OK);
	syncd_store_close(store);
	*items = info.item_count;
	return info.seq;
}

int main(int argc, char **argv)
{
	assert(argc == 2);
	snprintf(g_root, sizeof(g_root), "/tmp/test_store_import.%d", (int)getpid());
	char dir[100];
	snprintf(dir, sizeof(dir), "%s/capture", g_root);
	snprintf(g_cmd, sizeof(g_cmd), "%.600s --capture %s --device nada --store %s/store", argv[1], dir, g_root);
	char mk[140];
	snprintf(mk, sizeof(mk), "mkdir -p %s", dir);
	assert(system(mk) == 0);

	rra_store_t cap;
	rra_store_entry_t e;
	static const uint8_t file[] = {0x20, 0, 0, 0, 'A', 0, 0, 0, 'h', 'i'}, contact[] = {1, 2, 3, 4};
	assert(rra_store_open(&cap, dir, "nada", true, 0x7a04054c) == RRA_OK);
	assert(rra_store_put(&cap, "File", 1, 0x11, 0, file, sizeof(file), 1000, &e) == RRA_OK);

	uint64_t items, before;
	assert(import("--dry-run") == 0);
	assert(import("") == 0);
	before = seq(STORE_KIND_FILES, &items);
	assert(before == 1 && items == 1);

	/* a second import, now also with a datastore the store has never seen: only that one is taken */
	static const uint8_t other[] = {0x20, 0, 0, 0, 'A', 0, 0, 0, 'o', 'l', 'd'};
	assert(rra_store_put(&cap, "File", 1, 0x11, 0, other, sizeof(other), 900, &e) == RRA_OK);
	assert(rra_store_put(&cap, "File", 1, 0x12, 0, file, sizeof(file), 900, &e) == RRA_OK);
	assert(rra_store_put(&cap, "Contact", 2, 0x21, 0, contact, sizeof(contact), 900, &e) == RRA_OK);
	assert(import("") == 1);
	assert(seq(STORE_KIND_FILES, &items) == before && items == 1);
	assert(seq(STORE_KIND_CONTACTS, &items) == 1 && items == 1);

	/* and once everything is there, nothing changes any more */
	assert(import("") == 1);
	assert(seq(STORE_KIND_CONTACTS, &items) == 1 && seq(STORE_KIND_FILES, &items) == before);
	snprintf(mk, sizeof(mk), "rm -r %s", g_root);
	assert(system(mk) == 0);
	printf("store import: all tests passed\n");
	return 0;
}
