/* SPDX-License-Identifier: MIT */
/* dav_auth.c -- see dav_auth.h. */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "dav_auth.h"

#include "../rra/store/rra_sha256.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>

bool dav_user_name_valid(const char *name)
{
	if (!name || !*name || name[0] == '.')
		return false;
	size_t n = 0;
	for (const char *p = name; *p; p++, n++) {
		char c = *p;
		bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '_' ||
			c == '@' || c == '-';
		if (!ok)
			return false;
	}
	return n < DAV_AUTH_NAME_MAX;
}

/* ---- HMAC-SHA256 and PBKDF2 ---- */

typedef struct {
	rra_sha256_t inner, outer; /* states after absorbing the padded key */
} hmac_key_t;

static void hmac_key_init(hmac_key_t *k, const uint8_t *key, size_t key_len)
{
	uint8_t block[64] = {0}, pad[64];
	if (key_len > sizeof(block)) {
		rra_sha256_t h;
		rra_sha256_init(&h);
		rra_sha256_update(&h, key, key_len);
		rra_sha256_final(&h, block);
	} else if (key_len) {
		memcpy(block, key, key_len);
	}
	for (size_t i = 0; i < 64; i++)
		pad[i] = block[i] ^ 0x36;
	rra_sha256_init(&k->inner);
	rra_sha256_update(&k->inner, pad, 64);
	for (size_t i = 0; i < 64; i++)
		pad[i] = block[i] ^ 0x5c;
	rra_sha256_init(&k->outer);
	rra_sha256_update(&k->outer, pad, 64);
	explicit_bzero(block, sizeof(block));
	explicit_bzero(pad, sizeof(pad));
}

static void hmac_compute(const hmac_key_t *k, const uint8_t *a, size_t a_len, const uint8_t *b, size_t b_len,
	uint8_t out[32])
{
	rra_sha256_t h = k->inner;
	if (a_len)
		rra_sha256_update(&h, a, a_len);
	if (b_len)
		rra_sha256_update(&h, b, b_len);
	uint8_t inner[32];
	rra_sha256_final(&h, inner);
	h = k->outer;
	rra_sha256_update(&h, inner, 32);
	rra_sha256_final(&h, out);
}

void dav_pbkdf2_sha256(const uint8_t *password, size_t password_len, const uint8_t *salt, size_t salt_len,
	uint32_t iterations, uint8_t *out, size_t out_len)
{
	hmac_key_t key;
	hmac_key_init(&key, password, password_len);
	uint32_t block_index = 1;
	while (out_len) {
		uint8_t counter[4] = {(uint8_t)(block_index >> 24), (uint8_t)(block_index >> 16), (uint8_t)(block_index >> 8),
			(uint8_t)block_index};
		uint8_t u[32], t[32];
		hmac_compute(&key, salt, salt_len, counter, 4, u);
		memcpy(t, u, 32);
		for (uint32_t i = 1; i < iterations; i++) {
			hmac_compute(&key, u, 32, NULL, 0, u);
			for (int j = 0; j < 32; j++)
				t[j] ^= u[j];
		}
		size_t n = out_len < 32 ? out_len : 32;
		memcpy(out, t, n);
		out += n;
		out_len -= n;
		block_index++;
	}
	explicit_bzero(&key, sizeof(key));
}

static void to_hex(const uint8_t *in, size_t n, char *out)
{
	static const char hex[] = "0123456789abcdef";
	for (size_t i = 0; i < n; i++) {
		out[2 * i] = hex[in[i] >> 4];
		out[2 * i + 1] = hex[in[i] & 15];
	}
	out[2 * n] = '\0';
}

