/* SPDX-License-Identifier: MIT */
/*
 * test_syncd_cli.c — runs the real `syncd` binary (argv[1]) through its
 * housekeeping commands against:
 *
 *   - a STATEFUL fake device registry speaking the RAPI registry wire protocol
 *     on loopback port 19930 (open / create / close / query / set / enum), so
 *     the partnership commands' real traffic is exercised: verified writes,
 *     read-back, "key not found" on a fresh device;
 *   - a private control socket served by control_server's query thread, with
 *     sessions published by this test.
 *
 * The fake has NO delete opcodes: if a command ever tried to delete a key or
 * value, the fake answers with a protocol failure and the test fails.
 *
 * Green here means the commands, their safety gates and their bookkeeping
 * work against the documented wire shapes — not that a Jornada agrees.
 *
 * SYNCD_CLI_TEST_VERBOSE=1 prints every command with its output.
 */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "../../identity/device_registry.h"
#include "../../identity/session_directory.h"
#include "../../rapi/ops/registry_ops.h"
#include "../../rapi/wire/rapi_buffer.h"
#include "../../syncd/control_server.h"

#include <arpa/inet.h>
#include <assert.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define TEST_PORT 19930
#define LOCKED_PORT 19931 /* the password check of `syncd rapi` */
#define DEVICE "J720"
#define PARTNERS "Software\\Microsoft\\Windows CE Services\\Partners"

/* ------------------------------------------------------------ fake registry */

#define MAX_KEYS 32
#define MAX_VALUES 64
#define MAX_HANDLES 4096

typedef struct {
	char key[200];
	char name[64];
	uint32_t type;
	uint8_t data[256];
	uint32_t len;
} fake_value_t;

static struct {
	pthread_mutex_t lock;
	char keys[MAX_KEYS][200];
	int key_count;
	fake_value_t values[MAX_VALUES];
	int value_count;
	char handles[MAX_HANDLES][200]; /* handle = 0x100 + index */
	int handle_count;
	int unexpected_opcodes;
	int set_count;
	uint32_t missing_value_status; /* what asking for a key or value that is not there answers */
	const char *refuse_key;        /* a key that exists but cannot be opened: same answer */
} g_reg = { .lock = PTHREAD_MUTEX_INITIALIZER, .missing_value_status = RAPI_WIN32_ERROR_FILE_NOT_FOUND };

static int g_listen_fd = -1;
static volatile int g_stop;

static int key_index(const char *path)
{
	for (int i = 0; i < g_reg.key_count; i++)
		if (strcasecmp(g_reg.keys[i], path) == 0)
			return i;
	return -1;
}

/* Adds `path` and every parent. */
static void add_key(const char *path)
{
	char buf[200];
	snprintf(buf, sizeof(buf), "%s", path);
	for (char *p = buf;; p++) {
		if (*p == '\\' || *p == '\0') {
			char saved = *p;
			*p = '\0';
			if (buf[0] && key_index(buf) < 0) {
				assert(g_reg.key_count < MAX_KEYS);
				snprintf(g_reg.keys[g_reg.key_count++], 200, "%s", buf);
			}
			*p = saved;
			if (saved == '\0')
				break;
		}
	}
}

static fake_value_t *find_value(const char *key, const char *name)
{
	for (int i = 0; i < g_reg.value_count; i++)
		if (strcasecmp(g_reg.values[i].key, key) == 0 && strcasecmp(g_reg.values[i].name, name) == 0)
			return &g_reg.values[i];
	return NULL;
}

static void store_value(const char *key, const char *name, uint32_t type, const uint8_t *data, uint32_t len)
{
	fake_value_t *v = find_value(key, name);
	if (!v) {
		assert(g_reg.value_count < MAX_VALUES);
		v = &g_reg.values[g_reg.value_count++];
		snprintf(v->key, sizeof(v->key), "%s", key);
		snprintf(v->name, sizeof(v->name), "%s", name);
	}
	assert(len <= sizeof(v->data));
	v->type = type;
	v->len = len;
	memcpy(v->data, data, len);
}

static void seed_dword(const char *key, const char *name, uint32_t value)
{
	uint8_t le[4] = { (uint8_t)value, (uint8_t)(value >> 8), (uint8_t)(value >> 16), (uint8_t)(value >> 24) };
	pthread_mutex_lock(&g_reg.lock);
	add_key(key);
	store_value(key, name, RAPI_REG_DWORD, le, 4);
	pthread_mutex_unlock(&g_reg.lock);
}

static void seed_string(const char *key, const char *name, const char *ascii)
{
	uint8_t wide[256];
	size_t n = strlen(ascii) + 1;
	for (size_t i = 0; i < n; i++) {
		wide[2 * i] = (uint8_t)ascii[i];
		wide[2 * i + 1] = 0;
	}
	pthread_mutex_lock(&g_reg.lock);
	add_key(key);
	store_value(key, name, RAPI_REG_SZ, wide, (uint32_t)(n * 2));
	pthread_mutex_unlock(&g_reg.lock);
}

static bool get_dword(const char *key, const char *name, uint32_t *out)
{
	pthread_mutex_lock(&g_reg.lock);
	fake_value_t *v = find_value(key, name);
	bool ok = v && v->type == RAPI_REG_DWORD && v->len == 4;
	if (ok)
		*out = (uint32_t)v->data[0] | (uint32_t)v->data[1] << 8 | (uint32_t)v->data[2] << 16 |
			(uint32_t)v->data[3] << 24;
	pthread_mutex_unlock(&g_reg.lock);
	return ok;
}

static bool get_string(const char *key, const char *name, char *out, size_t out_size)
{
	pthread_mutex_lock(&g_reg.lock);
	fake_value_t *v = find_value(key, name);
	bool ok = v && v->type == RAPI_REG_SZ;
	if (ok) {
		size_t w = 0;
		for (uint32_t i = 0; i + 1 < v->len && v->data[i] && w + 1 < out_size; i += 2)
			out[w++] = (char)v->data[i];
		out[w] = '\0';
	}
	pthread_mutex_unlock(&g_reg.lock);
	return ok;
}

