/* SPDX-License-Identifier: MIT */
/*
 * The device side of the public API end to end: a real API runtime and socket,
 * the job manager, sessions, and every device.* and partnership.* method
 * against the stateful fake device in fake_rapi_device.h (port 19950). The
 * typed client library makes most of the calls. No real device is involved.
 */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "fake_rapi_device.h"

#include "../../api/api_runtime.h"
#include "../../client/syncd_client.h"
#include "../../identity/device_registry.h"
#include "../../identity/session_directory.h"
#include "../../sync/partnership.h"
#include "../../sync/sync_prefs.h"
#include "../device_api.h"
#include "../operations.h"
#include "../session_service.h"

#include <grp.h>
#include <sys/stat.h>
#include <sys/wait.h>

#define PORT 19950
#define DEV "nada"
#define SESSION "/dev/ttyUSB0"

static frd_t g_dev;
static char g_dir[128], g_conf[200], g_sock[200];
static int g_reconnects;

static session_reconnect_result_t fake_reconnect(const char *id)
{
	assert(strcmp(id, SESSION) == 0);
	g_reconnects++;
	return SESSION_RECONNECT_OK;
}

static void write_conf(bool writes)
{
	FILE *f = fopen(g_conf, "w");
	assert(f);
	fprintf(f, "[api]\nsocket = \"%s\"\nsocket_group = \"daemon\"\nread_group = \"nogroup\"\n"
		"device_writes = %s\n[store]\npath = \"%s/store\"\n", g_sock, writes ? "true" : "false", g_dir);
	fclose(f);
}

static void start(bool writes)
{
	write_conf(writes);
	assert(syncd_api_runtime_start(g_conf, g_dir));
	/* syncd never opens the socket to everyone; here the reader has to get in */
	assert(chmod(g_sock, 0666) == 0);
	session_service_sources_t src = {.reconnect = fake_reconnect};
	assert(operations_start() && session_service_start(&src) && device_api_start(g_dir));
	device_api_set_test_rapi(PORT, 1);
}

static void stop(void)
{
	operations_stop();
	session_service_stop();
	syncd_api_runtime_stop();
}

/* what syncd/main.c does on every state change */
static void device_state(const char *state)
{
	device_profile_t p;
	memset(&p, 0, sizeof(p));
	snprintf(p.name, sizeof(p.name), DEV);
	if (strcmp(state, "ready") == 0) {
		assert(device_registry_upsert(g_dir, &p) != DEVICE_REGISTRY_ERROR);
		assert(session_directory_publish_profile(SESSION, &p, "127.0.0.1", "127.0.0.1", 0, SESSION_STATE_READY));
	} else {
		session_directory_remove(SESSION);
	}
	syncd_api_runtime_device_state(SESSION, state, DEV, "127.0.0.1", "127.0.0.1");
	session_service_device_state(SESSION, state, DEV, "127.0.0.1", "127.0.0.1");
	if (strcmp(state, "closing") == 0 || strcmp(state, "closed") == 0)
		operations_session_gone(SESSION);
}

static syncd_client_t *connect_client(const char *name)
{
	syncd_client_t *c;
	char err[200];
	if (syncd_client_connect(&c, g_sock, name, err, sizeof(err)) != 0) {
		fprintf(stderr, "connect: %s\n", err);
		abort();
	}
	return c;
}

static const char *code(syncd_client_t *c) { return syncd_client_last_error(c)->code; }

#define OK(call) \
	do { \
		if ((call) != 0) { \
			fprintf(stderr, "%s:%d: %s: %s\n", __FILE__, __LINE__, code(c), syncd_client_last_error(c)->message); \
			abort(); \
		} \
	} while (0)
#define REFUSED(call, want) \
	do { \
		assert((call) != 0); \
		if (strcmp(code(c), want) != 0) { \
			fprintf(stderr, "%s:%d: got %s (%s), want %s\n", __FILE__, __LINE__, code(c), \
				syncd_client_last_error(c)->message, want); \
			abort(); \
		} \
	} while (0)
#define HAS(json, text) \
	do { \
		if (!strstr(json, text)) { \
			fprintf(stderr, "%s:%d: no %s in %s\n", __FILE__, __LINE__, text, json); \
			abort(); \
		} \
	} while (0)

/* runs a method to its end; -1 with the operation's error */
static int run(syncd_client_t *c, const char *method, const char *params)
{
	syncd_operation_t op;
	int rc = syncd_client_run(c, method, params, 20, &op);
	syncd_operation_release(&op);
	return rc;
}
static int call(syncd_client_t *c, const char *method, const char *params)
{
	return syncd_client_call(c, method, params, NULL);
}

static uint8_t g_big[300000];

