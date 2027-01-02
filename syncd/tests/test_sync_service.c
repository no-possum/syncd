/* SPDX-License-Identifier: MIT */
/*
 * The sync service and the CLI-over-API method inside a real API runtime:
 * a store and api.sock in /tmp, a READY session published in the session
 * directory, and the engine reaching the stateful fake device through the
 * service's test seam (no RAPI, no TCP ports).
 */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "../../rra/tests/fake_write_device.h"

#include "../../api/api_runtime.h"
#include "../../client/syncd_client.h"
#include "../../identity/session_directory.h"
#include "../../rra/replication/rra_file_object.h"
#include "../device_ops.h"
#include "../sync_service.h"
#include "../sync_service_test.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/stat.h>
#include <unistd.h>

#define RAPI_TEST_PORT 19940
#define RRA_TEST_PORT 19941

static const rra_write_policy_t GATE_ALL = { true, true, true };
static fwd_t g_dev;
static int g_engine_runs;

static rra_status_t pair_run(void *ctx, const rra_read_plan_t *plan, rra_session_body_fn body, void *body_ctx,
	rra_transaction_report_t *report)
{
	(void)ctx;
	memset(report, 0, sizeof(*report));
	int c[2], d[2];
	assert(socketpair(AF_UNIX, SOCK_STREAM, 0, c) == 0 && socketpair(AF_UNIX, SOCK_STREAM, 0, d) == 0);
	fwd_start(&g_dev, c[1], d[1]);
	rra_session_t *s = NULL;
	assert(rra_session_create(c[0], d[0], NULL, &s) == RRA_OK);
	s->io_timeout_ms = 1500;
	rra_session_set_write_policy(s, &GATE_ALL);
	report->stage = RRA_TX_READ;
	rra_status_t st = rra_read_run(s, plan, &report->read);
	if (st == RRA_OK && body) {
		report->stage = RRA_TX_BODY;
		st = body(body_ctx, s, &report->read);
		report->read.counters = s->counters;
	}
	if (st == RRA_OK)
		report->stage = RRA_TX_DONE;
	rra_session_close(s);
	fwd_join(&g_dev);
	return report->status = st;
}

/* what the service would do with RAPI, minus RAPI */
static void hook_run(void *ctx, const sync_engine_options_t *options, sync_engine_report_t *report)
{
	(void)ctx;
	g_engine_runs++;
	sync_engine_options_t o = *options;
	o.notify_idle_ms = 80;
	o.ack_settle_ms = 30;
	sync_engine_run(pair_run, NULL, &o, report);
}

/* ---- a fake RAPI server for the real (RAPI-activated) path: answers
 * CeStartReplication by making the fake device dial the service's RRA
 * listener, and every other call (the time-zone registry read) with
 * "not found". ---- */
static int g_rapi_listen = -1;
static int g_rapi_starts, g_rapi_other;

static int dial(uint16_t port)
{
	int fd = socket(AF_INET, SOCK_STREAM, 0);
	struct sockaddr_in dst = { .sin_family = AF_INET, .sin_port = htons(port) };
	inet_pton(AF_INET, "127.0.0.1", &dst.sin_addr);
	if (connect(fd, (struct sockaddr *)&dst, sizeof(dst)) != 0) {
		close(fd);
		return -1;
	}
	return fd;
}

static void *rapi_server(void *arg)
{
	(void)arg;
	for (;;) {
		int conn = accept(g_rapi_listen, NULL, NULL);
		if (conn < 0)
			break;
		bool started = false;
		for (;;) {
			uint8_t hdr[4], body[512], reply[12];
			if (!fd_read_all(conn, hdr, 4))
				break;
			uint32_t size = rra_get_u32(hdr);
			assert(size >= 4 && size <= sizeof(body) && fd_read_all(conn, body, size));
			rra_put_u32(reply, 8);
			rra_put_u32(reply + 4, 0);
			if (rra_get_u32(body) == 0x38) {
				g_rapi_starts++;
				int cmd = dial(RRA_TEST_PORT);
				int data = cmd >= 0 ? dial(RRA_TEST_PORT) : -1;
				assert(cmd >= 0 && data >= 0); /* the listener was up before CeStartReplication */
				fwd_start(&g_dev, cmd, data);
				started = true;
				rra_put_u32(reply + 8, 0);
			} else {
				g_rapi_other++;
				rra_put_u32(reply + 8, 2); /* ERROR_FILE_NOT_FOUND */
			}
			assert(fd_write_all(conn, reply, sizeof(reply)));
		}
		close(conn);
		if (started)
			fwd_join(&g_dev);
	}
	return NULL;
}