/* ---- wire helpers (shapes as in rapi/tests/test_registry_*_ops.c) ---- */

static void put_u32(rapi_buffer_t *b, uint32_t v) { assert(rapi_buffer_write_u32(b, v)); }
static void put_status(rapi_buffer_t *b, uint32_t status) { put_u32(b, status); put_u32(b, status); }
static void put_opt_u32(rapi_buffer_t *b, uint32_t v) { put_u32(b, 1); put_u32(b, 4); put_u32(b, 1); put_u32(b, v); }
static void put_opt_bytes(rapi_buffer_t *b, const void *d, uint32_t n)
{
	put_u32(b, 1); put_u32(b, n); put_u32(b, 1);
	assert(rapi_buffer_write_bytes(b, d, n));
}
static void put_opt_wide(rapi_buffer_t *b, const char *ascii)
{
	uint8_t wide[512];
	size_t n = strlen(ascii) + 1;
	for (size_t i = 0; i < n; i++) {
		wide[2 * i] = (uint8_t)ascii[i];
		wide[2 * i + 1] = 0;
	}
	put_opt_bytes(b, wide, (uint32_t)(n * 2));
}

/* write_string: [1][units incl NUL][utf16], or [0]. */
static bool read_plain_string(rapi_buffer_t *r, char *out, size_t cap)
{
	uint32_t present, units;
	out[0] = '\0';
	assert(rapi_buffer_read_u32(r, &present));
	if (!present)
		return false;
	assert(rapi_buffer_read_u32(r, &units));
	size_t w = 0;
	for (uint32_t i = 0; i < units; i++) {
		uint16_t u;
		assert(rapi_buffer_read_u16(r, &u));
		if (u && w + 1 < cap)
			out[w++] = (char)u;
	}
	out[w] = '\0';
	return true;
}

/* write_optional_string: [1][bytes incl NUL][1][utf16], or [0]. */
static bool read_opt_string(rapi_buffer_t *r, char *out, size_t cap)
{
	uint32_t present, bytes, flag;
	out[0] = '\0';
	assert(rapi_buffer_read_u32(r, &present));
	if (!present)
		return false;
	assert(rapi_buffer_read_u32(r, &bytes) && rapi_buffer_read_u32(r, &flag) && flag == 1);
	size_t w = 0;
	for (uint32_t i = 0; i < bytes / 2; i++) {
		uint16_t u;
		assert(rapi_buffer_read_u16(r, &u));
		if (u && w + 1 < cap)
			out[w++] = (char)u;
	}
	out[w] = '\0';
	return true;
}

/* Resolves a parent handle to its key path; false for a bad handle. */
static bool handle_path(uint32_t handle, char *out, size_t cap)
{
	if (handle == RAPI_HKEY_LOCAL_MACHINE) {
		out[0] = '\0';
		return true;
	}
	if (handle < 0x100 || handle >= 0x100 + (uint32_t)g_reg.handle_count)
		return false;
	snprintf(out, cap, "%s", g_reg.handles[handle - 0x100]);
	return true;
}

static uint32_t new_handle(const char *path)
{
	assert(g_reg.handle_count < MAX_HANDLES);
	snprintf(g_reg.handles[g_reg.handle_count], 200, "%s", path);
	return 0x100 + (uint32_t)g_reg.handle_count++;
}

static void join_path(const char *parent, const char *sub, char *out, size_t cap)
{
	if (parent[0] && sub[0])
		snprintf(out, cap, "%s\\%s", parent, sub);
	else
		snprintf(out, cap, "%s%s", parent, sub);
}

