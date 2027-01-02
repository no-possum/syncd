/* SPDX-License-Identifier: MIT */
/*
 * test_sync_prefs.c — global [services]/[services.sync] parsing, the
 * per-device sidecar round trip, and the "global wins" rule. No network.
 */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "../sync_prefs.h"
#include "../../identity/device_registry.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static char g_dir[128];

static void write_file(const char *path, const char *text)
{
	FILE *f = fopen(path, "w");
	assert(f);
	fputs(text, f);
	fclose(f);
}

static void test_names(void)
{
	sync_stream_t s;
	assert(sync_stream_parse("files", &s) && s == SYNC_STREAM_FILES);
	assert(sync_stream_parse("File", &s) && s == SYNC_STREAM_FILES);
	assert(sync_stream_parse("Appointment", &s) && s == SYNC_STREAM_CALENDAR);
	assert(sync_stream_parse("CONTACTS", &s) && s == SYNC_STREAM_CONTACTS);
	assert(sync_stream_parse("task", &s) && s == SYNC_STREAM_TASKS);
	assert(!sync_stream_parse("inbox", &s));
	assert(!sync_stream_parse(NULL, &s));
	assert(strcmp(sync_stream_rra_type(SYNC_STREAM_CALENDAR), "Appointment") == 0);
	printf("ok: stream names\n");
}

static void test_global_config(void)
{
	char path[200], err[256];
	snprintf(path, sizeof(path), "%s/syncd.conf", g_dir);
	sync_global_config_t g;

	sync_global_defaults(&g);
	assert(g.rra_enabled && !g.automatic && g.stream[SYNC_STREAM_FILES] && g.stream[SYNC_STREAM_TASKS]);
	assert(sync_global_load_file(&g, path, err, sizeof(err)) == 1); /* missing: defaults stand */

	/* Mixed with the network sections the other loader owns, comments, and
	 * [services] keys that belong to other subsystems. */
	write_file(path,
		"[network]\nenabled = true\n\n[network.forwarding]\nenabled = false  # a comment\n"
		"[services]\nrapi_enabled = true\nrra_enabled = true   # master switch\nobex_enabled = false\n"
		"[services.sync]\nautomatic = true\ncontacts = false\n  tasks=false\n"
		"[something.else]\nfiles = \"not ours\"\n");
	sync_global_defaults(&g);
	assert(sync_global_load_file(&g, path, err, sizeof(err)) == 0);
	assert(g.rra_enabled && g.automatic);
	assert(g.stream[SYNC_STREAM_FILES] && !g.stream[SYNC_STREAM_CONTACTS]);
	assert(g.stream[SYNC_STREAM_CALENDAR] && !g.stream[SYNC_STREAM_TASKS]);

	/* A typo in OUR section is an error, and leaves cfg untouched. */
	write_file(path, "[services.sync]\nfiles = false\ncontcts = true\n");
	sync_global_defaults(&g);
	assert(sync_global_load_file(&g, path, err, sizeof(err)) == -1);
	assert(strstr(err, "contcts") && g.stream[SYNC_STREAM_FILES]);

	/* The RRA type name is not a config key (one spelling per key). */
	write_file(path, "[services.sync]\nFile = false\n");
	assert(sync_global_load_file(&g, path, err, sizeof(err)) == -1);

	write_file(path, "[services]\nrra_enabled = yes\n");
	assert(sync_global_load_file(&g, path, err, sizeof(err)) == -1);
	unlink(path);
	printf("ok: global configuration\n");
}

