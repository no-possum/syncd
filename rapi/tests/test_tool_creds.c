/* SPDX-License-Identifier: MIT */
/* test_tool_creds.c — WP2c: option parsing and password sources. No ports. */
#define _DEFAULT_SOURCE
#include "../tools/tool_creds.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void test_fd_source_strips_newline(void)
{
	int p[2];
	assert(pipe(p) == 0);
	assert(write(p[1], "s3cret\n", 7) == 7);
	close(p[1]);

	char fdbuf[16];
	snprintf(fdbuf, sizeof(fdbuf), "%d", p[0]);
	char *argv[] = { "tool", "--password-fd", fdbuf, "-k", "0x5a" };
	tool_creds_t c;
	tool_creds_init(&c);
	for (int i = 1; i < 5; i++)
		assert(tool_creds_parse_option(&c, 5, argv, &i) == 1);
	assert(c.key == 0x5a);
	assert(tool_creds_resolve(&c));
	assert(strcmp(tool_creds_password(&c), "s3cret") == 0);
	tool_creds_wipe(&c);
	assert(tool_creds_password(&c) == NULL);
	assert(c.password[0] == '\0');
	printf("ok: --password-fd read, newline stripped, -k parsed, wipe clears\n");
}

static void test_env_source_is_scrubbed(void)
{
	setenv(TOOL_CREDS_ENV_VAR, "envpw", 1);
	tool_creds_t c;
	tool_creds_init(&c);
	assert(tool_creds_resolve(&c));
	assert(strcmp(tool_creds_password(&c), "envpw") == 0);
	assert(getenv(TOOL_CREDS_ENV_VAR) == NULL);
	printf("ok: env source works and is removed from the environment\n");
}

static void test_no_password_is_not_an_error(void)
{
	unsetenv(TOOL_CREDS_ENV_VAR);
	tool_creds_t c;
	tool_creds_init(&c);
	assert(tool_creds_resolve(&c));
	assert(tool_creds_password(&c) == NULL);
	printf("ok: no password supplied -> NULL, success\n");
}

static void test_legacy_dash_p_scrubs_argv(void)
{
	char pw[] = "oldstyle";
	char *argv[] = { "tool", "-P", pw };
	tool_creds_t c;
	tool_creds_init(&c);
	int i = 1;
	assert(tool_creds_parse_option(&c, 3, argv, &i) == 1);
	assert(i == 2);
	assert(pw[0] == '\0'); /* argv copy blanked */
	assert(tool_creds_resolve(&c));
	assert(strcmp(tool_creds_password(&c), "oldstyle") == 0);
	printf("ok: deprecated -P still works but blanks the argv string\n");
}

static void test_malformed_and_foreign_options(void)
{
	tool_creds_t c;
	tool_creds_init(&c);
	char *a1[] = { "tool", "--password-fd" };
	int i = 1;
	assert(tool_creds_parse_option(&c, 2, a1, &i) == -1);
	char *a2[] = { "tool", "--password-fd", "abc" };
	i = 1;
	assert(tool_creds_parse_option(&c, 3, a2, &i) == -1);
	char *a3[] = { "tool", "--stream" };
	i = 1;
	assert(tool_creds_parse_option(&c, 2, a3, &i) == 0); /* not ours */
	printf("ok: malformed options rejected, foreign options left alone\n");
}

int main(void)
{
	test_fd_source_strips_newline();
	test_env_source_is_scrubbed();
	test_no_password_is_not_an_error();
	test_legacy_dash_p_scrubs_argv();
	test_malformed_and_foreign_options();
	printf("All tool_creds tests passed.\n");
	return 0;
}
