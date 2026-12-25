/* SPDX-License-Identifier: MIT */
/* The raw capture store: payload preservation, digest, metadata, atomic commit. */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "../store/rra_store.h"

#include <assert.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static char g_root[256];

static int count_files(const char *dir, const char *suffix)
{
	int n = 0;
	DIR *d = opendir(dir);
	if (!d)
		return -1;
	struct dirent *e;
	while ((e = readdir(d))) {
		size_t len = strlen(e->d_name), sl = strlen(suffix);
		if (e->d_name[0] != '.' || len > 2)
			if (len >= sl && strcmp(e->d_name + len - sl, suffix) == 0)
				n++;
	}
	closedir(d);
	return n;
}

static void slurp(const char *path, char *out, size_t out_size)
{
	FILE *f = fopen(path, "r");
	assert(f);
	size_t n = fread(out, 1, out_size - 1, f);
	out[n] = '\0';
	fclose(f);
}

static void test_put_verify_read(void)
{
	rra_store_t store;
	assert(rra_store_open(&store, g_root, "Jornada 720 (nada)", true, 0x1a2b3c4d) == RRA_OK);
	assert(rra_store_open(&store, g_root, "", false, 0) == RRA_ERR_ARG);
	assert(rra_store_open(&store, g_root, "Jornada 720 (nada)", true, 0x1a2b3c4d) == RRA_OK);

	/* a payload with every byte value, NULs included: must come back bit for bit */
	uint8_t payload[700];
	for (size_t i = 0; i < sizeof(payload); i++)
		payload[i] = (uint8_t)(i * 37 + 3);
	rra_store_entry_t e;
	assert(rra_store_put(&store, "File", 0x2713, 0x0100002a, 0x40, payload, sizeof(payload), 1797638400, &e) == RRA_OK);
	char want[RRA_SHA256_HEX_SIZE];
	rra_sha256_hex(payload, sizeof(payload), want);
	assert(strcmp(e.sha256, want) == 0 && e.length == sizeof(payload));

	/* metadata association: everything the brief lists, in one record */
	rra_store_entry_t v;
	assert(rra_store_verify(&store, "File", 0x0100002a, &v) == RRA_OK);
	assert(strcmp(v.device, "Jornada 720 (nada)") == 0 && v.have_partner_id && v.partner_id == 0x1a2b3c4d);
	assert(strcmp(v.datastore, "File") == 0 && v.type_id == 0x2713 && v.object_id == 0x0100002a && v.flags == 0x40);
	assert(v.length == sizeof(payload) && strcmp(v.sha256, want) == 0 && v.captured_at == 1797638400);

	uint8_t *back = NULL;
	size_t back_len = 0;
	assert(rra_store_read(&store, "File", 0x0100002a, &back, &back_len, NULL) == RRA_OK);
	assert(back_len == sizeof(payload) && memcmp(back, payload, back_len) == 0);
	free(back);

	/* on-disk shape: sanitized directory names, 0600 files, readable key=value text */
	char dir[600], path[700], text[2048];
	rra_store_datastore_dir(&store, "File", dir, sizeof(dir));
	assert(strstr(dir, "/Jornada_720__nada_/File"));
	snprintf(path, sizeof(path), "%s/0100002a.meta", dir);
	struct stat sb;
	assert(stat(path, &sb) == 0 && (sb.st_mode & 0777) == 0600);
	slurp(path, text, sizeof(text));
	assert(strstr(text, "format=rra-raw-object-1\n") && strstr(text, "device=Jornada 720 (nada)\n"));
	assert(strstr(text, "partner_id=0x1a2b3c4d\n") && strstr(text, "datastore=File\n") && strstr(text, "type_id=0x00002713\n"));
	assert(strstr(text, "object_id=0x0100002a\n") && strstr(text, "flags=0x00000040\n") && strstr(text, "length=700\n"));
	assert(strstr(text, "captured_at=2026-12-19T00:00:00Z\n") && strstr(text, want));
	snprintf(path, sizeof(path), "%s/%s", dir, v.payload_file);
	assert(stat(path, &sb) == 0 && (sb.st_mode & 0777) == 0600 && sb.st_size == 700);
	assert(count_files(dir, ".bin") == 1 && count_files(dir, ".meta") == 1 && count_files(dir, ".tmp") == 0);

	/* an object that was never captured */
	assert(rra_store_verify(&store, "File", 0x0100002b, &v) == RRA_ERR_NOT_FOUND);
	assert(rra_store_verify(&store, "Contact", 0x0100002a, &v) == RRA_ERR_NOT_FOUND);

	/* zero-length payload */
	assert(rra_store_put(&store, "File", 0x2713, 0x0100002b, 0, NULL, 0, 0, &e) == RRA_OK);
	assert(strcmp(e.sha256, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855") == 0);
	assert(rra_store_verify(&store, "File", 0x0100002b, &v) == RRA_OK && v.length == 0 && v.captured_at > 0);

	/* unknown partnership is recorded as unknown, not as id 0 */
	rra_store_t anon;
	assert(rra_store_open(&anon, g_root, "anon", false, 0) == RRA_OK);
	assert(rra_store_put(&anon, "File", 1, 1, 0, payload, 4, 0, NULL) == RRA_OK);
	assert(rra_store_verify(&anon, "File", 1, &v) == RRA_OK && !v.have_partner_id);

	/* hostile names cannot escape the root */
	rra_store_t evil;
	assert(rra_store_open(&evil, g_root, "../../etc", false, 0) == RRA_OK);
	assert(rra_store_put(&evil, "..", 1, 7, 0, payload, 4, 0, NULL) == RRA_OK);
	rra_store_datastore_dir(&evil, "..", dir, sizeof(dir));
	/* no ".." path COMPONENT survives: "../../etc" became one literal directory name */
	assert(strncmp(dir, g_root, strlen(g_root)) == 0 && !strstr(dir, "/../") && strcmp(dir + strlen(dir) - 3, "/..") != 0);
	assert(strstr(dir, "/.._.._etc/_unnamed"));
	assert(rra_store_verify(&evil, "..", 7, &v) == RRA_OK);
	assert(store.objects_written == 2 && store.bytes_written == 700);
	printf("ok: raw payload preserved bit for bit, SHA-256 recorded, all metadata associated, names confined to the store\n");
}

static void test_tamper_detection(void)
{
	rra_store_t store;
	assert(rra_store_open(&store, g_root, "tamper", false, 0) == RRA_OK);
	uint8_t payload[64];
	memset(payload, 0x5a, sizeof(payload));
	rra_store_entry_t e;
	assert(rra_store_put(&store, "File", 1, 0x10, 0, payload, sizeof(payload), 0, &e) == RRA_OK);
	char dir[600], path[700];
	rra_store_datastore_dir(&store, "File", dir, sizeof(dir));
	snprintf(path, sizeof(path), "%s/%s", dir, e.payload_file);

	/* flip one byte: same length, different content */
	FILE *f = fopen(path, "r+b");
	assert(f && fseek(f, 10, SEEK_SET) == 0 && fputc(0x00, f) != EOF && fclose(f) == 0);
	assert(rra_store_verify(&store, "File", 0x10, NULL) == RRA_ERR_STORE);
	/* truncate */
	assert(truncate(path, 10) == 0);
	assert(rra_store_verify(&store, "File", 0x10, NULL) == RRA_ERR_STORE);
	/* payload gone */
	assert(unlink(path) == 0);
	assert(rra_store_verify(&store, "File", 0x10, NULL) == RRA_ERR_STORE);
	/* metadata pointing outside the directory is not followed */
	assert(rra_store_put(&store, "File", 1, 0x11, 0, payload, sizeof(payload), 0, &e) == RRA_OK);
	snprintf(path, sizeof(path), "%s/00000011.meta", dir);
	f = fopen(path, "a");
	assert(f && fputs("payload_file=../../../etc/passwd\n", f) >= 0 && fclose(f) == 0);
	assert(rra_store_verify(&store, "File", 0x11, NULL) == RRA_ERR_STORE);
	printf("ok: a corrupted, truncated or missing payload fails verification; metadata cannot point outside the store\n");
}

static void test_atomic_commit(void)
{
	rra_store_t store;
	assert(rra_store_open(&store, g_root, "atomic", false, 0) == RRA_OK);
	char dir[600];
	rra_store_datastore_dir(&store, "File", dir, sizeof(dir));
	uint8_t first[100], second[200];
	memset(first, 1, sizeof(first));
	memset(second, 2, sizeof(second));
	char sha_first[RRA_SHA256_HEX_SIZE];
	rra_sha256_hex(first, sizeof(first), sha_first);
	rra_store_entry_t v;

	/* A NEW object interrupted at each stage must not look captured. */
	for (int stage = 1; stage <= 3; stage++) {
		rra_store_fault_stage = stage;
		assert(rra_store_put(&store, "File", 1, 0x20 + (uint32_t)stage, 0, first, sizeof(first), 0, NULL) == RRA_ERR_STORE);
		rra_store_fault_stage = 0;
		assert(rra_store_verify(&store, "File", 0x20 + (uint32_t)stage, &v) == RRA_ERR_NOT_FOUND);
	}
	assert(count_files(dir, ".meta") == 0); /* no commit record exists for any of them */
	assert(store.objects_written == 0);

	/* A good capture, then an interrupted re-capture with DIFFERENT content at each stage:
	 * the earlier capture must stay intact and verifiable. */
	assert(rra_store_put(&store, "File", 1, 0x30, 0, first, sizeof(first), 0, NULL) == RRA_OK);
	for (int stage = 1; stage <= 3; stage++) {
		rra_store_fault_stage = stage;
		assert(rra_store_put(&store, "File", 1, 0x30, 0, second, sizeof(second), 0, NULL) == RRA_ERR_STORE);
		rra_store_fault_stage = 0;
		assert(rra_store_verify(&store, "File", 0x30, &v) == RRA_OK);
		assert(v.length == sizeof(first) && strcmp(v.sha256, sha_first) == 0);
		uint8_t *back;
		size_t len;
		assert(rra_store_read(&store, "File", 0x30, &back, &len, NULL) == RRA_OK && len == 100 && back[0] == 1);
		free(back);
	}

	/* The retry succeeds, replaces the capture, and removes the superseded payload. */
	assert(rra_store_put(&store, "File", 1, 0x30, 0, second, sizeof(second), 0, NULL) == RRA_OK);
	assert(rra_store_verify(&store, "File", 0x30, &v) == RRA_OK && v.length == sizeof(second));
	char path[700];
	snprintf(path, sizeof(path), "%s/00000030-%.16s.bin", dir, sha_first);
	assert(access(path, F_OK) != 0);
	snprintf(path, sizeof(path), "%s/%s", dir, v.payload_file);
	assert(access(path, F_OK) == 0);

	/* Re-capturing identical content keeps exactly one payload file for the object. */
	assert(rra_store_put(&store, "File", 1, 0x30, 0, second, sizeof(second), 0, NULL) == RRA_OK);
	assert(rra_store_verify(&store, "File", 0x30, &v) == RRA_OK && access(path, F_OK) == 0);

	/* an unwritable store reports failure instead of success */
	rra_store_t ro;
	assert(rra_store_open(&ro, g_root, "readonly", false, 0) == RRA_OK);
	assert(rra_store_put(&ro, "File", 1, 1, 0, first, 4, 0, NULL) == RRA_OK);
	rra_store_datastore_dir(&ro, "File", dir, sizeof(dir));
	if (geteuid() != 0) { /* root ignores directory permissions */
		assert(chmod(dir, 0500) == 0);
		assert(rra_store_put(&ro, "File", 1, 2, 0, first, 4, 0, NULL) == RRA_ERR_STORE);
		assert(rra_store_verify(&ro, "File", 2, &v) == RRA_ERR_NOT_FOUND);
		assert(chmod(dir, 0700) == 0);
	}
	printf("ok: interrupted writes never produce a commit record and never damage an earlier capture; a retry replaces it cleanly\n");
}

static void test_sink_adapter(void)
{
	rra_store_t store;
	assert(rra_store_open(&store, g_root, "sink", true, 7) == RRA_OK);
	rra_type_t type;
	memset(&type, 0, sizeof(type));
	type.id = 0x2713;
	strcpy(type.name1, "File");
	uint8_t payload[9] = "raw bytes";
	rra_object_t o = { .type = &type, .object_id = 0x55, .flags = 2, .state = RRA_ID_CHANGED, .payload = payload, .length = 9 };
	assert(rra_store_sink(&store, &o) == RRA_OK);
	rra_store_entry_t v;
	assert(rra_store_verify(&store, "File", 0x55, &v) == RRA_OK && v.flags == 2 && v.type_id == 0x2713 && v.length == 9);
	rra_store_fault_stage = 3;
	o.object_id = 0x56;
	assert(rra_store_sink(&store, &o) == RRA_ERR_STORE); /* not reported as persisted */
	rra_store_fault_stage = 0;
	assert(rra_store_verify(&store, "File", 0x56, &v) == RRA_ERR_NOT_FOUND);
	printf("ok: the sink adapter only reports success after payload and metadata are written and re-verified\n");
}

int main(void)
{
	snprintf(g_root, sizeof(g_root), "/tmp/rra-store-test-XXXXXX");
	assert(mkdtemp(g_root));
	test_put_verify_read();
	test_tamper_detection();
	test_atomic_commit();
	test_sink_adapter();
	char cmd[300];
	snprintf(cmd, sizeof(cmd), "rm -rf '%s'", g_root);
	if (system(cmd) != 0)
		fprintf(stderr, "note: could not remove %s\n", g_root);
	return 0;
}