static void seed(void)
{
	for (size_t i = 0; i < sizeof(g_big); i++)
		g_big[i] = (uint8_t)(i * 7 + i / 251);
	g_dev.next_oid = 0x02000000;
	frd_add_dir(&g_dev, "\\My Documents");
	frd_add_dir(&g_dev, "\\Empty");
	frd_add_dir(&g_dev, "\\Many");
	frd_add_file(&g_dev, "\\My Documents\\note.txt", "hello", 5);
	frd_add_file(&g_dev, "\\My Documents\\big.bin", g_big, sizeof(g_big));
	frd_add_file(&g_dev, "\\My Documents\\zero.bin", "", 0);
	for (int i = 0; i < 1100; i++) {
		char path[60];
		snprintf(path, sizeof(path), "\\Many\\file%04d.txt", i);
		frd_add_file(&g_dev, path, path, 10);
	}
	uint8_t wide[200];
	uint32_t n = 5;
	frd_add_key(&g_dev, "Software\\Test\\Sub");
	frd_add_key(&g_dev, "Software\\Test\\Other");
	frd_set_value(&g_dev, "Software\\Test", "Text", RAPI_REG_SZ, wide, (uint32_t)frd_wide("a \"text\"", wide));
	frd_set_value(&g_dev, "Software\\Test", "Number", RAPI_REG_DWORD, &n, 4);
	frd_set_value(&g_dev, "Software\\Test", "Bytes", RAPI_REG_BINARY, "\1\2\3", 3);
	static const uint8_t multi[] = {'a', 0, 0, 0, 'b', 0, 'c', 0, 0, 0, 0, 0};
	frd_set_value(&g_dev, "Software\\Test", "List", RAPI_REG_MULTI_SZ, multi, sizeof(multi));
	frd_set_value(&g_dev, "Software\\Test", "Odd", RAPI_REG_DWORD, "\1\2", 2);
	frd_set_value(&g_dev, "Software\\Test", "Large", RAPI_REG_BINARY, g_big, sizeof(g_big));
	for (int i = 0; i < 250; i++) {
		char text[40];
		snprintf(text, sizeof(text), "record %d", i);
		cedb_write_prop_t p[4] = {{.id = 1, .type = CEDB_V_LPWSTR, .str = text}, {.id = 2, .type = CEDB_V_I2, .i = -3},
			{.id = 3, .type = CEDB_V_FILETIME, .filetime_lo = 0, .filetime_hi = 0x01c00000},
			{.id = 4, .type = CEDB_V_BLOB, .blob = (const uint8_t *)"\0\1", .blob_len = 2}};
		uint8_t *buf;
		uint32_t len;
		assert(cedb_encode_property_buffer(p, 4, &buf, &len) == CEDB_OK);
		frd_put_record(&g_dev, 0, buf, len, 4);
		free(buf);
	}
	g_dev.records[7].malformed = true;
}

/* ---------------- reads ---------------- */

static void test_inspect(syncd_client_t *c)
{
	char *json;
	assert(syncd_client_has(c, "operations") && syncd_client_has(c, "sessions") && syncd_client_has(c, "device.registry") &&
		syncd_client_has(c, "partnerships"));
	OK(syncd_client_call(c, "device.inspect", NULL, &json));
	HAS(json, "\"connected\":true");
	HAS(json, "\"partnership_records\":[]");
	assert(!strstr(json, "pseudo") && !strstr(json, "password_key"));
	free(json);
	REFUSED(call(c, "device.inspect", "{\"device\":\"nobody\"}"), "not_found");

	syncd_device_method_t *m;
	size_t n;
	OK(syncd_client_device_methods(c, NULL, &m, &n));
	bool list = false, put = false;
	for (size_t i = 0; i < n; i++) {
		if (!strcmp(m[i].method, "device.files.list"))
			list = m[i].available && !m[i].changes_device && m[i].cancellable;
		if (!strcmp(m[i].method, "device.files.put"))
			put = !m[i].available && !strcmp(m[i].reason, "disabled") && m[i].changes_device;
	}
	assert(list && put);
	free(m);

	syncd_device_info_t info;
	OK(syncd_client_device_info(c, NULL, &info));
	assert(!strcmp(info.device, DEV) && info.os_major == 3 && info.os_build == 126 && !strcmp(info.architecture, "ARM"));
	assert(info.have_storage && info.storage_free == 5u << 20 && info.have_power && info.battery_percent == 88 &&
		!strcmp(info.ac_line, "online"));
	/* one part missing is not a failure */
	g_dev.no_power = true;
	syncd_operation_t op;
	OK(syncd_client_run(c, "device.system.info", NULL, 10, &op));
	HAS(op.result_json, "\"power\":null");
	HAS(op.result_json, "\"part\":\"power\"");
	HAS(op.result_json, "\"storage\":{\"total\":16777216");
	syncd_operation_release(&op);
	g_dev.no_power = false;
	REFUSED(call(c, "device.system.processes.list", NULL), "method_not_found");
}

static void test_files(syncd_client_t *c)
{
	syncd_file_t *f, one;
	size_t n, len;
	uint8_t *data;
	OK(syncd_client_files(c, DEV, "/My Documents/", &f, &n));
	assert(n == 3 && !strcmp(f[0].name, "note.txt") && f[0].size == 5 && !f[0].directory && f[0].modified[0] == '2');
	free(f);
	OK(syncd_client_files(c, NULL, "\\", &f, &n));
	assert(n == 3 && f[0].directory);
	free(f);
	OK(syncd_client_files(c, NULL, "\\Empty", &f, &n));
	assert(n == 0);
	free(f);
	OK(syncd_client_files(c, NULL, "\\Many", &f, &n)); /* more than one page */
	assert(n == 1100 && !strcmp(f[1099].name, "file1099.txt"));
	free(f);
	OK(syncd_client_file_info(c, NULL, "\\my documents\\NOTE.txt", &one));
	assert(!strcmp(one.name, "note.txt") && one.size == 5);
	OK(syncd_client_file_info(c, NULL, "\\", &one));
	assert(one.directory);
	OK(syncd_client_file_get(c, NULL, "\\My Documents\\big.bin", &data, &len));
	assert(len == sizeof(g_big) && memcmp(data, g_big, len) == 0);
	free(data);
	OK(syncd_client_file_get(c, NULL, "\\My Documents\\zero.bin", &data, &len));
	assert(len == 0);
	free(data);

	/* part of a file */
	syncd_operation_t op;
	OK(syncd_client_run(c, "device.files.get", "{\"path\":\"/My Documents/big.bin\",\"offset\":100000,\"length\":70000}",
		10, &op));
	HAS(op.result_json, "\"size\":300000");
	HAS(op.result_json, "\"next\":170000");
	assert(op.output_available && op.output_length == 70000);
	OK(syncd_client_operation_output(c, op.id, &data, &len));
	assert(len == 70000 && memcmp(data, g_big + 100000, len) == 0);
	free(data);
	syncd_operation_release(&op);

	REFUSED(syncd_client_file_get(c, NULL, "\\nothing.txt", &data, &len), "not_found");
	REFUSED(syncd_client_file_get(c, NULL, "\\My Documents", &data, &len), "wrong_type");
	REFUSED(syncd_client_files(c, NULL, "\\My Documents\\note.txt", &f, &n), "wrong_type");
	REFUSED(syncd_client_files(c, NULL, "\\Nowhere", &f, &n), "not_found");
	static const char *const bad[] = {"{}", "{\"path\":\"\"}", "{\"path\":\"relative\"}", "{\"path\":\"/a/../b\"}",
		"{\"path\":\"/*\"}", "{\"path\":\"/a\\nb\"}", "{\"path\":7}", "{\"path\":\"/a\",\"limit\":0}",
		"{\"path\":\"/a\",\"offset\":-1}", "{\"path\":\"/a\",\"limit\":\"9\"}", "{\"path\":\"/a\",\"wait\":1}",
		"{\"path\":\"/a\",\"wait\":true,\"timeout_seconds\":51}"};
	for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
		REFUSED(call(c, "device.files.list", bad[i]), "invalid_params");
	char longer[400] = "{\"path\":\"/";
	memset(longer + strlen(longer), 'x', 300);
	strcat(longer, "\"}");
	REFUSED(call(c, "device.files.info", longer), "invalid_params");
	REFUSED(call(c, "device.files.list", "{\"path\":\"/\",\"device\":\"other\"}"), "not_connected");
}