static void add_file(uint32_t id, const char *path, const char *content)
{
	uint8_t *p = NULL;
	size_t n = 0;
	assert(rra_file_object_encode(RRA_FILE_ATTR_FILE, path, (const uint8_t *)content, strlen(content), &p, &n) == RRA_OK);
	fwd_add(&g_dev, id, p, n, true);
	free(p);
}

static void write_file(const char *path, const char *text, mode_t mode)
{
	FILE *f = fopen(path, "w");
	assert(f);
	fputs(text, f);
	fclose(f);
	chmod(path, mode);
}

static void test_config(const char *dir)
{
	sync_service_config_t c;
	char path[300], err[200] = "";
	sync_service_config_defaults(&c);
	assert(c.acknowledge && !c.push && !c.push_deletes && !c.push_pim && c.settle_seconds == 3);
	snprintf(path, sizeof(path), "%s/nope.conf", dir);
	assert(sync_service_config_load_file(&c, path, err, sizeof(err)) == 1);
	snprintf(path, sizeof(path), "%s/a.conf", dir);
	write_file(path, "[api]\nenabled = true\n[sync]\nacknowledge = false # why\npush = yes\npush_deletes = \"on\"\npush_pim = true\n"
		"settle_seconds = 0\n[services.sync]\nautomatic = true\n", 0600);
	assert(sync_service_config_load_file(&c, path, err, sizeof(err)) == 0);
	assert(!c.acknowledge && c.push && c.push_deletes && c.push_pim && c.settle_seconds == 0);
	write_file(path, "[sync]\npush = maybe\n", 0600);
	sync_service_config_defaults(&c);
	assert(sync_service_config_load_file(&c, path, err, sizeof(err)) == -1 && strstr(err, "push") && !c.push);
	write_file(path, "[sync]\npsuh = true\n", 0600); /* a typo must not silently leave a switch at its default */
	assert(sync_service_config_load_file(&c, path, err, sizeof(err)) == -1 && strstr(err, "unknown key"));
}

static void test_classify(void)
{
	char why[200];
#define ROLE(...) device_ops_classify((const char *const[]){__VA_ARGS__}, (int)(sizeof((const char *const[]){__VA_ARGS__}) / sizeof(char *)), why, sizeof(why))
	assert(ROLE("status") == API_ROLE_READER);
	assert(ROLE("devices") == API_ROLE_READER);
	assert(ROLE("partnership", "list") == API_ROLE_READER);
	assert(ROLE("partnerships", "show", "nada", "--raw") == API_ROLE_READER);
	assert(ROLE("sync", "types", "my device") == API_ROLE_READER);
	assert(ROLE("partnership", "create", "--name", "pi", "--slot", "2", "--streams", "files,tasks") == API_ROLE_ADMIN);
	assert(ROLE("partnership", "delete", "1", "--yes") == API_ROLE_ADMIN);
	assert(ROLE("device", "forget", "nada", "-y") == API_ROLE_ADMIN);
	assert(ROLE("sync", "disable", "tasks") == API_ROLE_ADMIN);
	/* refused: anything that names a file, socket, descriptor, address or password */
	assert(ROLE("status", "--profile-dir", "/tmp/x") == 0 && strstr(why, "--profile-dir"));
	assert(ROLE("status", "--config", "/etc/shadow") == 0);
	assert(ROLE("status", "--control-socket", "/tmp/s") == 0);
	assert(ROLE("device", "info", "--ip", "10.0.0.1") == 0);
	assert(ROLE("device", "info", "--password-fd", "3") == 0);
	assert(ROLE("device", "info", "-W") == 0);
	assert(ROLE("device", "info", "--rapi-port", "1") == 0);
	assert(ROLE("partnership", "create", "--name") == 0);
	assert(ROLE("partnership", "create", "--name", "--yes") == 0);
	assert(ROLE("password", "provide") == 0 && strstr(why, "device.password.provide"));
	assert(ROLE("sync", "now") == 0);
	assert(ROLE("frobnicate") == 0 && ROLE("sync", "frob") == 0 && ROLE("--yes") == 0);
	assert(ROLE("status", "bad\narg") == 0);
#undef ROLE
}

