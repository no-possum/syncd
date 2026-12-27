/* SPDX-License-Identifier: MIT */
/*
 * test_device_session.c — the unified device-session lifecycle without
 * hardware: a fake connectivity provider (no pppd; "devices" are loopback
 * addresses 127.0.0.2, .3, ...) and fake DCCM devices that call back to the
 * real shared listener. RAPI probe and FUSE mount are switched off; they are
 * unchanged code that needs a device (or the rapi tests' fakes).
 *
 * Covers: state order, registry transport metadata, password hook,
 * no-hook disconnect, duplicate-device refusal, bring-up serialization, link
 * failure, callback timeout, link death while connected, stop while queued.
 */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "../device_session.h"
#include "../../support/byteorder.h"
#include "../../support/wstr.h"

#include <arpa/inet.h>
#include <assert.h>
#include <stdatomic.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static char test_dir[] = "/tmp/syncd_test_device_session_registry_XXXXXX";

static void reset_test_dir(void)
{
	static bool created;
	if (!created) {
		assert(mkdtemp(test_dir));
		created = true;
	}
	char cmd[256];
	snprintf(cmd, sizeof(cmd), "rm -rf '%s' && mkdir -p '%s'", test_dir, test_dir);
	assert(system(cmd) == 0);
}

static void msleep(int ms)
{
	usleep(ms * 1000);
}

/* ---- fake provider: /dev/ttyFAKE<n> is "connected" to 127.0.0.<2+n> ---- */

#define FAKE_MAX 8

typedef struct {
	_Atomic int opened[FAKE_MAX];   /* open() count per device number */
	_Atomic int closed[FAKE_MAX];
	_Atomic int dead[FAKE_MAX];     /* is_alive() answer */
	_Atomic int fail_open;
} fake_provider_t;

static fake_provider_t g_fake;

static int fake_devnum(const char *path)
{
	return atoi(path + strlen("/dev/ttyFAKE"));
}

static connectivity_open_result_t fake_open(void *ctx, const connectivity_target_t *target, syncd_connection_t *out)
{
	(void)ctx;
	if (g_fake.fail_open)
		return CONNECTIVITY_OPEN_EXITED_EARLY;
	int n = fake_devnum(target->device_path);
	memset(out, 0, sizeof(*out));
	out->type = SYNCD_TRANSPORT_USB_SERIAL;
	snprintf(out->provider_id, sizeof(out->provider_id), "fake-usb");
	snprintf(out->adapter_id, sizeof(out->adapter_id), "%s",
		target->adapter_id ? target->adapter_id : target->device_path);
	snprintf(out->tty_path, sizeof(out->tty_path), "%s", target->device_path);
	snprintf(out->local_ip, sizeof(out->local_ip), "127.0.0.1");
	snprintf(out->remote_ip, sizeof(out->remote_ip), "127.0.0.%d", 2 + n);
	out->provider_context = &g_fake;
	g_fake.opened[n]++;
	return CONNECTIVITY_OPEN_OK;
}

static bool fake_wait_ready(void *ctx, syncd_connection_t *conn, int timeout_seconds)
{
	(void)ctx;
	(void)timeout_seconds;
	snprintf(conn->interface_name, sizeof(conn->interface_name), "lo");
	conn->has_ip = true;
	return true;
}

static bool fake_is_alive(void *ctx, syncd_connection_t *conn)
{
	(void)ctx;
	return !g_fake.dead[fake_devnum(conn->tty_path)];
}

static void fake_close(void *ctx, syncd_connection_t *conn)
{
	(void)ctx;
	g_fake.closed[fake_devnum(conn->tty_path)]++;
	conn->provider_context = NULL;
	conn->has_ip = false;
}

static const connectivity_provider_ops_t g_fake_ops = {
	.name = "fake-usb", .transport = SYNCD_TRANSPORT_USB_SERIAL,
	.capabilities = CONNECTIVITY_CAP_HAS_TTY | CONNECTIVITY_CAP_PPP_LINK,
	.open = fake_open, .wait_ready = fake_wait_ready, .is_alive = fake_is_alive, .close = fake_close,
};

/* ---- fake DCCM device (same packet layout as test_session_orchestrator.c) ---- */