static void test_registry(syncd_client_t *c)
{
	syncd_registry_entry_t *e;
	size_t n;
	OK(syncd_client_registry_list(c, NULL, "HKLM\\Software\\Test", &e, &n));
	assert(n == 8 && e[0].is_key && !strcmp(e[0].name, "Sub") && e[1].is_key);
	for (size_t i = 2; i < n; i++) {
		if (!strcmp(e[i].name, "Text"))
			assert(!strcmp(e[i].type, "sz") && !strcmp(e[i].text, "a \"text\""));
		if (!strcmp(e[i].name, "Number"))
			assert(!strcmp(e[i].type, "dword") && e[i].number == 5);
		if (!strcmp(e[i].name, "Bytes"))
			assert(e[i].data_length == 3 && !memcmp(e[i].data, "\1\2\3", 3));
		if (!strcmp(e[i].name, "List"))
			assert(!strcmp(e[i].text, "a\nbc"));
		if (!strcmp(e[i].name, "Odd")) /* a DWORD of two bytes: shown as it is */
			assert(!strcmp(e[i].type, "dword") && e[i].data_length == 2);
		if (!strcmp(e[i].name, "Large"))
			assert(!e[i].data && e[i].size == sizeof(g_big));
	}
	syncd_registry_release(e, n);
	OK(syncd_client_registry_list(c, NULL, "hkey_local_machine", &e, &n)); /* a hive itself */
	assert(n == 1 && !strcmp(e[0].name, "Software"));
	syncd_registry_release(e, n);
	OK(syncd_client_registry_get(c, NULL, "HKLM\\Software\\Test", "Large", &e)); /* through operation.read */
	assert(e->data_length == sizeof(g_big) && !memcmp(e->data, g_big, sizeof(g_big)));
	syncd_registry_release(e, 1);
	/* pages cross from subkeys into values */
	syncd_operation_t op;
	OK(syncd_client_run(c, "device.registry.list", "{\"path\":\"HKLM\\\\Software\\\\Test\",\"offset\":1,\"limit\":2}", 10, &op));
	HAS(op.result_json, "\"subkeys\":[{\"name\":\"Other\"");
	HAS(op.result_json, "\"name\":\"Text\"");
	HAS(op.result_json, "\"next\":3");
	syncd_operation_release(&op);

	REFUSED(syncd_client_registry_get(c, NULL, "HKLM\\Software\\Test", "None", &e), "not_found");
	g_dev.missing_is_87 = true;
	REFUSED(syncd_client_registry_get(c, NULL, "HKLM\\Software\\Test", "None", &e), "not_found");
	REFUSED(syncd_client_registry_get(c, NULL, "HKLM\\Software\\None", "n", &e), "not_found");
	REFUSED(run(c, "device.registry.list", "{\"path\":\"HKLM\\\\Software\\\\None\"}"), "not_found");
	g_dev.missing_is_87 = false;
	REFUSED(syncd_client_registry_list(c, NULL, "HKLM\\Nope", &e, &n), "not_found");
	REFUSED(call(c, "device.registry.list", "{\"path\":\"HKXX\\\\a\"}"), "invalid_params");
	REFUSED(call(c, "device.registry.list", "{\"path\":\"HKLM\\\\a\\\\\\\\b\"}"), "invalid_params");
	REFUSED(call(c, "device.registry.get", "{\"path\":\"HKLM\\\\a\"}"), "invalid_params");
}