/* Returns false to answer with a protocol-level failure. */
static bool handle_request(uint32_t opcode, rapi_buffer_t *req, rapi_buffer_t *reply)
{
	char parent[200], sub[200], path[420], name[64];
	uint32_t handle = 0, index = 0;

	switch (opcode) {
	case RAPI_OP_REG_OPEN_KEY:
	case RAPI_OP_REG_CREATE_KEY:
		assert(rapi_buffer_read_u32(req, &handle));
		read_plain_string(req, sub, sizeof(sub));
		if (!handle_path(handle, parent, sizeof(parent))) {
			put_status(reply, 6); /* ERROR_INVALID_HANDLE */
			return true;
		}
		join_path(parent, sub, path, sizeof(path));
		if (opcode == RAPI_OP_REG_OPEN_KEY) {
			if (path[0] && (key_index(path) < 0 || (g_reg.refuse_key && strcmp(path, g_reg.refuse_key) == 0))) {
				put_status(reply, g_reg.missing_value_status);
				return true;
			}
			put_status(reply, 0);
			put_u32(reply, new_handle(path));
		} else {
			bool existed = key_index(path) >= 0;
			add_key(path);
			put_status(reply, 0);
			put_u32(reply, new_handle(path));
			put_u32(reply, existed ? RAPI_REG_OPENED_EXISTING_KEY : RAPI_REG_CREATED_NEW_KEY);
		}
		return true;

	case RAPI_OP_REG_CLOSE_KEY:
		put_status(reply, 0);
		return true;

	case RAPI_OP_REG_SET_VALUE: {
		uint32_t type, present, size = 0, flag;
		uint8_t data[256];
		assert(rapi_buffer_read_u32(req, &handle));
		read_opt_string(req, name, sizeof(name));
		assert(rapi_buffer_read_u32(req, &type) && rapi_buffer_read_u32(req, &present));
		if (present) {
			assert(rapi_buffer_read_u32(req, &size) && rapi_buffer_read_u32(req, &flag));
			assert(size <= sizeof(data) && rapi_buffer_read_bytes(req, data, size));
		}
		if (!handle_path(handle, path, sizeof(path))) {
			put_status(reply, 6);
			return true;
		}
		store_value(path, name, type, data, size);
		g_reg.set_count++;
		put_status(reply, 0);
		return true;
	}

	case RAPI_OP_REG_QUERY_VALUE: {
		assert(rapi_buffer_read_u32(req, &handle));
		read_opt_string(req, name, sizeof(name));
		fake_value_t *v = handle_path(handle, path, sizeof(path)) ? find_value(path, name) : NULL;
		if (!v) {
			put_status(reply, g_reg.missing_value_status);
			return true;
		}
		put_status(reply, 0);
		put_opt_u32(reply, v->type);
		put_opt_bytes(reply, v->data, v->len);
		put_opt_u32(reply, v->len);
		return true;
	}

	case RAPI_OP_REG_ENUM_VALUE: {
		assert(rapi_buffer_read_u32(req, &handle) && rapi_buffer_read_u32(req, &index));
		if (!handle_path(handle, path, sizeof(path))) {
			put_status(reply, 6);
			return true;
		}
		uint32_t seen = 0;
		for (int i = 0; i < g_reg.value_count; i++) {
			fake_value_t *v = &g_reg.values[i];
			if (strcasecmp(v->key, path) != 0 || seen++ != index)
				continue;
			put_status(reply, 0);
			put_opt_wide(reply, v->name);
			put_opt_u32(reply, (uint32_t)strlen(v->name));
			put_opt_u32(reply, v->type);
			put_opt_bytes(reply, v->data, v->len);
			put_opt_u32(reply, v->len);
			return true;
		}
		put_status(reply, RAPI_WIN32_ERROR_NO_MORE_ITEMS);
		return true;
	}

	case RAPI_OP_REG_ENUM_KEY: {
		assert(rapi_buffer_read_u32(req, &handle) && rapi_buffer_read_u32(req, &index));
		if (!handle_path(handle, path, sizeof(path))) {
			put_status(reply, 6);
			return true;
		}
		size_t plen = strlen(path);
		uint32_t seen = 0;
		for (int i = 0; i < g_reg.key_count; i++) {
			const char *k = g_reg.keys[i];
			const char *leaf;
			if (plen == 0)
				leaf = k;
			else if (strncasecmp(k, path, plen) == 0 && k[plen] == '\\')
				leaf = k + plen + 1;
			else
				continue;
			if (strchr(leaf, '\\') || seen++ != index)
				continue; /* not a direct child, or not the one asked for */
			static const uint8_t filetime[8] = { 0 };
			put_status(reply, 0);
			put_opt_wide(reply, leaf);
			put_opt_u32(reply, (uint32_t)strlen(leaf));
			put_u32(reply, 0);
			put_u32(reply, 0);
			put_opt_bytes(reply, filetime, 8);
			return true;
		}
		put_status(reply, RAPI_WIN32_ERROR_NO_MORE_ITEMS);
		return true;
	}
	}
	g_reg.unexpected_opcodes++; /* notably RAPI_OP_REG_DELETE_KEY / _DELETE_VALUE */
	fprintf(stderr, "fake device: unexpected opcode 0x%02x\n", opcode);
	return false;
}

static void *device_main(void *arg)
{
	(void)arg;
	rapi_buffer_t *req = rapi_buffer_new();
	rapi_buffer_t *reply = rapi_buffer_new();
	while (!g_stop) {
		struct pollfd pfd = { .fd = g_listen_fd, .events = POLLIN };
		if (poll(&pfd, 1, 200) <= 0)
			continue;
		int fd = accept(g_listen_fd, NULL, NULL);
		if (fd < 0)
			continue;
		while (rapi_buffer_recv(fd, req, 5)) {
			uint32_t opcode = 0;
			assert(rapi_buffer_read_u32(req, &opcode));
			rapi_buffer_clear(reply);
			put_u32(reply, 0);
			pthread_mutex_lock(&g_reg.lock);
			bool ok = handle_request(opcode, req, reply);
			pthread_mutex_unlock(&g_reg.lock);
			if (!ok) {
				rapi_buffer_clear(reply);
				put_u32(reply, 1);
				put_u32(reply, 0x80004005u);
			}
			assert(rapi_buffer_send(fd, reply));
		}
		close(fd);
	}
	rapi_buffer_free(req);
	rapi_buffer_free(reply);
	return NULL;
}

/* ------------------------------------------------------------ running syncd */

static char g_dir[128], g_socket[200], g_conf[200], g_profiles[200];
static const char *g_syncd;
static char g_out[16384];

/* Runs `syncd <args>` with the test's socket/registry/config; returns its exit code. */
static int run_env(const char *env, const char *args)
{
	char cmd[1200];
	snprintf(cmd, sizeof(cmd), "%s '%s' %s --control-socket '%s' --config '%s' --rapi-port %d 2>&1",
		env ? env : "", g_syncd, args, g_socket, g_conf, TEST_PORT);
	FILE *p = popen(cmd, "r");
	assert(p);
	size_t len = fread(g_out, 1, sizeof(g_out) - 1, p);
	g_out[len] = '\0';
	int status = pclose(p);
	assert(WIFEXITED(status));
	if (getenv("SYNCD_CLI_TEST_VERBOSE")) /* see what a user would see */
		printf("$ %ssyncd %s    [exit %d]\n%s\n", env ? env : "", args, WEXITSTATUS(status), g_out);
	return WEXITSTATUS(status);
}

static int run(const char *args) { return run_env(NULL, args); }

static void expect(int rc, int want_rc, const char *needle, const char *what)
{
	if (rc != want_rc || (needle && !strstr(g_out, needle))) {
		fprintf(stderr, "FAILED: %s\n  exit code %d (wanted %d)%s%s%s\n--- output ---\n%s--------------\n", what, rc,
			want_rc, needle ? ", output must contain \"" : "", needle ? needle : "", needle ? "\"" : "", g_out);
		exit(1);
	}
}

