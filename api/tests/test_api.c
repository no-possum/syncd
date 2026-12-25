/* SPDX-License-Identifier: MIT */
/* The public API end to end: a real server on a temp socket, the C client
 * library, raw-socket abuse, roles, events and their overflow behaviour. */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "../../client/syncd_client.h"
#include "../../identity/device_registry.h"
#include "../../identity/session_directory.h"
#include "../../sync/sync_prefs.h"
#include "../api_config.h"
#include "../api_core.h"
#include "../api_server.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

static char g_dir[200], g_profiles[256], g_conf[256];

typedef struct {
	syncd_api_config_t config;
	syncd_store_t *store;
	syncd_api_t *api;
	syncd_api_server_t *server;
} fixture_t;

static void fixture_start(fixture_t *f, const char *name, int force_role)
{
	memset(f, 0, sizeof(*f));
	syncd_api_config_defaults(&f->config);
	snprintf(f->config.socket_path, sizeof(f->config.socket_path), "%s/%s.sock", g_dir, name);
	snprintf(f->config.store_path, sizeof(f->config.store_path), "%s/store-%s", g_dir, name);
	f->config.socket_group[0] = '\0';
	f->config.test_force_role = force_role;
	assert(syncd_store_open(f->config.store_path, &f->store) == STORE_OK);
	syncd_api_options_t opt = {.store = f->store, .profile_dir = g_profiles, .config_path = g_conf,
		.daemon_version = "test-1", .config = &f->config};
	f->api = syncd_api_create(&opt);
	assert(f->api);
	char err[200] = "";
	f->server = syncd_api_server_start(f->api, &f->config, err, sizeof(err));
	if (!f->server)
		fprintf(stderr, "server: %s\n", err);
	assert(f->server);
}

static void fixture_stop(fixture_t *f)
{
	syncd_api_server_stop(f->server);
	syncd_api_destroy(f->api);
	syncd_store_close(f->store);
}

static syncd_client_t *connect_ok(fixture_t *f, const char *name)
{
	syncd_client_t *c = NULL;
	char err[300] = "";
	if (syncd_client_connect(&c, f->config.socket_path, name, err, sizeof(err)) != 0)
		fprintf(stderr, "connect: %s\n", err);
	assert(c);
	return c;
}

/* ---- raw socket helpers ---- */