static void test_databases(syncd_client_t *c)
{
	syncd_database_t *d;
	size_t n;
	OK(syncd_client_databases(c, NULL, &d, &n));
	assert(n == 1 && !strcmp(d->name, "Notes DB") && !strcmp(d->oid, "0x01000321") && d->records == 250);
	free(d);
	OK(run(c, "device.databases.info", "{\"database\":\"notes db\"}"));
	OK(run(c, "device.databases.info", "{\"database\":16778017}"));
	/* every record exactly once, over pages; the malformed one is counted, not returned */
	char next[16] = "", *json;
	int records = 0, pages = 0;
	do {
		char after[16];
		memcpy(after, next, sizeof(after));
		OK(syncd_client_records(c, NULL, "Notes DB", after, 60, &json, next));
		for (const char *p = json; (p = strstr(p, "\"string\"")); p++)
			records++;
		if (!pages++) {
			HAS(json, "\"value\":\"record 0\"");
			HAS(json, "\"type\":\"i2\",\"type_code\":2,\"value\":-3");
			HAS(json, "\"type\":\"filetime\",\"type_code\":64,\"value\":\"126100789566373888\",\"time\":\"2000-");
			HAS(json, "\"size\":2,\"data\":\"AAE=\"");
			HAS(json, "\"malformed\":1");
		}
		free(json);
	} while (next[0]);
	assert(records == 249 && pages == 5);
	OK(run(c, "device.databases.record.get", "{\"database\":\"0x01000321\",\"record\":\"0x02000003\"}"));
	REFUSED(run(c, "device.databases.record.get", "{\"database\":\"0x01000321\",\"record\":77}"), "not_found");
	REFUSED(run(c, "device.databases.records", "{\"database\":\"No Such\"}"), "not_found");
	REFUSED(run(c, "device.databases.info", "{\"database\":99}"), "not_found");
	REFUSED(call(c, "device.databases.records", "{}"), "invalid_params");
	REFUSED(call(c, "device.databases.records", "{\"database\":\"0xzz\"}"), "invalid_params");
}

/* ---------------- operations ---------------- */

static void test_operations(syncd_client_t *c)
{
	syncd_operation_t a, b, op, *list;
	size_t n;
	static const char get_big[] = "{\"path\":\"/My Documents/big.bin\"}";

	/* one at a time per device, in order; progress; a second client sees it all */
	syncd_client_t *other = connect_client("watcher");
	const char *topics[] = {"operation.*"};
	assert(syncd_client_subscribe(other, topics, 1) == 0);
	g_dev.read_delay_ms = 60; /* ten reads */
	g_dev.open_max = g_dev.open_now;
	OK(syncd_client_operation_start(c, "device.files.get", get_big, &a));
	OK(syncd_client_operation_start(c, "device.files.info", "{\"path\":\"/Empty\"}", &b));
	assert(!strcmp(b.state, "queued") && b.cancellable && !strcmp(a.client, "test") &&
		!strcmp(a.target, "\\My Documents\\big.bin"));
	assert(syncd_client_operations(other, DEV, true, &list, &n) == 0);
	assert(n == 2 && !strcmp(list[0].id, b.id) && !strcmp(list[1].id, a.id));
	free(list);
	OK(syncd_client_operation_wait(c, b.id, 20, NULL, NULL, &op));
	assert(op.succeeded);
	syncd_operation_release(&op);
	OK(syncd_client_operation_get(c, a.id, 0, &op));
	assert(op.succeeded && op.completed == sizeof(g_big) && op.total == sizeof(g_big)); /* the first one was first */
	syncd_operation_release(&op);
	assert(g_dev.open_max == 1);
	int started = 0, progress = 0, finished = 0;
	bool in_order = true;
	syncd_event_t ev;
	while (finished < 2 && syncd_client_next_event(other, 2000, &ev) == 1) {
		assert(!strcmp(ev.device, DEV) && !strstr(ev.data_json, "\"result\""));
		if (strstr(ev.data_json, a.id)) {
			started += !strcmp(ev.topic, "operation.started");
			progress += !strcmp(ev.topic, "operation.progress");
			in_order = in_order && finished == 0;
		}
		if (!strcmp(ev.topic, "operation.finished")) {
			finished++;
			HAS(ev.data_json, "\"state\":\"succeeded\"");
		}
		free(ev.data_json);
	}
	assert(started == 1 && progress >= 2 && finished == 2 && in_order);

	/* cancel: running and queued. The device stays usable. */
	OK(syncd_client_operation_start(c, "device.files.get", get_big, &a));
	OK(syncd_client_operation_start(c, "device.files.get", get_big, &b));
	usleep(250 * 1000);
	OK(syncd_client_operation_cancel(c, b.id));
	OK(syncd_client_operation_cancel(c, a.id));
	OK(syncd_client_operation_wait(c, a.id, 5, NULL, NULL, &op));
	assert(op.finished && !op.succeeded && !strcmp(op.state, "cancelled") && !strcmp(op.error_code, "cancelled") &&
		op.started[0] && !op.output_available);
	OK(syncd_client_operation_wait(c, b.id, 5, NULL, NULL, &op));
	assert(!strcmp(op.state, "cancelled") && !op.started[0]);
	OK(syncd_client_operation_cancel(c, a.id)); /* once more: harmless */
	REFUSED(syncd_client_operation_cancel(c, "op-0-1"), "not_found");
	uint8_t *data;
	REFUSED(syncd_client_operation_output(c, a.id, &data, &n), "invalid_state");

	/* the client that started it goes away; the work does not */
	syncd_client_t *gone = connect_client("gone");
	assert(syncd_client_operation_start(gone, "device.files.get", get_big, &a) == 0);
	syncd_client_close(gone);
	OK(syncd_client_operation_wait(c, a.id, 10, NULL, NULL, &op));
	assert(op.succeeded && !strcmp(op.client, "gone"));
	syncd_operation_release(&op);
	OK(syncd_client_operation_output(c, a.id, &data, &n));
	assert(n == sizeof(g_big));
	free(data);
	g_dev.read_delay_ms = 0;

	/* wait in one call */
	char *json;
	OK(syncd_client_call(c, "device.files.info", "{\"path\":\"/Empty\",\"wait\":true}", &json));
	HAS(json, "\"state\":\"succeeded\"");
	HAS(json, "\"result\":{\"path\":\"\\\\Empty\"");
	free(json);

	/* too many at once */
	g_dev.hang = true;
	int accepted = 0;
	while (syncd_client_operation_start(c, "device.info", NULL, &op) == 0)
		accepted++;
	assert(!strcmp(code(c), "busy") && accepted == OPERATIONS_MAX_PENDING_PER_DEVICE);
	/* the device goes away: the one that hangs ends at once, the queued ones never run */
	usleep(200 * 1000);
	int before = g_dev.connections;
	device_state("closing");
	g_dev.hang = false;
	OK(syncd_client_operation_wait(c, op.id[0] ? op.id : a.id, 5, NULL, NULL, &b));
	OK(syncd_client_operations(c, DEV, false, &list, &n));
	int lost = 0;
	for (int tries = 0; tries < 50 && lost < accepted; tries++) {
		lost = 0;
		free(list);
		OK(syncd_client_operations(c, DEV, false, &list, &n));
		for (size_t i = 0; i < n; i++)
			lost += !strcmp(list[i].state, "failed") && !strcmp(list[i].error_code, "device_disconnected");
		usleep(20 * 1000);
	}
	assert(lost == accepted && g_dev.connections == before);
	free(list);
	syncd_operation_release(&b);
	device_state("closed");
	REFUSED(call(c, "device.info", NULL), "not_connected");
	OK(call(c, "device.inspect", "{\"device\":\"nada\"}")); /* still known */
	device_state("ready");
	OK(run(c, "device.info", NULL));
	syncd_client_close(other);
}

