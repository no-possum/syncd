/* SPDX-License-Identifier: MIT */
#include "../profile_dir.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void touch_dir_with_file(const char *dir, const char *file)
{
	char cmd[1200];
	snprintf(cmd, sizeof(cmd), "mkdir -p '%s' && : > '%s/%s'", dir, dir, file);
	assert(system(cmd) == 0);
}

int main(void)
{
	char out[512];

	/* root always gets the system path, whatever $HOME says */
	profile_dir_default(true, "/home/user", out, sizeof(out));
	assert(!strcmp(out, "/var/lib/syncd/devices"));
	profile_dir_default(true, NULL, out, sizeof(out));
	assert(!strcmp(out, "/var/lib/syncd/devices"));
	profile_dir_default(true, "/root", out, sizeof(out));
	assert(!strcmp(out, PROFILE_DIR_SYSTEM));
	/* anyone else: under their home; without a home, the system path (which they will fail to create,
	 * loudly, rather than land in /tmp) */
	profile_dir_default(false, "/home/user", out, sizeof(out));
	assert(!strcmp(out, "/home/user/.syncd/devices"));
	profile_dir_default(false, NULL, out, sizeof(out));
	assert(!strcmp(out, PROFILE_DIR_SYSTEM));
	profile_dir_default(false, "", out, sizeof(out));
	assert(!strcmp(out, PROFILE_DIR_SYSTEM));
	printf("ok: the profile directory rule\n");

	/* legacy detection, in a scratch home */
	char home[] = "/tmp/profile-dir-test-XXXXXX";
	assert(mkdtemp(home));
	char legacy[600], fresh[600];
	snprintf(legacy, sizeof(legacy), "%s/.synce-revisited/devices", home);
	snprintf(fresh, sizeof(fresh), "%s/syncd-devices", home);
	char found[PROFILE_DIR_LEGACY_MAX][512];

	assert(profile_dir_legacy(fresh, home, NULL, found, PROFILE_DIR_LEGACY_MAX) == 0); /* nothing there */
	assert(mkdir(legacy, 0700) != 0); /* parent missing: not created by the code under test either */
	assert(system("true") == 0);
	char mk[700];
	snprintf(mk, sizeof(mk), "mkdir -p '%s'", legacy);
	assert(system(mk) == 0);
	assert(profile_dir_legacy(fresh, home, NULL, found, PROFILE_DIR_LEGACY_MAX) == 0); /* exists but empty */
	touch_dir_with_file(legacy, "nada.profile");
	assert(profile_dir_legacy(fresh, home, NULL, found, PROFILE_DIR_LEGACY_MAX) == 1 && !strcmp(found[0], legacy));
	assert(profile_dir_legacy(legacy, home, NULL, found, PROFILE_DIR_LEGACY_MAX) == 0); /* it is the chosen one */
	assert(profile_dir_legacy(fresh, home, "no-such-user-xyz", found, PROFILE_DIR_LEGACY_MAX) == 1); /* unknown sudo user: ignored */
	assert(profile_dir_legacy(fresh, home, NULL, found, 0) == 0); /* a zero-size result is respected */
	printf("ok: older profile directories are found when they hold something, never the chosen one\n");

	/* the report (reads $HOME / $SUDO_USER): counts them whether or not the new directory is populated */
	setenv("HOME", home, 1);
	unsetenv("SUDO_USER");
	assert(profile_dir_report_legacy(fresh) == 1);
	touch_dir_with_file(fresh, "nada.profile");
	assert(profile_dir_report_legacy(fresh) == 1);
	assert(profile_dir_report_legacy(legacy) == 0);
	printf("ok: the legacy report\n");

	char rm[700];
	snprintf(rm, sizeof(rm), "rm -rf '%s'", home);
	assert(system(rm) == 0);
	return 0;
}