static void expect_absent(const char *needle, const char *what)
{
	if (strstr(g_out, needle)) {
		fprintf(stderr, "FAILED: %s\n  output must NOT contain \"%s\"\n--- output ---\n%s--------------\n", what,
			needle, g_out);
		exit(1);
	}
}

static void write_file(const char *path, const char *text)
{
	FILE *f = fopen(path, "w");
	assert(f);
	fputs(text, f);
	fclose(f);
}

static void publish(const char *id, const char *name, session_state_t state)
{
	device_profile_t p;
	memset(&p, 0, sizeof(p));
	snprintf(p.name, sizeof(p.name), "%s", name);
	snprintf(p.model_name, sizeof(p.model_name), "HP Jornada 720");
	snprintf(p.pseudo_guid, sizeof(p.pseudo_guid), "{0000-test}");
	assert(session_directory_publish_profile(id, &p, "127.0.0.2", "127.0.0.1", 0, state));
}

/* ------------------------------------------------------------ the tests */

static void test_no_daemon(void)
{
	char args[400];
	snprintf(args, sizeof(args), "status --profile-dir '%s'", g_profiles);
	expect(run(args), 0, "not running", "status with nothing listening");
	snprintf(args, sizeof(args), "partnership list --profile-dir '%s'", g_profiles);
	expect(run(args), 1, "syncd is not running", "a device command with nothing listening");
	expect(run("help"), 0, "partnership create", "help");
	expect(run("bogus"), 2, "unknown command", "unknown command");
	expect(run("partnership"), 2, "unknown command", "group without a verb");
	expect(run("partnership list --no-such-flag"), 2, "unknown option", "unknown option");
	printf("ok: behaviour with no syncd running, usage errors\n");
}

static void test_status_and_devices(void)
{
	expect(run("status"), 0, "no device connected", "status with no sessions");
	expect(run("partnership list"), 1, "no device is connected", "device command with no sessions");

	publish("/dev/ttyUSB0", DEVICE, SESSION_STATE_READY);
	device_profile_t p;
	memset(&p, 0, sizeof(p));
	snprintf(p.name, sizeof(p.name), DEVICE);
	snprintf(p.model_name, sizeof(p.model_name), "HP Jornada 720");
	snprintf(p.pseudo_guid, sizeof(p.pseudo_guid), "{0000-test}");
	snprintf(p.last_remote_ip, sizeof(p.last_remote_ip), "127.0.0.1");
	p.os_major = 3;
	p.last_seen = time(NULL);
	assert(device_registry_upsert(g_profiles, &p) == DEVICE_REGISTRY_NEW);

	expect(run("status"), 0, "device:    " DEVICE " (HP Jornada 720)", "status shows the session");
	expect(run("status"), 0, "state:     ready", "status shows it ready");
	expect(run("status"), 0, "files=on contacts=off", "status shows the global stream switches");
	expect(run("devices"), 0, DEVICE, "devices lists the profile");
	expect(run("devices"), 0, "yes", "devices marks it connected");
	expect(run("password status"), 0, "cached password: no", "password status");
	expect(run("password provide"), 1, "no session is waiting", "provide with nobody waiting");
	printf("ok: status, devices\n");
}

/*
 * What the Jornada 720 did on 2026-12-18: one ActiveSync partnership in P1,
 * a P2 key with nothing in it, and status 87 (ERROR_INVALID_PARAMETER) rather
 * than 2 for a value that is not there. That used to fail the whole read.
 */
static void test_missing_value_reported_as_87(void)
{
	static const uint8_t id[4] = { 0x4c, 0x05, 0x04, 0x7a }, one[4] = { 1, 0, 0, 0 };
	static const uint8_t name[] = { 'D', 0, 'E', 0, 'S', 0, 'K', 0, 0, 0 };

	pthread_mutex_lock(&g_reg.lock);
	int keys_before = g_reg.key_count, values_before = g_reg.value_count;
	add_key(PARTNERS "\\P1");
	add_key(PARTNERS "\\P2");
	store_value(PARTNERS, "PCur", RAPI_REG_DWORD, one, 4);
	store_value(PARTNERS "\\P1", "PId", RAPI_REG_DWORD, id, 4);
	store_value(PARTNERS "\\P1", "PName", RAPI_REG_SZ, name, sizeof(name));
	g_reg.missing_value_status = 87;
	pthread_mutex_unlock(&g_reg.lock);

	expect(run("partnership show --raw"), 0, "0x7a04054c  \"DESK\"", "P1 is read when P2 answers 87");
	expect(run("partnership show --raw"), 0, "slot 2    empty", "empty P2 that answers 87 is an empty slot");
	expect(run("partnership show"), 0, "answered status 87 for 2 value(s)", "the 87 answers are reported, not hidden");
	expect(run("partnership list"), 0, "current:  slot 1", "list with 87 answers");
	expect_absent("status 87", "list stays terse");
	expect(run("sync status"), 0, "partnership: none with this host (syncd partnership create)", "sync status verdict");
	expect_absent("cannot read", "sync status reads the table with 87 answers");
	assert(g_reg.set_count == 0); /* reading never wrote */

	/* Back to a device that has never had a partnership, for the next test. */
	pthread_mutex_lock(&g_reg.lock);
	g_reg.key_count = keys_before; /* both tables only ever append */
	g_reg.value_count = values_before;
	g_reg.missing_value_status = RAPI_WIN32_ERROR_FILE_NOT_FOUND;
	pthread_mutex_unlock(&g_reg.lock);
}

/*
 * The Jornada 720 also answers 87 for opening a key that is not there. With no
 * partnership keys at all (a device after a hard reset) both slots are empty;
 * a key that is listed but answers 87 must stay an error.
 */