static int raw_connect(fixture_t *f)
{
	struct sockaddr_un addr = {.sun_family = AF_UNIX};
	memcpy(addr.sun_path, f->config.socket_path, strlen(f->config.socket_path) + 1);
	int fd = socket(AF_UNIX, SOCK_STREAM, 0);
	assert(fd >= 0 && connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
	struct timeval tv = {.tv_sec = 5};
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	return fd;
}

static void raw_send(int fd, const char *text)
{
	assert(send(fd, text, strlen(text), MSG_NOSIGNAL) == (ssize_t)strlen(text));
}

/* Reads one line into buf. Returns false on EOF/timeout. */
static bool raw_line(int fd, char *buf, size_t size)
{
	size_t n = 0;
	while (n + 1 < size) {
		char ch;
		ssize_t r = recv(fd, &ch, 1, 0);
		if (r <= 0)
			return false;
		if (ch == '\n')
			break;
		buf[n++] = ch;
	}
	buf[n] = '\0';
	return true;
}

static void expect_reply(int fd, const char *request, const char *needle)
{
	char line[8192];
	raw_send(fd, request);
	assert(raw_line(fd, line, sizeof(line)));
	if (!strstr(line, needle)) {
		fprintf(stderr, "request: %sreply:   %s\nwanted:  %s\n", request, line, needle);
		abort();
	}
}

#define HELLO "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"syncd.hello\",\"params\":{\"client\":\"raw\",\"api\":\"1\"}}\n"

static void test_protocol(void)
{
	fixture_t f;
	fixture_start(&f, "proto", -1);
	int fd = raw_connect(&f);
	/* nothing works before the handshake */
	expect_reply(fd, "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"syncd.status\"}\n", "\"code\":\"hello_required\"");
	expect_reply(fd, "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"syncd.hello\",\"params\":{\"api\":\"7\"}}\n", "\"code\":\"unsupported_api\"");
	expect_reply(fd, "this is not json\n", "\"code\":-32700");
	expect_reply(fd, "[1,2,3]\n", "\"code\":\"invalid_request\"");
	expect_reply(fd, "{\"jsonrpc\":\"1.0\",\"id\":3,\"method\":\"syncd.hello\"}\n", "\"code\":\"invalid_request\"");
	expect_reply(fd, "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"syncd.hello\",\"params\":[1]}\n", "\"code\":\"invalid_request\"");
	expect_reply(fd, HELLO, "\"api\":\"1.0\"");
	expect_reply(fd, "{\"jsonrpc\":\"2.0\",\"id\":\"abc\",\"method\":\"syncd.status\"}\n", "\"id\":\"abc\",\"result\":{\"daemon\":\"test-1\"");
	expect_reply(fd, "{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"no.such\"}\n", "\"code\":-32601");
	expect_reply(fd, "{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"store.get\",\"params\":{\"uid\":7}}\n", "\"code\":-32602");
	expect_reply(fd, "{\"jsonrpc\":\"2.0\",\"id\":6,\"method\":\"store.get\",\"params\":{\"uid\":\"nope\"}}\n", "\"code\":\"not_found\"");
	expect_reply(fd, "{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"store.list\",\"params\":{\"device\":\"x\",\"kind\":\"bogus\"}}\n", "unknown kind");
	/* a notification gets no reply; blank lines and CRLF are tolerated; two requests in one write both answer */
	raw_send(fd, "{\"jsonrpc\":\"2.0\",\"method\":\"syncd.status\"}\n\r\n");
	raw_send(fd, "{\"jsonrpc\":\"2.0\",\"id\":8,\"method\":\"syncd.describe\"}\r\n{\"jsonrpc\":\"2.0\",\"id\":9,\"method\":\"syncd.status\"}\n");
	char line[16384];
	assert(raw_line(fd, line, sizeof(line)) && strstr(line, "\"id\":8") && strstr(line, "\"name\":\"store.put\""));
	assert(raw_line(fd, line, sizeof(line)) && strstr(line, "\"id\":9"));
	/* a request split across writes */
	raw_send(fd, "{\"jsonrpc\":\"2.0\",\"id\":10,");
	usleep(50000);
	expect_reply(fd, "\"method\":\"syncd.status\"}\n", "\"id\":10");
	close(fd);

	/* a line over the limit is refused and the connection dropped; the server lives on */
	fd = raw_connect(&f);
	size_t big = SYNCD_API_MAX_MESSAGE + 4096;
	char *junk = malloc(big);
	memset(junk, 'a', big);
	size_t sent = 0;
	while (sent < big) {
		ssize_t n = send(fd, junk + sent, big - sent, MSG_NOSIGNAL);
		if (n <= 0)
			break;
		sent += (size_t)n;
	}
	free(junk);
	assert(raw_line(fd, line, sizeof(line)) && strstr(line, "message too large"));
	assert(!raw_line(fd, line, sizeof(line)));
	close(fd);
	fd = raw_connect(&f);
	expect_reply(fd, HELLO, "\"role\":\"admin\"");
	close(fd);
	fixture_stop(&f);
}

static void test_devices_and_prefs(void)
{
	fixture_t f;
	fixture_start(&f, "dev", -1);
	syncd_client_t *c = connect_ok(&f, "test");
	assert(strcmp(syncd_client_role(c), "admin") == 0 && strcmp(syncd_client_api_version(c), "1.0") == 0);
	assert(syncd_client_has(c, "store") && syncd_client_has(c, "events") && !syncd_client_has(c, "teleport"));

	syncd_device_t *d = NULL;
	size_t n = 0;
	assert(syncd_client_devices(c, &d, &n) == 0 && n == 1);
	assert(strcmp(d[0].device, "nada") == 0 && strcmp(d[0].model, "Jornada 720") == 0 && !d[0].connected);
	assert(strcmp(d[0].partner_id, "0x7a04054c") == 0);
	free(d);

	/* secrets never leave the daemon */
	char *json = NULL;
	assert(syncd_client_call(c, "device.get", "{\"device\":\"nada\"}", &json) == 0);
	assert(!strstr(json, "hunter2") && !strstr(json, "password\":\"") && !strstr(json, "pseudo"));
	free(json);
	assert(syncd_client_call(c, "device.get", "{\"device\":\"ghost\"}", NULL) == -1);
	assert(strcmp(syncd_client_last_error(c)->code, "not_found") == 0);

	/* a live session shows up */
	session_entry_t e = {.id = "/dev/ttyUSB0", .device_name = "nada", .model_name = "Jornada 720", .local_ip = "192.168.131.1",
		.remote_ip = "192.168.131.129", .current_partner_id = 0x7a04054c, .state = SESSION_STATE_READY};
	assert(session_directory_publish(&e));
	assert(syncd_client_devices(c, &d, &n) == 0 && n == 1 && d[0].connected);
	assert(strcmp(d[0].state, "ready") == 0 && strcmp(d[0].device_address, "192.168.131.129") == 0);
	free(d);
	/* nothing is waiting for a password */
	assert(syncd_client_call(c, "device.password.provide", "{\"password\":\"x\"}", NULL) == -1);
	assert(strcmp(syncd_client_last_error(c)->code, "not_found") == 0);
	session_directory_remove("/dev/ttyUSB0");

	/* preferences: read, change one stream for the device, read back from disk */
	assert(syncd_client_call(c, "sync.prefs.get", "{\"device\":\"nada\"}", &json) == 0);
	assert(strstr(json, "\"replication\":true") && strstr(json, "\"conflict\":\"device\""));
	assert(strstr(json, "\"tasks\":{\"setting\":\"default\",\"effective\":true"));
	free(json);
	assert(syncd_client_call(c, "sync.prefs.set", "{\"device\":\"nada\",\"streams\":{\"tasks\":\"off\",\"files\":true},\"automatic\":\"off\"}", &json) == 0);
	assert(strstr(json, "\"tasks\":{\"setting\":\"off\",\"effective\":false"));
	free(json);
	sync_device_prefs_t prefs;
	assert(sync_device_prefs_load(g_profiles, "nada", &prefs));
	assert(prefs.stream[SYNC_STREAM_TASKS] == SYNC_PREF_OFF && prefs.stream[SYNC_STREAM_FILES] == SYNC_PREF_ON);
	assert(prefs.automatic == SYNC_PREF_OFF && prefs.stream[SYNC_STREAM_CONTACTS] == SYNC_PREF_DEFAULT);
	assert(syncd_client_call(c, "sync.prefs.set", "{\"device\":\"nada\",\"streams\":{\"email\":\"on\"}}", NULL) == -1);
	assert(syncd_client_call(c, "sync.prefs.set", "{\"device\":\"nada\",\"streams\":{\"tasks\":\"maybe\"}}", NULL) == -1);
	assert(syncd_client_call(c, "sync.prefs.set", "{\"device\":\"ghost\"}", NULL) == -1);
	assert(syncd_client_call(c, "syncd.status", "not an object", NULL) == -1);
	syncd_client_close(c);
	fixture_stop(&f);
}

static void test_store_and_events(void)
{
	fixture_t f;
	fixture_start(&f, "store", -1);

	/* what a sync would have put there */
	syncd_store_sync_t *t = NULL;
	int64_t col = 0;
	assert(syncd_store_sync_begin(f.store, "nada", "nada", 0x7a04054c, STORE_CONFLICT_DEVICE_WINS, &t) == STORE_OK);
	assert(syncd_store_sync_collection(t, STORE_KIND_CONTACTS, NULL, "Contact", 0x2715, &col) == STORE_OK);
	const char *vcf = "BEGIN:VCARD\r\nVERSION:3.0\r\nFN:Ada Lovelace\r\nEND:VCARD\r\n";
	uint8_t rawbytes[300];
	for (size_t i = 0; i < sizeof(rawbytes); i++)
		rawbytes[i] = (uint8_t)(i * 7);
	store_raw_t raw = {.type_id = 0x2715, .object_id = 0x02001230, .payload = rawbytes, .length = sizeof(rawbytes)};
	store_decoded_t dec = {.media_type = "text/vcard", .body = (const uint8_t *)vcf, .length = strlen(vcf),
		.summary = "Ada Lovelace", .decoder_version = 1, .status = STORE_DECODE_OK};
	store_item_info_t ada;
	assert(syncd_store_sync_put(t, col, &raw, &dec, NULL, &ada, NULL) == STORE_OK);
	assert(syncd_store_sync_commit(t, "ok", NULL) == STORE_OK);

	syncd_client_t *c = connect_ok(&f, "editor/1.0");
	syncd_client_t *watcher = connect_ok(&f, "watcher");
	const char *topics[] = {"store.*", "device.connected"};
	assert(syncd_client_subscribe(watcher, topics, 2) == 0);

	syncd_collection_t *cols = NULL;
	size_t n = 0;
	assert(syncd_client_collections(c, NULL, &cols, &n) == 0 && n == 1);
	assert(strcmp(cols[0].kind, "contacts") == 0 && cols[0].items == 1 && cols[0].seq == 1 && cols[0].pending == 0);
	assert(strcmp(cols[0].rra_datastore, "Contact") == 0);
	free(cols);

	syncd_item_t *items = NULL;
	uint64_t cursor = 0;
	bool more = true;
	assert(syncd_client_changes(c, "nada", "contacts", 0, &items, &n, &cursor, &more) == 0);
	assert(n == 1 && cursor == 1 && !more && strcmp(items[0].uid, ada.uid) == 0 && strcmp(items[0].summary, "Ada Lovelace") == 0);
	assert(strcmp(items[0].object_id, "0x02001230") == 0 && !items[0].pending && strcmp(items[0].origin, "device") == 0);
	free(items);
	assert(syncd_client_changes(c, "nada", "tasks", 0, &items, &n, &cursor, &more) == -1);
	assert(strcmp(syncd_client_last_error(c)->code, "not_found") == 0);

	syncd_item_t it;
	assert(syncd_client_get(c, ada.uid, &it) == 0);
	assert(it.text && strcmp(it.text, vcf) == 0 && strcmp(it.media_type, "text/vcard") == 0 && it.raw_length == 300);
	syncd_item_release(&it);

	/* raw payload: whole, and in chunks */
	char *json = NULL, params[400];
	snprintf(params, sizeof(params), "{\"uid\":\"%s\",\"raw\":true,\"decoded\":false}", ada.uid);
	assert(syncd_client_call(c, "store.get", params, &json) == 0);
	assert(strstr(json, "\"raw_data\":\"AAcOFRwj") && !strstr(json, "\"text\""));
	free(json);
	snprintf(params, sizeof(params), "{\"uid\":\"%s\",\"form\":\"raw\",\"offset\":297,\"length\":100}", ada.uid);
	assert(syncd_client_call(c, "store.blob.read", params, &json) == 0);
	assert(strstr(json, "\"length\":3") && strstr(json, "\"total\":300") && strstr(json, "\"eof\":true"));
	free(json);
	snprintf(params, sizeof(params), "{\"uid\":\"%s\",\"form\":\"decoded\",\"offset\":0,\"length\":11}", ada.uid);
	assert(syncd_client_call(c, "store.blob.read", params, &json) == 0);
	assert(strstr(json, "\"data\":\"QkVHSU46VkNBUkQ=\"") && strstr(json, "\"eof\":false"));
	free(json);

	/* edit from the host: revision check, then success, then the event */
	const char *vcf2 = "BEGIN:VCARD\r\nVERSION:3.0\r\nFN:Ada King\r\nEND:VCARD\r\n";
	assert(syncd_client_put_text(c, "nada", "contacts", ada.uid, "text/vcard", vcf2, 40, &it) == -1);
	assert(strcmp(syncd_client_last_error(c)->code, "conflict") == 0);
	assert(syncd_client_last_error(c)->have_current_rev && syncd_client_last_error(c)->current_rev == 1);
	assert(syncd_client_put_text(c, "nada", "contacts", ada.uid, "text/vcard", vcf2, 1, &it) == 0);
	assert(it.rev == 2 && it.pending && strcmp(it.origin, "api") == 0 && strcmp(it.summary, "Ada King") == 0);
	store_item_info_t direct;
	assert(syncd_store_get(f.store, ada.uid, &direct) == STORE_OK && strcmp(direct.origin_detail, "editor/1.0") == 0);

	syncd_event_t ev;
	assert(syncd_client_next_event(watcher, 3000, &ev) == 1);
	assert(strcmp(ev.topic, "store.changed") == 0 && strcmp(ev.device, "nada") == 0 && ev.seq == 1);
	assert(strstr(ev.data_json, "\"kind\":\"contacts\"") && strstr(ev.data_json, "\"seq\":2"));
	free(ev.data_json);

	/* a new item in a collection that did not exist yet, then delete it */
	assert(syncd_client_put_text(c, "nada", "tasks", NULL, "text/calendar", "BEGIN:VCALENDAR\r\nBEGIN:VTODO\r\nSUMMARY;LANGUAGE=en:Buy CF card\r\nEND:VTODO\r\nEND:VCALENDAR\r\n",
		SYNCD_REV_NEW, &it) == 0);
	assert(strlen(it.uid) == 36 && strcmp(it.summary, "Buy CF card") == 0 && it.object_id[0] == '\0');
	assert(syncd_client_delete(c, it.uid, 99) == -1 && strcmp(syncd_client_last_error(c)->code, "conflict") == 0);
	assert(syncd_client_delete(c, it.uid, it.rev) == 0);
	/* the tombstone still returns the last version's text */
	{
		syncd_item_t gone;
		assert(syncd_client_get(c, it.uid, &gone) == 0 && gone.deleted && gone.text && strstr(gone.text, "Buy CF card"));
		syncd_item_release(&gone);
	}
	assert(syncd_client_delete(c, "missing", SYNCD_REV_ANY) == -1);
	assert(syncd_client_changes(c, "nada", "tasks", 0, &items, &n, &cursor, &more) == 0 && n == 1 && items[0].deleted && cursor == 2);
	free(items);
	assert(syncd_client_call(c, "store.put", "{\"device\":\"nada\",\"kind\":\"contacts\",\"media_type\":\"text/vcard\"}", NULL) == -1);
	assert(syncd_client_call(c, "store.put", "{\"device\":\"nada\",\"kind\":\"contacts\",\"media_type\":\"x/y\",\"data\":\"!!!\"}", NULL) == -1);
	assert(syncd_client_call(c, "store.put", "{\"device\":\"nada\",\"kind\":\"contacts\",\"uid\":\"../x\",\"media_type\":\"x/y\",\"text\":\"t\"}", NULL) == -1);
	assert(strcmp(syncd_client_last_error(c)->code, "invalid_params") == 0);

	/* the watcher got one store.changed per write (put, delete), in order; its own calls still work in between */
	assert(syncd_client_call(watcher, "syncd.status", NULL, NULL) == 0);
	assert(syncd_client_next_event(watcher, 3000, &ev) == 1 && strstr(ev.data_json, "\"kind\":\"tasks\"") && ev.seq == 2);
	free(ev.data_json);
	assert(syncd_client_next_event(watcher, 3000, &ev) == 1 && ev.seq == 3);
	free(ev.data_json);
	assert(syncd_client_next_event(watcher, 100, &ev) == 0);

	/* events from the daemon side; topics the watcher did not ask for are not delivered */
	syncd_api_emit(f.api, "device.state", "nada", "{\"state\":\"connecting\"}");
	syncd_api_emit(f.api, "device.connected", "nada", "{\"session\":\"/dev/ttyUSB0\"}");
	assert(syncd_client_next_event(watcher, 3000, &ev) == 1 && strcmp(ev.topic, "device.connected") == 0 && ev.seq == 5);
	free(ev.data_json);

	/* a client that connects later replays what it missed */
	syncd_client_t *late = connect_ok(&f, "late");
	assert(syncd_client_call(late, "events.subscribe", "{\"topics\":[\"device.*\"],\"since\":0}", NULL) == 0);
	assert(syncd_client_next_event(late, 3000, &ev) == 1 && strcmp(ev.topic, "device.state") == 0 && ev.seq == 4);
	free(ev.data_json);
	assert(syncd_client_next_event(late, 3000, &ev) == 1 && ev.seq == 5);
	free(ev.data_json);
	assert(syncd_client_call(late, "events.unsubscribe", NULL, &json) == 0 && strstr(json, "\"topics\":[]"));
	free(json);
	syncd_api_emit(f.api, "device.state", "nada", NULL);
	assert(syncd_client_next_event(late, 100, &ev) == 0);
	syncd_client_close(late);

	/* store.check through the API */
	assert(syncd_client_call(c, "store.check", NULL, &json) == 0 && strstr(json, "\"ok\":true") && strstr(json, "\"index_ok\":true") &&
		strstr(json, "\"orphan_rows\":0") && strstr(json, "\"length_mismatches\":0"));
	free(json);

	/* overflow: a subscriber that does not read loses events, is told so, and the daemon never blocks */
	const char *all[] = {"*"};
	syncd_client_t *slow = connect_ok(&f, "slow");
	assert(syncd_client_subscribe(slow, all, 1) == 0);
	for (int i = 0; i < 3000; i++)
		syncd_api_emit(f.api, "device.state", "nada", "{\"filler\":\"xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx\"}");
	int got = 0, overflow = 0;
	while (syncd_client_next_event(slow, 500, &ev) == 1) {
		got++;
		if (strcmp(ev.topic, "events.overflow") == 0)
			overflow++;
		free(ev.data_json);
	}
	assert(got < 3000 && overflow >= 1);
	assert(syncd_client_call(slow, "syncd.status", NULL, NULL) == 0); /* still a healthy connection */
	syncd_client_close(slow);

	/* stopping with clients still connected does not hang, and they see the close */
	fixture_stop(&f);
	assert(syncd_client_call(c, "syncd.status", NULL, NULL) == -1 && strcmp(syncd_client_last_error(c)->code, "io") == 0);
	syncd_client_close(c);
	syncd_client_close(watcher);
}

static void test_roles(void)
{
	fixture_t f;
	syncd_client_t *c;
	char err[300];

	fixture_start(&f, "reader", API_ROLE_READER);
	c = connect_ok(&f, "r");
	assert(strcmp(syncd_client_role(c), "reader") == 0);
	assert(syncd_client_call(c, "syncd.status", NULL, NULL) == 0);
	char *json = NULL;
	assert(syncd_client_call(c, "syncd.status", NULL, &json) == 0 && !strstr(json, "\"path\"")); /* store path is admin-only */
	free(json);
	assert(syncd_client_put_text(c, "nada", "contacts", NULL, "text/vcard", "x", SYNCD_REV_ANY, NULL) == -1);
	assert(strcmp(syncd_client_last_error(c)->code, "permission_denied") == 0);
	assert(syncd_client_delete(c, "x", SYNCD_REV_ANY) == -1 && strcmp(syncd_client_last_error(c)->code, "permission_denied") == 0);
	assert(syncd_client_call(c, "device.password.provide", "{\"password\":\"x\"}", NULL) == -1);
	assert(strcmp(syncd_client_last_error(c)->code, "permission_denied") == 0);
	syncd_client_close(c);
	fixture_stop(&f);

	fixture_start(&f, "user", API_ROLE_USER);
	c = connect_ok(&f, "u");
	assert(syncd_client_put_text(c, "nada", "contacts", NULL, "text/vcard", "x", SYNCD_REV_ANY, NULL) == 0);
	assert(syncd_client_call(c, "sync.prefs.set", "{\"device\":\"nada\"}", NULL) == -1);
	assert(strcmp(syncd_client_last_error(c)->code, "permission_denied") == 0);
	assert(syncd_client_call(c, "store.check", NULL, NULL) == -1);
	assert(syncd_client_call(c, "syncd.describe", NULL, &json) == 0);
	assert(strstr(json, "{\"name\":\"store.check\",\"role\":\"admin\",\"summary\":\"Verify stored content against its digests\",\"allowed\":false}"));
	free(json);
	syncd_client_close(c);
	fixture_stop(&f);

	/* connected but in no group: refused at the handshake with advice */
	fixture_start(&f, "none", API_ROLE_NONE);
	assert(syncd_client_connect(&c, f.config.socket_path, "x", err, sizeof(err)) == -1 && c == NULL);
	assert(strstr(err, "group"));
	fixture_stop(&f);

	/* role resolution without the test override */
	syncd_api_config_t cfg;
	syncd_api_config_defaults(&cfg);
	assert(syncd_api_role_for(&cfg, 0, 0) == API_ROLE_ADMIN);
	assert(syncd_api_role_for(&cfg, geteuid(), getegid()) == API_ROLE_ADMIN);
	snprintf(cfg.socket_group, sizeof(cfg.socket_group), "no-such-group-xyz");
	assert(syncd_api_role_for(&cfg, 54321, 54321) == API_ROLE_NONE);

	/* a second daemon does not steal a live socket; a nonexistent connect target explains itself */
	fixture_start(&f, "dup", -1);
	assert(syncd_api_server_start(f.api, &f.config, err, sizeof(err)) == NULL && strstr(err, "already serving"));
	fixture_stop(&f);
	assert(syncd_client_connect(&c, "/nonexistent/api.sock", "x", err, sizeof(err)) == -1 && strstr(err, "not running"));
}

static void write_file(const char *path, const char *text)
{
	FILE *fp = fopen(path, "w");
	assert(fp);
	fputs(text, fp);
	fclose(fp);
}

static void test_config(void)
{
	char path[300], err[300];
	snprintf(path, sizeof(path), "%s/api.conf", g_dir);
	syncd_api_config_t cfg;
	syncd_api_config_defaults(&cfg);
	assert(cfg.enabled && cfg.socket_mode == 0660 && strcmp(cfg.socket_group, "syncd") == 0);
	assert(syncd_api_config_load_file(&cfg, "/nonexistent.conf", err, sizeof(err)) == 1);

	write_file(path, "[network]\nenabled = true\nsocket = nonsense # other owners' sections are ignored\n"
					 "[api]\nenabled = false\nsocket = \"/tmp/x.sock\"  # comment\nsocket_group = \"pda\"\nsocket_mode = \"0640\"\n"
					 "admin_group = sudo\n[store]\npath = \"/srv/syncd # not a comment\"\nconflict = \"duplicate\"\n"
					 "[services.sync]\nfiles = true\n");
	assert(syncd_api_config_load_file(&cfg, path, err, sizeof(err)) == 0);
	assert(!cfg.enabled && strcmp(cfg.socket_path, "/tmp/x.sock") == 0 && strcmp(cfg.socket_group, "pda") == 0);
	assert(cfg.socket_mode == 0640 && strcmp(cfg.admin_group, "sudo") == 0 && cfg.conflict == STORE_CONFLICT_DUPLICATE);
	assert(strcmp(cfg.store_path, "/srv/syncd # not a comment") == 0);

	const char *bad[] = {"[api]\nsoket = \"/x\"\n", "[api]\nsocket_mode = \"0666\"\n", "[api]\nsocket_mode = \"abc\"\n",
		"[api]\nsocket = \"relative.sock\"\n", "[store]\nconflict = \"newest\"\n", "[store]\npath = \"var\"\n",
		"[api]\nenabled = maybe\n", "[api\nenabled = true\n", "[store]\njust a line\n"};
	for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		syncd_api_config_t before = cfg;
		write_file(path, bad[i]);
		assert(syncd_api_config_load_file(&cfg, path, err, sizeof(err)) == -1 && err[0]);
		assert(memcmp(&before, &cfg, sizeof(cfg)) == 0); /* a bad file changes nothing */
	}
}

