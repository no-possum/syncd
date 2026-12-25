/* SPDX-License-Identifier: MIT */
#define _DEFAULT_SOURCE
#include "tool_creds.h"
#include "../../support/secure.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

void tool_creds_init(tool_creds_t *creds)
{
	memset(creds, 0, sizeof(*creds));
	creds->password_fd = -1;
}

const char *tool_creds_usage(void)
{
	return "[--password-fd N | -W] [-k KEY]   (password: fd, $" TOOL_CREDS_ENV_VAR ", or -W prompt; "
	       "-P is deprecated and insecure)";
}

void tool_creds_set_legacy(tool_creds_t *creds, char *argv_password)
{
	fprintf(stderr,
		"warning: passing the password on the command line is insecure (visible to ps and shell history) "
		"and will be removed; use --password-fd N, $" TOOL_CREDS_ENV_VAR ", or -W instead.\n");

	size_t len = strlen(argv_password);
	if (len >= sizeof(creds->password)) {
		fprintf(stderr, "password too long (max %d characters)\n", TOOL_CREDS_MAX_PASSWORD - 1);
		len = sizeof(creds->password) - 1;
	}
	memcpy(creds->password, argv_password, len);
	creds->password[len] = '\0';
	creds->have_legacy = true;

	/* Best effort: blank the original so /proc/<pid>/cmdline stops showing it. */
	sr_secure_zero(argv_password, strlen(argv_password));
}

int tool_creds_parse_option(tool_creds_t *creds, int argc, char **argv, int *i)
{
	const char *a = argv[*i];

	if (strcmp(a, "--password-fd") == 0) {
		if (*i + 1 >= argc) {
			fprintf(stderr, "--password-fd needs a file descriptor number\n");
			return -1;
		}
		char *end = NULL;
		long fd = strtol(argv[*i + 1], &end, 10);
		if (!end || *end != '\0' || fd < 0 || fd > 1024) {
			fprintf(stderr, "invalid --password-fd value '%s'\n", argv[*i + 1]);
			return -1;
		}
		creds->password_fd = (int)fd;
		(*i)++;
		return 1;
	}

	if (strcmp(a, "-W") == 0 || strcmp(a, "--prompt-password") == 0) {
		creds->prompt = true;
		return 1;
	}

	if (strcmp(a, "-k") == 0) {
		if (*i + 1 >= argc) {
			fprintf(stderr, "-k needs a key value\n");
			return -1;
		}
		creds->key = (uint8_t)strtoul(argv[*i + 1], NULL, 0);
		(*i)++;
		return 1;
	}

	if (strcmp(a, "-P") == 0) {
		if (*i + 1 >= argc) {
			fprintf(stderr, "-P needs a password\n");
			return -1;
		}
		tool_creds_set_legacy(creds, argv[*i + 1]);
		(*i)++;
		return 1;
	}

	return 0;
}

static bool read_from_fd(int fd, char *out, size_t out_size)
{
	size_t got = 0;
	for (;;) {
		if (got + 1 >= out_size) {
			fprintf(stderr, "password read from fd %d is too long (max %zu)\n", fd, out_size - 1);
			sr_secure_zero(out, out_size);
			return false;
		}
		ssize_t n = read(fd, out + got, out_size - 1 - got);
		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0) {
			fprintf(stderr, "failed to read password from fd %d: %s\n", fd, strerror(errno));
			sr_secure_zero(out, out_size);
			return false;
		}
		if (n == 0)
			break;
		got += (size_t)n;
	}
	out[got] = '\0';
	/* A trailing newline is just how people feed it in (echo / here-string). */
	while (got > 0 && (out[got - 1] == '\n' || out[got - 1] == '\r'))
		out[--got] = '\0';
	return true;
}

bool tool_creds_prompt(char *out, size_t out_size)
{
	if (!isatty(STDIN_FILENO)) {
		fprintf(stderr, "cannot prompt for a password: stdin is not a terminal "
			"(use --password-fd or $" TOOL_CREDS_ENV_VAR ")\n");
		return false;
	}

	struct termios original, silent;
	if (tcgetattr(STDIN_FILENO, &original) != 0)
		return false;
	silent = original;
	silent.c_lflag &= ~ECHO;
	tcsetattr(STDIN_FILENO, TCSAFLUSH, &silent);

	fprintf(stderr, "Password: ");
	fflush(stderr);
	bool ok = fgets(out, (int)out_size, stdin) != NULL;
	fprintf(stderr, "\n");
	tcsetattr(STDIN_FILENO, TCSAFLUSH, &original);

	if (ok) {
		size_t len = strlen(out);
		while (len > 0 && (out[len - 1] == '\n' || out[len - 1] == '\r'))
			out[--len] = '\0';
	} else {
		sr_secure_zero(out, out_size);
	}
	return ok;
}

bool tool_creds_resolve(tool_creds_t *creds)
{
	if (creds->password_fd >= 0) {
		if (!read_from_fd(creds->password_fd, creds->password, sizeof(creds->password)))
			return false;
		close(creds->password_fd);
		creds->password_fd = -1;
		creds->have_password = creds->password[0] != '\0';
		return true;
	}

	const char *env = getenv(TOOL_CREDS_ENV_VAR);
	if (env && env[0] != '\0' && !creds->prompt) {
		if (strlen(env) >= sizeof(creds->password)) {
			fprintf(stderr, "$" TOOL_CREDS_ENV_VAR " is too long (max %d characters)\n",
				TOOL_CREDS_MAX_PASSWORD - 1);
			return false;
		}
		snprintf(creds->password, sizeof(creds->password), "%s", env);
		unsetenv(TOOL_CREDS_ENV_VAR); /* don't pass it on to anything we might spawn */
		creds->have_password = true;
		return true;
	}

	if (creds->prompt) {
		if (!tool_creds_prompt(creds->password, sizeof(creds->password)))
			return false;
		creds->have_password = creds->password[0] != '\0';
		return true;
	}

	creds->have_password = creds->have_legacy && creds->password[0] != '\0';
	return true;
}

const char *tool_creds_password(const tool_creds_t *creds)
{
	return creds->have_password ? creds->password : NULL;
}

void tool_creds_wipe(tool_creds_t *creds)
{
	sr_secure_zero(creds->password, sizeof(creds->password));
	creds->have_password = false;
	creds->have_legacy = false;
}