static void test_missing_key_reported_as_87(void)
{
	static const uint8_t id[4] = { 0x4c, 0x05, 0x04, 0x7a };

	pthread_mutex_lock(&g_reg.lock);
	int keys_before = g_reg.key_count, values_before = g_reg.value_count;
	assert(key_index(PARTNERS) < 0);
	g_reg.missing_value_status = 87;
	pthread_mutex_unlock(&g_reg.lock);

	expect(run("partnership show"), 0, "slot 1    empty", "no keys: slot 1 is empty");
	expect(run("partnership show"), 0, "slot 2    empty", "no keys: slot 2 is empty");
	assert(g_reg.set_count == 0);

	pthread_mutex_lock(&g_reg.lock);
	add_key(PARTNERS "\\P1");
	store_value(PARTNERS "\\P1", "PId", RAPI_REG_DWORD, id, 4);
	g_reg.refuse_key = PARTNERS "\\P1";
	pthread_mutex_unlock(&g_reg.lock);
	int rc = run("partnership show");
	assert(rc != 0);
	rc = run("partnership create --yes");
	assert(rc != 0);
	assert(g_reg.set_count == 0); /* an occupied slot was not taken for empty */

	pthread_mutex_lock(&g_reg.lock);
	g_reg.refuse_key = NULL;
	g_reg.key_count = keys_before;
	g_reg.value_count = values_before;
	pthread_mutex_unlock(&g_reg.lock);
	printf("ok: missing keys answered with 87\n");
}

static void test_partnership_lifecycle(void)
{
	char name[64], sidecar[300], text[2048];
	uint32_t id = 0, cur = 0, id2 = 0;

	/* A device that has never had a partnership: the Partners key does not exist. */
	expect(run("partnership list"), 0, "PCur is missing", "list on a fresh device");
	expect(run("partnership list"), 0, "slot 2    empty  (never used)", "fresh device slots");
	expect(run("partnership use 1"), 1, "that slot is empty", "use on an empty slot");
	expect(run("partnership delete 1 --yes"), 0, "already empty", "delete on an empty slot");
	assert(g_reg.set_count == 0); /* nothing above wrote to the device */

	expect(run("partnership create --streams files,bogus"), 2, "unknown stream", "bad --streams is caught first");
	expect(run("partnership create --slot 3"), 2, "--slot must be 1 or 2", "bad --slot");
	assert(g_reg.set_count == 0);

	setenv("SUDO_UID", "65534", 1); /* as `sudo` leaves it: the person, not root */
	expect(run("partnership create --name pi5 --streams files,calendar"), 0, "partnership created",
		"create on a fresh device");
	assert(get_dword(PARTNERS "\\P1", "PId", &id) && id != 0 && id <= 0x7fffffffu);
	assert(get_string(PARTNERS "\\P1", "PName", name, sizeof(name)) && strcmp(name, "pi5") == 0);
	assert(get_dword(PARTNERS, "PCur", &cur) && cur == 1);
	assert(g_reg.set_count == 3);

	/* Host record + stream preferences landed in the sidecar. */
	device_registry_sidecar_path(g_profiles, DEVICE, ".sync", sidecar, sizeof(sidecar));
	FILE *f = fopen(sidecar, "r");
	assert(f);
	size_t n = fread(text, 1, sizeof(text) - 1, f);
	text[n] = '\0';
	fclose(f);
	char want[64];
	snprintf(want, sizeof(want), "partner.%08x=1|", id);
	assert(strstr(text, want) && strstr(text, "|pi5\n"));
	snprintf(want, sizeof(want), "partner_user.%08x=nobody\n", id);
	assert(strstr(text, want)); /* whose files folder it is */
	unsetenv("SUDO_UID");
	assert(strstr(text, "stream.files=on") && strstr(text, "stream.calendar=on"));
	assert(strstr(text, "stream.contacts=off") && strstr(text, "stream.tasks=off"));

	expect(run("partnership list"), 0, "\"pi5\"  (this host)", "list recognises our partnership");
	expect(run("partnership list"), 0, "current:  slot 1", "list shows the current slot");
	expect(run("partnership show"), 0, "created by this host", "show has the host record");
	expect(run("partnership show --raw"), 0, "[P1]", "raw dump lists the P1 key");
	expect(run("partnership show --raw"), 0, "PName = \"pi5\"", "raw dump lists its values");

	/* Creating again is a no-op that says so. */
	expect(run("partnership create"), 0, "already has a partnership", "create is idempotent");
	assert(g_reg.set_count == 3);

	/* Another computer (a Windows PC with ActiveSync) owns slot 2 and is current. */
	seed_dword(PARTNERS "\\P2", "PId", 0x0badcafe);
	seed_string(PARTNERS "\\P2", "PName", "WINPC");
	seed_dword(PARTNERS, "PCur", 2);
	expect(run("partnership list"), 0, "\"WINPC\"  (another computer)", "list shows the other computer");
	expect(run("sync status"), 0, "NOT current", "sync status notices we are not current");
	expect(run("partnership create"), 0, "made slot 1 the current partner", "create re-selects our slot");
	assert(get_dword(PARTNERS, "PCur", &cur) && cur == 1);
	expect(run("sync status"), 0, "this host is the current partner", "sync status after re-select");
	expect(run("partnership use 2"), 0, "slot 2 is now the current partner", "use");
	assert(get_dword(PARTNERS, "PCur", &cur) && cur == 2);

	/* Both slots taken: a third partnership is refused, nothing overwritten. */
	int sets = g_reg.set_count;
	unlink(sidecar); /* pretend this host has no record: now both slots are foreign */
	expect(run("partnership create --name pi5"), 1, "both partnership slots are in use", "no free slot");
	expect(run("partnership create --name pi5 --slot 2"), 1, "already holds a partnership", "explicit slot in use");
	assert(g_reg.set_count == sets);
	assert(get_string(PARTNERS "\\P2", "PName", name, sizeof(name)) && strcmp(name, "WINPC") == 0);
	expect(run("partnership list"), 0, "\"pi5\"  (another computer)", "without a host record it is not ours");

	/* Deleting needs --yes, and says what it would do. */
	expect(run("partnership delete 2"), 2, "would empty slot 2: 0x0badcafe \"WINPC\" (another computer)  <- the CURRENT",
		"delete without --yes is a dry run");
	expect(run("partnership clean"), 2, "Re-run with --yes", "clean without --yes is a dry run");
	assert(g_reg.set_count == sets);
	expect(run("partnership delete"), 2, "usage:", "delete without a slot");
	expect(run("partnership delete 7 --yes"), 2, "usage:", "delete with a bad slot");

	expect(run("partnership delete 2 --yes"), 0, "slot 2 emptied (was 0x0badcafe \"WINPC\")", "delete with --yes");
	assert(get_dword(PARTNERS "\\P2", "PId", &id2) && id2 == 0);
	assert(get_string(PARTNERS "\\P2", "PName", name, sizeof(name)) && name[0] == '\0');
	assert(get_dword(PARTNERS "\\P1", "PId", &id2) && id2 == id); /* the other slot is untouched */
	expect(run("partnership list"), 0, "slot 2 *  empty", "the emptied slot reads as empty");

	/* A new partnership goes into the freed slot, then clean empties everything. */
	expect(run("partnership create --name pi5"), 0, "slot 2, id 0x", "create reuses the freed slot");
	expect(run("partnership clean --yes"), 0, "slot 1 emptied", "clean empties slot 1");
	assert(get_dword(PARTNERS "\\P1", "PId", &id2) && id2 == 0);
	assert(get_dword(PARTNERS "\\P2", "PId", &id2) && id2 == 0);
	expect(run("partnership list"), 0, "slot 1    empty", "all empty after clean");
	expect(run("sync status"), 0, "none with this host (syncd partnership create)", "sync status with none");

	/* Host records for partnerships the device no longer has. */
	f = fopen(sidecar, "a");
	assert(f);
	fputs("partner.00c0ffee=1|1700000000|old-host\n", f);
	fclose(f);
	expect(run("partnership show"), 0, "1 record(s) for partnerships the device no longer has", "show flags stale records");
	expect(run("partnership prune"), 0, "forgetting host record 0x00c0ffee", "prune");
	expect(run("partnership prune"), 0, "nothing to prune", "prune is idempotent");

	assert(g_reg.unexpected_opcodes == 0); /* in particular: no registry delete was ever sent */
	printf("ok: partnership lifecycle (create / use / delete / clean / prune), no delete opcode sent\n");
}