static int hex_val(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

static bool from_hex(const char *in, size_t hex_len, uint8_t *out, size_t out_size, size_t *out_len)
{
	if (hex_len % 2 || hex_len / 2 > out_size || hex_len == 0)
		return false;
	for (size_t i = 0; i < hex_len / 2; i++) {
		int hi = hex_val(in[2 * i]), lo = hex_val(in[2 * i + 1]);
		if (hi < 0 || lo < 0)
			return false;
		out[i] = (uint8_t)(hi << 4 | lo);
	}
	*out_len = hex_len / 2;
	return true;
}

static bool random_bytes(uint8_t *out, size_t n)
{
	size_t got = 0;
	while (got < n) {
		ssize_t r = getrandom(out + got, n - got, 0);
		if (r < 0) {
			if (errno == EINTR)
				continue;
			return false;
		}
		got += (size_t)r;
	}
	return true;
}

static bool equal_ct(const uint8_t *a, const uint8_t *b, size_t n)
{
	uint8_t diff = 0;
	for (size_t i = 0; i < n; i++)
		diff |= (uint8_t)(a[i] ^ b[i]);
	return diff == 0;
}

bool dav_password_encode(const char *password, uint32_t iterations, char out[DAV_AUTH_ENCODED_MAX])
{
	if (!password || iterations < DAV_AUTH_ITERATIONS_MIN || iterations > DAV_AUTH_ITERATIONS_MAX)
		return false;
	uint8_t salt[DAV_AUTH_SALT_SIZE], hash[DAV_AUTH_HASH_SIZE];
	if (!random_bytes(salt, sizeof(salt)))
		return false;
	dav_pbkdf2_sha256((const uint8_t *)password, strlen(password), salt, sizeof(salt), iterations, hash, sizeof(hash));
	char salt_hex[2 * DAV_AUTH_SALT_SIZE + 1], hash_hex[2 * DAV_AUTH_HASH_SIZE + 1];
	to_hex(salt, sizeof(salt), salt_hex);
	to_hex(hash, sizeof(hash), hash_hex);
	snprintf(out, DAV_AUTH_ENCODED_MAX, "pbkdf2-sha256$%u$%s$%s", iterations, salt_hex, hash_hex);
	explicit_bzero(hash, sizeof(hash));
	return true;
}

bool dav_password_verify(const char *password, const char *encoded)
{
	static const char prefix[] = "pbkdf2-sha256$";
	if (!password || !encoded || strncmp(encoded, prefix, sizeof(prefix) - 1) != 0)
		return false;
	const char *p = encoded + sizeof(prefix) - 1;
	char *end = NULL;
	unsigned long iterations = strtoul(p, &end, 10);
	if (end == p || *end != '$' || iterations < DAV_AUTH_ITERATIONS_MIN || iterations > DAV_AUTH_ITERATIONS_MAX)
		return false;
	const char *salt_hex = end + 1;
	const char *sep = strchr(salt_hex, '$');
	if (!sep)
		return false;
	uint8_t salt[64], want[DAV_AUTH_HASH_SIZE], got[DAV_AUTH_HASH_SIZE];
	size_t salt_len = 0, want_len = 0;
	if (!from_hex(salt_hex, (size_t)(sep - salt_hex), salt, sizeof(salt), &salt_len))
		return false;
	if (!from_hex(sep + 1, strlen(sep + 1), want, sizeof(want), &want_len) || want_len != sizeof(want))
		return false;
	dav_pbkdf2_sha256((const uint8_t *)password, strlen(password), salt, salt_len, (uint32_t)iterations, got, sizeof(got));
	bool ok = equal_ct(want, got, sizeof(got));
	explicit_bzero(got, sizeof(got));
	return ok;
}

long dav_base64_decode(const char *text, size_t length, uint8_t *out, size_t out_size)
{
	uint32_t acc = 0;
	int bits = 0;
	size_t n = 0;
	bool padded = false;
	for (size_t i = 0; i < length; i++) {
		char c = text[i];
		int v;
		if (c >= 'A' && c <= 'Z')
			v = c - 'A';
		else if (c >= 'a' && c <= 'z')
			v = c - 'a' + 26;
		else if (c >= '0' && c <= '9')
			v = c - '0' + 52;
		else if (c == '+')
			v = 62;
		else if (c == '/')
			v = 63;
		else if (c == '=') {
			padded = true;
			continue;
		} else
			return -1;
		if (padded)
			return -1;
		acc = acc << 6 | (uint32_t)v;
		bits += 6;
		if (bits >= 8) {
			bits -= 8;
			if (n >= out_size)
				return -1;
			out[n++] = (uint8_t)(acc >> bits);
		}
	}
	return (long)n;
}

bool dav_basic_parse(const char *header_value, char user[DAV_AUTH_NAME_MAX], char password[DAV_AUTH_PASSWORD_MAX])
{
	if (!header_value || strncasecmp(header_value, "Basic", 5) != 0 || (header_value[5] != ' ' && header_value[5] != '\t'))
		return false;
	const char *p = header_value + 6;
	while (*p == ' ' || *p == '\t')
		p++;
	size_t len = strlen(p);
	while (len && (p[len - 1] == ' ' || p[len - 1] == '\t'))
		len--;
	uint8_t raw[DAV_AUTH_NAME_MAX + DAV_AUTH_PASSWORD_MAX + 2];
	long n = dav_base64_decode(p, len, raw, sizeof(raw) - 1);
	bool ok = false;
	if (n > 0 && !memchr(raw, '\0', (size_t)n)) {
		raw[n] = '\0';
		char *colon = strchr((char *)raw, ':');
		if (colon) {
			size_t ulen = (size_t)(colon - (char *)raw);
			size_t plen = (size_t)n - ulen - 1;
			if (ulen > 0 && ulen < DAV_AUTH_NAME_MAX && plen < DAV_AUTH_PASSWORD_MAX) {
				memcpy(user, raw, ulen);
				user[ulen] = '\0';
				memcpy(password, colon + 1, plen);
				password[plen] = '\0';
				ok = true;
			}
		}
	}
	explicit_bzero(raw, sizeof(raw));
	return ok;
}

/* ---- the user list ---- */

typedef struct {
	char name[DAV_AUTH_NAME_MAX];
	char encoded[DAV_AUTH_ENCODED_MAX];
	bool read_only;
	bool cached;
	uint8_t cache[32]; /* SHA-256(process salt || name || 0 || password) of the last password that verified */
} dav_user_t;

struct dav_users {
	pthread_mutex_t lock;
	char path[512];
	dav_user_t *list;
	size_t count;
	bool loaded;
	struct timespec mtime;
	off_t size;
	ino_t inode;
	uint8_t process_salt[32];
};

/* Splits one file line. Returns false for blank lines, comments and malformed lines. */
static bool parse_line(char *line, dav_user_t *u)
{
	size_t len = strlen(line);
	while (len && (line[len - 1] == '\n' || line[len - 1] == '\r' || line[len - 1] == ' ' || line[len - 1] == '\t'))
		line[--len] = '\0';
	if (!len || line[0] == '#')
		return false;
	char *c1 = strchr(line, ':');
	if (!c1)
		return false;
	*c1 = '\0';
	char *enc = c1 + 1;
	char *c2 = strchr(enc, ':');
	memset(u, 0, sizeof(*u));
	if (c2) {
		*c2 = '\0';
		if (!strcmp(c2 + 1, "ro"))
			u->read_only = true;
		else if (strcmp(c2 + 1, "rw") != 0 && c2[1] != '\0')
			return false;
	}
	if (!dav_user_name_valid(line) || strlen(enc) >= sizeof(u->encoded) || strncmp(enc, "pbkdf2-sha256$", 14) != 0)
		return false;
	snprintf(u->name, sizeof(u->name), "%s", line);
	snprintf(u->encoded, sizeof(u->encoded), "%s", enc);
	return true;
}

static bool read_file(const char *path, dav_user_t **out, size_t *count)
{
	*out = NULL;
	*count = 0;
	FILE *f = fopen(path, "re");
	if (!f)
		return errno == ENOENT;
	char line[512];
	dav_user_t *list = NULL;
	size_t n = 0;
	bool ok = true;
	while (fgets(line, sizeof(line), f)) {
		dav_user_t u;
		if (!parse_line(line, &u))
			continue;
		bool replaced = false;
		for (size_t i = 0; i < n; i++) {
			if (!strcmp(list[i].name, u.name)) {
				list[i] = u; /* the last line for a name wins */
				replaced = true;
			}
		}
		if (replaced)
			continue;
		dav_user_t *grown = realloc(list, (n + 1) * sizeof(*list));
		if (!grown) {
			ok = false;
			break;
		}
		list = grown;
		list[n++] = u;
	}
	fclose(f);
	if (!ok) {
		free(list);
		return false;
	}
	*out = list;
	*count = n;
	return true;
}

/* Reloads if the file changed. Called with the lock held. */
static void refresh(dav_users_t *users)
{
	struct stat st;
	if (stat(users->path, &st) != 0) {
		if (users->loaded && users->count == 0 && users->inode == 0)
			return;
		free(users->list);
		users->list = NULL;
		users->count = 0;
		users->loaded = true;
		users->inode = 0;
		return;
	}
	if (users->loaded && users->inode == st.st_ino && users->size == st.st_size &&
		users->mtime.tv_sec == st.st_mtim.tv_sec && users->mtime.tv_nsec == st.st_mtim.tv_nsec)
		return;
	dav_user_t *list = NULL;
	size_t count = 0;
	if (!read_file(users->path, &list, &count))
		return; /* keep what we had */
	/* a password that did not change keeps its fast path */
	for (size_t i = 0; i < count; i++) {
		for (size_t j = 0; j < users->count; j++) {
			if (!strcmp(list[i].name, users->list[j].name) && !strcmp(list[i].encoded, users->list[j].encoded)) {
				list[i].cached = users->list[j].cached;
				memcpy(list[i].cache, users->list[j].cache, sizeof(list[i].cache));
			}
		}
	}
	free(users->list);
	users->list = list;
	users->count = count;
	users->loaded = true;
	users->mtime = st.st_mtim;
	users->size = st.st_size;
	users->inode = st.st_ino;
}

dav_users_t *dav_users_open(const char *path)
{
	dav_users_t *users = calloc(1, sizeof(*users));
	if (!users)
		return NULL;
	pthread_mutex_init(&users->lock, NULL);
	snprintf(users->path, sizeof(users->path), "%s", path ? path : "");
	if (!random_bytes(users->process_salt, sizeof(users->process_salt))) {
		free(users);
		return NULL;
	}
	pthread_mutex_lock(&users->lock);
	refresh(users);
	pthread_mutex_unlock(&users->lock);
	return users;
}

void dav_users_close(dav_users_t *users)
{
	if (!users)
		return;
	pthread_mutex_destroy(&users->lock);
	if (users->list)
		explicit_bzero(users->list, users->count * sizeof(*users->list));
	free(users->list);
	free(users);
}

size_t dav_users_count(dav_users_t *users)
{
	if (!users)
		return 0;
	pthread_mutex_lock(&users->lock);
	refresh(users);
	size_t n = users->count;
	pthread_mutex_unlock(&users->lock);
	return n;
}

static void fast_digest(const dav_users_t *users, const char *name, const char *password, uint8_t out[32])
{
	rra_sha256_t h;
	rra_sha256_init(&h);
	rra_sha256_update(&h, users->process_salt, sizeof(users->process_salt));
	rra_sha256_update(&h, name, strlen(name) + 1);
	rra_sha256_update(&h, password, strlen(password));
	rra_sha256_final(&h, out);
}

dav_access_t dav_users_check(dav_users_t *users, const char *name, const char *password)
{
	if (!users || !name || !password)
		return DAV_ACCESS_NONE;
	char encoded[DAV_AUTH_ENCODED_MAX];
	uint8_t digest[32];
	bool read_only = false, found = false, fast = false;

	pthread_mutex_lock(&users->lock);
	refresh(users);
	fast_digest(users, name, password, digest);
	for (size_t i = 0; i < users->count; i++) {
		dav_user_t *u = &users->list[i];
		if (strcmp(u->name, name) != 0)
			continue;
		found = true;
		read_only = u->read_only;
		snprintf(encoded, sizeof(encoded), "%s", u->encoded);
		fast = u->cached && equal_ct(u->cache, digest, sizeof(digest));
		break;
	}
	pthread_mutex_unlock(&users->lock);

	if (!found) {
		/* spend the same time as for a real user, so the answer does not reveal which names exist */
		uint8_t sink[32];
		dav_pbkdf2_sha256((const uint8_t *)password, strlen(password), users->process_salt, DAV_AUTH_SALT_SIZE,
			DAV_AUTH_ITERATIONS_DEFAULT, sink, sizeof(sink));
		return DAV_ACCESS_NONE;
	}
	if (!fast) {
		/* the slow check runs without the lock, so one login cannot stall the others */
		if (!dav_password_verify(password, encoded))
			return DAV_ACCESS_NONE;
		pthread_mutex_lock(&users->lock);
		for (size_t i = 0; i < users->count; i++) {
			dav_user_t *u = &users->list[i];
			if (!strcmp(u->name, name) && !strcmp(u->encoded, encoded)) {
				memcpy(u->cache, digest, sizeof(digest));
				u->cached = true;
			}
		}
		pthread_mutex_unlock(&users->lock);
	}
	return read_only ? DAV_ACCESS_READ : DAV_ACCESS_WRITE;
}

/* ---- file maintenance ---- */

static void set_err(char *err, size_t err_size, const char *fmt, const char *a, const char *b)
{
	if (err && err_size)
		snprintf(err, err_size, fmt, a, b);
}

static bool write_file(const char *path, const dav_user_t *list, size_t count, char *err, size_t err_size)
{
	char tmp[600];
	snprintf(tmp, sizeof(tmp), "%s.tmp.%ld", path, (long)getpid());
	int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	if (fd < 0) {
		set_err(err, err_size, "cannot write %s: %s", tmp, strerror(errno));
		return false;
	}
	FILE *f = fdopen(fd, "w");
	if (!f) {
		close(fd);
		unlink(tmp);
		set_err(err, err_size, "cannot write %s: %s", tmp, strerror(errno));
		return false;
	}
	fprintf(f, "# Syncd DAV users. Managed by syncd-dav-passwd; one user per line:\n"
			   "# name:pbkdf2-sha256$iterations$salt$hash[:ro]\n");
	for (size_t i = 0; i < count; i++)
		fprintf(f, "%s:%s%s\n", list[i].name, list[i].encoded, list[i].read_only ? ":ro" : "");
	bool ok = fflush(f) == 0 && fsync(fd) == 0 && fchmod(fd, 0600) == 0;
	if (fclose(f) != 0)
		ok = false;
	if (ok && rename(tmp, path) != 0)
		ok = false;
	if (!ok) {
		set_err(err, err_size, "cannot write %s: %s", path, strerror(errno));
		unlink(tmp);
	}
	return ok;
}

bool dav_users_file_set(const char *path, const char *name, const char *password, int read_only, uint32_t iterations,
	char *err, size_t err_size)
{
	if (!dav_user_name_valid(name)) {
		set_err(err, err_size, "invalid user name '%s' (use letters, digits, '.', '_', '@', '-'; at most 63)%s", name, "");
		return false;
	}
	if (!password || !*password || strlen(password) >= DAV_AUTH_PASSWORD_MAX) {
		set_err(err, err_size, "the password must be 1 to %s characters%s", "255", "");
		return false;
	}
	dav_user_t *list = NULL;
	size_t count = 0;
	if (!read_file(path, &list, &count)) {
		set_err(err, err_size, "cannot read %s: %s", path, strerror(errno));
		return false;
	}
	dav_user_t *target = NULL;
	for (size_t i = 0; i < count; i++)
		if (!strcmp(list[i].name, name))
			target = &list[i];
	if (!target) {
		dav_user_t *grown = realloc(list, (count + 1) * sizeof(*list));
		if (!grown) {
			free(list);
			set_err(err, err_size, "out of memory%s%s", "", "");
			return false;
		}
		list = grown;
		target = &list[count++];
		memset(target, 0, sizeof(*target));
		snprintf(target->name, sizeof(target->name), "%s", name);
	}
	if (read_only >= 0)
		target->read_only = read_only != 0;
	bool ok = dav_password_encode(password, iterations ? iterations : DAV_AUTH_ITERATIONS_DEFAULT, target->encoded);
	if (!ok)
		set_err(err, err_size, "cannot hash the password%s%s", "", "");
	else
		ok = write_file(path, list, count, err, err_size);
	free(list);
	return ok;
}

bool dav_users_file_remove(const char *path, const char *name, char *err, size_t err_size)
{
	dav_user_t *list = NULL;
	size_t count = 0;
	if (!read_file(path, &list, &count)) {
		set_err(err, err_size, "cannot read %s: %s", path, strerror(errno));
		return false;
	}
	size_t kept = 0;
	for (size_t i = 0; i < count; i++)
		if (strcmp(list[i].name, name) != 0)
			list[kept++] = list[i];
	bool ok = kept != count;
	if (!ok)
		set_err(err, err_size, "no such user '%s'%s", name, "");
	else
		ok = write_file(path, list, kept, err, err_size);
	free(list);
	return ok;
}

bool dav_users_file_list(const char *path, void (*cb)(const char *name, bool read_only, void *ctx), void *ctx,
	char *err, size_t err_size)
{
	dav_user_t *list = NULL;
	size_t count = 0;
	if (!read_file(path, &list, &count)) {
		set_err(err, err_size, "cannot read %s: %s", path, strerror(errno));
		return false;
	}
	for (size_t i = 0; i < count; i++)
		cb(list[i].name, list[i].read_only, ctx);
	free(list);
	return true;
}
