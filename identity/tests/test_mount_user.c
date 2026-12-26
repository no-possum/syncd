/* SPDX-License-Identifier: MIT */
#define _GNU_SOURCE
#undef NDEBUG
#include "mount_user.h"

#include <assert.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int main(void)
{
	char out[128];
	const char *none = "/nonexistent", *nogroup = "no-such-group-for-syncd";

	mount_user_pick("alex", none, nogroup, out, sizeof(out));
	assert(strcmp(out, "alex") == 0);
	mount_user_pick("root", none, nogroup, out, sizeof(out));
	assert(strcmp(out, "root") == 0);
	mount_user_pick(NULL, none, nogroup, out, sizeof(out));
	assert(strcmp(out, "root") == 0);

	/* the seat's active user, when it is a login account that exists */
	char path[] = "/tmp/syncd-seat-XXXXXX";
	int fd = mkstemp(path);
	assert(fd >= 0);
	struct passwd *pw;
	setpwent();
	while ((pw = getpwent()) && pw->pw_uid < 1000)
		;
	if (pw) {
		char name[128];
		snprintf(name, sizeof(name), "%s", pw->pw_name);
		dprintf(fd, "IS_SEAT0=1\nACTIVE=2\nACTIVE_UID=%u\n", (unsigned)pw->pw_uid);
		mount_user_pick(NULL, path, nogroup, out, sizeof(out));
		assert(strcmp(out, name) == 0);
	}
	endpwent();

	/* a system account on the seat (a login greeter) is not a person */
	assert(ftruncate(fd, 0) == 0 && lseek(fd, 0, SEEK_SET) == 0);
	dprintf(fd, "ACTIVE_UID=110\n");
	mount_user_pick(NULL, path, nogroup, out, sizeof(out));
	assert(strcmp(out, "root") == 0);
	close(fd);
	unlink(path);
	puts("test_mount_user: ok");
	return 0;
}
