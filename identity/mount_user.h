/* SPDX-License-Identifier: MIT */
#ifndef SYNCD_MOUNT_USER_H
#define SYNCD_MOUNT_USER_H

#include <stdbool.h>
#include <stddef.h>

/*
 * Whose /run/media/<user>/ a device is mounted under, when --mount-user was not
 * given. File managers only list mounts under the person's own directory, and a
 * daemon started by systemd has no $SUDO_USER to say who that is. In order:
 * $SUDO_USER, the user active on the local seat (as logind records it), the
 * only member of the syncd group (known before anyone logs in), "root".
 * Ask at attach time: the daemon starts before the desktop login.
 */
void mount_user_resolve(char *out, size_t out_size);

/* The same with its sources named, for tests. */
void mount_user_pick(const char *sudo_user, const char *seat_path, const char *group_name, char *out,
	size_t out_size);

#endif
