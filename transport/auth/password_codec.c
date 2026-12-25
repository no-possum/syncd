/* SPDX-License-Identifier: MIT */
#define _DEFAULT_SOURCE /* must precede any system header */
#include "password_codec.h"
#include "../../support/byteorder.h"
#include "../../support/ioutil.h"
#include "../../support/log.h"
#include "../../support/secure.h"
#include "../../support/wstr.h"

#include <stdlib.h>
#include <string.h>

bool password_codec_send(int fd, const char *ascii_password, uint8_t key)
{
	wchar16_t *wide = wstr_from_utf8(ascii_password);
	if (!wide) {
		sr_error("failed to convert password to UTF-16LE");
		return false;
	}

	size_t char_count = wstr_strlen(wide) + 1; /* incl. NUL, matching password.c */
	size_t byte_size = char_count * sizeof(wchar16_t);
	/* The wire carries the size as a u16: a longer password would silently
	 * wrap and desync the exchange. (Real passwords are nowhere near this.) */
	if (byte_size > UINT16_MAX) {
		sr_error("password too long to encode (%zu bytes, max %u)", byte_size, (unsigned)UINT16_MAX);
		sr_secure_zero(wide, byte_size);
		wstr_free(wide);
		return false;
	}
	uint8_t *encoded = malloc(byte_size);
	if (!encoded) {
		sr_secure_zero(wide, byte_size);
		wstr_free(wide);
		return false;
	}
	memcpy(encoded, wide, byte_size);
	sr_secure_zero(wide, byte_size); /* plaintext UTF-16 copy of the password */
	wstr_free(wide);

	for (size_t i = 0; i < byte_size; i++)
		encoded[i] ^= key;

	uint16_t size_le = htole16((uint16_t)byte_size);
	bool ok = io_write_fully(fd, &size_le, sizeof(size_le)) &&
		  io_write_fully(fd, encoded, byte_size);
	/* XOR with a one-byte key is obfuscation, not secrecy — but the encoded
	 * form is trivially reversible, so treat it like the password itself. */
	sr_secure_zero(encoded, byte_size);
	free(encoded);
	return ok;
}

bool password_codec_recv_reply(int fd, size_t reply_size, int timeout_seconds, bool *out_correct)
{
	if (reply_size != 1 && reply_size != 2) {
		sr_error("password_codec_recv_reply: invalid reply_size %zu (must be 1 or 2)", reply_size);
		return false;
	}

	uint8_t raw[2] = { 0, 0 };
	io_status_t status = io_read_fully_timeout(fd, raw, reply_size, timeout_seconds);
	if (status != IO_OK)
		return false;

	if (reply_size == 1) {
		*out_correct = raw[0] != 0;
	} else {
		uint16_t word_le;
		memcpy(&word_le, raw, sizeof(word_le));
		*out_correct = letoh16(word_le) != 0;
	}
	return true;
}