static bool wait_event(syncd_client_t *c, const char *topic, char *data, size_t data_size)
{
	for (int i = 0; i < 200; i++) {
		syncd_event_t ev;
		int rc = syncd_client_next_event(c, 100, &ev);
		assert(rc >= 0);
		if (rc == 1) {
			bool hit = strcmp(ev.topic, topic) == 0;
			if (hit && data)
				snprintf(data, data_size, "%s", ev.data_json ? ev.data_json : "");
			free(ev.data_json);
			if (hit)
				return true;
		}
	}
	return false;
}

/* ---- live mode through the service and the public API ---- */

static void live_device_acts(void *fwd, char what)
{
	fwd_t *d = fwd;
	uint32_t id = 0x0f004444;
	if (what != 'c')
		return;
	uint8_t *p = NULL;
	size_t n = 0;
	assert(rra_file_object_encode(RRA_FILE_ATTR_FILE, "live.txt", (const uint8_t *)"live", 4, &p, &n) == RRA_OK);
	fwd_add(d, id, p, n, true);
	free(p);
	fd_send_notify_ids(d->cmd_fd, RRA_NOTIFY_UPDATE, FWD_FILE_TYPE, 1, &id, 1, false);
}

static bool status_has(syncd_client_t *c, const char *needle)
{
	for (int i = 0; i < 300; i++) {
		char *json = NULL;
		assert(syncd_client_call(c, "sync.status", "{\"device\":\"nada\"}", &json) == 0);
		bool hit = strstr(json, needle) != NULL;
		free(json);
		if (hit)
			return true;
		usleep(10 * 1000);
	}
	return false;
}

static void wait_reason(syncd_client_t *c, const char *reason, char *data, size_t size)
{
	char want[40];
	snprintf(want, sizeof(want), "\"reason\":\"%s\"", reason);
	do
		assert(wait_event(c, "sync.finished", data, size));
	while (!strstr(data, want));
}

