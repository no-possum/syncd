/* SPDX-License-Identifier: MIT */
#define _DEFAULT_SOURCE
#include "../control/dccm_control.h"
#include "../../support/byteorder.h"
#include "../../support/wstr.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

/* Builds a fake info packet matching the layout confirmed in
 * dccm_control.c (device name is a plain NUL-terminated UTF-16LE string at
 * its offset, not length-prefixed — platform/model point at a shared empty
 * string right after it). */
static uint8_t *build_fake_info_packet(const char *device_name, size_t *out_size)
{
	wchar16_t *wide_name = wstr_from_utf8(device_name);
	size_t name_units = wstr_strlen(wide_name);

	size_t header_size = 36;
	size_t name_field_size = (name_units + 1) * 2; /* UTF-16LE data + NUL terminator, no length prefix */
	size_t empty_field_size = 2;                    /* shared empty (just-NUL) string for platform/model */
	size_t total = header_size + name_field_size + empty_field_size;

	uint8_t *buf = calloc(1, total);

	buf[4] = 3;  /* os_major */
	buf[5] = 0;  /* os_minor */

	uint16_t cpu_type_le = htole16(0x01c2); /* arbitrary StrongARM-ish placeholder */
	memcpy(buf + 8, &cpu_type_le, 2);

	uint32_t partner_le = htole32(0x1234);
	memcpy(buf + 16, &partner_le, 4);

	uint32_t name_off_le = htole32((uint32_t)header_size); /* device name string starts right after the fixed header */
	memcpy(buf + 24, &name_off_le, 4);

	for (size_t i = 0; i < name_units; i++) {
		uint16_t c_le = htole16(wide_name[i]);
		memcpy(buf + header_size + i * 2, &c_le, 2);
	}
	uint16_t nul_le = 0;
	memcpy(buf + header_size + name_units * 2, &nul_le, 2); /* NUL terminator */

	/* platform/model: point at a valid empty (NUL-only) string in its own
	 * trailing field, rather than at the packet boundary, so parsing them
	 * isn't an out-of-range warning in this fixture. */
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
	ssize_t n = send(fd, &le, sizeof(le), 0);
	assert(n == (ssize_t)sizeof(le));
}

/* --- Test 1: no password configured (pw_key == 0) --- */
static void test_connect_no_password(void)
{
	int fds[2];
	assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
	int device_side = fds[0];
	int host_side = fds[1];

	size_t packet_size;
	uint8_t *packet = build_fake_info_packet("Jornada728", &packet_size);

	/* Device sends: info-length header, then the info packet body. */
	send_u32(device_side, (uint32_t)packet_size);
	ssize_t n = send(device_side, packet, packet_size, 0);
	assert(n == (ssize_t)packet_size);
	free(packet);

	dccm_control_conn_t *conn = dccm_control_conn_new(host_side);
	assert(dccm_control_conn_state(conn) == DCCM_STATE_WAITING_HEADER);

	dccm_step_result_t result = dccm_control_conn_step(conn, 5);
	assert(result == DCCM_STEP_CONNECTED);
	assert(dccm_control_conn_state(conn) == DCCM_STATE_CONNECTED);
	assert(!dccm_control_conn_needs_password(conn));

	const dccm_device_info_t *info = dccm_control_conn_info(conn);
	assert(info != NULL);
	assert(info->os_major == 3);
	assert(info->current_partner_id == 0x1234);
	assert(info->device_name != NULL);
	assert(strcmp(info->device_name, "Jornada728") == 0);

	/* Pseudo-GUID: the packet's first 16 bytes formatted as a GUID string
	 * (see format_pseudo_guid() / synce_guid_to_string()). v1 = bytes 0-3
	 * (the unknown u32, 0 in this fixture) LE; v2 = bytes 4-5 (os_major=3,
	 * os_minor=0) LE = 0x0003; v3 = bytes 6-7 (unknown u16, 0) LE = 0x0000;
	 * remaining raw bytes 8-15 = cpu_type LE (0x01c2 -> C2 01) then zeros. */
	assert(strcmp(info->synth_guid, "{00000000-0003-0000-C201-000000000000}") == 0);

	dccm_control_conn_free(conn);
	close(device_side);
	printf("ok: connect sequence with no password configured\n");
}