static void test_sessions(syncd_client_t *c)
{
	syncd_session_t *s;
	size_t n;
	const char *topics[] = {"session.*"};
	OK(syncd_client_sessions(c, false, &s, &n));
	assert(n == 1 && s->ready && s->active && !strcmp(s->device, DEV) && !strcmp(s->id, SESSION) && s->started[0] == '2');
	free(s);
	OK(syncd_client_subscribe(c, topics, 1));
	device_state("closing");
	device_state("closed");
	OK(syncd_client_sessions(c, false, &s, &n));
	assert(n == 0);
	free(s);
	OK(syncd_client_sessions(c, true, &s, &n));
	assert(n == 1 && !s->active && !strcmp(s->state, "closed") && s->ended[0]);
	free(s);
	REFUSED(call(c, "session.get", NULL), "not_found");
	REFUSED(call(c, "session.reconnect", "{\"device\":\"nada\"}"), "not_connected");
	device_state("connecting");
	device_state("ready");
	static const char *const want[] = {"session.changed", "session.stopped", "session.started", "session.changed"};
	for (int i = 0; i < 4; i++) {
		syncd_event_t ev;
		assert(syncd_client_next_event(c, 2000, &ev) == 1);
		assert(!strcmp(ev.topic, want[i]));
		if (i == 1)
			HAS(ev.data_json, "\"ended_in\":\"ready\"");
		free(ev.data_json);
	}
	OK(call(c, "events.unsubscribe", NULL));
	char *json;
	OK(syncd_client_call(c, "session.status", NULL, &json));
	HAS(json, "\"active\":1,\"ready\":1,\"waiting_for_password\":0,\"can_reconnect\":true,\"network\":null");
	free(json);
	syncd_network_t net;
	OK(syncd_client_network(c, NULL, &net));
	assert(!net.known && !net.link_up);
	OK(run(c, "device.info", NULL));
	OK(syncd_client_call(c, "session.get", "{\"device\":\"NADA\"}", &json));
	HAS(json, "\"rapi\":{\"status\":\"available\"");
	free(json);

	OK(call(c, "session.reconnect", NULL));
	assert(g_reconnects == 1);
	g_dev.hang = true;
	syncd_operation_t op;
	OK(syncd_client_operation_start(c, "device.info", NULL, &op));
	REFUSED(call(c, "session.reconnect", NULL), "busy");
	OK(call(c, "session.reconnect", "{\"force\":true}"));
	assert(g_reconnects == 2);
	device_state("closing");
	g_dev.hang = false;
	OK(syncd_client_operation_wait(c, op.id, 5, NULL, NULL, &op));
	assert(!strcmp(op.error_code, "device_disconnected"));
	device_state("closed");
	device_state("ready");
}

/* ---------------- partnerships ---------------- */

static void test_partnerships(syncd_client_t *c)
{
	syncd_partnership_t *p;
	size_t n;
	uint8_t wide[100];
	uint32_t other = 0x11223344;
	OK(syncd_client_partnerships(c, NULL, &p, &n)); /* a device that never had one */
	assert(n == 2 && p[0].empty && p[1].empty && p[0].slot == 1);
	free(p);
	frd_set_value(&g_dev, PARTNERSHIP_KEY_PARTNERS "\\P1", "PId", RAPI_REG_DWORD, &other, 4);
	frd_set_value(&g_dev, PARTNERSHIP_KEY_PARTNERS "\\P1", "PName", RAPI_REG_SZ, wide, (uint32_t)frd_wide("OLDPC", wide));

	REFUSED(syncd_client_partnership_create(c, NULL, 1, "PI"), "exists");
	REFUSED(run(c, "partnership.use", "{\"slot\":2}"), "not_found");
	REFUSED(call(c, "partnership.create", "{\"streams\":[\"mail\"]}"), "invalid_params");
	REFUSED(call(c, "partnership.get", "{\"slot\":3}"), "invalid_params");
	OK(run(c, "partnership.create", "{\"name\":\"PI\",\"streams\":[\"files\",\"tasks\"]}"));
	OK(syncd_client_partnerships(c, NULL, &p, &n));
	assert(!p[0].this_host && !strcmp(p[0].name, "OLDPC") && !strcmp(p[0].id, "0x11223344") && !p[0].current);
	assert(p[1].this_host && !strcmp(p[1].name, "PI") && p[1].current && p[1].created[0] == '2');
	char id[16];
	memcpy(id, p[1].id, sizeof(id));
	free(p);
	sync_device_prefs_t prefs;
	assert(sync_device_prefs_load(g_dir, DEV, &prefs) && prefs.partner_count == 1 &&
		prefs.stream[SYNC_STREAM_FILES] == SYNC_PREF_ON && prefs.stream[SYNC_STREAM_CONTACTS] == SYNC_PREF_OFF);

	/* again: nothing new is created */
	OK(syncd_client_partnership_create(c, NULL, 0, "PI"));
	OK(syncd_client_partnerships(c, NULL, &p, &n));
	assert(!strcmp(p[1].id, id));
	free(p);
	OK(run(c, "partnership.use", "{\"slot\":1}"));

	int writes = g_dev.writes;
	REFUSED(syncd_client_partnership_delete(c, NULL, 2, "0x11223344"), "conflict");
	REFUSED(call(c, "partnership.delete", "{\"slot\":2}"), "invalid_params");
	assert(g_dev.writes == writes);
	OK(syncd_client_partnership_delete(c, NULL, 2, id));
	OK(syncd_client_partnerships(c, NULL, &p, &n));
	assert(!p[0].empty && p[1].empty);
	free(p);
	assert(sync_device_prefs_load(g_dir, DEV, &prefs) && prefs.partner_count == 0);
	REFUSED(syncd_client_partnership_delete(c, NULL, 2, id), "not_found");
}

