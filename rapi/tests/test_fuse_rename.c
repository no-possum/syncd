/* SPDX-License-Identifier: MIT */
/* fuse_rename against an in-memory stand-in for the device: names ignore case,
 * CeMoveFile refuses an existing destination (0xb7), and CeRemoveDirectory
 * refuses a directory that is not empty (0x91). */
#include "../tools/fuse_rename.h"

#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

#define DIR_ATTR RAPI_FILE_ATTRIBUTE_DIRECTORY
#define RO_ATTR  RAPI_FILE_ATTRIBUTE_READONLY

static struct node { char name[128]; uint32_t attrs; char data; bool used; } fs[16];
static int moves, fail_move_at; /* fail_move_at: that move call reports 0x05 */

static struct node *find(const char *p)
{
	for (int i = 0; i < 16; i++)
		if (fs[i].used && strcasecmp(fs[i].name, p) == 0)
			return &fs[i];
	return NULL;
}

static void add(const char *p, uint32_t attrs, char data)
{
	for (int i = 0; i < 16; i++)
		if (!fs[i].used) {
			fs[i] = (struct node){ .attrs = attrs, .data = data, .used = true };
			snprintf(fs[i].name, sizeof(fs[i].name), "%s", p);
			return;
		}
	assert(0);
}

static void reset(void)
{
	memset(fs, 0, sizeof(fs));
	moves = 0;
	fail_move_at = 0;
}

static int count(void)
{
	int n = 0;
	for (int i = 0; i < 16; i++)
		n += fs[i].used;
	return n;
}

static bool fail(uint32_t *le, uint32_t code)
{
	if (le)
		*le = code;
	return false;
}

bool rapi_op_move_file(rapi_session_t *s, const char *from, const char *to, uint32_t *le)
{
	(void)s;
	if (++moves == fail_move_at)
		return fail(le, 0x05);
	struct node *n = find(from);
	if (!n)
		return fail(le, 0x02);
	if (find(to))
		return fail(le, 0xb7);
	snprintf(n->name, sizeof(n->name), "%s", to);
	return true;
}

uint32_t rapi_op_get_file_attributes(rapi_session_t *s, const char *p, uint32_t *le)
{
	(void)s;
	struct node *n = find(p);
	if (!n) {
		fail(le, 0x02);
		return RAPI_INVALID_FILE_SIZE;
	}
	return n->attrs;
}

bool rapi_op_delete_file(rapi_session_t *s, const char *p, uint32_t *le)
{
	(void)s;
	struct node *n = find(p);
	if (!n)
		return fail(le, 0x02);
	n->used = false;
	return true;
}

bool rapi_op_remove_directory(rapi_session_t *s, const char *p, uint32_t *le)
{
	size_t len = strlen(p);
	for (int i = 0; i < 16; i++)
		if (fs[i].used && strncasecmp(fs[i].name, p, len) == 0 && fs[i].name[len] == '\\')
			return fail(le, 0x91);
	return rapi_op_delete_file(s, p, le);
}

bool rapi_op_create_directory(rapi_session_t *s, const char *p, uint32_t *le)
{
	(void)s;
	(void)le;
	add(p, DIR_ATTR, 0);
	return true;
}

static int ren(const char *a, const char *b, bool noreplace)
{
	return fuse_rename_on_device(NULL, a, b, noreplace);
}

int main(void)
{
	/* plain rename: one call */
	reset(); add("\\a", 0, 'a');
	assert(ren("\\a", "\\b", false) == 0 && moves == 1 && find("\\b")->data == 'a');

	/* the reported bug: move over an existing file */
	reset(); add("\\new", 0, 'n'); add("\\old", 0, 'o');
	assert(ren("\\new", "\\old", false) == 0);
	assert(count() == 1 && find("\\old")->data == 'n');

	/* RENAME_NOREPLACE */
	reset(); add("\\a", 0, 'a'); add("\\b", 0, 'b');
	assert(ren("\\a", "\\b", true) == -EEXIST && count() == 2);

	/* the new file cannot be moved in (third move): the old one comes back */
	reset(); add("\\new", 0, 'n'); add("\\old", 0, 'o'); fail_move_at = 3;
	assert(ren("\\new", "\\old", false) == -EACCES);
	assert(count() == 2 && find("\\old")->data == 'o' && find("\\new")->data == 'n');

	/* a leftover set-aside name does not block the next replacement */
	reset(); add("\\new", 0, 'n'); add("\\old", 0, 'o'); add("\\old.syncd-old0", 0, 'x');
	assert(ren("\\new", "\\old", false) == 0);
	assert(find("\\old")->data == 'n' && find("\\old.syncd-old0")->data == 'x' && count() == 2);

	/* case-only rename */
	reset(); add("\\a.txt", 0, 'a');
	assert(ren("\\a.txt", "\\A.txt", false) == 0);
	assert(count() == 1 && strcmp(find("\\a.txt")->name, "\\A.txt") == 0);

	/* read-only destination and type mismatches change nothing */
	reset(); add("\\a", 0, 'a'); add("\\ro", RO_ATTR, 'r'); add("\\d", DIR_ATTR, 0);
	assert(ren("\\a", "\\ro", false) == -EACCES);
	assert(ren("\\a", "\\d", false) == -EISDIR);
	assert(ren("\\d", "\\a", false) == -ENOTDIR);
	assert(count() == 3 && find("\\a")->data == 'a');

	/* directory over directory: only when the destination is empty */
	reset(); add("\\s", DIR_ATTR, 0); add("\\d", DIR_ATTR, 0); add("\\d\\f", 0, 'f');
	assert(ren("\\s", "\\d", false) == -ENOTEMPTY && count() == 3);
	find("\\d\\f")->used = false;
	assert(ren("\\s", "\\d", false) == 0 && count() == 1 && find("\\d"));

	/* missing source */
	reset();
	assert(ren("\\nope", "\\b", false) == -ENOENT);

	puts("fuse_rename: ok");
	return 0;
}
