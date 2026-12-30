/* SPDX-License-Identifier: MIT */
#define _DEFAULT_SOURCE
#include "../session_orchestrator.h"
#include "../../support/byteorder.h"
#include "../../support/wstr.h"

#include <arpa/inet.h>
#include <assert.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static char test_dir[] = "/tmp/syncd_test_orchestrator_registry_XXXXXX";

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

/* Builds a fake info packet, matching the layout confirmed in
 * dccm_control.c (plain NUL-terminated UTF-16LE strings, no length
 * prefix). Reused across these tests rather than duplicating
 * transport/tests/test_dccm_control.c's version, since that file isn't a
 * library this module can link against. */
static uint8_t *build_fake_info_packet(const char *device_name, size_t *out_size)
{
	wchar16_t *wide_name = wstr_from_utf8(device_name);
	size_t name_units = wstr_strlen(wide_name);

	size_t header_size = 36;
	size_t name_field_size = (name_units + 1) * 2;
	size_t empty_field_size = 2;
	size_t total = header_size + name_field_size + empty_field_size;

	uint8_t *buf = calloc(1, total);
	buf[4] = 3; /* os_major */
	buf[5] = 0; /* os_minor */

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
	uint16_t nul_le = 0;
	memcpy(buf + header_size + name_units * 2, &nul_le, 2);

	size_t empty_off = header_size + name_field_size;
	uint32_t empty_off_le = htole32((uint32_t)empty_off);
	memcpy(buf + 28, &empty_off_le, 4);
	memcpy(buf + 32, &empty_off_le, 4);
	uint16_t zero_le = 0;
	memcpy(buf + empty_off, &zero_le, 2);

	wstr_free(wide_name);
	*out_size = total;
	return buf;
}

static void send_u32(int fd, uint32_t v)
{
	uint32_t le = htole32(v);
	assert(send(fd, &le, sizeof(le), 0) == (ssize_t)sizeof(le));
}

/* Uses distinct loopback addresses to stand in for distinct device IPs
 * (confirmed working in this container — see
 * transport/tests/test_dccm_listener_accept_from.c). "remote_ip" here is
 * where the fake device thread binds its outbound connection FROM;
 * dccm_send_trigger() sends a UDP packet there, which the fake device
 * thread just ignores (it already knows to connect immediately — no real
 * device-side trigger listener exists in this test). */

struct fake_device_args {
	const char *bind_ip;
	const char *device_name;
	uint8_t pw_key;              /* 0 == no password challenge at all */
	bool expect_password_attempt; /* whether the orchestrator will actually try a password
	                                * (false when no cached password exists to try — the
	                                * orchestrator correctly sends nothing in that case) */
	const char *expect_password; /* only checked if expect_password_attempt */
	bool reply_correct;
};

static void *fake_device_thread(void *arg)
{
	struct fake_device_args *args = arg;

	int fd = socket(AF_INET, SOCK_STREAM, 0);
	assert(fd >= 0);
	struct sockaddr_in local_addr;
	memset(&local_addr, 0, sizeof(local_addr));
	local_addr.sin_family = AF_INET;
	inet_pton(AF_INET, args->bind_ip, &local_addr.sin_addr);
	assert(bind(fd, (struct sockaddr *)&local_addr, sizeof(local_addr)) == 0);

	struct sockaddr_in dest_addr;
	memset(&dest_addr, 0, sizeof(dest_addr));
	dest_addr.sin_family = AF_INET;
	dest_addr.sin_port = htons(DCCM_PORT);
	inet_pton(AF_INET, "127.0.0.1", &dest_addr.sin_addr);
	assert(connect(fd, (struct sockaddr *)&dest_addr, sizeof(dest_addr)) == 0);

	if (args->pw_key != 0) {
		/* Password challenge BEFORE info, per the sequencing note in
		 * dccm_control.c. */
		send_u32(fd, (uint32_t)(512 + args->pw_key));
	}

	size_t packet_size;
	uint8_t *packet = build_fake_info_packet(args->device_name, &packet_size);
	send_u32(fd, (uint32_t)packet_size);
	send(fd, packet, packet_size, 0);
	free(packet);

	if (args->expect_password_attempt) {
		uint16_t size_le;
		assert(recv(fd, &size_le, 2, MSG_WAITALL) == 2);
		uint16_t enc_size = letoh16(size_le);
		uint8_t *enc = malloc(enc_size);
		assert(recv(fd, enc, enc_size, MSG_WAITALL) == (ssize_t)enc_size);

		if (args->expect_password) {
			for (uint16_t i = 0; i < enc_size; i++)
				enc[i] ^= args->pw_key;
			char *decoded = wstr_to_utf8((wchar16_t *)enc, enc_size / 2 - 1);
			assert(strcmp(decoded, args->expect_password) == 0);
			free(decoded);
		}
		free(enc);

		uint16_t reply_le = htole16(args->reply_correct ? 1 : 0);
		send(fd, &reply_le, 2, 0);
	}

	/* Keep the connection open briefly so the orchestrator's read of the
	 * accept-side isn't racing our close(); the test joins this thread
	 * before inspecting results anyway. */
	usleep(100 * 1000);
	close(fd);
	return NULL;
}

