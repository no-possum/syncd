/* SPDX-License-Identifier: MIT */
/*
 * Command and data channel framing.
 *
 * GOLDEN BYTES. Every array named golden_* below was produced by compiling
 * librra-0.14's lib/rrac.c UNMODIFIED against stub libsynce headers, calling
 * its own rrac_send_6f / rrac_send_70_3 / rrac_send_67 / rrac_send_data with
 * the arguments noted, and capturing what it wrote to the socket (2026-12-18).
 * They pin this implementation to the historical host's exact bytes. They are
 * NOT hardware captures.
 */
#include "fake_device.h"

#include "../wire/rra_io.h"

static const uint8_t golden_6f_7c1[] = { 0x6f, 0x00, 0x04, 0x00, 0xc1, 0x07, 0x00, 0x00 };

/* rrac_send_70_3(ids = {0x2711, 0x2712, 0x2714}, 3) */
static const uint8_t golden_70_3[] = {
	0x70, 0x00, 0x2c, 0x00, 0x28, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0xf0, 0x03, 0x00, 0x00, 0x00,
	0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x03, 0x00, 0x00, 0x00, 0x11, 0x27, 0x00, 0x00, 0x12, 0x27, 0x00, 0x00, 0x14, 0x27, 0x00, 0x00,
};

/* rrac_send_70_3(ids, 0) */
static const uint8_t golden_70_3_empty[] = {
	0x70, 0x00, 0x20, 0x00, 0x1c, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0xf0, 0x03, 0x00, 0x00, 0x00,
	0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00,
};

/* rrac_send_67(type 0x2713, ids = {0x0100002a, 0x0100002b}, 2) */
static const uint8_t golden_67[] = {
	0x67, 0x00, 0x14, 0x00, 0x00, 0x00, 0x00, 0x00, 0x13, 0x27, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00,
	0x2a, 0x00, 0x00, 0x01, 0x2b, 0x00, 0x00, 0x01,
};

/* rrac_send_data(object 0x0100002a, type 0x2713, flags 0, "abcde", 5): one chunk, 3 pad bytes */
static const uint8_t golden_data_5[] = {
	0x2a, 0x00, 0x00, 0x01, 0x13, 0x27, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x05, 0x00, 0xac, 0xff,
	0x61, 0x62, 0x63, 0x64, 0x65, 0x00, 0x00, 0x00,
};

/* rrac_send_data(object 0x0100002b, type 0x2713, flags 0x40, {1..8}, 8): one chunk, no padding */
static const uint8_t golden_data_8[] = {
	0x2b, 0x00, 0x00, 0x01, 0x13, 0x27, 0x00, 0x00, 0x40, 0x00, 0x00, 0x00, 0x08, 0x00, 0xa0, 0xff,
	0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08,
};

/* rrac_send_data(object 0x0100002c, ..., 0x1003 bytes): header + first chunk header, then the
 * second chunk header and its 3 data bytes + 1 pad byte (the 0x1000 data bytes between are
 * byte i = i*7+1). */
static const uint8_t golden_data_big_head[] = { 0x2c, 0x00, 0x00, 0x01, 0x13, 0x27, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x10, 0x10, 0x00 };
static const uint8_t golden_data_big_tail[] = { 0x03, 0x00, 0xa4, 0xff, 0x01, 0x08, 0x0f, 0x00 };

/* rrac_send_data(OBJECT_ID_STOP, 0, 0, NULL, 0) */
static const uint8_t golden_stop[] = { 0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };

static rra_session_t *make_session(int *peer_cmd, int *peer_data)
{
	int c[2], d[2];
	assert(socketpair(AF_UNIX, SOCK_STREAM, 0, c) == 0);
	assert(socketpair(AF_UNIX, SOCK_STREAM, 0, d) == 0);
	rra_session_t *s = NULL;
	assert(rra_session_create(c[0], d[0], NULL, &s) == RRA_OK);
	s->io_timeout_ms = 300;
	*peer_cmd = c[1];
	*peer_data = d[1];
	return s;
}