/* --- Test 2: keepalive (header==0) is consumed without changing state --- */
static void test_keepalive_then_info(void)
{
	int fds[2];
	assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
	int device_side = fds[0];
	int host_side = fds[1];

	send_u32(device_side, 0); /* empty keepalive */

	size_t packet_size;
	uint8_t *packet = build_fake_info_packet("Test", &packet_size);
	send_u32(device_side, (uint32_t)packet_size);
	send(device_side, packet, packet_size, 0);
	free(packet);

	dccm_control_conn_t *conn = dccm_control_conn_new(host_side);

	dccm_step_result_t r1 = dccm_control_conn_step(conn, 5);
	assert(r1 == DCCM_STEP_PROGRESS);
	assert(dccm_control_conn_state(conn) == DCCM_STATE_WAITING_HEADER);

	dccm_step_result_t r2 = dccm_control_conn_step(conn, 5);
	assert(r2 == DCCM_STEP_CONNECTED);

	dccm_control_conn_free(conn);
	close(device_side);
	printf("ok: keepalive header consumed, then info packet connects\n");
}

/* --- Test 3: password challenge -> correct password -> connected --- */
static void test_password_flow_correct(void)
{
	int fds[2];
	assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
	int device_side = fds[0];
	int host_side = fds[1];

	/* Password-challenge header BEFORE the info packet — see the sequencing
	 * comment above dccm_control_conn_step() in dccm_control.c for why that
	 * order (not the reverse) is what step 8's synchronous pw_key check
	 * implies. */
	uint8_t pw_key = 0x5a;
	send_u32(device_side, (uint32_t)(512 + pw_key)); /* header >= 512 => password challenge */

	size_t packet_size;
	uint8_t *packet = build_fake_info_packet("Locked", &packet_size);
	send_u32(device_side, (uint32_t)packet_size);
	send(device_side, packet, packet_size, 0);
	free(packet);

	dccm_control_conn_t *conn = dccm_control_conn_new(host_side);

	dccm_step_result_t r1 = dccm_control_conn_step(conn, 5); /* consumes password-challenge header */
	assert(r1 == DCCM_STEP_PROGRESS);
	assert(dccm_control_conn_state(conn) == DCCM_STATE_WAITING_HEADER);

	dccm_step_result_t r2 = dccm_control_conn_step(conn, 5); /* consumes info packet, decides AUTH_PENDING */
	assert(r2 == DCCM_STEP_NEED_PASSWORD);
	assert(dccm_control_conn_state(conn) == DCCM_STATE_AUTH_PENDING);
	assert(dccm_control_conn_needs_password(conn));

	/* This all runs in one thread, so the "device" side can't block waiting
	 * to read the request before replying — pre-queue the reply (2-byte LE
	 * nonzero = correct) first; it'll just sit in the socketpair buffer
	 * until provide_password()'s read reaches it. Verify what the host
	 * actually sent afterward, once provide_password() has returned (by
	 * then the write is long complete, so this recv won't block either). */
	uint16_t reply_le = htole16(1);
	send(device_side, &reply_le, sizeof(reply_le), 0);

	bool correct = false;
	bool ok = dccm_control_conn_provide_password(conn, "hunter2", &correct);
	assert(ok);
	assert(correct);
	assert(dccm_control_conn_state(conn) == DCCM_STATE_CONNECTED);
	assert(strcmp(dccm_control_conn_cached_password(conn), "hunter2") == 0);

	uint16_t size_le;
	ssize_t n = recv(device_side, &size_le, sizeof(size_le), MSG_WAITALL);
	assert(n == (ssize_t)sizeof(size_le));
	uint16_t enc_size = letoh16(size_le);

	uint8_t *enc = malloc(enc_size);
	n = recv(device_side, enc, enc_size, MSG_WAITALL);
	assert(n == (ssize_t)enc_size);

	for (uint16_t i = 0; i < enc_size; i++)
		enc[i] ^= pw_key;
	wchar16_t *decoded = (wchar16_t *)enc;
	char *decoded_utf8 = wstr_to_utf8(decoded, enc_size / sizeof(wchar16_t) - 1); /* drop NUL */
	assert(strcmp(decoded_utf8, "hunter2") == 0);
	free(decoded_utf8);
	free(enc);

	dccm_control_conn_free(conn);
	close(device_side);
	printf("ok: password challenge, correct password -> connected\n");
}