static void test_no_password_needed(void)
{
	reset_test_dir();
	int listener = dccm_listener_create(NULL);
	assert(listener >= 0);

	struct fake_device_args args = { .bind_ip = "127.0.0.2", .device_name = "PlainJornada", .pw_key = 0 };
	pthread_t thread;
	pthread_create(&thread, NULL, fake_device_thread, &args);

	orchestrator_outcome_t outcome;
	orchestrator_result_t r = session_orchestrator_resolve(listener, "/dev/ttyUSB0", "192.168.131.1",
		"127.0.0.2", test_dir, false, 5, &outcome);

	assert(r == ORCHESTRATOR_CONNECTED);
	assert(outcome.conn != NULL);
	assert(strcmp(outcome.profile.name, "PlainJornada") == 0);
	assert(strcmp(outcome.profile.transport_hint, "/dev/ttyUSB0") == 0);
	/* The legacy tty-based wrapper still works and fills the new fields. */
	assert(strcmp(outcome.profile.last_tty, "/dev/ttyUSB0") == 0);
	assert(strcmp(outcome.profile.last_transport, "unknown") == 0);
	assert(strcmp(outcome.profile.last_remote_ip, "127.0.0.2") == 0);

	device_profile_t stored;
	assert(device_registry_load(test_dir, "PlainJornada", &stored));
	assert(stored.current_partner_id == 0x1234);

	dccm_control_conn_free(outcome.conn);
	pthread_join(thread, NULL);
	close(listener);
	printf("ok: no password needed -> CONNECTED, identity persisted\n");
}

static void test_cached_password_succeeds(void)
{
	reset_test_dir();

	/* Pre-seed the registry as if this device connected once before. */
	device_profile_t seed;
	memset(&seed, 0, sizeof(seed));
	strcpy(seed.name, "LockedJornada");
	strcpy(seed.cached_password, "hunter2");
	strcpy(seed.pseudo_guid, "{00000000-0003-0000-C201-000000000000}"); /* matches this fixture's fixed header bytes */
	assert(device_registry_upsert(test_dir, &seed) == DEVICE_REGISTRY_NEW);

	int listener = dccm_listener_create(NULL);
	assert(listener >= 0);

	struct fake_device_args args = {
		.bind_ip = "127.0.0.3", .device_name = "LockedJornada",
		.pw_key = 0x5a, .expect_password_attempt = true, .expect_password = "hunter2", .reply_correct = true,
	};
	pthread_t thread;
	pthread_create(&thread, NULL, fake_device_thread, &args);

	orchestrator_outcome_t outcome;
	orchestrator_result_t r = session_orchestrator_resolve(listener, "/dev/ttyUSB1", "192.168.131.1",
		"127.0.0.3", test_dir, false, 5, &outcome);

	assert(r == ORCHESTRATOR_AUTHENTICATED);
	assert(outcome.conn != NULL);
	assert(strcmp(outcome.profile.cached_password, "hunter2") == 0);

	dccm_control_conn_free(outcome.conn);
	pthread_join(thread, NULL);
	close(listener);
	printf("ok: cached password from a prior connection succeeds -> AUTHENTICATED\n");
}

