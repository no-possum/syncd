/* SPDX-License-Identifier: MIT */
/* Host-side id lists: librra's deleted-id detection, purge and register,
 * without its implicit rewrite. No device, no network. */
#include "../store/rra_idset.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

int main(void)
{
	char root[] = "/tmp/rra-idset-test-XXXXXX";
	assert(mkdtemp(root));
	char path[1024];
	assert(rra_idset_path(root, "nada", 0x7a04054c, "File", path, sizeof(path)) == RRA_OK);
	assert(strstr(path, "/nada/_ids/partner-7a04054c-File.ids"));
	char odd[1024];
	assert(rra_idset_path(root, "../evil dev", 1, "a/b", odd, sizeof(odd)) == RRA_OK);
	assert(strstr(odd, "/.._evil_dev/_ids/partner-00000001-a_b.ids") && !strstr(odd, "/../"));
	assert(rra_idset_path(root, "", 1, "File", odd, sizeof(odd)) == RRA_ERR_ARG);

	/* a missing file is an empty set */
	rra_idset_t set;
	assert(rra_idset_load(path, &set) == RRA_OK && set.count == 0);

	/* add keeps the set sorted and unique */
	uint32_t in[] = { 0x0f001f45, 0x01001d3c, 0x0f001d76, 0x01001d3c };
	for (size_t i = 0; i < 4; i++)
		assert(rra_idset_add(&set, in[i]) == RRA_OK);
	assert(set.count == 3 && set.ids[0] == 0x01001d3c && set.ids[1] == 0x0f001d76 && set.ids[2] == 0x0f001f45);
	assert(rra_idset_contains(&set, 0x0f001d76) && !rra_idset_contains(&set, 0x0f001d77));
	assert(rra_idset_save(path, &set) == RRA_OK);
	struct stat sb;
	assert(stat(path, &sb) == 0 && (sb.st_mode & 0777) == 0600 && sb.st_size == 27);

	rra_idset_t loaded;
	assert(rra_idset_load(path, &loaded) == RRA_OK && loaded.count == 3 && memcmp(loaded.ids, set.ids, 12) == 0);

	/* librra rra_syncmgr_get_deleted_object_ids: previous - current */
	rra_idset_t current = { 0 }, deleted;
	rra_idset_add(&current, 0x0f001f45);
	rra_idset_add(&current, 0x0f002222); /* new on the device: not a deletion */
	assert(rra_idset_missing(&loaded, &current, &deleted) == RRA_OK);
	assert(deleted.count == 2 && deleted.ids[0] == 0x01001d3c && deleted.ids[1] == 0x0f001d76);
	/* ... and, unlike librra, computing that did NOT rewrite the file */
	rra_idset_t again;
	assert(rra_idset_load(path, &again) == RRA_OK && again.count == 3);
	rra_idset_free(&again);

	/* librra rra_syncmgr_purge_deleted_object_ids */
	assert(rra_idset_purge_deleted(path, deleted.ids, deleted.count) == RRA_OK);
	assert(rra_idset_load(path, &again) == RRA_OK && again.count == 1 && again.ids[0] == 0x0f001f45);
	rra_idset_free(&again);
	uint32_t absent = 0x12345678;
	assert(rra_idset_purge_deleted(path, &absent, 1) == RRA_OK); /* unknown id: no-op */

	/* librra rra_syncmgr_register_added_object_ids */
	uint32_t added[] = { 0x0f002222, 0x00000010, 0x0f001f45 };
	assert(rra_idset_register_added(path, added, 3) == RRA_OK);
	assert(rra_idset_load(path, &again) == RRA_OK && again.count == 3 && again.ids[0] == 0x10 && again.ids[2] == 0x0f002222);
	rra_idset_free(&again);

	/* a damaged list is an error, never silently treated as empty (that would
	 * turn every object into "not deleted" or lose the list on the next save) */
	FILE *f = fopen(path, "w");
	fputs("0f001f45\nnot-hex!\n", f);
	fclose(f);
	assert(rra_idset_load(path, &again) == RRA_ERR_STORE && again.count == 0);
	assert(rra_idset_register_added(path, added, 1) == RRA_ERR_STORE);
	f = fopen(path, "r");
	char line[32];
	assert(fgets(line, sizeof(line), f) && strcmp(line, "0f001f45\n") == 0); /* untouched */
	fclose(f);

	/* no temp file is left behind */
	char cmd[1200];
	snprintf(cmd, sizeof(cmd), "test -z \"$(find '%s' -name '*.tmp.*')\"", root);
	assert(system(cmd) == 0);

	rra_idset_remove(&set, 0x0f001d76);
	rra_idset_remove(&set, 0x0f001d76);
	assert(set.count == 2);
	rra_idset_free(&set);
	rra_idset_free(&loaded);
	rra_idset_free(&current);
	rra_idset_free(&deleted);
	snprintf(cmd, sizeof(cmd), "rm -rf '%s'", root);
	assert(system(cmd) == 0);
	printf("ok: id lists: sorted/unique, atomic save, deleted = previous - current, purge, register, damaged file refused\n");
	return 0;
}
