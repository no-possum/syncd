/* SPDX-License-Identifier: MIT */
/*
 * test_control_server.c — the control socket's query verbs and the daemon-mode
 * password hand-off, with a fake DCCM device on a socketpair. No ports.
 */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "../control_server.h"
#include "../../identity/session_directory.h"
#include "../../support/byteorder.h"
#include "../../support/wstr.h"

#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

static char g_dir[128];

/* Runs one request through control_server_try_handle() and returns the reply. */
static bool ask(const char *request, char *reply, size_t reply_size)
{
	int fds[2];
	assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
	bool handled = control_server_try_handle(fds[0], request, strlen(request), g_dir);
	close(fds[0]);
	size_t len = 0;
	ssize_t n;
	while ((n = read(fds[1], reply + len, reply_size - 1 - len)) > 0)
		len += (size_t)n;
	reply[len] = '\0';
	close(fds[1]);
	return handled;
}

static void test_hex(void)
{
	char hex[64], back[32];
	assert(control_hex_encode("a b\t!", hex, sizeof(hex)) && strcmp(hex, "6120620921") == 0);
	assert(control_hex_decode(hex, back, sizeof(back)) && strcmp(back, "a b\t!") == 0);
	assert(!control_hex_decode("abc", back, sizeof(back)));   /* odd */
	assert(!control_hex_decode("zz", back, sizeof(back)));    /* not hex */
	assert(!control_hex_decode("6100", back, sizeof(back)));  /* embedded NUL */
	assert(!control_hex_encode("too long", hex, 8));
	assert(!control_hex_decode("61626364", back, 4));
	printf("ok: hex codec\n");
}

static void test_status_and_passthrough(void)
{
	char reply[2048];
	/* The udev shim's verbs are NOT ours: untouched, nothing written. */
	assert(!ask("ATTACH /devices/x /dev/ttyUSB0\n", reply, sizeof(reply)) && reply[0] == '\0');
	assert(!ask("REMOVE /devices/x\n", reply, sizeof(reply)) && reply[0] == '\0');
	assert(!ask("STATUSX\n", reply, sizeof(reply)));
	assert(!ask("PASSWORD\n", reply, sizeof(reply)));

	assert(ask("PING\n", reply, sizeof(reply)) && strcmp(reply, "OK\n") == 0);

	assert(ask("STATUS\n", reply, sizeof(reply)));
	assert(strstr(reply, "daemon\tpid=") && strstr(reply, g_dir) && !strstr(reply, "session\t"));
	assert(strcmp(reply + strlen(reply) - 3, "OK\n") == 0);

	device_profile_t p;
	memset(&p, 0, sizeof(p));
	snprintf(p.name, sizeof(p.name), "My\tJornada"); /* a tab must not break the framing */
	snprintf(p.model_name, sizeof(p.model_name), "HP Jornada 720");
	snprintf(p.pseudo_guid, sizeof(p.pseudo_guid), "{guid}");
	p.current_partner_id = 0x1234;
	assert(session_directory_publish_profile("/dev/ttyUSB0", &p, "192.168.131.1", "192.168.131.129", 0x5a,
		SESSION_STATE_READY));
	assert(ask("STATUS\r\n", reply, sizeof(reply)));
	assert(strstr(reply, "session\tid=/dev/ttyUSB0\tstate=ready\tname=My Jornada\tmodel=HP Jornada 720\t"
		"guid={guid}\tlocal=192.168.131.1\tremote=192.168.131.129\tkey=90\tpartner=4660\tsince="));

	session_entry_t e;
	assert(session_directory_find("my\tjornada", -1, &e) == 1 && e.pw_key == 0x5a);
	assert(session_directory_find(NULL, SESSION_STATE_NEED_PASSWORD, &e) == 0);
	assert(session_directory_find("nope", -1, &e) == 0);

	/* Nobody is waiting for a password. */
	assert(ask("PASSWORD - 6869\n", reply, sizeof(reply)) && strncmp(reply, "ERR ", 4) == 0);
	assert(ask("PASSWORD - zz\n", reply, sizeof(reply)) && strncmp(reply, "ERR ", 4) == 0);
	assert(ask("PASSWORD -\n", reply, sizeof(reply)) && strncmp(reply, "ERR ", 4) == 0);

	session_directory_remove("/dev/ttyUSB0");
	session_directory_remove("/dev/ttyUSB0"); /* idempotent */
	assert(session_directory_find(NULL, -1, &e) == 0);
	printf("ok: STATUS / PING, and ATTACH/REMOVE left alone\n");
}