static void test_encoders_match_librra(void)
{
	uint8_t *m = NULL;
	size_t len = 0;

	assert(rra_cmd_encode_discover(&m, &len) == RRA_OK);
	assert(len == sizeof(golden_6f_7c1) && memcmp(m, golden_6f_7c1, len) == 0);
	free(m);

	uint32_t ignored[3] = { 0x2711, 0x2712, 0x2714 };
	assert(rra_cmd_encode_subscribe(ignored, 3, &m, &len) == RRA_OK);
	assert(len == sizeof(golden_70_3) && memcmp(m, golden_70_3, len) == 0);
	free(m);
	assert(rra_cmd_encode_subscribe(NULL, 0, &m, &len) == RRA_OK);
	assert(len == sizeof(golden_70_3_empty) && memcmp(m, golden_70_3_empty, len) == 0);
	free(m);

	uint32_t ids[2] = { 0x0100002a, 0x0100002b };
	assert(rra_cmd_encode_get_objects(0x2713, ids, 2, &m, &len) == RRA_OK);
	assert(len == sizeof(golden_67) && memcmp(m, golden_67, len) == 0);
	free(m);

	assert(rra_cmd_encode_get_objects(0x2713, ids, 0, &m, &len) == RRA_ERR_ARG);
	assert(rra_cmd_encode_get_objects(0x2713, ids, RRA_GET_OBJECTS_MAX_IDS + 1, &m, &len) == RRA_ERR_ARG);
	assert(rra_cmd_encode_subscribe(ids, RRA_SUBSCRIBE_MAX_IDS + 1, &m, &len) == RRA_ERR_ARG);

	/* explicit little-endian helpers, independent of host byte order */
	uint8_t b[4];
	rra_put_u32(b, 0x11223344);
	assert(b[0] == 0x44 && b[1] == 0x33 && b[2] == 0x22 && b[3] == 0x11 && rra_get_u32(b) == 0x11223344);
	rra_put_u16(b, 0xbeef);
	assert(b[0] == 0xef && b[1] == 0xbe && rra_get_u16(b) == 0xbeef);
	printf("ok: encoders reproduce librra's bytes for 0x6F/0x7C1, 0x70/3 and 0x67\n");
}

static void expect_refused(rra_session_t *s, int peer, const uint8_t *msg, size_t len, const char *what)
{
	uint64_t before = s->counters.refused_by_gate;
	assert(!rra_cmd_is_read_only(msg, len));
	assert(rra_cmd_send(s, msg, len) == RRA_ERR_READ_ONLY);
	assert(s->counters.refused_by_gate == before + 1);
	uint8_t byte;
	assert(recv(peer, &byte, 1, MSG_DONTWAIT) < 0); /* nothing reached the wire */
	(void)what;
}