int main(void)
{
	char tmpl[] = "/tmp/syncd-api-test-XXXXXX";
	assert(mkdtemp(tmpl));
	snprintf(g_dir, sizeof(g_dir), "%s", tmpl);
	snprintf(g_profiles, sizeof(g_profiles), "%s/devices", g_dir);
	snprintf(g_conf, sizeof(g_conf), "%s/syncd.conf", g_dir);
	assert(mkdir(g_profiles, 0700) == 0);
	write_file(g_conf, "[services]\nrra_enabled = true\n[services.sync]\nautomatic = false\n");

	device_profile_t p;
	memset(&p, 0, sizeof(p));
	snprintf(p.name, sizeof(p.name), "nada");
	snprintf(p.platform_name, sizeof(p.platform_name), "HP");
	snprintf(p.model_name, sizeof(p.model_name), "Jornada 720");
	snprintf(p.pseudo_guid, sizeof(p.pseudo_guid), "{pseudo-guid-value}");
	snprintf(p.cached_password, sizeof(p.cached_password), "hunter2");
	p.current_partner_id = 0x7a04054c;
	p.last_seen = 1797638400;
	assert(device_registry_upsert(g_profiles, &p) == DEVICE_REGISTRY_NEW);

	test_config();
	test_protocol();
	test_devices_and_prefs();
	test_store_and_events();
	test_roles();

	char cmd[300];
	snprintf(cmd, sizeof(cmd), "rm -rf %s", g_dir);
	if (system(cmd) != 0)
		return 1;
	printf("api: all tests passed\n");
	return 0;
}