static void test_rejected_cached_password_is_cleared(void)
{
	reset_test_dir();

	device_profile_t seed;
	memset(&seed, 0, sizeof(seed));
	strcpy(seed.name, "ChangedPwJornada");
	strcpy(seed.cached_password, "old-password");
	strcpy(seed.pseudo_guid, "{00000000-0003-0000-C201-000000000000}");
	assert(device_registry_upsert(test_dir, &seed) == DEVICE_REGISTRY_NEW);

	int listener = dccm_listener_create(NULL);
	assert(listener >= 0);

	/* The device owner changed the password: the cached one is refused. */
	struct fake_device_args args = {
		.bind_ip = "127.0.0.5", .device_name = "ChangedPwJornada",
		.pw_key = 0x21, .expect_password_attempt = true, .expect_password = "old-password",
		.reply_correct = false,
	};
	pthread_t thread;
	pthread_create(&thread, NULL, fake_device_thread, &args);

	orchestrator_outcome_t outcome;
	orchestrator_result_t r = session_orchestrator_resolve(listener, "/dev/ttyUSB4", "192.168.131.1",
		"127.0.0.5", test_dir, false, 5, &outcome);

	assert(r == ORCHESTRATOR_NEED_PASSWORD);
	assert(outcome.cached_password_tried);
	assert(outcome.cached_password_rejected);
	assert(outcome.profile.cached_password[0] == '\0');
	assert(dccm_control_conn_state(outcome.conn) == DCCM_STATE_AUTH_PENDING);

	/* The stale password is gone from disk, so the NEXT reconnect has
	 * nothing to retry. */
	device_profile_t stored;
	assert(device_registry_load(test_dir, "ChangedPwJornada", &stored));
	assert(stored.cached_password[0] == '\0');
	assert(strcmp(stored.pseudo_guid, "{00000000-0003-0000-C201-000000000000}") == 0);

	dccm_control_conn_free(outcome.conn);
	pthread_join(thread, NULL);
	close(listener);
	printf("ok: rejected cached password -> NEED_PASSWORD, flagged, and cleared from the registry\n");
}

static void test_no_cached_password_needs_prompt(void)
{
	reset_test_dir();
	int listener = dccm_listener_create(NULL);
	assert(listener >= 0);

	struct fake_device_args args = {
		.bind_ip = "127.0.0.4", .device_name = "NewLockedDevice",
		.pw_key = 0x11, .expect_password_attempt = false,
	};
	pthread_t thread;
	pthread_create(&thread, NULL, fake_device_thread, &args);

	orchestrator_outcome_t outcome;
	orchestrator_result_t r = session_orchestrator_resolve(listener, "/dev/ttyUSB2", "192.168.131.1",
		"127.0.0.4", test_dir, false, 5, &outcome);

	assert(r == ORCHESTRATOR_NEED_PASSWORD);
	assert(outcome.conn != NULL); /* handed back live so an interactive caller can retry */
	assert(!outcome.cached_password_tried); /* nothing was cached to try */
	assert(!outcome.cached_password_rejected);
	assert(dccm_control_conn_state(outcome.conn) == DCCM_STATE_AUTH_PENDING);
	assert(strcmp(outcome.profile.name, "NewLockedDevice") == 0); /* identity still recorded */

	dccm_control_conn_free(outcome.conn);
	pthread_join(thread, NULL);
	close(listener);
	printf("ok: no cached password -> NEED_PASSWORD, connection handed back live for interactive retry\n");
}

static void test_timeout_when_device_never_connects(void)
{
	reset_test_dir();
	int listener = dccm_listener_create(NULL);
	assert(listener >= 0);

	orchestrator_outcome_t outcome;
	orchestrator_result_t r = session_orchestrator_resolve(listener, "/dev/ttyUSB3", "192.168.131.1",
		"127.0.0.9" /* nobody home */, test_dir, false, 1, &outcome);

	assert(r == ORCHESTRATOR_TIMED_OUT);
	assert(outcome.conn == NULL);

	close(listener);
	printf("ok: device never connecting -> TIMED_OUT, no dangling connection\n");
}

/* Phase 3: the orchestrator consumes a transport-neutral connection
 * descriptor. A tty-less link (IrDA-shaped here) must resolve and be recorded
 * just as well; a USB-serial one records its tty exactly as before. */