static uint8_t *build_fake_info_packet(const char *device_name, size_t *out_size)
{
	wchar16_t *wide_name = wstr_from_utf8(device_name);
	size_t name_units = wstr_strlen(wide_name);

	size_t header_size = 36;
	size_t name_field_size = (name_units + 1) * 2;
	size_t total = header_size + name_field_size + 2;

	uint8_t *buf = calloc(1, total);
	buf[4] = 3; /* os_major */
	uint16_t cpu_type_le = htole16(450);
	memcpy(buf + 8, &cpu_type_le, 2);
	uint32_t partner_le = htole32(0x1234);
	memcpy(buf + 16, &partner_le, 4);

	uint32_t name_off_le = htole32((uint32_t)header_size);
	memcpy(buf + 24, &name_off_le, 4);
	for (size_t i = 0; i < name_units; i++) {
		uint16_t c_le = htole16(wide_name[i]);
		memcpy(buf + header_size + i * 2, &c_le, 2);
	}
	uint32_t empty_off_le = htole32((uint32_t)(header_size + name_field_size));
	memcpy(buf + 28, &empty_off_le, 4);
	memcpy(buf + 32, &empty_off_le, 4);

	wstr_free(wide_name);
	*out_size = total;
	return buf;
}

typedef struct {
	int devnum;                 /* connects from 127.0.0.<2+devnum> once that link is opened */
	const char *device_name;
	uint8_t pw_key;             /* 0: no password challenge */
	const char *accept_password; /* replies "correct" only to this one */
	int connect_delay_ms;       /* after the link was opened */
	_Atomic int never_connect;
	_Atomic int release;       /* set by the test to let the thread hang up */
	_Atomic int password_attempts;
	_Atomic int connected;
	pthread_t thread;
} fake_device_t;

static void *fake_device_thread(void *arg)
{
	fake_device_t *d = arg;

	/* A real device calls back once PPP is up: wait for "our" link. */
	while (!g_fake.opened[d->devnum] && !d->release)
		msleep(10);
	if (d->release || d->never_connect) {
		while (!d->release)
			msleep(10);
		return NULL;
	}
	msleep(d->connect_delay_ms);

	int fd = socket(AF_INET, SOCK_STREAM, 0);
	assert(fd >= 0);
	int one = 1;
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	struct sockaddr_in local_addr;
	memset(&local_addr, 0, sizeof(local_addr));
	local_addr.sin_family = AF_INET;
	char bind_ip[32];
	snprintf(bind_ip, sizeof(bind_ip), "127.0.0.%d", 2 + d->devnum);
	inet_pton(AF_INET, bind_ip, &local_addr.sin_addr);
	assert(bind(fd, (struct sockaddr *)&local_addr, sizeof(local_addr)) == 0);

	struct sockaddr_in dest_addr;
	memset(&dest_addr, 0, sizeof(dest_addr));
	dest_addr.sin_family = AF_INET;
	dest_addr.sin_port = htons(DCCM_PORT);
	inet_pton(AF_INET, "127.0.0.1", &dest_addr.sin_addr);
	assert(connect(fd, (struct sockaddr *)&dest_addr, sizeof(dest_addr)) == 0);
	d->connected = 1;

	if (d->pw_key != 0) {
		uint32_t le = htole32((uint32_t)(512 + d->pw_key));
		assert(send(fd, &le, sizeof(le), MSG_NOSIGNAL) == (ssize_t)sizeof(le));
	}
	size_t packet_size;
	uint8_t *packet = build_fake_info_packet(d->device_name, &packet_size);
	uint32_t size_le = htole32((uint32_t)packet_size);
	send(fd, &size_le, sizeof(size_le), MSG_NOSIGNAL);
	send(fd, packet, packet_size, MSG_NOSIGNAL);
	free(packet);

	/* Password attempts (if any), then just hold the connection open. The
	 * 200 ms receive timeout lets the thread notice `release`. */
	struct timeval tv = { .tv_sec = 0, .tv_usec = 200 * 1000 };
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	bool authenticated = d->pw_key == 0;
	while (!d->release) {
		if (authenticated) {
			char sink[64];
			ssize_t n = recv(fd, sink, sizeof(sink), 0); /* keepalive pings; not echoed */
			if (n == 0)
				break; /* the host hung up */
			continue;
		}
		uint16_t len_le;
		ssize_t n = recv(fd, &len_le, 2, MSG_WAITALL);
		if (n == 0)
			break;
		if (n != 2)
			continue;
		uint16_t enc_size = letoh16(len_le);
		uint8_t *enc = malloc(enc_size);
		assert(recv(fd, enc, enc_size, MSG_WAITALL) == (ssize_t)enc_size);
		for (uint16_t i = 0; i < enc_size; i++)
			enc[i] ^= d->pw_key;
		char *decoded = wstr_to_utf8((wchar16_t *)enc, enc_size / 2 - 1);
		d->password_attempts++;
		authenticated = d->accept_password && strcmp(decoded, d->accept_password) == 0;
		free(decoded);
		free(enc);
		uint16_t reply_le = htole16(authenticated ? 1 : 0);
		send(fd, &reply_le, 2, MSG_NOSIGNAL);
	}
	close(fd);
	return NULL;
}