static void test_read_only_gate(void)
{
	int pc, pd;
	rra_session_t *s = make_session(&pc, &pd);

	assert(rra_cmd_is_read_only(golden_6f_7c1, sizeof(golden_6f_7c1)));
	assert(rra_cmd_is_read_only(golden_70_3, sizeof(golden_70_3)));
	assert(rra_cmd_is_read_only(golden_70_3_empty, sizeof(golden_70_3_empty)));
	assert(rra_cmd_is_read_only(golden_67, sizeof(golden_67)));

	/* The historical WRITE messages, built exactly as librra builds them. */
	/* rrac_send_65(type, id, id, 0): "mark object unchanged" (rra_syncmgr_mark_object_unchanged) */
	uint8_t c65[20] = { 0x65, 0x00, 0x10, 0x00, 0x13, 0x27, 0, 0, 0x2a, 0, 0, 1, 0x2a, 0, 0, 1, 0, 0, 0, 0 };
	expect_refused(s, pc, c65, sizeof(c65), "0x65");
	/* rrac_send_66(type, id, flags): delete / put announce */
	uint8_t c66[20] = { 0x66, 0x00, 0x10, 0x00, 0, 0, 0, 0, 0x13, 0x27, 0, 0, 0x2a, 0, 0, 1, 0, 0, 0, 0 };
	expect_refused(s, pc, c66, sizeof(c66), "0x66");
	/* rrac_send_6f(6): used by rra_syncmgr_put_multiple_objects */
	uint8_t c6f6[8] = { 0x6f, 0x00, 0x04, 0x00, 0x06, 0, 0, 0 };
	expect_refused(s, pc, c6f6, sizeof(c6f6), "0x6F/6");
	uint8_t c6f10[8] = { 0x6f, 0x00, 0x04, 0x00, 0x10, 0, 0, 0 };
	expect_refused(s, pc, c6f10, sizeof(c6f10), "0x6F/0x10");
	/* rrac_send_70_2: same command as the subscription, subcommand 2 */
	uint8_t c702[244];
	memset(c702, 0, sizeof(c702));
	rra_put_u16(c702, 0x70);
	rra_put_u16(c702 + 2, sizeof(c702) - 4);
	rra_put_u32(c702 + 4, sizeof(c702) - 8);
	rra_put_u32(c702 + 8, 0xf0000001u);
	rra_put_u32(c702 + 12, 2);
	expect_refused(s, pc, c702, sizeof(c702), "0x70/2");

	/* Malformed variants of the allowed commands are refused too. */
	uint8_t bad[sizeof(golden_67)];
	memcpy(bad, golden_67, sizeof(bad));
	bad[12] = 3; /* count says 3, message carries 2 */
	expect_refused(s, pc, bad, sizeof(bad), "0x67 count mismatch");
	memcpy(bad, golden_67, sizeof(bad));
	bad[2] = 0x10; /* header size disagrees with the length */
	expect_refused(s, pc, bad, sizeof(bad), "0x67 size mismatch");
	uint8_t bad70[sizeof(golden_70_3)];
	memcpy(bad70, golden_70_3, sizeof(bad70));
	bad70[16] = 3; /* the undocumented word librra always sends as 2 */
	expect_refused(s, pc, bad70, sizeof(bad70), "0x70/3 altered");
	expect_refused(s, pc, golden_67, 3, "truncated");
	expect_refused(s, pc, NULL, 0, "null");
	uint8_t unknown[8] = { 0x71, 0x00, 0x04, 0x00, 0, 0, 0, 0 };
	expect_refused(s, pc, unknown, sizeof(unknown), "unknown command");

	/* An allowed message does go out, unchanged. */
	assert(rra_cmd_send(s, golden_67, sizeof(golden_67)) == RRA_OK);
	uint8_t got[sizeof(golden_67)];
	assert(fd_read_all(pc, got, sizeof(got)) && memcmp(got, golden_67, sizeof(got)) == 0);
	assert(s->counters.cmd_messages_sent == 1 && s->counters.cmd_bytes_sent == sizeof(golden_67));

	close(pc);
	close(pd);
	rra_session_close(s);
	printf("ok: read-only gate passes only 0x6F/0x7C1, 0x70/3, 0x67; 0x65, 0x66, 0x6F/6, 0x6F/0x10, 0x70/2 and malformed forms never reach the wire\n");
}

struct dribbler {
	int fd;
	const uint8_t *data;
	size_t len;
	size_t stop_after; /* close after this many bytes (0 = send all, keep open) */
	size_t piece;      /* 0 = one byte at a time; else write in pieces of this size */
};

static void *dribble_thread(void *arg)
{
	struct dribbler *d = arg;
	size_t n = d->stop_after ? d->stop_after : d->len;
	if (d->piece) {
		for (size_t off = 0; off < n; off += d->piece) {
			fd_write_all(d->fd, d->data + off, n - off < d->piece ? n - off : d->piece);
			fd_sleep_ms(1);
		}
	} else {
		fd_write_dribble(d->fd, d->data, n);
	}
	if (d->stop_after)
		shutdown(d->fd, SHUT_WR);
	return NULL;
}

