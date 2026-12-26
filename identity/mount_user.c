/* SPDX-License-Identifier: MIT */
#include "mount_user.h"

#include <grp.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The login user ids start here; below are system accounts such as the greeter's. */
#define FIRST_LOGIN_UID 1000

static bool seat_user(const char *seat_path, char *out, size_t out_size)
{
	FILE *f = fopen(seat_path, "r");
	if (!f)
		return false;
	char line[256];
	unsigned long uid = 0;
	while (fgets(line, sizeof(line), f))
		if (sscanf(line, "ACTIVE_UID=%lu", &uid) == 1)
			break;
	fclose(f);
	if (uid < FIRST_LOGIN_UID)
		return false;
	struct passwd pw, *found = NULL;
	char buf[4096];
	if (getpwuid_r((uid_t)uid, &pw, buf, sizeof(buf), &found) != 0 || !found)
		return false;
	snprintf(out, out_size, "%s", pw.pw_name);
	return true;
}

static bool only_group_member(const char *group_name, char *out, size_t out_size)
{
	struct group grp, *found = NULL;
	char buf[4096];
	if (getgrnam_r(group_name, &grp, buf, sizeof(buf), &found) != 0 || !found)
		return false;
	if (!grp.gr_mem[0] || grp.gr_mem[1]) /* none, or no way to choose between them */
		return false;
	snprintf(out, out_size, "%s", grp.gr_mem[0]);
	return true;
}

void mount_user_pick(const char *sudo_user, const char *seat_path, const char *group_name, char *out,
	size_t out_size)
{
	if (sudo_user && sudo_user[0] && strcmp(sudo_user, "root") != 0)
		snprintf(out, out_size, "%s", sudo_user);
	else if (!seat_user(seat_path, out, out_size) && !only_group_member(group_name, out, out_size))
		snprintf(out, out_size, "root");
}

void mount_user_resolve(char *out, size_t out_size)
{
	mount_user_pick(getenv("SUDO_USER"), "/run/systemd/seats/seat0", "syncd", out, out_size);
}