static void device_start(fake_device_t *d)
{
	assert(pthread_create(&d->thread, NULL, fake_device_thread, d) == 0);
}

static void device_stop(fake_device_t *d)
{
	d->release = 1;
	pthread_join(d->thread, NULL);
}

/* ---- one session on its own thread, with a recorded state trail ---- */

#define TRAIL_MAX 256
static pthread_mutex_t g_trail_lock = PTHREAD_MUTEX_INITIALIZER;
static struct {
	int runner;
	device_session_state_t state;
} g_trail[TRAIL_MAX];
static int g_trail_len;

typedef struct {
	int id;
	int devnum;
	const char *adapter_id;
	device_session_config_t config;
	volatile sig_atomic_t stop;
	_Atomic int last_state;
	_Atomic int saw_password_in_profile;
	_Atomic int saw_control_when_ready;
	char seen_name[128];
	char seen_transport[32];
	const char *hook_password;     /* what the obtain_password hook tries */
	_Atomic int hook_calls;
	device_session_result_t result;
	_Atomic int finished;
	pthread_t thread;
} runner_t;

static void state_hook(void *ctx, const device_session_info_t *info)
{
	runner_t *r = ctx;
	pthread_mutex_lock(&g_trail_lock);
	if (g_trail_len < TRAIL_MAX) {
		g_trail[g_trail_len].runner = r->id;
		g_trail[g_trail_len].state = info->state;
		g_trail_len++;
	}
	if (info->profile) {
		snprintf(r->seen_name, sizeof(r->seen_name), "%s", info->profile->name);
		if (info->profile->cached_password[0])
			r->saw_password_in_profile = 1;
	}
	if (info->connection)
		snprintf(r->seen_transport, sizeof(r->seen_transport), "%s", syncd_transport_name(info->connection->type));
	if (info->state == DEVICE_SESSION_READY && info->control)
		r->saw_control_when_ready = 1;
	if (info->state == DEVICE_SESSION_CLOSED)
		assert(info->control == NULL);
	pthread_mutex_unlock(&g_trail_lock);
	r->last_state = info->state;
}

static bool password_hook(void *ctx, const device_session_info_t *info, char *accepted, size_t accepted_size)
{
	runner_t *r = ctx;
	r->hook_calls++;
	assert(info->profile && info->profile->cached_password[0] == '\0');
	assert(info->control && info->connection);
	bool correct = false;
	if (!dccm_control_conn_provide_password(info->control, r->hook_password, &correct) || !correct)
		return false;
	snprintf(accepted, accepted_size, "%s", r->hook_password);
	return true;
}

static void *runner_thread(void *arg)
{
	runner_t *r = arg;
	char tty[32];
	snprintf(tty, sizeof(tty), "/dev/ttyFAKE%d", r->devnum);
	connectivity_candidate_t candidate = { .transport = SYNCD_TRANSPORT_USB_SERIAL,
		.adapter_id = r->adapter_id, .device_path = tty };
	r->result = device_session_run(&r->config, &candidate, &r->stop);
	r->finished = 1;
	return NULL;
}

static connectivity_manager_t *g_cm;
static int g_listener = -1;
static volatile sig_atomic_t g_shutdown;

