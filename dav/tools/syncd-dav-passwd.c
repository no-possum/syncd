/* SPDX-License-Identifier: MIT */
/*
 * syncd-dav-passwd -- manages the DAV user list (default /etc/syncd/dav-users).
 *
 *     syncd-dav-passwd add NAME [--read-only]      create or replace a user; asks for the password twice
 *     syncd-dav-passwd passwd NAME                 change the password, keep the access level
 *     syncd-dav-passwd remove NAME
 *     syncd-dav-passwd list
 *
 * Options: --file PATH (another user file), --password-stdin (read the
 * password from standard input, one line, for scripts), --read-only /
 * --read-write (access level).
 *
 * The file holds only salted PBKDF2-SHA256 hashes and is written with mode
 * 0600. A running syncd notices the change by itself; no restart is needed.
 */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "../dav_auth.h"
#include "../dav_config.h"
#include "../../support/version_flag.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

static int usage(FILE *out)
{
	fprintf(out,
		"usage: syncd-dav-passwd [--file PATH] add NAME [--read-only|--read-write] [--password-stdin]\n"
		"       syncd-dav-passwd [--file PATH] passwd NAME [--password-stdin]\n"
		"       syncd-dav-passwd [--file PATH] remove NAME\n"
		"       syncd-dav-passwd [--file PATH] list\n"
		"The default file is %s (needs sudo).\n",
		DAV_USERS_FILE_DEFAULT);
	return out == stderr ? 2 : 0;
}

static bool read_line(const char *prompt, bool echo, char *out, size_t size)
{
	struct termios old;
	bool tty = isatty(STDIN_FILENO);
	if (tty && prompt) {
		fputs(prompt, stderr);
		fflush(stderr);
	}
	bool changed = false;
	if (tty && !echo && tcgetattr(STDIN_FILENO, &old) == 0) {
		struct termios quiet = old;
		quiet.c_lflag &= ~(tcflag_t)ECHO;
		changed = tcsetattr(STDIN_FILENO, TCSAFLUSH, &quiet) == 0;
	}
	bool ok = fgets(out, (int)size, stdin) != NULL;
	if (changed) {
		tcsetattr(STDIN_FILENO, TCSAFLUSH, &old);
		fputc('\n', stderr);
	}
	if (!ok)
		return false;
	size_t len = strlen(out);
	if (len && out[len - 1] != '\n' && len + 1 == size)
		return false; /* too long */
	while (len && (out[len - 1] == '\n' || out[len - 1] == '\r'))
		out[--len] = '\0';
	return true;
}

static void print_user(const char *name, bool read_only, void *ctx)
{
	(*(int *)ctx)++;
	printf("%-32s %s\n", name, read_only ? "read-only" : "read-write");
}

int main(int argc, char **argv)
{
	if (version_flag(argc, argv, "syncd-dav-passwd"))
		return 0;
	const char *file = DAV_USERS_FILE_DEFAULT, *command = NULL, *name = NULL;
	int read_only = -1;
	bool from_stdin = false;
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--file") && i + 1 < argc)
			file = argv[++i];
		else if (!strcmp(argv[i], "--read-only"))
			read_only = 1;
		else if (!strcmp(argv[i], "--read-write"))
			read_only = 0;
		else if (!strcmp(argv[i], "--password-stdin"))
			from_stdin = true;
		else if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h"))
			return usage(stdout);
		else if (argv[i][0] == '-')
			return usage(stderr);
		else if (!command)
			command = argv[i];
		else if (!name)
			name = argv[i];
		else
			return usage(stderr);
	}
	if (!command)
		return usage(stderr);
	char err[400] = "";

	if (!strcmp(command, "list")) {
		int count = 0;
		if (!dav_users_file_list(file, print_user, &count, err, sizeof(err))) {
			fprintf(stderr, "syncd-dav-passwd: %s\n", err);
			return 1;
		}
		if (!count)
			fprintf(stderr, "no users in %s\n", file);
		return 0;
	}
	if (!name)
		return usage(stderr);
	if (!strcmp(command, "remove")) {
		if (!dav_users_file_remove(file, name, err, sizeof(err))) {
			fprintf(stderr, "syncd-dav-passwd: %s\n", err);
			return 1;
		}
		printf("removed %s\n", name);
		return 0;
	}
	bool add = !strcmp(command, "add");
	if (!add && strcmp(command, "passwd") != 0)
		return usage(stderr);
	if (!dav_user_name_valid(name)) {
		fprintf(stderr, "syncd-dav-passwd: invalid user name (use letters, digits, '.', '_', '@', '-'; at most 63)\n");
		return 1;
	}
	char pw[DAV_AUTH_PASSWORD_MAX + 2], again[DAV_AUTH_PASSWORD_MAX + 2];
	if (from_stdin || !isatty(STDIN_FILENO)) {
		if (!read_line(NULL, true, pw, sizeof(pw))) {
			fprintf(stderr, "syncd-dav-passwd: no password on standard input\n");
			return 1;
		}
	} else {
		if (!read_line("New password: ", false, pw, sizeof(pw)) || !read_line("Again: ", false, again, sizeof(again))) {
			fprintf(stderr, "syncd-dav-passwd: could not read the password\n");
			return 1;
		}
		if (strcmp(pw, again) != 0) {
			fprintf(stderr, "syncd-dav-passwd: the two entries differ; nothing changed\n");
			return 1;
		}
	}
	if (add && read_only < 0)
		read_only = 0; /* add always sets the level; passwd keeps it */
	bool ok = dav_users_file_set(file, name, pw, read_only, 0, err, sizeof(err));
	explicit_bzero(pw, sizeof(pw));
	explicit_bzero(again, sizeof(again));
	if (!ok) {
		fprintf(stderr, "syncd-dav-passwd: %s\n", err);
		return 1;
	}
	printf("%s %s in %s\n", add ? "saved" : "updated", name, file);
	return 0;
}
