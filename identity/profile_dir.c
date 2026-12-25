/* SPDX-License-Identifier: MIT */
#include "profile_dir.h"

#include "../support/log.h"

#include <dirent.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

void profile_dir_default(bool is_root, const char *home, char *out, size_t out_size)
{
	if (!is_root && home && home[0])
		snprintf(out, out_size, "%s/.syncd/devices", home);
	else
		snprintf(out, out_size, "%s", PROFILE_DIR_SYSTEM);
}

/* true when `path` is a directory with at least one entry besides . and .. */
static bool holds_something(const char *path)
{
	DIR *d = opendir(path);
	if (!d)
		return false;
	bool found = false;
	struct dirent *e;
	while (!found && (e = readdir(d)))
		found = strcmp(e->d_name, ".") != 0 && strcmp(e->d_name, "..") != 0;
	closedir(d);
	return found;
}

static void add_candidate(const char *path, const char *chosen, char found[][512], size_t max, size_t *n)
{
	if (!path[0] || !strcmp(path, chosen) || !holds_something(path))
		return;
	for (size_t i = 0; i < *n; i++)
		if (!strcmp(found[i], path))
			return;
	if (*n < max)
		snprintf(found[(*n)++], 512, "%s", path);
}

size_t profile_dir_legacy(const char *chosen, const char *home, const char *sudo_user,
	char found[][512], size_t max)
{
	size_t n = 0;
	char path[512];
	add_candidate("/var/lib/synce-revisited/devices", chosen, found, max, &n);
	if (home && home[0]) {
		snprintf(path, sizeof(path), "%s/.synce-revisited/devices", home);
		add_candidate(path, chosen, found, max, &n);
	}
	add_candidate("/root/.synce-revisited/devices", chosen, found, max, &n);
	if (sudo_user && sudo_user[0]) {
		struct passwd *pw = getpwnam(sudo_user);
		if (pw && pw->pw_dir && pw->pw_dir[0]) {
			snprintf(path, sizeof(path), "%s/.synce-revisited/devices", pw->pw_dir);
			add_candidate(path, chosen, found, max, &n);
		}
	}
	return n;
}

size_t profile_dir_report_legacy(const char *chosen)
{
	char found[PROFILE_DIR_LEGACY_MAX][512];
	size_t n = profile_dir_legacy(chosen, getenv("HOME"), getenv("SUDO_USER"), found, PROFILE_DIR_LEGACY_MAX);
	if (n == 0)
		return 0;
	if (!holds_something(chosen)) {
		sr_warning("the profile directory %s is empty, but device profiles (and cached device passwords) "
			"exist in an older location, so every device will look new:", chosen);
		for (size_t i = 0; i < n; i++)
			sr_warning("  %s   ->   copy with: sudo cp -a %s/. %s/", found[i], found[i], chosen);
		sr_warning("(if more than one is listed, use the one with the newest files: ls -lt DIR)");
	} else {
		for (size_t i = 0; i < n; i++)
			sr_info("older profile directory %s still exists; it is not used (current: %s)", found[i], chosen);
	}
	return n;
}