static void runner_init(runner_t *r, int id, int devnum)
{
	memset(r, 0, sizeof(*r));
	r->id = id;
	r->devnum = devnum;
	r->last_state = -1;
	device_session_config_defaults(&r->config);
	r->config.connectivity = g_cm;
	r->config.dccm_listener = g_listener;
	r->config.profile_dir = test_dir;
	r->config.dccm_timeout_seconds = 5;
	r->config.duplicate_wait_seconds = 1;
	r->config.rapi_probe_enabled = false;
	r->config.fuse_mount_enabled = false;
	r->config.shutdown_requested = &g_shutdown;
	r->config.on_state = state_hook;
	r->config.hook_ctx = r;
}

static void runner_start(runner_t *r)
{
	assert(pthread_create(&r->thread, NULL, runner_thread, r) == 0);
}

static void runner_join(runner_t *r)
{
	pthread_join(r->thread, NULL);
}

static void wait_for_state(runner_t *r, device_session_state_t state, int timeout_ms)
{
	for (int waited = 0; waited < timeout_ms; waited += 10) {
		if (r->last_state == (int)state)
			return;
		msleep(10);
	}
	fprintf(stderr, "runner %d never reached state %s (last=%d)\n", r->id, device_session_state_name(state),
		r->last_state);
	abort();
}

static void fresh(void)
{
	reset_test_dir();
	memset(&g_fake, 0, sizeof(g_fake));
	pthread_mutex_lock(&g_trail_lock);
	g_trail_len = 0;
	pthread_mutex_unlock(&g_trail_lock);
	assert(connectivity_manager_snapshot(g_cm, NULL, 0) == 0);
}

/* The trail of one runner, as a compact string of state initials. */
static void trail_of(int runner, char *out, size_t out_size)
{
	static const char initials[] = "CcLDIARXZ"; /* candidate connecting Link Dccm Identified Authenticated Ready closing(X) closed(Z) */
	size_t n = 0;
	pthread_mutex_lock(&g_trail_lock);
	for (int i = 0; i < g_trail_len && n + 1 < out_size; i++)
		if (g_trail[i].runner == runner)
			out[n++] = initials[g_trail[i].state];
	pthread_mutex_unlock(&g_trail_lock);
	out[n] = '\0';
}

/* ---- tests ---- */

static void test_full_lifecycle_and_registry_metadata(void)
{
	fresh();
	fake_device_t dev = { .devnum = 0, .device_name = "LifeJornada" };
	device_start(&dev);

	runner_t r;
	runner_init(&r, 1, 0);
	r.adapter_id = "/devices/platform/usb/1-1/ttyFAKE0";
	runner_start(&r);
	wait_for_state(&r, DEVICE_SESSION_READY, 5000);

	/* While READY: exactly one link, claimed by this device. */
	connectivity_link_info_t info[2];
	assert(connectivity_manager_snapshot(g_cm, info, 2) == 1);
	assert(info[0].state == CONNECTIVITY_LINK_READY && strcmp(info[0].device_name, "LifeJornada") == 0);
	assert(r.saw_control_when_ready && !r.saw_password_in_profile);

	/* The registry recorded where the device was seen — and still the tty in
	 * transport_hint, as before Phase 3. */
	device_profile_t p;
	assert(device_registry_load(test_dir, "LifeJornada", &p));
	assert(strcmp(p.transport_hint, "/dev/ttyFAKE0") == 0);
	assert(strcmp(p.last_transport, "usb-serial") == 0 && strcmp(p.last_provider, "fake-usb") == 0);
	assert(strcmp(p.last_interface, "lo") == 0 && strcmp(p.last_tty, "/dev/ttyFAKE0") == 0);
	assert(strcmp(p.last_adapter, "/devices/platform/usb/1-1/ttyFAKE0") == 0);
	assert(strcmp(p.last_local_ip, "127.0.0.1") == 0 && strcmp(p.last_remote_ip, "127.0.0.2") == 0);
	assert(p.current_partner_id == 0x1234);

	r.stop = 1;
	runner_join(&r);
	assert(r.result == DEVICE_SESSION_ENDED);
	assert(g_fake.opened[0] == 1 && g_fake.closed[0] == 1);
	assert(connectivity_manager_snapshot(g_cm, NULL, 0) == 0);
	char trail[32];
	trail_of(1, trail, sizeof(trail));
	assert(strcmp(trail, "CcLDIARXZ") == 0);
	assert(strcmp(r.seen_transport, "usb-serial") == 0);

	device_stop(&dev);
	printf("ok: full lifecycle in order (candidate..ready..closed), transport metadata in the registry, link closed\n");
}