static void test_command_receive(void)
{
	int pc, pd;
	rra_session_t *s = make_session(&pc, &pd);
	rra_cmd_t cmd;

	/* nothing arrives: clean timeout */
	int64_t t0 = rra_now_ms();
	assert(rra_cmd_recv(s, rra_deadline_in(80), &cmd) == RRA_ERR_TIMEOUT);
	assert(rra_now_ms() - t0 >= 70 && cmd.payload == NULL);

	/* a 0x6C reply to 0x70 delivered ONE BYTE AT A TIME: partial header and partial payload reads */
	static const uint8_t reply70[] = { 0x6c, 0x00, 0x10, 0x00, 0x70, 0, 0, 0, 1, 0, 0, 0, 2, 0, 0, 0, 3, 0, 0, 0 };
	struct dribbler d = { .fd = pc, .data = reply70, .len = sizeof(reply70) };
	pthread_t th;
	pthread_create(&th, NULL, dribble_thread, &d);
	assert(rra_cmd_recv(s, rra_deadline_in(2000), &cmd) == RRA_OK);
	pthread_join(th, NULL);
	uint32_t reply_to = 0;
	assert(cmd.command == 0x6c && cmd.size == 16 && rra_cmd_reply_to(&cmd, &reply_to) == RRA_OK && reply_to == 0x70);
	assert(rra_get_u32(cmd.payload + 12) == 3);
	rra_cmd_free(&cmd);

	/* zero-length payload is a valid frame */
	static const uint8_t empty[] = { 0x69, 0x00, 0x00, 0x00 };
	assert(fd_write_all(pc, empty, sizeof(empty)));
	assert(rra_cmd_recv(s, rra_deadline_in(500), &cmd) == RRA_OK && cmd.size == 0 && cmd.payload == NULL);
	uint32_t code;
	assert(rra_notify_code(&cmd, &code) == RRA_ERR_PROTOCOL); /* invalid header content: too short for a notify */
	rra_cmd_free(&cmd);

	/* parsers reject wrong command / short payloads */
	rra_cmd_t fake = { .command = 0x6c, .size = 3, .payload = (uint8_t *)"\0\0\0" };
	assert(rra_cmd_reply_to(&fake, &reply_to) == RRA_ERR_PROTOCOL);
	fake.command = 0x6e;
	rra_error_packet_t ep;
	assert(rra_cmd_parse_error(&fake, &ep) == RRA_ERR_PROTOCOL);
	rra_negotiation_t np;
	fake.command = 0x65;
	assert(rra_cmd_parse_negotiation(&fake, &np) == RRA_ERR_PROTOCOL);

	/* maximum payload the 16-bit size field allows: accepted, fully read */
	static uint8_t big[4 + 0xffff];
	rra_put_u16(big, 0x69);
	rra_put_u16(big + 2, 0xffff);
	for (size_t i = 4; i < sizeof(big); i++)
		big[i] = (uint8_t)i;
	struct dribbler db = { .fd = pc, .data = big, .len = sizeof(big), .piece = 1021 }; /* 65 uneven pieces */
	pthread_create(&th, NULL, dribble_thread, &db);
	assert(rra_cmd_recv(s, rra_deadline_in(60000), &cmd) == RRA_OK && cmd.size == 0xffff);
	pthread_join(th, NULL);
	assert(memcmp(cmd.payload, big + 4, 0xffff) == 0);
	rra_cmd_free(&cmd);

	/* header promises 16 bytes, only 5 arrive, then silence: deadline hits mid-payload */
	static const uint8_t stalled[] = { 0x6c, 0x00, 0x10, 0x00, 1, 2, 3, 4, 5 };
	assert(fd_write_all(pc, stalled, sizeof(stalled)));
	assert(rra_cmd_recv(s, rra_deadline_in(100), &cmd) == RRA_ERR_TIMEOUT && cmd.payload == NULL);

	close(pc);
	close(pd);
	rra_session_close(s);

	/* connection closed in the middle of a command (after 2 of 4 header bytes, and mid-payload) */
	for (size_t stop = 2; stop <= 9; stop += 7) {
		s = make_session(&pc, &pd);
		struct dribbler dc = { .fd = pc, .data = reply70, .len = sizeof(reply70), .stop_after = stop };
		pthread_create(&th, NULL, dribble_thread, &dc);
		assert(rra_cmd_recv(s, rra_deadline_in(2000), &cmd) == RRA_ERR_CLOSED);
		pthread_join(th, NULL);
		close(pc);
		close(pd);
		rra_session_close(s);
	}
	printf("ok: command receive handles byte-at-a-time delivery, empty and 64 KiB payloads, stalls and mid-command closure\n");
}