/* ---- fake locked device on a socketpair ---- */

static uint8_t *build_info_packet(const char *device_name, size_t *out_size)
{
	wchar16_t *wide = wstr_from_utf8(device_name);
	size_t units = wstr_strlen(wide), header = 36, name_field = (units + 1) * 2;
	size_t total = header + name_field + 2;
	uint8_t *buf = calloc(1, total);
	buf[4] = 3;
	uint32_t off = htole32((uint32_t)header), empty = htole32((uint32_t)(header + name_field));
	memcpy(buf + 24, &off, 4);
	memcpy(buf + 28, &empty, 4);
	memcpy(buf + 32, &empty, 4);
	for (size_t i = 0; i < units; i++) {
		uint16_t c = htole16(wide[i]);
		memcpy(buf + header + i * 2, &c, 2);
	}
	wstr_free(wide);
	*out_size = total;
	return buf;
}

typedef struct {
	int fd;
	uint8_t key;
	const char *good_password;
	int attempts_seen;
} fake_device_t;

/* Answers password attempts until the host hangs up. */
static void *device_main(void *arg)
{
	fake_device_t *d = arg;
	for (;;) {
		uint16_t size_le;
		if (recv(d->fd, &size_le, 2, MSG_WAITALL) != 2)
			break;
		uint16_t size = letoh16(size_le);
		uint8_t enc[512];
		assert(size <= sizeof(enc) && recv(d->fd, enc, size, MSG_WAITALL) == (ssize_t)size);
		for (uint16_t i = 0; i < size; i++)
			enc[i] ^= d->key;
		char *utf8 = wstr_to_utf8((wchar16_t *)enc, size / 2 - 1);
		uint16_t verdict = htole16(strcmp(utf8, d->good_password) == 0 ? 1 : 0);
		free(utf8);
		d->attempts_seen++;
		send(d->fd, &verdict, 2, 0);
	}
	return NULL;
}

static dccm_control_conn_t *locked_conn(fake_device_t *d, pthread_t *thread, const char *name)
{
	int fds[2];
	assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
	d->fd = fds[0];
	d->attempts_seen = 0;
	uint32_t challenge = htole32(512u + d->key);
	send(fds[0], &challenge, 4, 0);
	size_t size;
	uint8_t *packet = build_info_packet(name, &size);
	uint32_t size_le = htole32((uint32_t)size);
	send(fds[0], &size_le, 4, 0);
	send(fds[0], packet, size, 0);
	free(packet);

	dccm_control_conn_t *conn = dccm_control_conn_new(fds[1]);
	assert(dccm_control_conn_step(conn, 5) == DCCM_STEP_PROGRESS);
	assert(dccm_control_conn_step(conn, 5) == DCCM_STEP_NEED_PASSWORD);
	assert(pthread_create(thread, NULL, device_main, d) == 0);
	return conn;
}

typedef struct {
	const char *session_id;
	dccm_control_conn_t *conn;
	device_profile_t profile;
	int timeout, max_attempts;
	volatile sig_atomic_t stop;
	bool result;
} waiter_t;

static void *waiter_main(void *arg)
{
	waiter_t *w = arg;
	w->result = control_server_await_password(w->session_id, w->conn, &w->profile, "192.168.131.1",
		"192.168.131.129", g_dir, w->timeout, w->max_attempts, &w->stop, NULL);
	return NULL;
}

static void wait_for_state(const char *id, session_state_t state)
{
	session_entry_t e;
	for (int i = 0; i < 500; i++) {
		if (session_directory_find(id, state, &e) == 1)
			return;
		usleep(10 * 1000);
	}
	assert(!"session never reached the expected state");
}