/* ---------------- writes ---------------- */

static void test_writes_off(syncd_client_t *c)
{
	assert(!syncd_client_has(c, "device.write"));
	int writes = g_dev.writes;
	REFUSED(syncd_client_file_put(c, NULL, "\\x.txt", "x", 1, true), "disabled");
	REFUSED(syncd_client_file_delete(c, NULL, "\\My Documents\\note.txt"), "disabled");
	REFUSED(syncd_client_registry_set_dword(c, NULL, "HKLM\\Software\\Test", "Number", 6), "disabled");
	REFUSED(call(c, "device.registry.delete", "{\"path\":\"HKLM\\\\Software\\\\Test\",\"name\":\"Number\"}"), "disabled");
	REFUSED(call(c, "device.databases.record.delete", "{\"database\":1,\"record\":1}"), "disabled");
	REFUSED(call(c, "device.system.set_clock", NULL), "disabled");
	REFUSED(call(c, "device.system.clock", NULL), "disabled");
	assert(g_dev.writes == writes);
}

static void test_file_writes(syncd_client_t *c)
{
	uint8_t *data;
	size_t n;
	assert(syncd_client_has(c, "device.write"));
	OK(syncd_client_file_put(c, NULL, "\\My Documents\\new.bin", g_big, 200000, false));
	OK(syncd_client_file_get(c, NULL, "\\My Documents\\new.bin", &data, &n));
	assert(n == 200000 && !memcmp(data, g_big, n));
	free(data);
	REFUSED(syncd_client_file_put(c, NULL, "\\My Documents\\new.bin", "x", 1, false), "exists");
	OK(syncd_client_file_put(c, NULL, "\\My Documents\\new.bin", "", 0, true));
	assert(g_dev.files[frd_find(&g_dev, "\\My Documents\\new.bin")].size == 0);
	assert(frd_find(&g_dev, "\\My Documents\\new.bin.syncd-part") < 0);

	/* the device stores less than it was sent: the old file survives */
	g_dev.lie_on_write = true;
	REFUSED(syncd_client_file_put(c, NULL, "\\My Documents\\note.txt", "changed", 7, true), "verify_failed");
	g_dev.lie_on_write = false;
	assert(g_dev.files[frd_find(&g_dev, "\\My Documents\\note.txt")].size == 5);
	assert(frd_find(&g_dev, "\\My Documents\\note.txt.syncd-part") < 0);
	/* the rename fails after the old file is gone: the new content is kept and named */
	g_dev.fail_move = true;
	REFUSED(syncd_client_file_put(c, NULL, "\\My Documents\\new.bin", "content", 7, true), "device_error");
	HAS(syncd_client_last_error(c)->message, "new.bin.syncd-part");
	assert(frd_find(&g_dev, "\\My Documents\\new.bin.syncd-part") >= 0);
	REFUSED(syncd_client_file_put(c, NULL, "\\My Documents\\fresh.bin", "content", 7, true), "access_denied");
	assert(frd_find(&g_dev, "\\My Documents\\fresh.bin.syncd-part") < 0);
	g_dev.fail_move = false;
	REFUSED(syncd_client_file_put(c, NULL, "\\Empty", "x", 1, true), "wrong_type");
	REFUSED(syncd_client_file_put(c, NULL, "\\big", g_big, SYNCD_FILE_PUT_MAX + 1, true), "too_large");
	REFUSED(call(c, "device.files.put", "{\"path\":\"/a\",\"data\":\"***\"}"), "invalid_params");
	REFUSED(call(c, "device.files.put", "{\"path\":\"/a\"}"), "invalid_params");
	uint8_t *full = calloc(1, SYNCD_FILE_PUT_MAX); /* the documented maximum fits one message */
	OK(syncd_client_file_put(c, NULL, "\\full", full, SYNCD_FILE_PUT_MAX, true));
	free(full);

	OK(syncd_client_file_delete(c, NULL, "\\full"));
	REFUSED(syncd_client_file_delete(c, NULL, "\\full"), "not_found");
	REFUSED(syncd_client_file_delete(c, NULL, "\\Empty"), "wrong_type");
	REFUSED(call(c, "device.files.delete", "{\"path\":\"/\",\"directory\":true}"), "invalid_params");
	REFUSED(run(c, "device.files.delete", "{\"path\":\"/My Documents\",\"directory\":true}"), "not_empty");
	OK(run(c, "device.files.delete", "{\"path\":\"/Empty\",\"directory\":true}"));
	assert(frd_find(&g_dev, "\\Empty") < 0 && frd_find(&g_dev, "\\My Documents") >= 0);
}

