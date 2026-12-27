/* SPDX-License-Identifier: MIT */
/*
 * dav_auth.h -- who may use the DAV server.
 *
 * The DAV server has its own user list, separate from system accounts, so a
 * calendar password is never a login password. The list is a text file
 * (default /etc/syncd/dav-users, root-only), one user per line:
 *
 *     name:pbkdf2-sha256$<iterations>$<salt hex>$<hash hex>[:ro]
 *
 * `:ro` makes the user read-only. Lines are written by the `syncd-dav-passwd`
 * tool; passwords are never stored in clear text. PBKDF2-HMAC-SHA256 is built
 * on the tree's own SHA-256 (rra/store/rra_sha256), so there is no crypto
 * library dependency.
 *
 * HTTP Basic sends the password with every request, and PBKDF2 is slow on
 * purpose, so a successful check is remembered in memory (as a salted digest,
 * with a salt that lives only in this process) and later requests with the
 * same password take the fast path.
 */
#ifndef SYNCD_DAV_AUTH_H
#define SYNCD_DAV_AUTH_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define DAV_AUTH_ITERATIONS_DEFAULT 600000
#define DAV_AUTH_ITERATIONS_MIN 1000
#define DAV_AUTH_ITERATIONS_MAX 10000000
#define DAV_AUTH_SALT_SIZE 16
#define DAV_AUTH_HASH_SIZE 32
#define DAV_AUTH_NAME_MAX 64
#define DAV_AUTH_ENCODED_MAX 160
#define DAV_AUTH_PASSWORD_MAX 256

typedef enum { DAV_ACCESS_NONE = 0, DAV_ACCESS_READ, DAV_ACCESS_WRITE } dav_access_t;

typedef struct dav_users dav_users_t;

/* A user name: 1-63 of [A-Za-z0-9._@-], not starting with '.'. */
bool dav_user_name_valid(const char *name);

/* PBKDF2-HMAC-SHA256 (RFC 8018). */
void dav_pbkdf2_sha256(const uint8_t *password, size_t password_len, const uint8_t *salt, size_t salt_len,
	uint32_t iterations, uint8_t *out, size_t out_len);

/* Makes the stored form of a password with a fresh random salt. */
bool dav_password_encode(const char *password, uint32_t iterations, char out[DAV_AUTH_ENCODED_MAX]);
/* Checks a password against a stored form (constant-time comparison). */
bool dav_password_verify(const char *password, const char *encoded);

/* Decodes standard base64 (padding optional). Returns the decoded length, or -1. */
long dav_base64_decode(const char *text, size_t length, uint8_t *out, size_t out_size);

/* The user list. dav_users_open never fails for a missing file: the list is
 * then empty and nobody can log in. The file is re-read when it changes. */
dav_users_t *dav_users_open(const char *path);
void dav_users_close(dav_users_t *users);
size_t dav_users_count(dav_users_t *users);
/* Access for name + password; DAV_ACCESS_NONE for an unknown user or a wrong password. */
dav_access_t dav_users_check(dav_users_t *users, const char *name, const char *password);

/* Parses "Basic <base64(user:password)>". user and password are NUL-terminated on success. */
bool dav_basic_parse(const char *header_value, char user[DAV_AUTH_NAME_MAX], char password[DAV_AUTH_PASSWORD_MAX]);

/* ---- file maintenance, used by syncd-dav-passwd ---- */

/* Adds or replaces a user. Rewrites the file atomically with mode 0600.
 * read_only: 0 = read-write, 1 = read-only, -1 = keep (read-write for a new user). */
bool dav_users_file_set(const char *path, const char *name, const char *password, int read_only, uint32_t iterations,
	char *err, size_t err_size);
/* Removes a user. Returns false with err "no such user" if absent. */
bool dav_users_file_remove(const char *path, const char *name, char *err, size_t err_size);
/* Calls cb for each user in the file. Returns false if the file cannot be read. */
bool dav_users_file_list(const char *path, void (*cb)(const char *name, bool read_only, void *ctx), void *ctx,
	char *err, size_t err_size);

#endif /* SYNCD_DAV_AUTH_H */
