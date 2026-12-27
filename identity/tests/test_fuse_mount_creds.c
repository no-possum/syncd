/* SPDX-License-Identifier: MIT */
/*
 * test_fuse_mount_creds.c — WP2b: credential handoff from fuse_mount_start()
 * to the rapi-fuse child. A shell script stands in for rapi-fuse: it records
 * its argv and whatever arrives on the fd named by --cred-fd. Verifies that
 * (1) the password and key arrive intact over the pipe, (2) the password
 * never appears on argv, (3) with no password, no --cred-fd is passed.
 */
#define _DEFAULT_SOURCE
#include "../fuse_mount.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define FAKE "/tmp/syncd_test_fake_rapi_fuse.sh"
#define ARGS "/tmp/syncd_test_fake_rapi_fuse.args"
#define CREDS "/tmp/syncd_test_fake_rapi_fuse.creds"
#define MNT "/tmp/syncd_test_fuse_mnt"

static void write_fake(void)
{
	FILE *f = fopen(FAKE, "w");
	assert(f);
	fputs("#!/bin/sh\n"
	      "echo \"$@\" > " ARGS "\n"
	      "fd=\n"
	      "while [ $# -gt 0 ]; do\n"
	      "  if [ \"$1\" = \"--cred-fd\" ]; then fd=$2; fi\n"
	      "  shift\n"
	      "done\n"
	      "if [ -n \"$fd\" ]; then eval \"cat <&$fd\" > " CREDS "; else : > " CREDS ".none; fi\n",
	      f);
	fclose(f);
	chmod(FAKE, 0755);
}

static void wait_for_exit(fuse_mount_t *m)
{
	for (int i = 0; i < 50 && fuse_mount_is_alive(m); i++)
		usleep(100 * 1000);
	assert(!fuse_mount_is_alive(m));
}

static char *slurp(const char *path, size_t *len)
{
	FILE *f = fopen(path, "rb");
	assert(f);
	char *buf = malloc(4096);
	*len = fread(buf, 1, 4095, f);
	buf[*len] = '\0';
	fclose(f);
	return buf;
}

static void test_password_via_pipe_not_argv(void)
{
	unlink(ARGS);
	unlink(CREDS);
	fuse_mount_t *m = fuse_mount_start(FAKE, "192.168.131.129", MNT, NULL, true, "hunter2", 0x5a);
	assert(m);
	wait_for_exit(m);

	size_t n;
	char *creds = slurp(CREDS, &n);
	assert(n == strlen("hunter2") + 2);
	assert(memcmp(creds, "hunter2", 7) == 0);
	assert(creds[7] == '\0');
	assert((unsigned char)creds[8] == 0x5a);
	free(creds);

	char *args = slurp(ARGS, &n);
	assert(strstr(args, "--cred-fd") != NULL);
	assert(strstr(args, "--read-write") != NULL);
	assert(strstr(args, "hunter2") == NULL); /* the whole point */
	free(args);

	fuse_mount_stop(m);
	printf("ok: password and key arrive over the inherited pipe, never on argv\n");
}

static void test_no_password_no_cred_fd(void)
{
	unlink(ARGS);
	unlink(CREDS);
	unlink(CREDS ".none");
	fuse_mount_t *m = fuse_mount_start(FAKE, "192.168.131.129", MNT, NULL, false, NULL, 0);
	assert(m);
	wait_for_exit(m);

	size_t n;
	char *args = slurp(ARGS, &n);
	assert(strstr(args, "--cred-fd") == NULL);
	assert(strstr(args, "--read-write") == NULL);
	free(args);
	assert(access(CREDS ".none", F_OK) == 0);

	fuse_mount_stop(m);
	printf("ok: no password -> no --cred-fd, read-only flag omitted\n");
}

int main(void)
{
	write_fake();
	test_password_via_pipe_not_argv();
	test_no_password_no_cred_fd();
	unlink(FAKE);
	unlink(ARGS);
	unlink(CREDS);
	unlink(CREDS ".none");
	printf("All fuse_mount credential tests passed.\n");
	return 0;
}