static void test_effective(void)
{
	sync_global_config_t g;
	sync_device_prefs_t d;
	sync_global_defaults(&g);
	memset(&d, 0, sizeof(d));

	assert(sync_prefs_effective_stream(&g, &d, SYNC_STREAM_FILES).enabled);
	d.stream[SYNC_STREAM_FILES] = SYNC_PREF_OFF;
	assert(!sync_prefs_effective_stream(&g, &d, SYNC_STREAM_FILES).enabled);

	/* THE rule: a device "on" never overrides a global "off". */
	g.stream[SYNC_STREAM_CONTACTS] = false;
	d.stream[SYNC_STREAM_CONTACTS] = SYNC_PREF_ON;
	sync_effective_t e = sync_prefs_effective_stream(&g, &d, SYNC_STREAM_CONTACTS);
	assert(!e.enabled && strstr(e.reason, "global wins"));

	g.rra_enabled = false;
	d.stream[SYNC_STREAM_TASKS] = SYNC_PREF_ON;
	for (int i = 0; i < SYNC_STREAM_COUNT; i++)
		assert(!sync_prefs_effective_stream(&g, &d, (sync_stream_t)i).enabled);
	assert(!sync_prefs_effective_automatic(&g, &d).enabled);

	sync_global_defaults(&g);
	d.automatic = SYNC_PREF_ON;
	assert(!sync_prefs_effective_automatic(&g, &d).enabled); /* global automatic is off by default */
	g.automatic = true;
	assert(sync_prefs_effective_automatic(&g, &d).enabled);
	d.automatic = SYNC_PREF_OFF;
	assert(!sync_prefs_effective_automatic(&g, &d).enabled);
	printf("ok: effective values (global wins)\n");
}

static void test_sidecar(void)
{
	const char *dev = "My Jornada/720"; /* needs sanitising */
	sync_device_prefs_t d, back;

	assert(sync_device_prefs_load(g_dir, dev, &d)); /* missing = defaults */
	assert(d.partner_count == 0 && d.stream[SYNC_STREAM_FILES] == SYNC_PREF_DEFAULT);

	d.stream[SYNC_STREAM_FILES] = SYNC_PREF_ON;
	d.stream[SYNC_STREAM_TASKS] = SYNC_PREF_OFF;
	d.automatic = SYNC_PREF_OFF;
	assert(sync_device_prefs_put_partner(&d, 0x1a2b3c4d, 2, "pi-host", 1700000000));
	assert(sync_device_prefs_put_partner(&d, 0x00000007, 1, "name|with|bars", 5));
	assert(sync_device_prefs_put_partner(&d, 0x1a2b3c4d, 1, "renamed", 1700000001)); /* replace, not add */
	assert(d.partner_count == 2);
	assert(sync_device_prefs_save(g_dir, dev, &d));

	char path[300];
	device_registry_sidecar_path(g_dir, dev, SYNC_PREFS_SIDECAR_EXTENSION, path, sizeof(path));
	assert(strstr(path, "My_Jornada_720.sync"));
	struct stat st;
	assert(stat(path, &st) == 0 && (st.st_mode & 0777) == 0600);

	assert(sync_device_prefs_load(g_dir, dev, &back));
	assert(back.stream[SYNC_STREAM_FILES] == SYNC_PREF_ON && back.stream[SYNC_STREAM_TASKS] == SYNC_PREF_OFF);
	assert(back.stream[SYNC_STREAM_CONTACTS] == SYNC_PREF_DEFAULT && back.automatic == SYNC_PREF_OFF);
	assert(back.partner_count == 2);
	const sync_partner_record_t *r = sync_device_prefs_find_partner(&back, 0x1a2b3c4d);
	assert(r && r->slot == 1 && r->created == 1700000001 && strcmp(r->name, "renamed") == 0);
	r = sync_device_prefs_find_partner(&back, 7);
	assert(r && strcmp(r->name, "name|with|bars") == 0);

	assert(sync_device_prefs_drop_partner(&back, 7) && !sync_device_prefs_drop_partner(&back, 7));
	assert(back.partner_count == 1);

	/* Garbage lines are skipped, not fatal. */
	write_file(path, "stream.files=maybe\nstream.bogus=on\npartner.zz=1|2|x\npartner.00000000=1|2|x\n"
		"partner.0000beef=2\nno equals sign\nstream.tasks=on\n");
	assert(sync_device_prefs_load(g_dir, dev, &back));
	assert(back.partner_count == 0 && back.stream[SYNC_STREAM_TASKS] == SYNC_PREF_ON &&
		back.stream[SYNC_STREAM_FILES] == SYNC_PREF_DEFAULT);

	assert(sync_device_prefs_remove(g_dir, dev) && sync_device_prefs_remove(g_dir, dev));
	assert(access(path, F_OK) != 0);
	printf("ok: per-device sidecar\n");
}