static void test_password_hook_and_persistence(void)
{
	fresh();
	fake_device_t dev = { .devnum = 1, .device_name = "LockedJornada", .pw_key = 0x5a, .accept_password = "1234" };
	device_start(&dev);

	runner_t r;
	runner_init(&r, 1, 1);
	r.config.obtain_password = password_hook;
	r.hook_password = "1234";
	runner_start(&r);
	wait_for_state(&r, DEVICE_SESSION_READY, 5000);
	assert(r.hook_calls == 1 && dev.password_attempts == 1);
	assert(!r.saw_password_in_profile); /* observers never see it */

	device_profile_t p;
	assert(device_registry_load(test_dir, "LockedJornada", &p));
	assert(strcmp(p.cached_password, "1234") == 0); /* accepted password persisted */

	r.stop = 1;
	runner_join(&r);
	assert(r.result == DEVICE_SESSION_ENDED);
	device_stop(&dev);

	/* Reconnect: the cached password is used, the hook is not needed. */
	memset(&g_fake, 0, sizeof(g_fake));
	fake_device_t again = { .devnum = 1, .device_name = "LockedJornada", .pw_key = 0x5a, .accept_password = "1234" };
	device_start(&again);
	runner_t r2;
	runner_init(&r2, 2, 1);
	r2.config.obtain_password = password_hook;
	r2.hook_password = "wrong";
	runner_start(&r2);
	wait_for_state(&r2, DEVICE_SESSION_READY, 5000);
	assert(r2.hook_calls == 0 && again.password_attempts == 1);
	r2.stop = 1;
	runner_join(&r2);
	device_stop(&again);
	printf("ok: password hook authenticates, the accepted password is persisted and reused, observers never see it\n");
}

static void test_password_without_hook_or_wrong_password(void)
{
	fresh();
	fake_device_t dev = { .devnum = 2, .device_name = "NoPromptJornada", .pw_key = 0x21, .accept_password = "pw" };
	device_start(&dev);
	runner_t r;
	runner_init(&r, 1, 2); /* no obtain_password: daemon mode today */
	runner_start(&r);
	runner_join(&r);
	assert(r.result == DEVICE_SESSION_FAILED);
	assert(g_fake.closed[2] == 1 && connectivity_manager_snapshot(g_cm, NULL, 0) == 0);
	char trail[32];
	trail_of(1, trail, sizeof(trail));
	assert(strcmp(trail, "CcLDIXZ") == 0); /* identified, never authenticated */
	device_stop(&dev);

	memset(&g_fake, 0, sizeof(g_fake));
	fake_device_t dev2 = { .devnum = 2, .device_name = "NoPromptJornada", .pw_key = 0x21, .accept_password = "pw" };
	device_start(&dev2);
	runner_t r2;
	runner_init(&r2, 2, 2);
	r2.config.obtain_password = password_hook;
	r2.hook_password = "nope";
	runner_start(&r2);
	runner_join(&r2);
	assert(r2.result == DEVICE_SESSION_FAILED && r2.hook_calls == 1);
	device_profile_t p;
	assert(device_registry_load(test_dir, "NoPromptJornada", &p) && p.cached_password[0] == '\0');
	device_stop(&dev2);
	printf("ok: password required with no hook (or a wrong password) -> session ends, link torn down, nothing cached\n");
}

