/* SPDX-License-Identifier: MIT */
/* Write-path wire layer: the four write encoders and the data-channel sender
 * against librra's own bytes, and the policy-aware gate.
 *
 * GOLDEN BYTES. Produced by compiling librra-0.14 lib/rrac.c VERBATIM against
 * stub headers and capturing what rrac_send_65 / rrac_send_66 / rrac_send_6f /
 * rrac_send_data write (harness: rra/tests/golden/librra_write_harness.c).
 * They are librra's bytes, NOT hardware captures. */
#include "fake_device.h"

#include "../replication/rra_file_object.h"
#include "../wire/rra_command.h"
#include "../wire/rra_data.h"
#include "../wire/rra_io.h"

/* rrac_send_65(0x2712, 0x0f001d76, 0x0f001d76, 0)  == rra_syncmgr_mark_object_unchanged */
static const uint8_t golden_ack[] = { 0x65, 0x00, 0x10, 0x00, 0x12, 0x27, 0x00, 0x00, 0x76, 0x1d, 0x00, 0x0f, 0x76, 0x1d,
	0x00, 0x0f, 0x00, 0x00, 0x00, 0x00 };
/* rrac_send_65(0x2712, 0x0f002000, 0x0f002000, 0x08000000) */
static const uint8_t golden_confirm[] = { 0x65, 0x00, 0x10, 0x00, 0x12, 0x27, 0x00, 0x00, 0x00, 0x20, 0x00, 0x0f, 0x00,
	0x20, 0x00, 0x0f, 0x00, 0x00, 0x00, 0x08 };
/* rrac_send_66(0x2712, 0x0f001d76, 1) */
static const uint8_t golden_delete[] = { 0x66, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x12, 0x27, 0x00, 0x00, 0x76, 0x1d,
	0x00, 0x0f, 0x01, 0x00, 0x00, 0x00 };
/* rrac_send_6f(6) */
static const uint8_t golden_put_done[] = { 0x6f, 0x00, 0x04, 0x00, 0x06, 0x00, 0x00, 0x00 };
/* rrac_send_data(0, 0x2712, 2, "hello", 5) */
static const uint8_t golden_data_new[] = { 0x00, 0x00, 0x00, 0x00, 0x12, 0x27, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x05,
	0x00, 0xac, 0xff, 0x68, 0x65, 0x6c, 0x6c, 0x6f, 0x00, 0x00, 0x00 };
/* rrac_send_data(0x0f001d76, 0x2712, 0x40, {1..8}, 8) */
static const uint8_t golden_data_update[] = { 0x76, 0x1d, 0x00, 0x0f, 0x12, 0x27, 0x00, 0x00, 0x40, 0x00, 0x00, 0x00, 0x08,
	0x00, 0xa0, 0xff, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08 };
/* rrac_send_data(0x0f001d76, 0x2712, 0x40, 0x2003 bytes of (i*7+(i>>8))): 8220 bytes on the wire,
 * chunk headers at 12 (size 0x1000 stuff 0x0010), 4112 (0x1000, 0x0020), 8212 (0x0003, 0xffa4),
 * last four bytes 20 27 2e 00. */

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

static bool nothing_on(int fd)
{
	uint8_t byte;
	return recv(fd, &byte, 1, MSG_DONTWAIT) < 0;
}

