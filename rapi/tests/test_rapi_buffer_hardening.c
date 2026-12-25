/* SPDX-License-Identifier: MIT */
/*
 * test_rapi_buffer_hardening.c — WP1 (wire-layer hardening) tests.
 *
 * Kept as its own file so it doesn't have to be merged into the existing
 * test_rapi_buffer.c; fold it in or leave it separate, either works with the
 * CMake registration. Uses socketpair(), so it needs no loopback port.
 */
#define _DEFAULT_SOURCE
#include "../wire/rapi_buffer.h"
#include "../../support/byteorder.h"

#include <assert.h>
#include <stdio.h>
#include <signal.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static void raw_send_u32(int fd, uint32_t v)
{
	uint32_t le = htole32(v);
	assert(write(fd, &le, sizeof(le)) == (ssize_t)sizeof(le));
}

static void test_oversized_frame_rejected(void)
{
	int fds[2];
	assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);

	/* Declares a frame just past the limit; no body follows. A correct
	 * implementation must refuse on the header alone (not allocate, not
	 * wait for 16 MiB+ of body that will never come). */
	raw_send_u32(fds[0], RAPI_BUFFER_MAX_FRAME + 1);

	rapi_buffer_t *buf = rapi_buffer_new();
	assert(!rapi_buffer_recv(fds[1], buf, 2));
	assert(rapi_buffer_size(buf) == 0);

	rapi_buffer_free(buf);
	close(fds[0]);
	close(fds[1]);
	printf("ok: oversized declared frame rejected before allocation\n");
}

static void test_huge_declared_frame_rejected(void)
{
	int fds[2];
	assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
	raw_send_u32(fds[0], 0xFFFFFFFFu);

	rapi_buffer_t *buf = rapi_buffer_new();
	assert(!rapi_buffer_recv(fds[1], buf, 2));

	rapi_buffer_free(buf);
	close(fds[0]);
	close(fds[1]);
	printf("ok: 0xFFFFFFFF declared frame rejected\n");
}

static void test_frame_at_limit_boundary_accepted_header(void)
{
	/* A small, valid frame still round-trips (no behavior change for
	 * existing callers). */
	int fds[2];
	assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);

	rapi_buffer_t *out = rapi_buffer_new();
	assert(rapi_buffer_write_u32(out, 0xdeadbeef));
	assert(rapi_buffer_send(fds[0], out));

	rapi_buffer_t *in = rapi_buffer_new();
	assert(rapi_buffer_recv(fds[1], in, 2));
	uint32_t v = 0;
	assert(rapi_buffer_read_u32(in, &v) && v == 0xdeadbeef);

	rapi_buffer_free(out);
	rapi_buffer_free(in);
	close(fds[0]);
	close(fds[1]);
	printf("ok: ordinary frame still round-trips\n");
}

static void test_truncated_frame(void)
{
	int fds[2];
	assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);

	raw_send_u32(fds[0], 100);
	assert(write(fds[0], "0123456789", 10) == 10);
	close(fds[0]); /* peer vanishes mid-frame */

	rapi_buffer_t *buf = rapi_buffer_new();
	assert(!rapi_buffer_recv(fds[1], buf, 2));

	rapi_buffer_free(buf);
	close(fds[1]);
	printf("ok: truncated frame fails cleanly\n");
}

static void test_counted_string_round_trip(void)
{
	rapi_buffer_t *b = rapi_buffer_new();
	/* [count=3]['A','B','C'] — count excludes any terminator */
	assert(rapi_buffer_write_u32(b, 3));
	assert(rapi_buffer_write_u16(b, 'A'));
	assert(rapi_buffer_write_u16(b, 'B'));
	assert(rapi_buffer_write_u16(b, 'C'));
	assert(rapi_buffer_write_u32(b, 0x11223344)); /* trailing sentinel */

	/* Reading goes through the same buffer: reuse as a read buffer by
	 * round-tripping it over a socketpair. */
	int fds[2];
	assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
	assert(rapi_buffer_send(fds[0], b));
	rapi_buffer_t *r = rapi_buffer_new();
	assert(rapi_buffer_recv(fds[1], r, 2));

	wchar16_t out[8];
	uint32_t cap = 8;
	assert(rapi_buffer_read_counted_string(r, out, &cap));
	assert(cap == 3);
	assert(out[0] == 'A' && out[1] == 'B' && out[2] == 'C' && out[3] == 0);

	uint32_t sentinel = 0;
	assert(rapi_buffer_read_u32(r, &sentinel) && sentinel == 0x11223344);

	rapi_buffer_free(b);
	rapi_buffer_free(r);
	close(fds[0]);
	close(fds[1]);
	printf("ok: counted string round trip (no presence flag, NUL appended)\n");
}