static void test_streams(void)
{
	char sidecar[300];
	device_registry_sidecar_path(g_profiles, DEVICE, ".sync", sidecar, sizeof(sidecar));
	unlink(sidecar);

	/* g_conf has contacts = false. */
	expect(run("sync streams"), 0, "streams for '" DEVICE "'", "streams picks the connected device");
	expect(run("sync enable contacts"), 0, "global configuration has it off, and that wins", "global wins");
	expect(run("sync streams"), 0, "global wins over the device preference", "streams explains why");
	expect(run("sync disable Task " DEVICE), 0, "tasks for '" DEVICE "': device preference off; effective off",
		"disable by RRA type name");
	expect(run("sync enable files"), 0, "effective ON (on: enabled for this device)", "enable");
	expect(run("sync default files"), 0, "effective ON (on: global default)", "back to default");
	expect(run("sync enable inbox"), 2, "usage:", "unknown stream");
	expect(run("sync enable files NoSuchDevice"), 1, "unknown device", "unknown device");

	expect(run("sync types"), 0, "Appointment", "types lists the device's object types");
	expect(run("sync types"), 0, "contacts (off)", "types maps them to streams");
	expect(run("sync types"), 0, "not handled by syncd", "types flags the ones syncd does not handle");
	expect(run("sync status"), 0, "\\My Documents\\Synchronized Files", "sync status shows the file folder");

	char args[400];
	snprintf(args, sizeof(args), "sync streams --config '%s/missing.conf'", g_dir);
	/* run() appends its own --config last, which wins; build this one by hand. */
	char cmd[900];
	snprintf(cmd, sizeof(cmd), "'%s' sync streams --control-socket '%s' --config '%s/missing.conf' 2>&1", g_syncd,
		g_socket, g_dir);
	FILE *p = popen(cmd, "r");
	size_t len = fread(g_out, 1, sizeof(g_out) - 1, p);
	g_out[len] = '\0';
	int rc = WEXITSTATUS(pclose(p));
	expect(rc, 1, "does not exist", "a named but missing config file is an error");
	printf("ok: stream toggles (global configuration wins)\n");
}

static volatile int g_unlock_stop;

/* Stands in for the session thread of a locked device: accepts "hunter2". */
static void *unlocker_main(void *arg)
{
	const char *id = arg;
	while (!g_unlock_stop) {
		char pw[SESSION_PASSWORD_MAX];
		if (!session_directory_take_password(id, pw, sizeof(pw))) {
			usleep(20 * 1000);
			continue;
		}
		bool good = strcmp(pw, "hunter2") == 0;
		if (good)
			publish(id, "Locked", SESSION_STATE_READY);
		session_directory_password_verdict(id, good ? SESSION_PW_ACCEPTED : SESSION_PW_REJECTED);
	}
	return NULL;
}