static void test_encoders(void)
{
	uint8_t *m = NULL;
	size_t len = 0;
	assert(rra_cmd_encode_mark_unchanged(0x2712, 0x0f001d76, &m, &len) == RRA_OK);
	assert(len == sizeof(golden_ack) && memcmp(m, golden_ack, len) == 0);
	free(m);
	assert(rra_cmd_encode_confirm_id(0x2712, 0x0f002000, &m, &len) == RRA_OK);
	assert(len == sizeof(golden_confirm) && memcmp(m, golden_confirm, len) == 0);
	free(m);
	assert(rra_cmd_encode_delete(0x2712, 0x0f001d76, &m, &len) == RRA_OK);
	assert(len == sizeof(golden_delete) && memcmp(m, golden_delete, len) == 0);
	free(m);
	assert(rra_cmd_encode_put_done(&m, &len) == RRA_OK);
	assert(len == sizeof(golden_put_done) && memcmp(m, golden_put_done, len) == 0);
	free(m);

	/* ids that can never name an object are refused at the encoder */
	assert(rra_cmd_encode_mark_unchanged(0x2712, 0, &m, &len) == RRA_ERR_ARG);
	assert(rra_cmd_encode_mark_unchanged(0x2712, 0xffffffffu, &m, &len) == RRA_ERR_ARG);
	assert(rra_cmd_encode_delete(0x2712, 0, &m, &len) == RRA_ERR_ARG);
	assert(rra_cmd_encode_delete(0x2712, 0xffffffffu, &m, &len) == RRA_ERR_ARG);
	assert(rra_cmd_encode_confirm_id(0x2712, 0, &m, &len) == RRA_ERR_ARG);
	printf("ok: 0x65 acknowledge, 0x65 id confirmation, 0x66 delete and 0x6F/6 reproduce librra's bytes\n");
}

static void test_classification(void)
{
	assert(rra_cmd_classify(golden_ack, sizeof(golden_ack)) == RRA_MSG_WRITE_ACK);
	assert(rra_cmd_classify(golden_confirm, sizeof(golden_confirm)) == RRA_MSG_WRITE_PUT);
	assert(rra_cmd_classify(golden_put_done, sizeof(golden_put_done)) == RRA_MSG_WRITE_PUT);
	assert(rra_cmd_classify(golden_delete, sizeof(golden_delete)) == RRA_MSG_WRITE_DELETE);
	/* none of them is a read message */
	assert(!rra_cmd_is_read_only(golden_ack, sizeof(golden_ack)) && !rra_cmd_is_read_only(golden_delete, sizeof(golden_delete)) &&
		!rra_cmd_is_read_only(golden_put_done, sizeof(golden_put_done)));
	uint8_t *m = NULL;
	size_t len = 0;
	assert(rra_cmd_encode_discover(&m, &len) == RRA_OK && rra_cmd_classify(m, len) == RRA_MSG_READ);
	free(m);

	/* near misses stay refused whatever the policy */
	uint8_t v[20];
	memcpy(v, golden_ack, 20);
	rra_put_u32(v + 12, 0x0f001d77); /* two different ids */
	assert(rra_cmd_classify(v, 20) == RRA_MSG_REFUSED);
	memcpy(v, golden_ack, 20);
	rra_put_u32(v + 16, 1); /* unknown flags */
	assert(rra_cmd_classify(v, 20) == RRA_MSG_REFUSED);
	memcpy(v, golden_ack, 20);
	rra_put_u32(v + 8, 0);
	rra_put_u32(v + 12, 0); /* id 0 */
	assert(rra_cmd_classify(v, 20) == RRA_MSG_REFUSED);
	memcpy(v, golden_delete, 20);
	rra_put_u32(v + 16, 2); /* an index librra never sends */
	assert(rra_cmd_classify(v, 20) == RRA_MSG_REFUSED);
	memcpy(v, golden_delete, 20);
	rra_put_u32(v + 4, 1); /* non-zero first word */
	assert(rra_cmd_classify(v, 20) == RRA_MSG_REFUSED);
	memcpy(v, golden_delete, 20);
	rra_put_u32(v + 12, 0xffffffffu); /* the STOP id */
	assert(rra_cmd_classify(v, 20) == RRA_MSG_REFUSED);
	uint8_t sub10[8] = { 0x6f, 0, 4, 0, 0x10, 0, 0, 0 }; /* 0x6F sub 0x10: librra has only a receiver for it */
	assert(rra_cmd_classify(sub10, 8) == RRA_MSG_REFUSED);
	uint8_t wrong_size[20];
	memcpy(wrong_size, golden_ack, 20);
	rra_put_u16(wrong_size + 2, 12);
	assert(rra_cmd_classify(wrong_size, 20) == RRA_MSG_REFUSED);
	assert(rra_cmd_classify(golden_ack, 19) == RRA_MSG_REFUSED && rra_cmd_classify(NULL, 0) == RRA_MSG_REFUSED);

	rra_write_policy_t none = { 0 }, ack = { .allow_ack = true }, put = { .allow_put = true }, del = { .allow_delete = true };
	assert(rra_write_policy_allows(&none, RRA_MSG_READ) && rra_write_policy_allows(NULL, RRA_MSG_READ));
	assert(!rra_write_policy_allows(&none, RRA_MSG_WRITE_ACK) && !rra_write_policy_allows(&none, RRA_MSG_WRITE_PUT) &&
		!rra_write_policy_allows(&none, RRA_MSG_WRITE_DELETE) && !rra_write_policy_allows(NULL, RRA_MSG_WRITE_ACK));
	assert(rra_write_policy_allows(&ack, RRA_MSG_WRITE_ACK) && !rra_write_policy_allows(&ack, RRA_MSG_WRITE_PUT) &&
		!rra_write_policy_allows(&ack, RRA_MSG_WRITE_DELETE));
	assert(rra_write_policy_allows(&put, RRA_MSG_WRITE_PUT) && !rra_write_policy_allows(&put, RRA_MSG_WRITE_ACK) &&
		!rra_write_policy_allows(&put, RRA_MSG_WRITE_DELETE));
	assert(rra_write_policy_allows(&del, RRA_MSG_WRITE_DELETE) && !rra_write_policy_allows(&del, RRA_MSG_WRITE_ACK) &&
		!rra_write_policy_allows(&del, RRA_MSG_WRITE_PUT));
	rra_write_policy_t all = { true, true, true };
	assert(!rra_write_policy_allows(&all, RRA_MSG_REFUSED));
	printf("ok: messages are classified by exact bytes; near misses are refused under every policy\n");
}