static void test_duplicate_device_is_refused(void)
{
	fresh();
	/* The same device ("TwinJornada", identical info packet) reachable over
	 * two adapters at once. */
	fake_device_t first = { .devnum = 0, .device_name = "TwinJornada" };
	fake_device_t second = { .devnum = 3, .device_name = "TwinJornada" };
	device_start(&first);
	device_start(&second);

	runner_t a, b;
	runner_init(&a, 1, 0);
	runner_start(&a);
	wait_for_state(&a, DEVICE_SESSION_READY, 5000);

	runner_init(&b, 2, 3);
	runner_start(&b);
	runner_join(&b);
	assert(b.result == DEVICE_SESSION_DUPLICATE);
	assert(g_fake.opened[3] == 1 && g_fake.closed[3] == 1); /* its link was opened, then torn down */
	char trail[32];
	trail_of(2, trail, sizeof(trail));
	assert(strcmp(trail, "CcLDIXZ") == 0);

	/* The first session is untouched and knows about the alternative. */
	assert(!a.finished && a.last_state == DEVICE_SESSION_READY);
	connectivity_link_info_t info[2];
	assert(connectivity_manager_snapshot(g_cm, info, 2) == 1);
	assert(strcmp(info[0].key, "/dev/ttyFAKE0") == 0);
	assert(strcmp(info[0].alternative, "usb-serial:/dev/ttyFAKE3") == 0);

	a.stop = 1;
	runner_join(&a);
	assert(a.result == DEVICE_SESSION_ENDED);
	device_stop(&first);
	device_stop(&second);

	/* With the first one gone, the same device connects normally again. */
	memset(&g_fake, 0, sizeof(g_fake));
	fake_device_t third = { .devnum = 3, .device_name = "TwinJornada" };
	device_start(&third);
	runner_t c;
	runner_init(&c, 3, 3);
	runner_start(&c);
	wait_for_state(&c, DEVICE_SESSION_READY, 5000);
	c.stop = 1;
	runner_join(&c);
	device_stop(&third);
	printf("ok: a second connection to an already-connected device is refused; the first session keeps running\n");
}

static void test_dead_holder_is_superseded(void)
{
	fresh();
	fake_device_t first = { .devnum = 0, .device_name = "MovedJornada" };
	fake_device_t second = { .devnum = 1, .device_name = "MovedJornada" };
	device_start(&first);
	runner_t a;
	runner_init(&a, 1, 0);
	runner_start(&a);
	wait_for_state(&a, DEVICE_SESSION_READY, 5000);

	/* The first adapter's link dies (cable moved to another port). Its
	 * session notices within a keepalive tick; the new session waits for
	 * that teardown rather than running beside it. */
	g_fake.dead[0] = 1;
	device_start(&second);
	runner_t b;
	runner_init(&b, 2, 1);
	runner_start(&b);
	wait_for_state(&b, DEVICE_SESSION_READY, 8000);
	runner_join(&a);
	assert(a.result == DEVICE_SESSION_ENDED && g_fake.closed[0] == 1);

	connectivity_link_info_t info[2];
	assert(connectivity_manager_snapshot(g_cm, info, 2) == 1 && strcmp(info[0].key, "/dev/ttyFAKE1") == 0);
	b.stop = 1;
	runner_join(&b);
	device_stop(&first);
	device_stop(&second);
	printf("ok: when the old link is dead, the device's new connection takes over after the old session closes\n");
}

static void test_bringup_is_serialized(void)
{
	fresh();
	/* Two different devices attached at the same moment. The first to take
	 * the lock holds it until its identity is resolved; the other must not
	 * even have opened its link by then (its device's callback would
	 * otherwise be accepted-and-closed by the first session's accept). */
	fake_device_t d0 = { .devnum = 4, .device_name = "SerialOne", .connect_delay_ms = 400 };
	fake_device_t d1 = { .devnum = 5, .device_name = "SerialTwo", .connect_delay_ms = 400 };
	device_start(&d0);
	device_start(&d1);
	runner_t a, b;
	runner_init(&a, 1, 4);
	runner_init(&b, 2, 5);
	runner_start(&a);
	runner_start(&b);
	wait_for_state(&a, DEVICE_SESSION_READY, 8000);
	wait_for_state(&b, DEVICE_SESSION_READY, 8000);

	/* In the global trail, each runner's connecting..identified run must be
	 * contiguous: nothing of the other runner's link window inside it. */
	pthread_mutex_lock(&g_trail_lock);
	int owner = 0; /* runner currently inside its serialized window */
	for (int i = 0; i < g_trail_len; i++) {
		int runner = g_trail[i].runner;
		device_session_state_t st = g_trail[i].state;
		if (st == DEVICE_SESSION_CONNECTING) {
			assert(owner == 0);
			owner = runner;
		} else if (st == DEVICE_SESSION_LINK_READY || st == DEVICE_SESSION_DCCM_WAIT) {
			assert(owner == runner);
		} else if (st == DEVICE_SESSION_IDENTIFIED) {
			assert(owner == runner);
			owner = 0;
		}
	}
	pthread_mutex_unlock(&g_trail_lock);
	assert(d0.connected && d1.connected);

	a.stop = b.stop = 1;
	runner_join(&a);
	runner_join(&b);
	assert(a.result == DEVICE_SESSION_ENDED && b.result == DEVICE_SESSION_ENDED);
	device_stop(&d0);
	device_stop(&d1);
	printf("ok: two simultaneous attaches: link bring-up and DCCM accept are serialized, both devices connect\n");
}