static void test_other_writes(syncd_client_t *c)
{
	syncd_registry_entry_t *e;
	OK(syncd_client_registry_set_dword(c, NULL, "HKLM\\Software\\Test", "Number", 4000000000u));
	OK(syncd_client_registry_set_text(c, NULL, "HKLM\\Software\\Test", "Text", "new"));
	OK(syncd_client_registry_get(c, NULL, "HKLM\\Software\\Test", "Number", &e));
	assert(e->number == 4000000000u);
	syncd_registry_release(e, 1);
	OK(syncd_client_registry_get(c, NULL, "HKLM\\Software\\Test", "Text", &e));
	assert(!strcmp(e->text, "new") && e->size == 8);
	syncd_registry_release(e, 1);
	REFUSED(syncd_client_registry_set_text(c, NULL, "HKLM\\Software\\New", "a", "b"), "not_found");
	OK(run(c, "device.registry.set", "{\"path\":\"HKLM\\\\Software\\\\New\",\"name\":\"a\",\"type\":\"multi_sz\","
		"\"value\":[\"x\",\"yz\"],\"create\":true}"));
	OK(syncd_client_registry_get(c, NULL, "HKLM\\Software\\New", "a", &e));
	assert(!strcmp(e->text, "x\nyz") && e->size == 12);
	syncd_registry_release(e, 1);
	static const char *const bad[] = {
		"{\"path\":\"HKLM\",\"name\":\"a\",\"type\":\"sz\",\"value\":\"x\"}",
		"{\"path\":\"HKLM\\\\S\",\"name\":\"a\",\"type\":\"dword\",\"value\":-1}",
		"{\"path\":\"HKLM\\\\S\",\"name\":\"a\",\"type\":\"dword\",\"value\":4294967296}",
		"{\"path\":\"HKLM\\\\S\",\"name\":\"a\",\"type\":\"sz\",\"value\":1}",
		"{\"path\":\"HKLM\\\\S\",\"name\":\"a\",\"type\":\"multi_sz\",\"value\":[1]}",
		"{\"path\":\"HKLM\\\\S\",\"name\":\"a\",\"type\":\"link\",\"value\":\"x\"}"};
	for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
		REFUSED(call(c, "device.registry.set", bad[i]), "invalid_params");
	REFUSED(call(c, "device.registry.delete", "{\"path\":\"HKLM\\\\Software\\\\New\"}"), "invalid_params");
	REFUSED(call(c, "device.registry.delete", "{\"path\":\"HKLM\",\"key\":true}"), "invalid_params");
	OK(run(c, "device.registry.delete", "{\"path\":\"HKLM\\\\Software\\\\New\",\"name\":\"a\"}"));
	REFUSED(run(c, "device.registry.delete", "{\"path\":\"HKLM\\\\Software\\\\New\",\"name\":\"a\"}"), "not_found");
	REFUSED(run(c, "device.registry.delete", "{\"path\":\"HKLM\\\\Software\\\\Test\",\"key\":true}"), "not_empty");
	g_dev.missing_is_87 = true;
	REFUSED(run(c, "device.registry.delete", "{\"path\":\"HKLM\\\\Software\\\\New\",\"name\":\"a\"}"), "not_found");
	OK(run(c, "device.registry.delete", "{\"path\":\"HKLM\\\\Software\\\\New\",\"key\":true}"));
	REFUSED(run(c, "device.registry.delete", "{\"path\":\"HKLM\\\\Software\\\\New\",\"key\":true}"), "not_found");
	REFUSED(syncd_client_registry_set_text(c, NULL, "HKLM\\Software\\New", "a", "b"), "not_found");
	g_dev.missing_is_87 = false;

	syncd_operation_t op;
	OK(syncd_client_run(c, "device.databases.record.put", "{\"database\":\"Notes DB\",\"properties\":["
		"{\"id\":1,\"type\":\"string\",\"value\":\"made here\"},{\"id\":9,\"type\":\"r8\",\"value\":0.5},"
		"{\"id\":3,\"type\":\"filetime\",\"value\":\"126100789566373888\"},{\"id\":5,\"type\":\"blob\",\"data\":\"AAE=\"},"
		"{\"id\":6,\"type\":\"bool\",\"value\":true}]}", 10, &op));
	HAS(op.result_json, "\"created\":true,\"verified\":true");
	const char *at = strstr(op.result_json, "\"record\":\"");
	char record[11], params[300];
	snprintf(record, sizeof(record), "%s", at + 10);
	syncd_operation_release(&op);
	snprintf(params, sizeof(params), "{\"database\":\"Notes DB\",\"record\":\"%s\"}", record);
	OK(syncd_client_run(c, "device.databases.record.get", params, 10, &op));
	HAS(op.result_json, "\"value\":\"made here\"");
	HAS(op.result_json, "\"type\":\"r8\",\"type_code\":5,\"value\":0.5");
	HAS(op.result_json, "\"value\":true");
	syncd_operation_release(&op);
	OK(run(c, "device.databases.record.delete", params));
	REFUSED(run(c, "device.databases.record.delete", params), "not_found");
	REFUSED(call(c, "device.databases.record.put", "{\"database\":1,\"properties\":[]}"), "invalid_params");
	REFUSED(call(c, "device.databases.record.put",
		"{\"database\":1,\"properties\":[{\"id\":1,\"type\":\"i2\",\"value\":40000}]}"), "invalid_params");

	g_dev.clock_offset_ms = -3600 * 1000;
	OK(syncd_client_run(c, "device.system.clock", NULL, 10, &op));
	HAS(op.result_json, "\"skew_ms\":-3");
	syncd_operation_release(&op);
	OK(run(c, "device.system.set_clock", "{\"force\":true}"));
	assert(llabs((long long)g_dev.clock_offset_ms) < 2000);
	assert(frd_find(&g_dev, "\\My Documents\\note.txt") >= 0);
	/* once a write has begun there is nothing to cancel, and the API says so beforehand */
	assert(!op.cancellable);
}