static void test_password_handoff(void)
{
	fake_device_t dev = { .key = 0x5a, .good_password = "hunter2" };
	pthread_t dev_thread, wait_thread;
	waiter_t w = { .session_id = "/dev/ttyUSB3", .timeout = 30, .max_attempts = 3 };
	w.conn = locked_conn(&dev, &dev_thread, "Locked");
	snprintf(w.profile.name, sizeof(w.profile.name), "Locked");
	snprintf(w.profile.pseudo_guid, sizeof(w.profile.pseudo_guid), "{locked}");
	assert(pthread_create(&wait_thread, NULL, waiter_main, &w) == 0);
	wait_for_state("/dev/ttyUSB3", SESSION_STATE_NEED_PASSWORD);

	char reply[512], request[256], sel[64], pw[64];
	assert(ask("STATUS\n", reply, sizeof(reply)) && strstr(reply, "state=need-password") && strstr(reply, "key=90"));

	/* Wrong selector, then a wrong password (session keeps waiting), then the right one by name. */
	control_hex_encode("SomeoneElse", sel, sizeof(sel));
	control_hex_encode("hunter2", pw, sizeof(pw));
	snprintf(request, sizeof(request), "PASSWORD %s %s\n", sel, pw);
	assert(ask(request, reply, sizeof(reply)) && strstr(reply, "ERR no session is waiting"));
	assert(dev.attempts_seen == 0);

	control_hex_encode("wrong guess", pw, sizeof(pw));
	snprintf(request, sizeof(request), "PASSWORD - %s\n", pw);
	assert(ask(request, reply, sizeof(reply)) && strstr(reply, "ERR rejected by the device"));
	assert(dev.attempts_seen == 1);
	wait_for_state("/dev/ttyUSB3", SESSION_STATE_NEED_PASSWORD);

	control_hex_encode("locked", sel, sizeof(sel)); /* device name, case-insensitive */
	control_hex_encode("hunter2", pw, sizeof(pw));
	snprintf(request, sizeof(request), "PASSWORD %s %s\n", sel, pw);
	assert(ask(request, reply, sizeof(reply)) && strcmp(reply, "OK accepted\n") == 0);

	pthread_join(wait_thread, NULL);
	assert(w.result && dev.attempts_seen == 2);
	assert(dccm_control_conn_state(w.conn) == DCCM_STATE_CONNECTED);
	assert(strcmp(w.profile.cached_password, "hunter2") == 0);

	/* Cached for the next connection, like the interactive path. */
	device_profile_t stored;
	assert(device_registry_load(g_dir, "Locked", &stored) && strcmp(stored.cached_password, "hunter2") == 0);

	/* The entry is left for the caller to republish as READY. */
	session_entry_t e;
	assert(session_directory_find("/dev/ttyUSB3", -1, &e) == 1);
	session_directory_remove("/dev/ttyUSB3");
	dccm_control_conn_free(w.conn);
	pthread_join(dev_thread, NULL);
	close(dev.fd);
	device_registry_remove(g_dir, "Locked");
	printf("ok: password hand-off (wrong, then right; cached in the registry)\n");
}

static void test_password_limits(void)
{
	/* Too many wrong passwords: gives up and removes the entry. */
	fake_device_t dev = { .key = 0x11, .good_password = "right" };
	pthread_t dev_thread, wait_thread;
	waiter_t w = { .session_id = "s-limit", .timeout = 30, .max_attempts = 2 };
	w.conn = locked_conn(&dev, &dev_thread, "Limit");
	snprintf(w.profile.name, sizeof(w.profile.name), "Limit");
	assert(pthread_create(&wait_thread, NULL, waiter_main, &w) == 0);
	wait_for_state("s-limit", SESSION_STATE_NEED_PASSWORD);
	assert(session_directory_offer_password("s-limit", "no1", 5000) == SESSION_PW_REJECTED);
	assert(session_directory_offer_password(NULL, "no2", 5000) == SESSION_PW_REJECTED);
	pthread_join(wait_thread, NULL);
	session_entry_t e;
	assert(!w.result && session_directory_find("s-limit", -1, &e) == 0);
	device_profile_t stored;
	assert(!device_registry_load(g_dir, "Limit", &stored)); /* nothing cached for a failure */
	dccm_control_conn_free(w.conn);
	pthread_join(dev_thread, NULL);
	close(dev.fd);

	/* Nobody provides one: times out on its own. */
	waiter_t t = { .session_id = "s-timeout", .timeout = 1, .max_attempts = 3 };
	t.conn = locked_conn(&dev, &dev_thread, "Slow");
	snprintf(t.profile.name, sizeof(t.profile.name), "Slow");
	waiter_main(&t);
	assert(!t.result && session_directory_find("s-timeout", -1, &e) == 0 && dev.attempts_seen == 0);
	dccm_control_conn_free(t.conn);
	pthread_join(dev_thread, NULL);
	close(dev.fd);

	/* Stop flag (device unplugged / daemon shutting down) ends the wait at once. */
	waiter_t s = { .session_id = "s-stop", .timeout = 600, .max_attempts = 3 };
	s.conn = locked_conn(&dev, &dev_thread, "Gone");
	snprintf(s.profile.name, sizeof(s.profile.name), "Gone");
	assert(pthread_create(&wait_thread, NULL, waiter_main, &s) == 0);
	wait_for_state("s-stop", SESSION_STATE_NEED_PASSWORD);
	s.stop = 1;
	pthread_join(wait_thread, NULL);
	assert(!s.result);
	/* The waiter removed its entry on the way out: nothing left to offer to. */
	assert(session_directory_offer_password("s-stop", "x", 200) == SESSION_PW_NO_SESSION);
	dccm_control_conn_free(s.conn);
	pthread_join(dev_thread, NULL);
	close(dev.fd);

	/* timeout 0 = the old behaviour: no wait at all. */
	waiter_t z = { .session_id = "s-zero", .timeout = 0, .max_attempts = 3 };
	z.conn = NULL;
	waiter_main(&z);
	assert(!z.result);
	printf("ok: wrong-attempt limit, timeout, stop flag\n");
}