static void expect_refused(rra_session_t *s, int peer, const uint8_t *msg, size_t len)
{
	uint64_t before = s->counters.refused_by_gate, sent = s->counters.cmd_messages_sent;
	assert(rra_cmd_send(s, msg, len) == RRA_ERR_READ_ONLY);
	assert(s->counters.refused_by_gate == before + 1 && s->counters.cmd_messages_sent == sent);
	assert(nothing_on(peer));
}

static void expect_sent(rra_session_t *s, int peer, const uint8_t *msg, size_t len)
{
	uint8_t got[64];
	assert(rra_cmd_send(s, msg, len) == RRA_OK);
	assert(fd_read_all(peer, got, len) && memcmp(got, msg, len) == 0 && nothing_on(peer));
}

static void test_gate_policy(void)
{
	int pc, pd;
	rra_session_t *s = make_session(&pc, &pd);

	/* a fresh session is read-only: every write message is refused */
	assert(!s->write_policy.allow_ack && !s->write_policy.allow_put && !s->write_policy.allow_delete);
	expect_refused(s, pc, golden_ack, sizeof(golden_ack));
	expect_refused(s, pc, golden_confirm, sizeof(golden_confirm));
	expect_refused(s, pc, golden_put_done, sizeof(golden_put_done));
	expect_refused(s, pc, golden_delete, sizeof(golden_delete));

	/* each switch opens exactly its own class */
	rra_write_policy_t p = { .allow_ack = true };
	rra_session_set_write_policy(s, &p);
	expect_sent(s, pc, golden_ack, sizeof(golden_ack));
	expect_refused(s, pc, golden_confirm, sizeof(golden_confirm));
	expect_refused(s, pc, golden_put_done, sizeof(golden_put_done));
	expect_refused(s, pc, golden_delete, sizeof(golden_delete));
	assert(s->counters.acks_sent == 1);

	p = (rra_write_policy_t){ .allow_put = true };
	rra_session_set_write_policy(s, &p);
	expect_refused(s, pc, golden_ack, sizeof(golden_ack));
	expect_sent(s, pc, golden_confirm, sizeof(golden_confirm));
	expect_sent(s, pc, golden_put_done, sizeof(golden_put_done));
	expect_refused(s, pc, golden_delete, sizeof(golden_delete));
	assert(s->counters.id_confirms_sent == 1 && s->counters.commits_sent == 1);

	p = (rra_write_policy_t){ .allow_delete = true };
	rra_session_set_write_policy(s, &p);
	expect_refused(s, pc, golden_ack, sizeof(golden_ack));
	expect_refused(s, pc, golden_put_done, sizeof(golden_put_done));
	expect_sent(s, pc, golden_delete, sizeof(golden_delete));
	assert(s->counters.deletes_sent == 1 && s->counters.acks_sent == 1);

	/* a hand-built near miss is refused even with everything on */
	p = (rra_write_policy_t){ true, true, true };
	rra_session_set_write_policy(s, &p);
	uint8_t bad[20];
	memcpy(bad, golden_ack, 20);
	rra_put_u32(bad + 16, 0x40);
	expect_refused(s, pc, bad, sizeof(bad));

	/* NULL policy = back to read-only */
	rra_session_set_write_policy(s, NULL);
	expect_refused(s, pc, golden_ack, sizeof(golden_ack));
	assert(nothing_on(pd) && s->counters.data_bytes_sent == 0);
	close(pc);
	close(pd);
	rra_session_close(s);
	printf("ok: default session refuses every write; each policy switch opens only its own message class\n");
}