/* ---------------- roles: real uids, so only when run as root ---------------- */

static void as_user(uid_t uid, const char *group, void (*fn)(syncd_client_t *c))
{
	struct group *g = getgrnam(group);
	if (geteuid() != 0 || !g) {
		printf("roles: skipped (needs root and the group %s)\n", group);
		return;
	}
	pid_t pid = fork();
	assert(pid >= 0);
	if (pid == 0) {
		if (setgroups(0, NULL) != 0 || setgid(g->gr_gid) != 0 || setuid(uid) != 0)
			_exit(9);
		fn(connect_client("roles"));
		_exit(0);
	}
	int status;
	assert(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static char g_root_op[40];

static void reader(syncd_client_t *c)
{
	assert(!strcmp(syncd_client_role(c), "reader"));
	OK(run(c, "device.info", NULL));
	OK(run(c, "partnership.list", NULL));
	OK(call(c, "session.list", NULL));
	REFUSED(call(c, "device.files.put", "{\"path\":\"/a\",\"data\":\"\"}"), "permission_denied");
	REFUSED(call(c, "device.registry.set", "{}"), "permission_denied");
	REFUSED(syncd_client_operation_cancel(c, g_root_op), "permission_denied");
}

static void user(syncd_client_t *c)
{
	assert(!strcmp(syncd_client_role(c), "user"));
	OK(syncd_client_file_put(c, NULL, "\\user.txt", "u", 1, true));
	static const char *const admin_only[] = {"device.registry.set", "device.registry.delete", "device.databases.record.put",
		"device.databases.record.delete", "device.system.set_clock", "partnership.create", "partnership.use",
		"partnership.delete", "session.reconnect"};
	for (size_t i = 0; i < sizeof(admin_only) / sizeof(admin_only[0]); i++)
		REFUSED(call(c, admin_only[i], "{}"), "permission_denied");
	REFUSED(syncd_client_operation_cancel(c, g_root_op), "permission_denied");
	syncd_operation_t op;
	OK(syncd_client_operation_start(c, "device.info", NULL, &op)); /* one's own can be cancelled */
	int rc = syncd_client_operation_cancel(c, op.id);
	assert(rc == 0 || !strcmp(code(c), "not_cancellable"));
}

int main(void)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	snprintf(g_dir, sizeof(g_dir), "/tmp/test_device_api.%d", (int)getpid());
	snprintf(g_conf, sizeof(g_conf), "%s/syncd.conf", g_dir);
	snprintf(g_sock, sizeof(g_sock), "%s/api.sock", g_dir);
	assert(mkdir(g_dir, 0755) == 0);
	seed();
	assert(!operations_start() && !device_api_start(g_dir)); /* nothing without the API */
	device_state("connecting"); /* before the API runs: remembered */
	frd_start(&g_dev, "127.0.0.1", PORT);

	start(false);
	device_state("ready");
	syncd_client_t *c = connect_client("test");
	test_inspect(c);
	test_files(c);
	test_registry(c);
	test_databases(c);
	test_writes_off(c);
	test_operations(c);
	test_sessions(c);
	test_partnerships(c);

	/* the device's RAPI service refuses connections */
	device_api_set_test_rapi(PORT + 1, 1);
	REFUSED(run(c, "device.info", NULL), "device_unreachable");
	char *json;
	OK(syncd_client_call(c, "session.get", NULL, &json));
	HAS(json, "\"rapi\":{\"status\":\"unavailable\"");
	free(json);
	device_api_set_test_rapi(PORT, 1);

	/* a restart forgets operations, and says so; stopping does not wait for a silent device */
	syncd_operation_t op;
	OK(syncd_client_operation_start(c, "device.info", NULL, &op));
	OK(syncd_client_operation_wait(c, op.id, 5, NULL, NULL, &op));
	char old[40];
	memcpy(old, op.id, sizeof(old));
	syncd_operation_release(&op);
	g_dev.hang = true;
	OK(syncd_client_operation_start(c, "device.info", NULL, &op));
	usleep(100 * 1000);
	time_t t = time(NULL);
	stop();
	assert(time(NULL) - t < 5);
	g_dev.hang = false;
	syncd_client_close(c);

	start(true);
	c = connect_client("test");
	REFUSED(syncd_client_operation_get(c, old, 0, &op), "not_found");
	test_file_writes(c);
	test_other_writes(c);
	g_dev.read_delay_ms = 300;
	OK(syncd_client_operation_start(c, "device.files.get", "{\"path\":\"/My Documents/big.bin\"}", &op));
	memcpy(g_root_op, op.id, sizeof(g_root_op));
	g_dev.read_delay_ms = 100;
	as_user(65534, "nogroup", reader);
	OK(syncd_client_operation_start(c, "device.files.get", "{\"path\":\"/My Documents/big.bin\"}", &op));
	memcpy(g_root_op, op.id, sizeof(g_root_op));
	as_user(1, "daemon", user);
	syncd_client_close(c);
	stop();
	frd_stop(&g_dev);
	assert(g_dev.unexpected == 0); /* nothing was started, killed or invoked on the device */

	char cmd[200];
	snprintf(cmd, sizeof(cmd), "rm -rf %s", g_dir);
	if (system(cmd) != 0)
		return 1;
	printf("device api: all tests passed\n");
	return 0;
}
