/* SPDX-License-Identifier: MIT */
/* Passwords and the user list. */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "../dav_auth.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void hex(const uint8_t *in, size_t n, char *out)
{
	for (size_t i = 0; i < n; i++)
		sprintf(out + 2 * i, "%02x", in[i]);
}

static void test_pbkdf2_vectors(void)
{
	/* PBKDF2-HMAC-SHA256 vectors (the RFC 6070 inputs with SHA-256; also in RFC 7914 section 11) */
	uint8_t out[40];
	char text[81];
	dav_pbkdf2_sha256((const uint8_t *)"password", 8, (const uint8_t *)"salt", 4, 1, out, 32);
	hex(out, 32, text);
	assert(!strcmp(text, "120fb6cffcf8b32c43e7225256c4f837a86548c92ccc35480805987cb70be17b"));
	dav_pbkdf2_sha256((const uint8_t *)"password", 8, (const uint8_t *)"salt", 4, 2, out, 32);
	hex(out, 32, text);
	assert(!strcmp(text, "ae4d0c95af6b46d32d0adff928f06dd02a303f8ef3c251dfd6e2d85a95474c43"));
	dav_pbkdf2_sha256((const uint8_t *)"password", 8, (const uint8_t *)"salt", 4, 4096, out, 32);
	hex(out, 32, text);
	assert(!strcmp(text, "c5e478d59288c841aa530db6845c4c8d962893a001ce4e11a4963873aa98134a"));
	/* two output blocks, long password and salt */
	dav_pbkdf2_sha256((const uint8_t *)"passwordPASSWORDpassword", 24, (const uint8_t *)"saltSALTsaltSALTsaltSALTsaltSALTsalt", 36,
		4096, out, 40);
	hex(out, 40, text);
	assert(!strcmp(text, "348c89dbcbd32b2f32d814b8116e84cf2b17347ebc1800181c4e2a1fb8dd53e1c635518c7dac47e9"));
	/* RFC 7914: passwd / salt, 1 iteration, 64 bytes */
	uint8_t out64[64];
	char text64[129];
	dav_pbkdf2_sha256((const uint8_t *)"passwd", 6, (const uint8_t *)"salt", 4, 1, out64, 64);
	hex(out64, 64, text64);
	assert(!strcmp(text64, "55ac046e56e3089fec1691c22544b605f94185216dde0465e68b9d57c20dacbc"
						   "49ca9cccf179b645991664b39d77ef317c71b845b1e30bd509112041d3a19783"));
}

static void test_encode_verify(void)
{
	char a[DAV_AUTH_ENCODED_MAX], b[DAV_AUTH_ENCODED_MAX];
	assert(dav_password_encode("s3cret pass", DAV_AUTH_ITERATIONS_MIN, a));
	assert(dav_password_encode("s3cret pass", DAV_AUTH_ITERATIONS_MIN, b));
	assert(strcmp(a, b) != 0); /* fresh salt each time */
	assert(!strncmp(a, "pbkdf2-sha256$1000$", 19));
	assert(dav_password_verify("s3cret pass", a) && dav_password_verify("s3cret pass", b));
	assert(!dav_password_verify("s3cret pasS", a) && !dav_password_verify("", a));
	assert(!dav_password_encode("x", 10, a)); /* too few iterations */
	/* malformed stored forms never verify */
	assert(!dav_password_verify("x", "plain"));
	assert(!dav_password_verify("x", "pbkdf2-sha256$"));
	assert(!dav_password_verify("x", "pbkdf2-sha256$1000$zz$00"));
	assert(!dav_password_verify("x", "pbkdf2-sha256$1$00$00"));
	assert(!dav_password_verify("x", "pbkdf2-sha256$99999999999$00$00"));
	assert(!dav_password_verify("x", "pbkdf2-sha256$1000$00$abcd"));
}

static void test_basic(void)
{
	char user[DAV_AUTH_NAME_MAX], pw[DAV_AUTH_PASSWORD_MAX];
	/* "nana:open sesame" */
	assert(dav_basic_parse("Basic bmFuYTpvcGVuIHNlc2FtZQ==", user, pw));
	assert(!strcmp(user, "nana") && !strcmp(pw, "open sesame"));
	assert(dav_basic_parse("basic   bmFuYTpvcGVuIHNlc2FtZQ", user, pw)); /* case, spaces, no padding */
	assert(!strcmp(pw, "open sesame"));
	/* a password may contain ':' ("a:b:c") and may be empty ("a:") */
	assert(dav_basic_parse("Basic YTpiOmM=", user, pw) && !strcmp(user, "a") && !strcmp(pw, "b:c"));
	assert(dav_basic_parse("Basic YTo=", user, pw) && !strcmp(pw, ""));
	assert(!dav_basic_parse("Basic", user, pw));
	assert(!dav_basic_parse("Basic !!!!", user, pw));
	assert(!dav_basic_parse("Basic bm9jb2xvbg==", user, pw)); /* "nocolon" */
	assert(!dav_basic_parse("Basic OnB3", user, pw));          /* ":pw", empty user */
	assert(!dav_basic_parse("Basic YQBiOmM=", user, pw));      /* NUL inside */
	assert(!dav_basic_parse("Digest username=\"x\"", user, pw));
	assert(!dav_basic_parse("Bearer abc", user, pw));
	assert(!dav_basic_parse(NULL, user, pw));
	char huge[2000] = "Basic ";
	memset(huge + 6, 'A', sizeof(huge) - 7);
	huge[sizeof(huge) - 1] = '\0';
	assert(!dav_basic_parse(huge, user, pw));

	assert(dav_user_name_valid("nana") && dav_user_name_valid("a.b_c@d-1"));
	assert(!dav_user_name_valid("") && !dav_user_name_valid(".x") && !dav_user_name_valid("a b") &&
		!dav_user_name_valid("a:b") && !dav_user_name_valid("a/b"));
}