static void test_failures_before_identity(void)
{
	fresh();
	/* The provider cannot start the link (pppd missing / exits at once). */
	g_fake.fail_open = 1;
	runner_t r;
	runner_init(&r, 1, 6);
	runner_start(&r);
	runner_join(&r);
	assert(r.result == DEVICE_SESSION_FAILED && connectivity_manager_snapshot(g_cm, NULL, 0) == 0);
	char trail[32];
	trail_of(1, trail, sizeof(trail));
	assert(strcmp(trail, "CZ") == 0);
	g_fake.fail_open = 0;

	/* The device never calls back: bounded wait, then a clean teardown. */
	fake_device_t silent = { .devnum = 6, .device_name = "Silent", .never_connect = 1 };
	device_start(&silent);
	runner_t r2;
	runner_init(&r2, 2, 6);
	r2.config.dccm_timeout_seconds = 1;
	runner_start(&r2);
	runner_join(&r2);
	assert(r2.result == DEVICE_SESSION_FAILED);
	assert(g_fake.opened[6] == 1 && g_fake.closed[6] == 1);
	trail_of(2, trail, sizeof(trail));
	assert(strcmp(trail, "CcLDXZ") == 0);
	device_stop(&silent);

	/* A session queued behind another one's bring-up still obeys its stop flag. */
	memset(&g_fake, 0, sizeof(g_fake));
	fake_device_t slow = { .devnum = 6, .device_name = "Slow", .never_connect = 1 };
	device_start(&slow);
	runner_t holder, queued;
	runner_init(&holder, 3, 6);
	holder.config.dccm_timeout_seconds = 2;
	runner_start(&holder);
	wait_for_state(&holder, DEVICE_SESSION_DCCM_WAIT, 3000);
	runner_init(&queued, 4, 7);
	runner_start(&queued);
	msleep(200);
	assert(queued.last_state == DEVICE_SESSION_CANDIDATE && g_fake.opened[7] == 0);
	queued.stop = 1;
	runner_join(&queued);
	assert(queued.result == DEVICE_SESSION_FAILED && g_fake.opened[7] == 0);
	runner_join(&holder);
	device_stop(&slow);
	printf("ok: link failure, callback timeout and stop-while-queued all end cleanly with nothing left open\n");
}

static void test_link_death_ends_session(void)
{
	fresh();
	fake_device_t dev = { .devnum = 0, .device_name = "UnpluggedJornada" };
	device_start(&dev);
	runner_t r;
	runner_init(&r, 1, 0);
	runner_start(&r);
	wait_for_state(&r, DEVICE_SESSION_READY, 5000);
	g_fake.dead[0] = 1; /* pppd died: the cable was pulled */
	runner_join(&r);
	assert(r.result == DEVICE_SESSION_ENDED && g_fake.closed[0] == 1);
	assert(connectivity_manager_snapshot(g_cm, NULL, 0) == 0);
	device_stop(&dev);
	printf("ok: the link dying while connected ends the session and releases everything\n");
}

int main(void)
{
	assert(strcmp(device_session_state_name(DEVICE_SESSION_DCCM_WAIT), "dccm-wait") == 0);

	g_listener = dccm_listener_create(NULL);
	assert(g_listener >= 0);
	g_cm = connectivity_manager_create(NULL);
	assert(g_cm && connectivity_manager_register_provider(g_cm, &g_fake_ops, NULL));

	device_session_config_t bad;
	device_session_config_defaults(&bad);
	connectivity_candidate_t none = { 0 };
	assert(device_session_run(&bad, &none, NULL) == DEVICE_SESSION_FAILED); /* no manager configured */

	test_full_lifecycle_and_registry_metadata();
	test_password_hook_and_persistence();
	test_password_without_hook_or_wrong_password();
	test_duplicate_device_is_refused();
	test_dead_holder_is_superseded();
	test_bringup_is_serialized();
	test_failures_before_identity();
	test_link_death_ends_session();

	connectivity_manager_destroy(g_cm);
	close(g_listener);
	printf("All device session tests passed.\n");
	return 0;
}
