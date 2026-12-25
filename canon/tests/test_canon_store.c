/* SPDX-License-Identifier: MIT */
/* The provisional canonical store: stable UIDs, atomic replace, idempotent put. */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "../canon_store.h"

#include <assert.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static char g_root[256];

static int count_entries(const char *dir)
{
	int n = 0;
	DIR *d = opendir(dir);
	if (!d)
		return -1;
	struct dirent *e;
	while ((e = readdir(d)))
		if (strcmp(e->d_name, ".") && strcmp(e->d_name, ".."))
			n++;
	closedir(d);
	return n;
}

static canon_item_t make_item(const char *uid, uint32_t oid, const char *sha, const char *body)
{
	canon_item_t it = {
		.kind = CANON_KIND_CONTACTS,
		.uid = uid,
		.source_datastore = "Contact",
		.source_type_id = 0x2715,
		.source_object_id = oid,
		.raw_sha256 = sha,
		.media_type = "text/vcard",
		.extension = "vcf",
		.body = (const uint8_t *)body,
		.length = body ? strlen(body) : 0,
		.summary = "Ada\nExample", /* a line break must not corrupt the metadata */
		.decoder_version = 1,
		.status = CANON_DECODE_OK,
		.notes = NULL,
	};
	return it;
}

int main(void)
{
	snprintf(g_root, sizeof(g_root), "/tmp/test_canon_store.%d", (int)getpid());
	canon_store_t s;
	assert(canon_store_open(&s, g_root, "", true, 1) == CANON_ERR_ARG);
	assert(canon_store_open(&s, g_root, "nada (J720)", true, 0x7a04054c) == CANON_OK);
	char dir[900];
	canon_store_kind_dir(&s, CANON_KIND_CONTACTS, dir, sizeof(dir));
	assert(strstr(dir, "/nada__J720_/contacts"));

	const char *sha_a = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
	const char *sha_b = "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";

	/* a new object gets a fresh, well-formed, random UUID; nothing is on disk until put */
	char uid[CANON_UID_SIZE], uid2[CANON_UID_SIZE];
	assert(canon_store_uid_for(&s, CANON_KIND_CONTACTS, 0x02001230, uid) == CANON_OK);
	assert(canon_store_uid_for(&s, CANON_KIND_CONTACTS, 0x02001230, uid2) == CANON_OK);
	assert(strlen(uid) == 36 && uid[14] == '4' && strcmp(uid, uid2) != 0);
	assert(count_entries(dir) == -1);
	canon_entry_t e;
	assert(canon_store_get(&s, CANON_KIND_CONTACTS, 0x02001230, &e, NULL, NULL) == CANON_ERR_NOT_FOUND);

	/* put, read back */
	canon_item_t it = make_item(uid, 0x02001230, sha_a, "BEGIN:VCARD\r\nEND:VCARD\r\n");
	bool changed = false;
	assert(canon_store_put(&s, &it, &e, &changed) == CANON_OK && changed);
	assert(!strcmp(e.uid, uid) && !strcmp(e.body_file, "p7a04054c-02001230.vcf"));
	char *body = NULL;
	size_t len = 0;
	canon_entry_t g;
	assert(canon_store_get(&s, CANON_KIND_CONTACTS, 0x02001230, &g, &body, &len) == CANON_OK);
	assert(!strcmp(body, "BEGIN:VCARD\r\nEND:VCARD\r\n") && len == 24);
	assert(!strcmp(g.uid, uid) && !strcmp(g.raw_sha256, sha_a) && g.status == CANON_DECODE_OK && g.decoder_version == 1);
	assert(g.have_partner_id && g.partner_id == 0x7a04054c && g.source_type_id == 0x2715);
	assert(!strcmp(g.summary, "Ada Example") && !strcmp(g.media_type, "text/vcard"));
	free(body);
	assert(count_entries(dir) == 2); /* .vcf + .meta, no temp files, no .notes */

	/* the identity is now permanent for this (partnership, object id) */
	assert(canon_store_uid_for(&s, CANON_KIND_CONTACTS, 0x02001230, uid2) == CANON_OK && !strcmp(uid, uid2));

	/* the same thing again changes nothing on disk */
	struct stat before, after;
	char meta[1100];
	snprintf(meta, sizeof(meta), "%s/p7a04054c-02001230.meta", dir);
	assert(stat(meta, &before) == 0);
	assert(canon_store_put(&s, &it, NULL, &changed) == CANON_OK && !changed);
	assert(stat(meta, &after) == 0 && before.st_ino == after.st_ino);
	assert(s.items_written == 1 && s.items_unchanged == 1);

	/* a new payload for the same object: replaced, same UID, notes file appears */
	it = make_item(uid, 0x02001230, sha_b, "BEGIN:VCARD\r\nFN:x\r\nEND:VCARD\r\n");
	it.status = CANON_DECODE_PARTIAL;
	it.notes = "warning: something\n";
	assert(canon_store_put(&s, &it, NULL, &changed) == CANON_OK && changed);
	assert(canon_store_get(&s, CANON_KIND_CONTACTS, 0x02001230, &g, &body, &len) == CANON_OK);
	assert(strstr(body, "FN:x") && g.status == CANON_DECODE_PARTIAL && !strcmp(g.raw_sha256, sha_b));
	free(body);
	assert(count_entries(dir) == 3);

	/* a failed decode keeps the item (and its UID) but has no body; the old body is removed */
	it = make_item(uid, 0x02001230, sha_a, NULL);
	it.status = CANON_DECODE_FAILED;
	it.notes = "warning: not a property stream\n";
	assert(canon_store_put(&s, &it, NULL, &changed) == CANON_OK && changed);
	assert(canon_store_get(&s, CANON_KIND_CONTACTS, 0x02001230, &g, &body, &len) == CANON_OK);
	assert(body == NULL && g.status == CANON_DECODE_FAILED && !g.body_file[0] && !strcmp(g.uid, uid));
	assert(count_entries(dir) == 2); /* .meta + .notes */

	/* the same object id under another partnership is another item with another UID */
	canon_store_t s2;
	assert(canon_store_open(&s2, g_root, "nada (J720)", true, 0x11111111) == CANON_OK);
	assert(canon_store_uid_for(&s2, CANON_KIND_CONTACTS, 0x02001230, uid2) == CANON_OK && strcmp(uid, uid2) != 0);
	it = make_item(uid2, 0x02001230, sha_a, "BEGIN:VCARD\r\nEND:VCARD\r\n");
	assert(canon_store_put(&s2, &it, NULL, NULL) == CANON_OK);
	assert(canon_store_uid_for(&s, CANON_KIND_CONTACTS, 0x02001230, uid2) == CANON_OK && !strcmp(uid, uid2));

	/* kinds are separate directories */
	it = make_item(uid, 0x07000cf4, sha_a, "BEGIN:VCALENDAR\r\nEND:VCALENDAR\r\n");
	it.kind = CANON_KIND_CALENDAR;
	it.extension = "ics";
	it.media_type = "text/calendar";
	it.source_datastore = "Appointment";
	assert(canon_store_put(&s, &it, &e, NULL) == CANON_OK && !strcmp(e.body_file, "p7a04054c-07000cf4.ics"));
	assert(canon_store_get(&s, CANON_KIND_CONTACTS, 0x07000cf4, &g, NULL, NULL) == CANON_ERR_NOT_FOUND);
	assert(canon_store_get(&s, CANON_KIND_CALENDAR, 0x07000cf4, &g, NULL, NULL) == CANON_OK);

	/* refused: a UID that is not a UUID, a missing body for a decoded item */
	it = make_item("not-a-uuid", 0x1, sha_a, "x");
	assert(canon_store_put(&s, &it, NULL, NULL) == CANON_ERR_ARG);
	it = make_item(uid, 0x1, sha_a, NULL);
	assert(canon_store_put(&s, &it, NULL, NULL) == CANON_ERR_ARG);

	/* a body file that disappeared makes "unchanged" impossible: the item is rewritten */
	it = make_item(uid, 0x02001230, sha_b, "BEGIN:VCARD\r\nEND:VCARD\r\n");
	assert(canon_store_put(&s, &it, &e, &changed) == CANON_OK && changed);
	char body_path[1100];
	snprintf(body_path, sizeof(body_path), "%s/%s", dir, e.body_file);
	assert(unlink(body_path) == 0);
	assert(canon_store_put(&s, &it, NULL, &changed) == CANON_OK && changed);
	assert(access(body_path, R_OK) == 0);

	char cmd[400];
	snprintf(cmd, sizeof(cmd), "rm -rf '%s'", g_root);
	assert(system(cmd) == 0);
	printf("canon_store: ok\n");
	return 0;
}