static void test_password_and_forget(void)
{
	publish("/dev/ttyUSB1", "Locked", SESSION_STATE_NEED_PASSWORD);
	pthread_t unlocker;
	assert(pthread_create(&unlocker, NULL, unlocker_main, "/dev/ttyUSB1") == 0);

	expect(run("status"), 0, "LOCKED, waiting for a password", "status shows the locked session");
	expect(run("partnership list Locked"), 1, "syncd password provide \"Locked\"", "locked device: told what to do");
	expect(run("partnership list"), 0, DEVICE, "the only READY device is still picked");

	expect(run_env("SYNCD_PASSWORD=nope", "password provide"), 1, "rejected by the device", "wrong password");
	expect_absent("nope", "the password is never echoed");
	expect(run_env("SYNCD_PASSWORD=hunter2", "password provide Locked"), 0, "password accepted",
		"right password");
	expect(run("status"), 0, "state:     ready", "unlocked");
	expect(run("partnership list"), 1, "several devices are connected", "two READY devices: must name one");
	expect(run("partnership list " DEVICE), 0, "device:   " DEVICE, "named device");
	expect(run("partnership list /dev/ttyUSB0"), 0, "device:   " DEVICE, "device named by session id");

	g_unlock_stop = 1;
	pthread_join(unlocker, NULL);
	session_directory_remove("/dev/ttyUSB1");

	/* device forget: refuses while connected, needs --yes, host-only. */
	expect(run("device forget"), 2, "usage:", "forget without a name");
	expect(run("device forget " DEVICE " --yes"), 1, "is connected right now", "forget refuses a connected device");
	session_directory_remove("/dev/ttyUSB0");
	expect(run("device forget " DEVICE), 2, "Re-run with --yes", "forget without --yes is a dry run");
	char profile[300], sidecar[300];
	device_registry_sidecar_path(g_profiles, DEVICE, ".profile", profile, sizeof(profile));
	device_registry_sidecar_path(g_profiles, DEVICE, ".sync", sidecar, sizeof(sidecar));
	assert(access(profile, F_OK) == 0 && access(sidecar, F_OK) == 0);

	/* Cached password housekeeping on the (now offline) profile. */
	device_profile_t p;
	assert(device_registry_load(g_profiles, DEVICE, &p));
	snprintf(p.cached_password, sizeof(p.cached_password), "secret");
	assert(device_registry_upsert(g_profiles, &p) == DEVICE_REGISTRY_UPDATED);
	expect(run("password status"), 0, "cached password: yes", "password status sees the cache");
	expect_absent("secret", "password status never prints the password");
	expect(run("devices"), 0, "cached", "devices shows that one is cached");
	expect_absent("secret", "devices never prints the password");
	expect(run("password forget " DEVICE), 0, "cleared", "password forget");
	assert(device_registry_load(g_profiles, DEVICE, &p) && p.cached_password[0] == '\0');

	expect(run("sync streams " DEVICE), 0, "streams for '" DEVICE "'", "host-side commands work offline");
	expect(run("sync status " DEVICE), 0, "is not connected", "sync status offline");

	expect(run("device forget " DEVICE " --yes"), 0, "forgot '" DEVICE "'", "forget with --yes");
	assert(access(profile, F_OK) != 0 && access(sidecar, F_OK) != 0);
	expect(run("devices"), 0, "no devices known yet", "registry is empty again");
	printf("ok: password provide over the control socket, password forget, device forget\n");
}

static void test_direct_ip(void)
{
	/* No session at all: --ip talks to the device directly. */
	expect(run("partnership list --ip 127.0.0.1 " DEVICE), 0, "device:   " DEVICE " (127.0.0.1)", "--ip with a name");
	expect(run("partnership list --ip 127.0.0.1"), 0, "device name unknown", "--ip without a name still reads");
	/* Port 1 on loopback: nothing listens. */
	char cmd[700];
	snprintf(cmd, sizeof(cmd), "'%s' partnership list --ip 127.0.0.1 --rapi-port 1 --control-socket '%s' 2>&1",
		g_syncd, g_socket);
	FILE *p = popen(cmd, "r");
	size_t len = fread(g_out, 1, sizeof(g_out) - 1, p);
	g_out[len] = '\0';
	int rc = WEXITSTATUS(pclose(p));
	expect(rc, 1, "RAPI service is not answering", "unreachable device");
	printf("ok: direct --ip mode\n");
}

/* Runs `syncd rapi <ours> <words>` (options for syncd come before the command word). */
static int run_rapi(const char *ours, int port, const char *words)
{
	char cmd[1200];
	snprintf(cmd, sizeof(cmd), "'%s' rapi --control-socket '%s' --profile-dir '%s' --rapi-port %d %s %s 2>&1",
		g_syncd, g_socket, g_profiles, port, ours, words);
	FILE *p = popen(cmd, "r");
	assert(p);
	size_t len = fread(g_out, 1, sizeof(g_out) - 1, p);
	g_out[len] = '\0';
	int status = pclose(p);
	assert(WIFEXITED(status));
	return WEXITSTATUS(status);
}

/* One connection of a locked device: keeps the password bytes it was sent, refuses them. */
static uint8_t g_pw_wire[64];
static size_t g_pw_len;
static void *locked_main(void *arg)
{
	int fd = accept(*(int *)arg, NULL, NULL);
	assert(fd >= 0);
	uint8_t len[2];
	assert(recv(fd, len, 2, MSG_WAITALL) == 2);
	g_pw_len = (size_t)(len[0] | len[1] << 8);
	assert(g_pw_len <= sizeof(g_pw_wire));
	assert(recv(fd, g_pw_wire, g_pw_len, MSG_WAITALL) == (ssize_t)g_pw_len);
	uint8_t refused = 0;
	assert(send(fd, &refused, 1, 0) == 1);
	close(fd);
	return NULL;
}

