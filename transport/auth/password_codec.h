/* SPDX-License-Identifier: MIT */
/*
 * password_codec.h — the XOR password scheme shared by both device
 * connections (RE findings §5).
 *
 * Confirmed directly from source (password.c: synce_password_send/
 * synce_password_recv_reply, and rapi_context.c: rapi_context_connect's use
 * of them with reply size 1 on the port-990 RAPI connection): the wire
 * scheme is identical in both places —
 *   [u16 LE size][UTF-16LE password incl. NUL, XORed byte-wise against key]
 * — but the two call sites read back a DIFFERENT reply size:
 *   - port 5679 (transport/control's dccm_control.c): 2-byte LE reply
 *   - port 990 (rapi/session, this phase): 1-byte reply
 * synce_password_recv_reply() in the original handles both by taking size
 * as a parameter (1 or 2) — this module does the same, rather than having
 * two near-identical copies (which is what transport/control/dccm_control.c
 * had until this refactor).
 */
#ifndef SYNCD_PASSWORD_CODEC_H
#define SYNCD_PASSWORD_CODEC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Encodes `ascii_password` as SynCE's UTF-16LE-incl.-NUL, XORed against
 * `key`, and sends it on `fd` as [u16 LE size][data]. */
bool password_codec_send(int fd, const char *ascii_password, uint8_t key);

/* Reads the reply on `fd` and reports whether the device accepted the
 * password. `reply_size` must be 1 (port 990 / RAPI session) or 2 (port
 * 5679 / control connection) — passing anything else is a programming
 * error and returns false without touching the socket. */
bool password_codec_recv_reply(int fd, size_t reply_size, int timeout_seconds, bool *out_correct);

#endif /* SYNCD_PASSWORD_CODEC_H */
