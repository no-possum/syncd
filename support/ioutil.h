/* SPDX-License-Identifier: MIT */
/*
 * ioutil.h — blocking-with-timeout read/write over a bare fd.
 *
 * Pulled out during the auth phase since transport/control/dccm_control.c
 * and transport/auth/password_codec.c both needed the same "poll() then
 * read() in a loop, distinguishing timeout from a real error" logic.
 * rapi/wire/rapi_buffer.c has its own local copy with slightly different
 * (always-blocking, no timeout/error distinction needed at that layer) —
 * left as-is rather than forced onto this shape, but this is the one to
 * reach for in any new module.
 */
#ifndef SYNCD_IOUTIL_H
#define SYNCD_IOUTIL_H

#include <stdbool.h>
#include <stddef.h>

typedef enum {
	IO_OK,
	IO_TIMEOUT, /* nothing arrived within the timeout, and nothing partial was read either */
	IO_ERROR,   /* a real I/O error, EOF, or a stall mid-read (partial data then timeout) */
} io_status_t;

/* Reads exactly `size` bytes into `out`, waiting up to `timeout_seconds`
 * (via poll()) for the first byte. Once any byte has arrived, a subsequent
 * stall is treated as IO_ERROR rather than IO_TIMEOUT — a clean "nothing
 * happened yet" and a "the peer went silent mid-message" are different
 * situations for a caller to handle. */
io_status_t io_read_fully_timeout(int fd, void *out, size_t size, int timeout_seconds);

/* Writes exactly `size` bytes from `data`, retrying on EINTR. */
bool io_write_fully(int fd, const void *data, size_t size);

#endif /* SYNCD_IOUTIL_H */