/* `syncd rapi`: device selection, the password handoff, and the words reaching the tool. */
static void test_rapi(void)
{
	publish("/dev/ttyUSB0", DEVICE, SESSION_STATE_READY);
	expect(run_rapi("", TEST_PORT, "registry get HKLM 'Software\\Microsoft\\Windows CE Services' FileSyncPath"), 0,
		"Synchronized Files", "rapi registry get finds the only device itself");
	expect(run_rapi("--device " DEVICE, TEST_PORT,
		"reg get HKLM 'Windows CE Services\\Synchronization\\Objects\\File' Store"), 0, "filesync.dll",
		"rapi reg get, device named");
	expect(run_rapi("--device other", TEST_PORT, "registry ls HKLM"), 1, "is not connected", "unknown device");
	expect(run_rapi("", TEST_PORT, "nonsense"), 2, "unknown command: syncd rapi nonsense", "unknown family");
	expect(run_rapi("--yes", TEST_PORT, "version"), 2, "unexpected option '--yes'", "foreign option");
	expect(run_rapi("", TEST_PORT, "help"), 0, "syncd rapi [options]", "rapi help");
	expect(run_rapi("", TEST_PORT, "registry"), 2, "leave <device_ip> out", "missing words");
	expect(run_rapi("", TEST_PORT, "files rm '\\x'"), 2, "--allow-write", "the tools' own safety gates still hold");

	/* The cached password goes to the device, never to the output. */
	device_profile_t p;
	memset(&p, 0, sizeof(p));
	snprintf(p.name, sizeof(p.name), DEVICE);
	snprintf(p.cached_password, sizeof(p.cached_password), "hunter2");
	(void)device_registry_upsert(g_profiles, &p);
	assert(session_directory_publish_profile("/dev/ttyUSB0", &p, "127.0.0.2", "127.0.0.1", 0x5a, SESSION_STATE_READY));
	int lfd = socket(AF_INET, SOCK_STREAM, 0), one = 1;
	setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(LOCKED_PORT),
		.sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	assert(bind(lfd, (struct sockaddr *)&a, sizeof(a)) == 0 && listen(lfd, 1) == 0);
	pthread_t locked;
	assert(pthread_create(&locked, NULL, locked_main, &lfd) == 0);
	expect(run_rapi("", LOCKED_PORT, "version"), 1, "password rejected", "refused password");
	expect_absent("hunter2", "the password is never shown");
	pthread_join(locked, NULL);
	assert(g_pw_len == 2 * sizeof("hunter2"));
	for (size_t i = 0; i < sizeof("hunter2"); i++) /* UTF-16LE, XORed with the session's key */
		assert((g_pw_wire[2 * i] ^ 0x5a) == "hunter2"[i] && (g_pw_wire[2 * i + 1] ^ 0x5a) == 0);
	close(lfd);
	printf("ok: syncd rapi\n");
}

int main(int argc, char **argv)
{
	if (argc < 2) {
		fprintf(stderr, "usage: %s /path/to/syncd\n", argv[0]);
		return 2;
	}
	g_syncd = argv[1];

	snprintf(g_dir, sizeof(g_dir), "/tmp/test_syncd_cli.XXXXXX");
	assert(mkdtemp(g_dir));
	snprintf(g_socket, sizeof(g_socket), "%s/control.sock", g_dir);
	snprintf(g_conf, sizeof(g_conf), "%s/syncd.conf", g_dir);
	snprintf(g_profiles, sizeof(g_profiles), "%s/devices", g_dir);
	assert(mkdir(g_profiles, 0700) == 0);
	write_file(g_conf, "[network]\nenabled = true\n[services]\nrra_enabled = true\n"
		"[services.sync]\nautomatic = false\ncontacts = false\n");

	/* What a real Jornada 720 ROM registers (default.fdf) — enough for `sync types`. */
	seed_string("Windows CE Services\\Synchronization\\Objects\\File", "Store", "filesync.dll");
	seed_string("Windows CE Services\\Synchronization\\Objects\\File", "Display Name", "Files");
	seed_string("Windows CE Services\\Synchronization\\Objects\\Contact", "Store", "pimstore.dll");
	seed_string("Windows CE Services\\Synchronization\\Objects\\Appointment", "Store", "pimstore.dll");
	seed_string("Windows CE Services\\Synchronization\\Objects\\Inbox", "Store", "msgstore.dll");
	seed_string("Software\\Microsoft\\Windows CE Services", "FileSyncPath", "\\My Documents\\Synchronized Files");

	g_listen_fd = socket(AF_INET, SOCK_STREAM, 0);
	assert(g_listen_fd >= 0);
	int one = 1;
	setsockopt(g_listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	struct sockaddr_in a;
	memset(&a, 0, sizeof(a));
	a.sin_family = AF_INET;
	a.sin_port = htons(TEST_PORT);
	inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
	assert(bind(g_listen_fd, (struct sockaddr *)&a, sizeof(a)) == 0);
	assert(listen(g_listen_fd, 4) == 0);
	pthread_t device;
	assert(pthread_create(&device, NULL, device_main, NULL) == 0);

	test_no_daemon();

	assert(control_server_start_query_thread(g_socket, g_profiles));
	test_status_and_devices();
	test_missing_value_reported_as_87();
	test_missing_key_reported_as_87();
	g_reg.missing_value_status = 87; /* the whole life of a partnership, as on the Jornada */
	test_partnership_lifecycle();
	g_reg.missing_value_status = RAPI_WIN32_ERROR_FILE_NOT_FOUND;
	test_streams();
	test_password_and_forget();
	test_direct_ip();
	test_rapi();
	control_server_stop_query_thread();

	g_stop = 1;
	pthread_join(device, NULL);
	close(g_listen_fd);
	assert(g_reg.unexpected_opcodes == 0);

	char cmd[300];
	snprintf(cmd, sizeof(cmd), "rm -rf '%s'", g_dir);
	assert(system(cmd) == 0);
	printf("all syncd CLI tests passed\n");
	return 0;
}