static void test_one_call_api(void)
{
	char conf[200];
	snprintf(conf, sizeof(conf), "%s/syncd.conf", g_dir);
	write_file(conf, "[services.sync]\ncontacts = false\n");

	sync_device_prefs_t d;
	memset(&d, 0, sizeof(d));
	d.stream[SYNC_STREAM_CONTACTS] = SYNC_PREF_ON;
	d.stream[SYNC_STREAM_TASKS] = SYNC_PREF_OFF;
	assert(sync_device_prefs_save(g_dir, "J720", &d));

	assert(sync_prefs_stream_enabled(g_dir, conf, "J720", SYNC_STREAM_FILES));
	assert(!sync_prefs_stream_enabled(g_dir, conf, "J720", SYNC_STREAM_CONTACTS));
	assert(!sync_prefs_rra_type_enabled(g_dir, conf, "J720", "Task"));
	assert(sync_prefs_rra_type_enabled(g_dir, conf, "J720", "Appointment"));
	assert(sync_prefs_rra_type_enabled(g_dir, conf, "NeverSeen", "File")); /* no sidecar = defaults */
	assert(!sync_prefs_rra_type_enabled(g_dir, conf, "J720", "Inbox"));    /* unknown type: off */
	assert(!sync_prefs_rra_type_enabled(g_dir, conf, "J720", NULL));

	write_file(conf, "[services.sync]\nbroken\n"); /* config error: fail closed */
	assert(!sync_prefs_stream_enabled(g_dir, conf, "J720", SYNC_STREAM_FILES));
	unlink(conf);
	sync_device_prefs_remove(g_dir, "J720");
	printf("ok: one-call API for the replication code\n");
}

static void test_files_folder_settings(void)
{
	char dir[] = "/tmp/test_prefs_folder.XXXXXX", path[256], err[256];
	assert(mkdtemp(dir));
	snprintf(path, sizeof(path), "%s/syncd.conf", dir);
	FILE *f = fopen(path, "w");
	assert(f);
	fputs("[services.sync]\nfiles_dir = \"~/My Jornada\"  # quoted\nfiles_user = alice\n", f);
	fclose(f);
	sync_global_config_t g;
	sync_global_defaults(&g);
	assert(!g.files_dir[0]);
	assert(sync_global_load_file(&g, path, err, sizeof(err)) == 0);
	assert(!strcmp(g.files_dir, "~/My Jornada") && !strcmp(g.files_user, "alice") && g.stream[SYNC_STREAM_FILES]);

	static sync_device_prefs_t p, q;
	memset(&p, 0, sizeof(p));
	assert(sync_device_prefs_put_partner(&p, 0x1234, 1, "host", 1000));
	assert(sync_device_prefs_claim_user(&p, 0x1234, "eli"));
	assert(!sync_device_prefs_claim_user(&p, 0x1234, "someone")); /* the first owner stays */
	assert(!sync_device_prefs_claim_user(&p, 0x9999, "eli"));
	snprintf(p.partners[0].files_dir, sizeof(p.partners[0].files_dir), "/srv/pda");
	assert(sync_device_prefs_save(dir, "nada", &p) && sync_device_prefs_load(dir, "nada", &q));
	assert(q.partner_count == 1 && !strcmp(q.partners[0].user, "eli") && !strcmp(q.partners[0].files_dir, "/srv/pda"));
	/* a dropped record leaves nothing behind for the next one */
	assert(sync_device_prefs_drop_partner(&q, 0x1234) && sync_device_prefs_put_partner(&q, 0x5678, 2, "host", 2000));
	assert(!q.partners[0].user[0] && !q.partners[0].files_dir[0]);
	assert(sync_device_prefs_remove(dir, "nada"));
	unlink(path);
	rmdir(dir);
}

int main(void)
{
	test_files_folder_settings();
	snprintf(g_dir, sizeof(g_dir), "/tmp/test_sync_prefs.XXXXXX");
	assert(mkdtemp(g_dir));
	test_names();
	test_global_config();
	test_effective();
	test_sidecar();
	test_one_call_api();
	rmdir(g_dir);
	printf("all sync_prefs tests passed\n");
	return 0;
}