static int g_listed;
static void count_user(const char *name, bool ro, void *ctx)
{
	(void)ctx;
	g_listed++;
	if (!strcmp(name, "guest"))
		assert(ro);
	if (!strcmp(name, "nana"))
		assert(!ro);
}

static void test_user_file(void)
{
	char dir[] = "/tmp/syncd-dav-auth-XXXXXX";
	assert(mkdtemp(dir));
	char path[128], err[300];
	snprintf(path, sizeof(path), "%s/dav-users", dir);

	/* a missing file is an empty list, not an error */
	dav_users_t *users = dav_users_open(path);
	assert(users && dav_users_count(users) == 0);
	assert(dav_users_check(users, "nana", "pw") == DAV_ACCESS_NONE);

	assert(dav_users_file_set(path, "nana", "open sesame", 0, DAV_AUTH_ITERATIONS_MIN, err, sizeof(err)));
	assert(dav_users_file_set(path, "guest", "look only", 1, DAV_AUTH_ITERATIONS_MIN, err, sizeof(err)));
	struct stat st;
	assert(stat(path, &st) == 0 && (st.st_mode & 0777) == 0600);
	assert(!dav_users_file_set(path, "bad name", "x", 0, DAV_AUTH_ITERATIONS_MIN, err, sizeof(err)));
	assert(!dav_users_file_set(path, "nana", "", 0, DAV_AUTH_ITERATIONS_MIN, err, sizeof(err)));

	/* the open list notices the new file by itself */
	assert(dav_users_count(users) == 2);
	assert(dav_users_check(users, "nana", "open sesame") == DAV_ACCESS_WRITE);
	assert(dav_users_check(users, "nana", "open sesame") == DAV_ACCESS_WRITE); /* fast path */
	assert(dav_users_check(users, "nana", "open sesamE") == DAV_ACCESS_NONE);
	assert(dav_users_check(users, "nana", "open sesame") == DAV_ACCESS_WRITE);
	assert(dav_users_check(users, "guest", "look only") == DAV_ACCESS_READ);
	assert(dav_users_check(users, "guest", "open sesame") == DAV_ACCESS_NONE);
	assert(dav_users_check(users, "nobody", "open sesame") == DAV_ACCESS_NONE);

	/* a changed password ends the old one at once, fast path included */
	assert(dav_users_file_set(path, "nana", "new words", -1, DAV_AUTH_ITERATIONS_MIN, err, sizeof(err)));
	assert(dav_users_check(users, "nana", "open sesame") == DAV_ACCESS_NONE);
	assert(dav_users_check(users, "nana", "new words") == DAV_ACCESS_WRITE);
	/* -1 keeps the level */
	assert(dav_users_file_set(path, "guest", "look again", -1, DAV_AUTH_ITERATIONS_MIN, err, sizeof(err)));
	assert(dav_users_check(users, "guest", "look again") == DAV_ACCESS_READ);

	g_listed = 0;
	assert(dav_users_file_list(path, count_user, NULL, err, sizeof(err)) && g_listed == 2);

	assert(dav_users_file_remove(path, "guest", err, sizeof(err)));
	assert(!dav_users_file_remove(path, "guest", err, sizeof(err)) && strstr(err, "no such user"));
	assert(dav_users_check(users, "guest", "look again") == DAV_ACCESS_NONE);
	assert(dav_users_count(users) == 1);

	/* hand-edited junk is skipped, good lines still work */
	FILE *f = fopen(path, "a");
	fprintf(f, "\n# comment\nnocolon\n:empty\nplain:password\nbad name:pbkdf2-sha256$1000$00$00\nx:pbkdf2-sha256$1000$00$00:wat\n");
	fclose(f);
	assert(dav_users_count(users) == 1);
	assert(dav_users_check(users, "plain", "password") == DAV_ACCESS_NONE);
	assert(dav_users_check(users, "nana", "new words") == DAV_ACCESS_WRITE);

	/* removing the file locks everyone out */
	unlink(path);
	assert(dav_users_check(users, "nana", "new words") == DAV_ACCESS_NONE);
	dav_users_close(users);
	rmdir(dir);
}

int main(void)
{
	test_pbkdf2_vectors();
	test_encode_verify();
	test_basic();
	test_user_file();
	printf("dav_auth: all tests passed\n");
	return 0;
}