static void test_offer_without_taker(void)
{
	session_entry_t e;
	memset(&e, 0, sizeof(e));
	snprintf(e.id, sizeof(e.id), "idle");
	e.state = SESSION_STATE_NEED_PASSWORD;
	assert(session_directory_publish(&e));
	assert(session_directory_offer_password("idle", "pw", 150) == SESSION_PW_TIMEOUT);
	char out[32];
	assert(!session_directory_take_password("idle", out, sizeof(out))); /* withdrawn, not left lying around */

	snprintf(e.id, sizeof(e.id), "idle2");
	assert(session_directory_publish(&e));
	assert(session_directory_offer_password(NULL, "pw", 150) == SESSION_PW_AMBIGUOUS);
	session_directory_remove("idle");
	session_directory_remove("idle2");
	printf("ok: an untaken password is withdrawn; ambiguity is reported\n");
}

static void test_query_thread(void)
{
	char path[100];
	snprintf(path, sizeof(path), "%.80s/control.sock", g_dir);
	assert(control_server_start_query_thread(path, g_dir));
	struct stat st;
	assert(stat(path, &st) == 0 && (st.st_mode & 0777) == 0600);
	/* A second server must not steal a live socket. */
	assert(!control_server_start_query_thread(path, g_dir));

	for (int round = 0; round < 2; round++) {
		int fd = socket(AF_UNIX, SOCK_STREAM, 0);
		struct sockaddr_un addr;
		memset(&addr, 0, sizeof(addr));
		addr.sun_family = AF_UNIX;
		snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);
		assert(connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
		const char *req = round == 0 ? "STATUS\n" : "ATTACH /devices/x /dev/ttyUSB0\n";
		assert(write(fd, req, strlen(req)) == (ssize_t)strlen(req));
		char reply[512];
		size_t len = 0;
		ssize_t n;
		while ((n = read(fd, reply + len, sizeof(reply) - 1 - len)) > 0)
			len += (size_t)n;
		reply[len] = '\0';
		close(fd);
		if (round == 0)
			assert(strstr(reply, "daemon\t") && strstr(reply, "OK\n"));
		else
			assert(strncmp(reply, "ERR ", 4) == 0); /* one-shot mode does not take hotplug events */
	}
	control_server_stop_query_thread();
	assert(access(path, F_OK) != 0);
	printf("ok: one-shot query thread\n");
}

int main(void)
{
	snprintf(g_dir, sizeof(g_dir), "/tmp/test_control_server.XXXXXX");
	assert(mkdtemp(g_dir));
	test_hex();
	test_status_and_passthrough();
	test_offer_without_taker();
	test_password_handoff();
	test_password_limits();
	test_query_thread();
	rmdir(g_dir);
	printf("all control_server tests passed\n");
	return 0;
}