static void test_live_service(const char *dir, const device_profile_t *profile)
{
	char conf[200], sock[200], text[1200], data[4000], err[200] = "";
	snprintf(conf, sizeof(conf), "%s/live.conf", dir);
	snprintf(sock, sizeof(sock), "%s/live.sock", dir);
	snprintf(text, sizeof(text),
		"[api]\nsocket = \"%s\"\nsocket_group = \"\"\n[store]\npath = \"%s/livestore\"\nconflict = \"device\"\n"
		"[services.sync]\nautomatic = true\n[sync]\nacknowledge = true\npush = true\nsettle_seconds = 0\nlive = true\n",
		sock, dir);
	write_file(conf, text, 0600);

	fwd_free(&g_dev);
	memset(&g_dev, 0, sizeof(g_dev));
	g_dev.next_id = 0x0f002000;
	g_dev.put_reports_unchanged = true;
	g_dev.have_ctl = true;
	g_dev.on_ctl = live_device_acts;
	assert(pipe(g_dev.ctl) == 0);
	add_file(0x0f001d76, "BIO.TXT", "hello");
	g_engine_runs = 0;

	assert(syncd_api_runtime_start(conf, dir));
	static const struct sync_service_test_hooks hooks = { .run = hook_run, .live_quiet_ms = 50,
		.live_max_wait_ms = 300, .live_retry_ms = 50 };
	sync_service_set_test_hooks(&hooks);
	assert(sync_service_start(dir, conf));
	syncd_client_t *c = NULL;
	assert(syncd_client_connect(&c, sock, "test", err, sizeof(err)) == 0);
	const char *topics[] = { "sync.*" };
	assert(syncd_client_subscribe(c, topics, 1) == 0);

	assert(session_directory_publish_profile("/dev/ttyUSB0", profile, "192.168.131.1", "192.168.131.129", 0,
		SESSION_STATE_READY));
	sync_service_device_state("/dev/ttyUSB0", "ready", "nada");
	wait_reason(c, "automatic", data, sizeof(data));
	assert(status_has(c, "\"live\":\"watching\""));
	assert(status_has(c, "\"running\":false"));

	/* a change on the device arrives by itself */
	assert(write(g_dev.ctl[1], "c", 1) == 1);
	wait_reason(c, "live", data, sizeof(data));
	assert(strstr(data, "\"created\":1") && strstr(data, "\"acknowledged\":1"));

	/* a host write through the API reaches the device by itself */
	char *json = NULL;
	assert(syncd_client_call(c, "store.put",
		"{\"device\":\"nada\",\"kind\":\"files\",\"media_type\":\"text/plain\",\"path\":\"h.txt\",\"text\":\"host\"}", &json) == 0);
	free(json);
	wait_reason(c, "live", data, sizeof(data));
	assert(strstr(data, "\"pushed_created\":1") && g_dev.puts_new == 1);

	/* sync.run while watching is served by the held session; with nothing to do it still returns */
	assert(status_has(c, "\"live\":\"watching\""));
	assert(syncd_client_call(c, "sync.run", "{\"device\":\"nada\",\"wait\":true,\"timeout_seconds\":10}", &json) == 0);
	assert(strstr(json, "\"timed_out\":false"));
	free(json);
	assert(g_engine_runs == 1);
	/* --full starts over */
	assert(syncd_client_call(c, "sync.run",
		"{\"device\":\"nada\",\"full\":true,\"wait\":true,\"timeout_seconds\":10}", &json) == 0);
	assert(strstr(json, "\"timed_out\":false"));
	free(json);
	assert(g_engine_runs == 2);

	/* the link drops while the device is still READY: a new catch-up follows */
	assert(status_has(c, "\"live\":\"watching\""));
	assert(write(g_dev.ctl[1], "X", 1) == 1);
	wait_reason(c, "retry", data, sizeof(data));
	assert(g_engine_runs == 3 && status_has(c, "\"live\":\"watching\""));

	/* undock */
	sync_service_device_state("/dev/ttyUSB0", "closing", "nada");
	session_directory_remove("/dev/ttyUSB0");
	assert(status_has(c, "\"live\":\"off\""));
	assert(g_engine_runs == 3 && g_dev.forbidden == 0);

	syncd_client_close(c);
	sync_service_stop();
	syncd_api_runtime_stop();
	close(g_dev.ctl[0]);
	close(g_dev.ctl[1]);
}

