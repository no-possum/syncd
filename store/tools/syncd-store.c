/* SPDX-License-Identifier: MIT */
/*
 * syncd-store -- check and back up the canonical store (see store/syncd_store.h).
 *
 *   syncd-store check  [--store PATH] [--remove-orphans]
 *   syncd-store backup [--store PATH] DEST
 *
 * check   Runs SQLite's integrity_check, looks for rows that point at rows that
 *         do not exist, re-hashes every blob the index references, compares the
 *         recorded lengths with the files, and lists blobs nothing refers to.
 *         Exit status 0: the store is sound; 1: a problem was found (details are
 *         printed); 2: usage or the store could not be opened.
 *         --remove-orphans deletes unreferenced blob files (debris of a crash);
 *         it never deletes anything the index refers to.
 * backup  Writes a complete, consistent copy of the store into DEST, which must
 *         not exist or must be empty. The copy is itself a store root: to restore,
 *         stop syncd and put its contents where the store lives, or start syncd
 *         with the copy as its store. Safe while syncd is running.
 *
 * Both open the store the way the daemon does, so run them as the user that owns
 * it (the default, /var/lib/syncd, is root's).
 */
#include "syncd_store.h"
#include "../../support/version_flag.h"

#include <stdio.h>
#include <string.h>

static int usage(const char *argv0)
{
	fprintf(stderr,
		"usage: %s check  [--store PATH] [--remove-orphans]\n"
		"       %s backup [--store PATH] DEST\n"
		"  --store PATH  the store root (default /var/lib/syncd)\n",
		argv0, argv0);
	return 2;
}

static int do_check(syncd_store_t *store, bool remove_orphans)
{
	store_check_report_t r;
	store_status_t s = syncd_store_check(store, remove_orphans, &r);
	if (s != STORE_OK) {
		fprintf(stderr, "check could not run: %s: %s\n", store_status_str(s), syncd_store_last_error(store));
		return 2;
	}
	printf("index          %s\n", r.db_ok ? "ok (SQLite integrity_check)" : r.db_message);
	printf("references     %s\n", r.orphan_rows == 0 ? "ok (no row points at a missing row)" : r.orphan_detail);
	printf("blobs          %llu referenced: %llu ok, %llu missing, %llu damaged (%llu bytes)\n",
		(unsigned long long)r.blobs_referenced, (unsigned long long)r.blobs_ok, (unsigned long long)r.blobs_missing,
		(unsigned long long)r.blobs_corrupt, (unsigned long long)r.bytes_referenced);
	printf("lengths        %s\n", r.length_mismatches == 0 ? "ok (every blob is the size the index records)" : "MISMATCH");
	if (r.length_mismatches)
		printf("               %llu blob(s) differ from the recorded length\n", (unsigned long long)r.length_mismatches);
	printf("unreferenced   %llu blob file(s)%s", (unsigned long long)r.orphans_found,
		r.orphans_found ? (remove_orphans ? "" : " (harmless debris; --remove-orphans deletes them)") : "");
	if (remove_orphans && r.orphans_found)
		printf(", %llu removed", (unsigned long long)r.orphans_removed);
	printf("\ntmp/           %llu file(s)%s\n", (unsigned long long)r.tmp_files,
		r.tmp_files ? " (a write in flight, or left by a crash; syncd does not need them)" : "");
	bool clean = store_check_clean(&r);
	printf("\nRESULT: %s\n", clean ? "the store is sound" : "PROBLEMS FOUND");
	return clean ? 0 : 1;
}

static int do_backup(syncd_store_t *store, const char *dest)
{
	store_backup_report_t b;
	store_status_t s = syncd_store_backup(store, dest, &b);
	if (s != STORE_OK) {
		fprintf(stderr, "backup into %s FAILED: %s: %s\n", dest, store_status_str(s), syncd_store_last_error(store));
		if (b.blobs_copied)
			fprintf(stderr, "(%llu blob(s) were copied before it stopped; the directory is NOT a usable backup)\n",
				(unsigned long long)b.blobs_copied);
		return 1;
	}
	printf("backup written to %s: index snapshot + %llu blob(s), %llu bytes\n", dest, (unsigned long long)b.blobs_copied,
		(unsigned long long)b.bytes_copied);
	printf("verify it with: syncd-store check --store %s\n", dest);
	return 0;
}

int main(int argc, char **argv)
{
	if (version_flag(argc, argv, "syncd-store"))
		return 0;
	const char *store_path = "/var/lib/syncd", *dest = NULL;
	bool remove_orphans = false;
	if (argc < 2)
		return usage(argv[0]);
	const char *command = argv[1];
	for (int i = 2; i < argc; i++) {
		if (!strcmp(argv[i], "--store") && i + 1 < argc)
			store_path = argv[++i];
		else if (!strcmp(argv[i], "--remove-orphans"))
			remove_orphans = true;
		else if (argv[i][0] != '-' && !dest)
			dest = argv[i];
		else
			return usage(argv[0]);
	}
	bool is_check = !strcmp(command, "check"), is_backup = !strcmp(command, "backup");
	if (!is_check && !is_backup)
		return usage(argv[0]);
	if ((is_backup && (!dest || remove_orphans)) || (is_check && dest))
		return usage(argv[0]);

	syncd_store_t *store = NULL;
	store_status_t s = syncd_store_open(store_path, &store);
	if (s != STORE_OK) {
		fprintf(stderr, "cannot open the store at %s: %s: %s\n", store_path, store_status_str(s), syncd_store_last_error(NULL));
		return 2;
	}
	int rc = is_check ? do_check(store, remove_orphans) : do_backup(store, dest);
	syncd_store_close(store);
	return rc;
}