/* --- Test 4: password challenge -> wrong password -> back to AUTH_PENDING --- */
static void test_password_flow_incorrect(void)
{
	int fds[2];
	assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
	int device_side = fds[0];
	int host_side = fds[1];

	send_u32(device_side, 512 + 0x11); /* password challenge, before info, per the sequencing note */

	size_t packet_size;
	uint8_t *packet = build_fake_info_packet("Locked2", &packet_size);
	send_u32(device_side, (uint32_t)packet_size);
	send(device_side, packet, packet_size, 0);
	free(packet);

	dccm_control_conn_t *conn = dccm_control_conn_new(host_side);
	dccm_control_conn_step(conn, 5);
	dccm_step_result_t r2 = dccm_control_conn_step(conn, 5);
	assert(r2 == DCCM_STEP_NEED_PASSWORD);

	/* Pre-queue "incorrect" (2-byte LE zero) before calling provide_password
	 * — same one-thread ordering constraint as test 3. */
	uint16_t reply_le = htole16(0);
	send(device_side, &reply_le, sizeof(reply_le), 0);

	bool correct = true;
	bool ok = dccm_control_conn_provide_password(conn, "wrong-guess", &correct);
	assert(ok);
	assert(!correct);
	assert(dccm_control_conn_state(conn) == DCCM_STATE_AUTH_PENDING);

	/* Drain what the host actually sent, now that provide_password() has
	 * returned (the write already completed, so this won't block). */
	uint8_t drain[256];
	recv(device_side, drain, sizeof(drain), 0);

	dccm_control_conn_free(conn);
	close(device_side);
	printf("ok: incorrect password returns to AUTH_PENDING for retry\n");
}

static dccm_control_conn_t *connected_conn(int *device_side)
{
	int fds[2];
	assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
	*device_side = fds[0];
	size_t packet_size;
	uint8_t *packet = build_fake_info_packet("Pinger", &packet_size);
	send_u32(fds[0], (uint32_t)packet_size);
	assert(send(fds[0], packet, packet_size, 0) == (ssize_t)packet_size);
	free(packet);
	dccm_control_conn_t *conn = dccm_control_conn_new(fds[1]);
	assert(dccm_control_conn_step(conn, 5) == DCCM_STEP_CONNECTED);
	return conn;
}

static void test_ping_echo_is_consumed_and_counted(void)
{
	int dev;
	dccm_control_conn_t *conn = connected_conn(&dev);

	assert(dccm_control_conn_maybe_ping(conn)); /* sends ping #1 */
	assert(dccm_control_conn_pings_sent(conn) == 1);
	assert(dccm_control_conn_unanswered_pings(conn) == 1);

	uint32_t ping_le;
	assert(recv(dev, &ping_le, 4, MSG_WAITALL) == 4);
	assert(letoh32(ping_le) == DCCM_PING_MAGIC); /* what the host sent */
	send_u32(dev, DCCM_PING_MAGIC);              /* the device echoes it, as seen in the captures */
	send_u32(dev, 0);                            /* plus an empty keepalive word */

	assert(dccm_control_conn_maybe_ping(conn));  /* drains first (next ping not yet due) */
	assert(dccm_control_conn_ping_replies(conn) == 1);
	assert(dccm_control_conn_unanswered_pings(conn) == 0);
	assert(!dccm_control_conn_peer_closed(conn));
	assert(!dccm_control_conn_ping_timed_out(conn));

	dccm_control_conn_free(conn);
	close(dev);
	printf("ok: ping echoes are consumed and reset the unanswered counter\n");
}

static void test_peer_close_is_detected(void)
{
	int dev;
	dccm_control_conn_t *conn = connected_conn(&dev);
	assert(!dccm_control_conn_ping_timed_out(conn));

	close(dev); /* the device drops the control connection */
	assert(!dccm_control_conn_maybe_ping(conn));
	assert(dccm_control_conn_peer_closed(conn));
	assert(dccm_control_conn_ping_timed_out(conn));

	dccm_control_conn_free(conn);
	printf("ok: the device closing the control connection is detected\n");
}

int main(void)
{
	test_ping_echo_is_consumed_and_counted();
	test_peer_close_is_detected();
	test_connect_no_password();
	test_keepalive_then_info();
	test_password_flow_correct();
	test_password_flow_incorrect();
	printf("All dccm_control tests passed.\n");
	return 0;
}