int main(void)
{
	char dir[128], conf[200], sock[200], script[200], text[1200];
	snprintf(dir, sizeof(dir), "/tmp/test_sync_service.%d", (int)getpid());
	assert(mkdir(dir, 0700) == 0);
	test_config(dir);
	test_classify();

	snprintf(conf, sizeof(conf), "%s/syncd.conf", dir);
	snprintf(sock, sizeof(sock), "%s/api.sock", dir);
	snprintf(script, sizeof(script), "%s/fake-syncd", dir);
	snprintf(text, sizeof(text),
		"[api]\nsocket = \"%s\"\nsocket_group = \"\"\n[store]\npath = \"%s/store\"\nconflict = \"device\"\n"
		"[services.sync]\nautomatic = true\n[sync]\nacknowledge = true\npush = true\nsettle_seconds = 0\n", sock, dir);
	write_file(conf, text, 0600);
	/* stands in for the syncd binary cli.run executes: shows its arguments and environment */
	write_file(script, "#!/bin/sh\necho \"args: $*\"\necho \"api=$SYNCD_API_SOCKET secret=${SYNCD_PASSWORD:-none}\"\n"
		"echo oops >&2\nexit 3\n", 0700);
	setenv("SYNCD_PASSWORD", "must-not-leak", 1);

	/* the service refuses to start without the API (no store) */
	assert(!sync_service_start(dir, conf));
	assert(sync_service_request("nada", false, "test", NULL, 0) == SYNC_REQUEST_UNAVAILABLE);

	assert(syncd_api_runtime_start(conf, dir));
	static const struct sync_service_test_hooks hooks = { .run = hook_run };
	sync_service_set_test_hooks(&hooks);
	assert(sync_service_start(dir, conf));
	device_ops_set_executable(script);
	device_ops_set_control_socket("/tmp/ctl.sock");
	assert(device_ops_start(dir, conf));

	char err[200] = "";
	syncd_client_t *c = NULL;
	assert(syncd_client_connect(&c, sock, "test", err, sizeof(err)) == 0);
	assert(syncd_client_has(c, "sync.run") && syncd_client_has(c, "cli.run"));
	const char *topics[] = { "sync.*", "store.changed" };
	assert(syncd_client_subscribe(c, topics, 2) == 0);
	char *json = NULL;
	assert(syncd_client_call(c, "syncd.describe", NULL, &json) == 0);
	assert(strstr(json, "\"sync.run\"") && strstr(json, "\"sync.status\"") && strstr(json, "\"cli.run\"") &&
		strstr(json, "sync.finished"));
	free(json);

	/* nothing connected yet */
	assert(syncd_client_call(c, "sync.run", "{}", &json) != 0);
	assert(!strcmp(syncd_client_last_error(c)->code, "not_connected"));
	assert(syncd_client_call(c, "sync.status", NULL, &json) == 0 && strstr(json, "\"devices\":[]") &&
		strstr(json, "\"push\":true") && strstr(json, "\"push_deletes\":false") &&
		strstr(json, "\"push_pim\":false"));
	free(json);

	/* a device connects: automatic sync starts by itself */
	memset(&g_dev, 0, sizeof(g_dev));
	g_dev.next_id = 0x0f002000;
	g_dev.put_reports_unchanged = true;
	add_file(0x0f001d76, "BIO.TXT", "hello");
	add_file(0x0f001f45, "CAPT0000.BMP", "bitmap");
	device_profile_t profile;
	memset(&profile, 0, sizeof(profile));
	snprintf(profile.name, sizeof(profile.name), "nada");
	profile.current_partner_id = 0x7a04054c;
	snprintf(profile.pseudo_guid, sizeof(profile.pseudo_guid), "{00000000-0000-0000-0000-000000000001}");
	assert(device_registry_upsert(dir, &profile) != DEVICE_REGISTRY_ERROR);
	assert(session_directory_publish_profile("/dev/ttyUSB0", &profile, "192.168.131.1", "192.168.131.129", 0,
		SESSION_STATE_READY));
	sync_service_device_state("/dev/ttyUSB0", "ready", "nada");
	char data[2000];
	assert(wait_event(c, "sync.finished", data, sizeof(data)));
	assert(strstr(data, "\"reason\":\"automatic\"") && strstr(data, "\"result\":\"ok\"") &&
		strstr(data, "\"created\":2") && strstr(data, "\"acknowledged\":2"));
	assert(g_engine_runs == 1 && g_dev.acks == 2);
	assert(syncd_client_call(c, "sync.status", "{\"device\":\"nada\"}", &json) == 0);
	assert(strstr(json, "\"running\":false") && strstr(json, "\"runs\":1") && strstr(json, "\"last\":{"));
	free(json);
	syncd_collection_t *cols = NULL;
	size_t ncols = 0;
	assert(syncd_client_collections(c, "nada", &cols, &ncols) == 0);
	bool files_ok = false;
	for (size_t i = 0; i < ncols; i++) /* the device also announces Contact and Appointment: empty collections */
		if (!strcmp(cols[i].kind, "files"))
			files_ok = cols[i].items == 2 && cols[i].pending == 0;
		else
			assert(cols[i].items == 0);
	assert(files_ok);
	free(cols);

	/* a host-side file through the API, then sync.run with wait: it reaches the device */
	assert(syncd_client_call(c, "store.put",
		"{\"device\":\"nada\",\"kind\":\"files\",\"media_type\":\"text/plain\",\"path\":\"note.txt\",\"text\":\"from the host\"}", &json) == 0);
	free(json);
	assert(syncd_client_call(c, "sync.run", "{\"device\":\"nada\",\"wait\":true}", &json) == 0);
	assert(strstr(json, "\"started\":true") && strstr(json, "\"timed_out\":false") && strstr(json, "\"pushed_created\":1") &&
		strstr(json, "\"reason\":\"api\""));
	free(json);
	assert(g_engine_runs == 2 && g_dev.puts_new == 1 && g_dev.count == 3);

	/* a stream switched off for the device is not run; everything off = refused */
	assert(syncd_client_call(c, "sync.prefs.set", "{\"device\":\"nada\",\"streams\":{\"files\":\"off\",\"contacts\":\"off\","
		"\"calendar\":\"off\",\"tasks\":\"off\"}}", &json) == 0);
	free(json);
	assert(syncd_client_call(c, "sync.run", "{\"device\":\"nada\"}", &json) != 0);
	assert(!strcmp(syncd_client_last_error(c)->code, "disabled") && g_engine_runs == 2);
	assert(syncd_client_call(c, "sync.run", "{\"device\":\"nobody\"}", &json) != 0);
	assert(!strcmp(syncd_client_last_error(c)->code, "not_connected"));

	/* cli.run: the daemon executes the command with its own settings and a clean environment */
	assert(syncd_client_call(c, "cli.run", "{\"argv\":[\"partnership\",\"list\",\"my device\"]}", &json) == 0);
	assert(strstr(json, "\"exit\":3") && strstr(json, "args: partnership list my device --control-socket /tmp/ctl.sock "
		"--profile-dir ") && strstr(json, "--config ") && strstr(json, "oops"));
	assert(strstr(json, "secret=none") && !strstr(json, "must-not-leak") && strstr(json, sock));
	free(json);
	assert(syncd_client_call(c, "cli.run", "{\"argv\":[\"status\",\"--config\",\"/etc/shadow\"]}", &json) != 0);
	assert(!strcmp(syncd_client_last_error(c)->code, "invalid_params"));
	assert(syncd_client_call(c, "cli.run", "{\"argv\":[\"password\",\"provide\"]}", &json) != 0);
	assert(syncd_client_call(c, "cli.run", "{\"argv\":\"status\"}", &json) != 0);
	assert(syncd_client_call(c, "cli.run", "{}", &json) != 0);

	/* ---- the REAL path: own RAPI session, CeStartReplication, RRA listener, engine ---- */
	g_rapi_listen = socket(AF_INET, SOCK_STREAM, 0);
	int one = 1;
	setsockopt(g_rapi_listen, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	struct sockaddr_in addr = { .sin_family = AF_INET, .sin_port = htons(RAPI_TEST_PORT) };
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	assert(bind(g_rapi_listen, (struct sockaddr *)&addr, sizeof(addr)) == 0 && listen(g_rapi_listen, 4) == 0);
	pthread_t rapi_thread;
	pthread_create(&rapi_thread, NULL, rapi_server, NULL);
	static const struct sync_service_test_hooks real = { .rapi_port = RAPI_TEST_PORT, .rra_port = RRA_TEST_PORT,
		.notify_idle_ms = 100, .accept_timeout_ms = 3000 };
	sync_service_set_test_hooks(&real);
	assert(session_directory_publish_profile("/dev/ttyUSB0", &profile, "127.0.0.1", "127.0.0.1", 0, SESSION_STATE_READY));
	assert(syncd_client_call(c, "sync.prefs.set", "{\"device\":\"nada\",\"streams\":{\"files\":\"default\"}}", &json) == 0);
	free(json);
	add_file(0x0f003333, "late.txt", "added on the device");
	size_t acks_before = g_dev.acks;
	assert(syncd_client_call(c, "sync.run", "{\"device\":\"nada\",\"wait\":true}", &json) == 0);
	assert(strstr(json, "\"result\":\"ok\"") && strstr(json, "\"created\":1") && strstr(json, "\"acknowledged\":1"));
	assert(strstr(json, "\"partner_id\":\"0x7a04054c\""));
	free(json);
	assert(g_rapi_starts == 1 && g_rapi_other >= 1 && g_dev.acks == acks_before + 1 && g_engine_runs == 2);
	/* the device's RAPI service is gone: a clear failure, nothing hangs */
	shutdown(g_rapi_listen, SHUT_RDWR);
	close(g_rapi_listen);
	pthread_join(rapi_thread, NULL);

	/* the device goes away: requests are refused again, shutdown is clean */
	sync_service_device_state("/dev/ttyUSB0", "closing", "nada");
	session_directory_remove("/dev/ttyUSB0");
	assert(sync_service_request("nada", false, "test", NULL, 0) == SYNC_REQUEST_NOT_CONNECTED);
	syncd_client_close(c);
	sync_service_stop();
	syncd_api_runtime_stop();

	test_live_service(dir, &profile);
	fwd_free(&g_dev);

	char cmd[200];
	snprintf(cmd, sizeof(cmd), "rm -rf %s", dir);
	if (system(cmd) != 0)
		return 1;
	printf("sync service: all tests passed\n");
	return 0;
}