static void test_connection_descriptor_metadata(void)
{
	reset_test_dir();
	int listener = dccm_listener_create(NULL);
	assert(listener >= 0);

	/* 1) No tty at all. */
	struct fake_device_args args = { .bind_ip = "127.0.0.6", .device_name = "IrJornada", .pw_key = 0 };
	pthread_t thread;
	pthread_create(&thread, NULL, fake_device_thread, &args);

	syncd_connection_t c;
	memset(&c, 0, sizeof(c));
	c.type = SYNCD_TRANSPORT_IRDA_IRCOMM;
	snprintf(c.provider_id, sizeof(c.provider_id), "ircomm");
	snprintf(c.adapter_id, sizeof(c.adapter_id), "irda0");
	snprintf(c.interface_name, sizeof(c.interface_name), "ppp1");
	snprintf(c.local_ip, sizeof(c.local_ip), "192.168.131.2");
	snprintf(c.remote_ip, sizeof(c.remote_ip), "127.0.0.6");
	c.has_ip = true;

	orchestrator_outcome_t outcome;
	orchestrator_result_t r = session_orchestrator_resolve_connection(listener, &c, test_dir, false, 5, &outcome);
	assert(r == ORCHESTRATOR_CONNECTED && outcome.conn != NULL);
	dccm_control_conn_free(outcome.conn);
	pthread_join(thread, NULL);

	device_profile_t stored;
	assert(device_registry_load(test_dir, "IrJornada", &stored));
	assert(strcmp(stored.last_transport, "irda-ircomm") == 0);
	assert(strcmp(stored.last_provider, "ircomm") == 0);
	assert(strcmp(stored.last_interface, "ppp1") == 0);
	assert(strcmp(stored.last_adapter, "irda0") == 0);
	assert(stored.last_tty[0] == '\0');
	assert(strcmp(stored.transport_hint, "irda-ircomm:ppp1") == 0); /* no tty to fall back on */
	assert(strcmp(stored.last_local_ip, "192.168.131.2") == 0 && strcmp(stored.last_remote_ip, "127.0.0.6") == 0);

	/* 2) The same device later arrives over USB: the "last seen on" fields
	 * follow it, identity (name/pseudo_guid) does not change. */
	struct fake_device_args args2 = { .bind_ip = "127.0.0.7", .device_name = "IrJornada", .pw_key = 0 };
	pthread_create(&thread, NULL, fake_device_thread, &args2);
	memset(&c, 0, sizeof(c));
	c.type = SYNCD_TRANSPORT_USB_SERIAL;
	snprintf(c.provider_id, sizeof(c.provider_id), "usb-serial");
	snprintf(c.adapter_id, sizeof(c.adapter_id), "/devices/usb1/1-1/ttyUSB0");
	snprintf(c.interface_name, sizeof(c.interface_name), "ppp0");
	snprintf(c.tty_path, sizeof(c.tty_path), "/dev/ttyUSB0");
	snprintf(c.local_ip, sizeof(c.local_ip), "192.168.131.1");
	snprintf(c.remote_ip, sizeof(c.remote_ip), "127.0.0.7");
	c.has_ip = true;
	r = session_orchestrator_resolve_connection(listener, &c, test_dir, false, 5, &outcome);
	assert(r == ORCHESTRATOR_CONNECTED);
	dccm_control_conn_free(outcome.conn);
	pthread_join(thread, NULL);

	assert(device_registry_load(test_dir, "IrJornada", &stored));
	assert(strcmp(stored.last_transport, "usb-serial") == 0 && strcmp(stored.last_tty, "/dev/ttyUSB0") == 0);
	assert(strcmp(stored.transport_hint, "/dev/ttyUSB0") == 0); /* unchanged pre-Phase-3 content */
	assert(strcmp(stored.last_adapter, "/devices/usb1/1-1/ttyUSB0") == 0);

	/* 3) A descriptor with no device address cannot be resolved over. */
	memset(&c, 0, sizeof(c));
	assert(session_orchestrator_resolve_connection(listener, &c, test_dir, false, 1, &outcome) == ORCHESTRATOR_ERROR);
	assert(session_orchestrator_resolve_connection(listener, NULL, test_dir, false, 1, &outcome) == ORCHESTRATOR_ERROR);
	assert(outcome.conn == NULL);

	close(listener);
	printf("ok: connection descriptor drives resolution; transport metadata recorded with and without a tty\n");
}

int main(void)
{
	test_no_password_needed();
	test_cached_password_succeeds();
	test_rejected_cached_password_is_cleared();
	test_no_cached_password_needs_prompt();
	test_timeout_when_device_never_connects();
	test_connection_descriptor_metadata();
	printf("All session_orchestrator tests passed.\n");
	return 0;
}
