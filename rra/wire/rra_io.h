/* SPDX-License-Identifier: MIT */
/*
 * rra_io.h — deadline-based exact read/write on a socket.
 *
 * support/ioutil.h restarts its timeout on every poll() and works in whole
 * seconds; RRA wants ONE absolute deadline to cover a whole message (header
 * and payload, however TCP fragments them), so it carries its own helpers.
 * Deadlines are absolute CLOCK_MONOTONIC milliseconds from rra_now_ms().
 */
#ifndef SYNCD_RRA_IO_H
#define SYNCD_RRA_IO_H

#include "../rra_status.h"

#include <stddef.h>
#include <stdint.h>

int64_t rra_now_ms(void);

/* Absolute deadline `timeout_ms` from now (timeout_ms < 0 is treated as 0). */
int64_t rra_deadline_in(int timeout_ms);

/* Reads exactly `size` bytes. RRA_ERR_TIMEOUT if the deadline passes first
 * (also mid-message), RRA_ERR_CLOSED on EOF, RRA_ERR_IO on a socket error.
 * `*got` (may be NULL) is how many bytes arrived before a failure. */
rra_status_t rra_io_read_full(int fd, void *out, size_t size, int64_t deadline_ms, size_t *got);

/* Writes exactly `size` bytes (never raises SIGPIPE on a socket). */
rra_status_t rra_io_write_full(int fd, const void *data, size_t size, int64_t deadline_ms);

/* RRA_OK when `fd` is readable (or at EOF), RRA_ERR_TIMEOUT otherwise. */
rra_status_t rra_io_wait_readable(int fd, int64_t deadline_ms);

/* Waits until one of two fds is readable. *which = 0 or 1 (fd_a wins a tie). */
rra_status_t rra_io_wait_readable2(int fd_a, int fd_b, int64_t deadline_ms, int *which);

#endif /* SYNCD_RRA_IO_H */