static rapi_buffer_t *loop(rapi_buffer_t *w)
{
	int fds[2];
	assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
	assert(rapi_buffer_send(fds[0], w));
	rapi_buffer_t *r = rapi_buffer_new();
	assert(rapi_buffer_recv(fds[1], r, 2));
	close(fds[0]);
	close(fds[1]);
	return r;
}

static void test_counted_string_too_small_stays_aligned(void)
{
	rapi_buffer_t *w = rapi_buffer_new();
	assert(rapi_buffer_write_u32(w, 4));
	for (int i = 0; i < 4; i++)
		assert(rapi_buffer_write_u16(w, 'a' + i));
	assert(rapi_buffer_write_u32(w, 0xAABBCCDD));
	rapi_buffer_t *r = loop(w);

	wchar16_t out[4];
	uint32_t cap = 4; /* needs 5 (4 + NUL) */
	assert(!rapi_buffer_read_counted_string(r, out, &cap));
	assert(cap == 4); /* reports the exact wire count */

	uint32_t next = 0;
	assert(rapi_buffer_read_u32(r, &next) && next == 0xAABBCCDD); /* still aligned */

	rapi_buffer_free(w);
	rapi_buffer_free(r);
	printf("ok: counted string with too-small capacity fails but consumes its bytes\n");
}

static void test_counted_string_bogus_count(void)
{
	rapi_buffer_t *w = rapi_buffer_new();
	assert(rapi_buffer_write_u32(w, 0xFFFFFFFFu)); /* absurd count, no data */
	rapi_buffer_t *r = loop(w);

	wchar16_t out[8];
	uint32_t cap = 8;
	assert(!rapi_buffer_read_counted_string(r, out, &cap));

	rapi_buffer_free(w);
	rapi_buffer_free(r);
	printf("ok: counted string with a count beyond the buffer is rejected\n");
}

static void test_skip_bounds(void)
{
	rapi_buffer_t *w = rapi_buffer_new();
	assert(rapi_buffer_write_u32(w, 1));
	assert(rapi_buffer_write_u32(w, 2));
	rapi_buffer_t *r = loop(w);

	assert(!rapi_buffer_skip(r, 9));           /* more than remains: refused */
	assert(rapi_buffer_remaining(r) == 8);     /* ...and nothing moved */
	assert(rapi_buffer_skip(r, 4));
	uint32_t v = 0;
	assert(rapi_buffer_read_u32(r, &v) && v == 2);
	assert(rapi_buffer_skip(r, 0));            /* zero skip at the end is fine */

	rapi_buffer_free(w);
	rapi_buffer_free(r);
	printf("ok: skip is bounds-checked and non-destructive on failure\n");
}

static void test_filetime_round_trip(void)
{
	rapi_buffer_t *w = rapi_buffer_new();
	assert(rapi_buffer_write_filetime(w, 0x01234567, 0x89abcdef));
	rapi_buffer_t *r = loop(w);

	uint32_t lo = 0, hi = 0;
	assert(rapi_buffer_read_filetime(r, &lo, &hi));
	assert(lo == 0x01234567 && hi == 0x89abcdef);
	assert(!rapi_buffer_read_filetime(r, &lo, &hi)); /* exhausted */

	rapi_buffer_free(w);
	rapi_buffer_free(r);
	printf("ok: filetime round trip\n");
}