static void test_data_receive(void)
{
	int pc, pd;
	rra_session_t *s = make_session(&pc, &pd);
	rra_data_header_t h;
	uint8_t *payload;
	size_t len;
	rra_data_stats_t st;

	/* librra's own bytes: 5-byte object (3 pad bytes), final-chunk flag */
	assert(fd_write_all(pd, golden_data_5, sizeof(golden_data_5)));
	assert(rra_data_recv_header(s, rra_deadline_in(500), &h) == RRA_OK);
	assert(h.object_id == 0x0100002a && h.type_id == 0x2713 && h.flags == 0);
	assert(rra_data_recv_body(s, rra_deadline_in(500), &payload, &len, &st) == RRA_OK);
	assert(len == 5 && memcmp(payload, "abcde", 5) == 0);
	assert(st.chunks == 1 && st.pad_flag_mismatches == 0 && st.last_stuff == 0xffac && st.nonzero_pad_bytes == 0);
	free(payload);

	/* 8 bytes: already aligned, flags preserved */
	assert(fd_write_all(pd, golden_data_8, sizeof(golden_data_8)));
	assert(rra_data_recv_header(s, rra_deadline_in(500), &h) == RRA_OK && h.flags == 0x40);
	assert(rra_data_recv_body(s, rra_deadline_in(500), &payload, &len, &st) == RRA_OK);
	assert(len == 8 && payload[0] == 1 && payload[7] == 8 && st.chunks == 1 && st.last_stuff == 0xffa0);
	free(payload);

	/* multi-chunk: 0x1003 bytes = 0x1000 + 3 (+1 pad), assembled from librra's head/tail bytes */
	static uint8_t big[0x1003], wire[16 + 0x1000 + 8];
	for (size_t i = 0; i < sizeof(big); i++)
		big[i] = (uint8_t)(i * 7 + 1);
	memcpy(wire, golden_data_big_head, 16);
	memcpy(wire + 16, big, 0x1000);
	memcpy(wire + 16 + 0x1000, golden_data_big_tail, 8);
	struct dribbler d = { .fd = pd, .data = wire, .len = sizeof(wire) };
	pthread_t th;
	pthread_create(&th, NULL, dribble_thread, &d); /* a byte at a time: partial chunk reads */
	assert(rra_data_recv_header(s, rra_deadline_in(20000), &h) == RRA_OK && h.object_id == 0x0100002c);
	assert(rra_data_recv_body(s, rra_deadline_in(20000), &payload, &len, &st) == RRA_OK);
	pthread_join(th, NULL);
	assert(len == sizeof(big) && memcmp(payload, big, len) == 0);
	assert(st.chunks == 2 && st.first_stuff == 0x0010 && st.last_stuff == 0xffa4 && st.pad_flag_mismatches == 0);
	free(payload);

	/* the fake device's sender is the same encoding (it feeds every other test) */
	int sp[2];
	assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sp) == 0);
	assert(fd_send_object(sp[0], 0x0100002a, 0x2713, 0, (const uint8_t *)"abcde", 5, 0x1000, false));
	uint8_t echo[sizeof(golden_data_5)];
	assert(fd_read_all(sp[1], echo, sizeof(echo)) && memcmp(echo, golden_data_5, sizeof(echo)) == 0);
	assert(fd_send_object(sp[0], 0x0100002c, 0x2713, 0, big, sizeof(big), 0x1000, false));
	static uint8_t echo_big[sizeof(wire)];
	assert(fd_read_all(sp[1], echo_big, sizeof(echo_big)) && memcmp(echo_big, wire, sizeof(wire)) == 0);
	close(sp[0]);
	close(sp[1]);

	/* STOP marker: a bare header, no body */
	assert(fd_write_all(pd, golden_stop, sizeof(golden_stop)));
	assert(rra_data_recv_header(s, rra_deadline_in(500), &h) == RRA_OK && h.object_id == RRA_OBJECT_ID_STOP);

	/* zero-length object framed as one empty final chunk */
	static const uint8_t empty_final[] = { 0x00, 0x00, 0xa0, 0xff };
	assert(fd_write_all(pd, empty_final, sizeof(empty_final)));
	assert(rra_data_recv_body(s, rra_deadline_in(500), &payload, &len, &st) == RRA_OK && len == 0 && payload != NULL);
	free(payload);

	/* pad bits that disagree with the size: counted by default (librra only warns) ... */
	static const uint8_t mismatch[] = { 0x05, 0x00, 0xa0, 0xff, 'a', 'b', 'c', 'd', 'e', 0, 0, 0 };
	assert(fd_write_all(pd, mismatch, sizeof(mismatch)));
	assert(rra_data_recv_body(s, rra_deadline_in(500), &payload, &len, &st) == RRA_OK && len == 5);
	assert(st.pad_flag_mismatches == 1);
	free(payload);
	/* ... and non-zero padding is counted, never copied into the payload */
	static const uint8_t dirty_pad[] = { 0x02, 0x00, 0xa8, 0xff, 'x', 'y', 0x7f, 0x7f };
	assert(fd_write_all(pd, dirty_pad, sizeof(dirty_pad)));
	assert(rra_data_recv_body(s, rra_deadline_in(500), &payload, &len, &st) == RRA_OK && len == 2);
	assert(st.nonzero_pad_bytes == 2 && payload[0] == 'x' && payload[1] == 'y');
	free(payload);
	/* ... and an error in strict mode */
	s->limits.strict_chunk_padding = true;
	assert(fd_write_all(pd, mismatch, sizeof(mismatch)));
	assert(rra_data_recv_body(s, rra_deadline_in(500), &payload, &len, &st) == RRA_ERR_PROTOCOL && payload == NULL);
	close(pc);
	close(pd);
	rra_session_close(s);

	/* a chunk larger than librra's 0x1000 is accepted but counted */
	s = make_session(&pc, &pd);
	static uint8_t over[4 + 0x2000];
	rra_put_u16(over, 0x2000);
	rra_put_u16(over + 2, 0xffa0);
	assert(fd_write_all(pd, over, sizeof(over)));
	assert(rra_data_recv_body(s, rra_deadline_in(500), &payload, &len, &st) == RRA_OK && len == 0x2000);
	assert(st.oversize_chunks == 1);
	free(payload);

	/* payload-size limit: the object would exceed max_object_bytes */
	s->limits.max_object_bytes = 0x1800;
	static uint8_t two[4 + 0x1000 + 4];
	rra_put_u16(two, 0x1000);
	rra_put_u16(two + 2, 0x0010);
	rra_put_u16(two + 4 + 0x1000, 0x1000);
	rra_put_u16(two + 4 + 0x1000 + 2, 0xffa0);
	assert(fd_write_all(pd, two, sizeof(two)));
	assert(rra_data_recv_body(s, rra_deadline_in(500), &payload, &len, &st) == RRA_ERR_LIMIT && payload == NULL);
	close(pc);
	close(pd);
	rra_session_close(s);

	/* endless empty non-final chunks: a malformed stream, not an infinite loop */
	s = make_session(&pc, &pd);
	for (int i = 0; i < 32; i++) {
		static const uint8_t empty_more[] = { 0x00, 0x00, 0x10, 0x00 };
		assert(fd_write_all(pd, empty_more, sizeof(empty_more)));
	}
	assert(rra_data_recv_body(s, rra_deadline_in(500), &payload, &len, &st) == RRA_ERR_PROTOCOL);
	close(pc);
	close(pd);
	rra_session_close(s);

	/* truncated: header cut short, chunk header cut short, chunk data cut short, padding cut short */
	static const size_t cuts[] = { 7, 14, 19, 22 };
	for (size_t i = 0; i < sizeof(cuts) / sizeof(cuts[0]); i++) {
		s = make_session(&pc, &pd);
		assert(fd_write_all(pd, golden_data_5, cuts[i]));
		shutdown(pd, SHUT_WR);
		rra_status_t r = rra_data_recv_header(s, rra_deadline_in(500), &h);
		if (r == RRA_OK)
			r = rra_data_recv_body(s, rra_deadline_in(500), &payload, &len, &st);
		assert(r == RRA_ERR_CLOSED);
		close(pc);
		close(pd);
		rra_session_close(s);
	}
	/* ... and a chunk that simply stops arriving */
	s = make_session(&pc, &pd);
	assert(fd_write_all(pd, golden_data_5, 18));
	assert(rra_data_recv_header(s, rra_deadline_in(500), &h) == RRA_OK);
	assert(rra_data_recv_body(s, rra_deadline_in(100), &payload, &len, &st) == RRA_ERR_TIMEOUT && payload == NULL);
	assert(s->counters.data_bytes_sent == 0);
	close(pc);
	close(pd);
	rra_session_close(s);

	printf("ok: data receive handles single and multi-chunk objects, padding, final-chunk flag, STOP, limits, malformed and truncated streams\n");
}

static void test_session_and_io(void)
{
	rra_session_t *s = (rra_session_t *)1;
	assert(rra_session_create(-1, -1, NULL, &s) == RRA_ERR_ARG && s == NULL);
	rra_limits_t lim;
	rra_limits_default(&lim);
	assert(lim.max_object_bytes == 64u * 1024 * 1024 && !lim.strict_chunk_padding);
	rra_session_close(NULL);

	int sp[2];
	assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sp) == 0);
	close(sp[1]);
	uint8_t byte = 0;
	assert(rra_io_write_full(sp[0], &byte, 1, rra_deadline_in(200)) == RRA_ERR_CLOSED); /* no SIGPIPE */
	close(sp[0]);
	assert(strcmp(rra_status_str(RRA_ERR_READ_ONLY), "refused by read-only gate") == 0);
	printf("ok: session creation rejects bad fds; a write to a closed peer is an error, not a signal\n");
}

int main(void)
{
	test_encoders_match_librra();
	test_read_only_gate();
	test_command_receive();
	test_data_receive();
	test_session_and_io();
	return 0;
}