static void test_data_send(void)
{
	int pc, pd;
	rra_session_t *s = make_session(&pc, &pd);
	static uint8_t big[0x2003], got[0x3000];
	for (size_t i = 0; i < sizeof(big); i++)
		big[i] = (uint8_t)(i * 7 + (i >> 8));

	/* refused without allow_put: nothing reaches the data channel */
	uint64_t before = s->counters.refused_by_gate;
	assert(rra_data_send_object(s, 0, 0x2712, RRA_OBJECT_FLAG_NEW, (const uint8_t *)"hello", 5) == RRA_ERR_READ_ONLY);
	rra_write_policy_t p = { .allow_ack = true, .allow_delete = true };
	rra_session_set_write_policy(s, &p);
	assert(rra_data_send_object(s, 0, 0x2712, RRA_OBJECT_FLAG_NEW, (const uint8_t *)"hello", 5) == RRA_ERR_READ_ONLY);
	assert(s->counters.refused_by_gate == before + 2 && s->counters.data_bytes_sent == 0 && nothing_on(pd));

	p.allow_put = true;
	rra_session_set_write_policy(s, &p);

	/* argument rules: nothing is written for any of these */
	const uint8_t *h = (const uint8_t *)"hello";
	assert(rra_data_send_object(s, 5, 0x2712, RRA_OBJECT_FLAG_NEW, h, 5) == RRA_ERR_ARG);       /* new with an id */
	assert(rra_data_send_object(s, 0, 0x2712, RRA_OBJECT_FLAG_UPDATE, h, 5) == RRA_ERR_ARG);    /* update without one */
	assert(rra_data_send_object(s, 0xffffffffu, 0x2712, RRA_OBJECT_FLAG_UPDATE, h, 5) == RRA_ERR_ARG); /* the STOP id */
	assert(rra_data_send_object(s, 5, 0x2712, 0, h, 5) == RRA_ERR_ARG);                         /* unknown flags */
	assert(rra_data_send_object(s, 5, 0x2712, 0x42, h, 5) == RRA_ERR_ARG);
	assert(rra_data_send_object(s, 0, 0x2712, RRA_OBJECT_FLAG_NEW, h, 0) == RRA_ERR_ARG);       /* empty object */
	assert(rra_data_send_object(s, 0, 0x2712, RRA_OBJECT_FLAG_NEW, NULL, 5) == RRA_ERR_ARG);
	s->limits.max_object_bytes = 4;
	assert(rra_data_send_object(s, 0, 0x2712, RRA_OBJECT_FLAG_NEW, h, 5) == RRA_ERR_ARG);       /* over the size limit */
	rra_limits_default(&s->limits);
	assert(s->counters.data_bytes_sent == 0 && s->counters.objects_sent == 0 && nothing_on(pd));

	assert(rra_data_send_object(s, 0, 0x2712, RRA_OBJECT_FLAG_NEW, h, 5) == RRA_OK);
	assert(fd_read_all(pd, got, sizeof(golden_data_new)) && memcmp(got, golden_data_new, sizeof(golden_data_new)) == 0);
	uint8_t eight[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
	assert(rra_data_send_object(s, 0x0f001d76, 0x2712, RRA_OBJECT_FLAG_UPDATE, eight, 8) == RRA_OK);
	assert(fd_read_all(pd, got, sizeof(golden_data_update)) && memcmp(got, golden_data_update, sizeof(golden_data_update)) == 0);
	assert(s->counters.objects_sent == 2 && s->counters.data_bytes_sent == 48);

	/* multi-chunk: framing identical to librra's for the same input */
	assert(rra_data_send_object(s, 0x0f001d76, 0x2712, RRA_OBJECT_FLAG_UPDATE, big, sizeof(big)) == RRA_OK);
	assert(fd_read_all(pd, got, 8220) && nothing_on(pd));
	assert(memcmp(got, golden_data_update, 12) == 0);
	assert(rra_get_u16(got + 12) == 0x1000 && rra_get_u16(got + 14) == 0x0010);
	assert(rra_get_u16(got + 4112) == 0x1000 && rra_get_u16(got + 4114) == 0x0020);
	assert(rra_get_u16(got + 8212) == 0x0003 && rra_get_u16(got + 8214) == 0xffa4);
	assert(got[8216] == 0x20 && got[8217] == 0x27 && got[8218] == 0x2e && got[8219] == 0x00);
	assert(memcmp(got + 16, big, 0x1000) == 0 && memcmp(got + 4116, big + 0x1000, 0x1000) == 0);
	assert(s->counters.data_bytes_sent == 48 + 8220 && nothing_on(pc));

	/* the library's own receiver reads back what the sender writes (round trip, sizes around the chunk edge) */
	int rc, rd;
	rra_session_t *r = make_session(&rc, &rd);
	static const size_t sizes[] = { 1, 2, 3, 4, 5, 0xfff, 0x1000, 0x1001, 0x2000, 0x2003 };
	for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
		/* cross-wire: what `s` sends on its data channel, `r` receives on its own */
		assert(rra_data_send_object(s, 0x100 + (uint32_t)i, 0x2712, RRA_OBJECT_FLAG_UPDATE, big, sizes[i]) == RRA_OK);
		size_t wire = 12 + ((sizes[i] + 0xfff) / 0x1000) * 4 + ((sizes[i] + 3) & ~(size_t)3);
		assert(fd_read_all(pd, got, wire));
		assert(fd_write_all(rd, got, wire));
		rra_data_header_t hdr;
		uint8_t *payload = NULL;
		size_t plen = 0;
		rra_data_stats_t stats;
		assert(rra_data_recv_header(r, rra_deadline_in(300), &hdr) == RRA_OK && hdr.object_id == 0x100 + i &&
			hdr.flags == RRA_OBJECT_FLAG_UPDATE);
		assert(rra_data_recv_body(r, rra_deadline_in(300), &payload, &plen, &stats) == RRA_OK);
		assert(plen == sizes[i] && memcmp(payload, big, plen) == 0 && stats.pad_flag_mismatches == 0 &&
			stats.oversize_chunks == 0);
		free(payload);
	}
	close(rc);
	close(rd);
	rra_session_close(r);
	close(pc);
	close(pd);
	rra_session_close(s);
	printf("ok: data-channel sender is refused without allow_put, enforces id/flag rules, and reproduces librra's framing\n");
}