static void test_optional_bytes_overflow_cannot_run_past_end(void)
{
	/* have_parameter=1, size=1000, have_value=1, then only 4 data bytes.
	 * The caller expects at most 4. Before hardening, the 996-byte
	 * "overflow skip" just advanced read_index past the end, making
	 * remaining() wrap to a huge value. */
	rapi_buffer_t *w = rapi_buffer_new();
	assert(rapi_buffer_write_u32(w, 1));
	assert(rapi_buffer_write_u32(w, 1000));
	assert(rapi_buffer_write_u32(w, 1));
	assert(rapi_buffer_write_u32(w, 0x01020304));
	rapi_buffer_t *r = loop(w);

	uint32_t out = 0;
	assert(!rapi_buffer_read_optional_bytes(r, &out, sizeof(out)));
	assert(rapi_buffer_remaining(r) <= rapi_buffer_size(r)); /* no wrap */

	rapi_buffer_free(w);
	rapi_buffer_free(r);
	printf("ok: optional-bytes overflow skip is bounds-checked\n");
}

static void test_optional_u32_overflow_cannot_run_past_end(void)
{
	rapi_buffer_t *w = rapi_buffer_new();
	assert(rapi_buffer_write_u32(w, 1));
	assert(rapi_buffer_write_u32(w, 0x7fffffff)); /* claimed size */
	assert(rapi_buffer_write_u32(w, 1));
	assert(rapi_buffer_write_u32(w, 7));
	rapi_buffer_t *r = loop(w);

	bool present = false;
	uint32_t value = 0;
	assert(!rapi_buffer_read_optional_u32(r, &present, &value));
	assert(rapi_buffer_remaining(r) <= rapi_buffer_size(r));

	rapi_buffer_free(w);
	rapi_buffer_free(r);
	printf("ok: optional-u32 overflow skip is bounds-checked\n");
}

static double now_s(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void test_trickling_peer_cannot_rearm_timeout(void)
{
	int fds[2];
	assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);

	pid_t pid = fork();
	assert(pid >= 0);
	if (pid == 0) {
		/* 10-byte frame whose bytes arrive 300 ms apart: ~3 s in total,
		 * every individual wait is shorter than the 1 s timeout. */
		close(fds[1]);
		raw_send_u32(fds[0], 10);
		for (int i = 0; i < 10; i++) {
			usleep(300 * 1000);
			if (write(fds[0], "x", 1) != 1)
				break;
		}
		_exit(0);
	}
	close(fds[0]);

	rapi_buffer_t *buf = rapi_buffer_new();
	double t0 = now_s();
	assert(!rapi_buffer_recv(fds[1], buf, 1));
	double took = now_s() - t0;
	assert(took < 2.0); /* one deadline for the whole frame, not 1 s per partial read */

	rapi_buffer_free(buf);
	close(fds[1]);
	kill(pid, SIGKILL);
	waitpid(pid, NULL, 0);
	printf("ok: a trickling peer cannot re-arm the frame timeout (gave up after %.1fs)\n", took);
}

static void test_send_to_closed_peer_does_not_raise_sigpipe(void)
{
	int fds[2];
	assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
	close(fds[1]); /* peer gone; default SIGPIPE disposition is still in force */

	rapi_buffer_t *b = rapi_buffer_new();
	assert(rapi_buffer_write_u32(b, 1));
	assert(!rapi_buffer_send(fds[0], b));

	rapi_buffer_free(b);
	close(fds[0]);
	printf("ok: sending to a closed peer fails cleanly instead of killing the process\n");
}

int main(void)
{
	test_trickling_peer_cannot_rearm_timeout();
	test_send_to_closed_peer_does_not_raise_sigpipe();
	test_oversized_frame_rejected();
	test_huge_declared_frame_rejected();
	test_frame_at_limit_boundary_accepted_header();
	test_truncated_frame();
	test_counted_string_round_trip();
	test_counted_string_too_small_stays_aligned();
	test_counted_string_bogus_count();
	test_skip_bounds();
	test_filetime_round_trip();
	test_optional_bytes_overflow_cannot_run_past_end();
	test_optional_u32_overflow_cannot_run_past_end();
	printf("All rapi_buffer hardening tests passed.\n");
	return 0;
}