static void test_file_object(void)
{
	/* The BIO.TXT shape seen on hardware: 34 bytes = 4 + 8 UTF-16 units + 14 content bytes, attributes 0x20. */
	uint8_t *obj = NULL;
	size_t len = 0;
	assert(rra_file_object_encode(RRA_FILE_ATTR_FILE, "BIO.TXT", (const uint8_t *)"fourteen bytes", 14, &obj, &len) == RRA_OK);
	assert(len == 34 && rra_get_u32(obj) == 0x20 && obj[4] == 'B' && obj[5] == 0 && obj[16] == 'T' && obj[18] == 0 && obj[19] == 0);
	assert(memcmp(obj + 20, "fourteen bytes", 14) == 0);
	rra_file_object_t f;
	assert(rra_file_object_decode(obj, len, &f) == RRA_OK);
	assert(f.attributes == 0x20 && strcmp(f.path, "BIO.TXT") == 0 && f.content_length == 14 && f.content == obj + 20);
	free(obj);

	/* '/' becomes the device's separator; a zero-length file is header only */
	assert(rra_file_object_encode(RRA_FILE_ATTR_FILE, "dir/a.txt", NULL, 0, &obj, &len) == RRA_OK);
	assert(len == 4 + 2 * 10 && rra_file_object_decode(obj, len, &f) == RRA_OK && strcmp(f.path, "dir\\a.txt") == 0 &&
		f.content_length == 0);
	free(obj);
	assert(rra_file_object_encode(RRA_FILE_ATTR_DIRECTORY, "newdir", NULL, 0, &obj, &len) == RRA_OK);
	assert(rra_get_u32(obj) == 0x10);
	free(obj);

	/* paths that must never be sent */
	static const char *bad[] = { "", "\\abs.txt", "/abs.txt", "..", "../x", "a/../b", "a//b", "a/", ".", "c:x", "a*b", "a?b",
		"a\"b", "a<b", "a|b", "a\nb" };
	for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		assert(!rra_file_object_path_ok(bad[i]));
		assert(rra_file_object_encode(RRA_FILE_ATTR_FILE, bad[i], (const uint8_t *)"x", 1, &obj, &len) == RRA_ERR_ARG);
	}
	char longname[300];
	memset(longname, 'a', sizeof(longname));
	longname[259] = '\0';
	assert(rra_file_object_path_ok(longname));
	longname[259] = 'a';
	longname[260] = '\0';
	assert(!rra_file_object_path_ok(longname));
	assert(rra_file_object_path_ok("a.b") && rra_file_object_path_ok("...x") && rra_file_object_path_ok("sub dir\\file name.txt"));
	assert(rra_file_object_encode(0x21, "a.txt", NULL, 0, &obj, &len) == RRA_ERR_ARG);
	assert(rra_file_object_encode(RRA_FILE_ATTR_DIRECTORY, "d", (const uint8_t *)"x", 1, &obj, &len) == RRA_ERR_ARG);

	/* decoder: truncated or unterminated buffers are rejected */
	uint8_t raw[12] = { 0x20, 0, 0, 0, 'a', 0, 'b', 0, 'c', 0, 'd', 0 };
	assert(rra_file_object_decode(raw, sizeof(raw), &f) == RRA_ERR_PROTOCOL); /* no terminator */
	uint8_t empty_name[8] = { 0x20, 0, 0, 0, 0, 0, 'x', 'y' };
	assert(rra_file_object_decode(empty_name, sizeof(empty_name), &f) == RRA_ERR_PROTOCOL);
	assert(rra_file_object_decode(raw, 5, &f) == RRA_ERR_PROTOCOL);
	printf("ok: File object payload builder/parser (layout verified on hardware for reads) and path rules\n");
}

int main(void)
{
	test_encoders();
	test_classification();
	test_gate_policy();
	test_data_send();
	test_file_object();
	return 0;
}
