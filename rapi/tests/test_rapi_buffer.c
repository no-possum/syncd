/* SPDX-License-Identifier: MIT */
#include "../wire/rapi_buffer.h"
#include "../../support/wstr.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static void test_u32_roundtrip(void)
{
	rapi_buffer_t *buf = rapi_buffer_new();
	assert(rapi_buffer_write_u32(buf, 0xDEADBEEFu));
	assert(rapi_buffer_size(buf) == 4);

	uint32_t v = 0;
	assert(rapi_buffer_read_u32(buf, &v));
	assert(v == 0xDEADBEEFu);
	assert(rapi_buffer_remaining(buf) == 0);

	rapi_buffer_free(buf);
	printf("ok: u32 roundtrip\n");
}

static void test_string_roundtrip(void)
{
	rapi_buffer_t *buf = rapi_buffer_new();
	wchar16_t *w = wstr_from_utf8("Jornada");
	assert(w);
	assert(rapi_buffer_write_string(buf, w));

	wchar16_t out[32];
	uint32_t count = 32;
	assert(rapi_buffer_read_string(buf, out, &count));
	assert(count == wstr_strlen(w) + 1); /* incl. NUL, per wire convention */
	assert(out[count - 1] == 0);

	char *back = wstr_to_utf8(out, count - 1);
	assert(strcmp(back, "Jornada") == 0);

	free(back);
	wstr_free(w);
	rapi_buffer_free(buf);
	printf("ok: string roundtrip\n");
}

static void test_null_string(void)
{
	rapi_buffer_t *buf = rapi_buffer_new();
	assert(rapi_buffer_write_string(buf, NULL));
	assert(rapi_buffer_size(buf) == 4);

	uint32_t presence = 1;
	assert(rapi_buffer_read_u32(buf, &presence));
	assert(presence == 0);

	rapi_buffer_free(buf);
	printf("ok: null string encodes as bare 0\n");
}

/* rapi_buffer_read_optional_u32() parses the general presence+size+have_value
 * wire shape that a device response uses for an out/inout parameter — that's
 * the wire format rapi_buffer_write_optional_inout() (and _out()) produce,
 * NOT the simpler 3-field presence+size+data shape write_optional_in()
 * produces for a pure request-side "in" parameter (there's nothing on the
 * response side to read back for those). Exercise the actual pairing here. */
static void test_optional_inout_roundtrip(void)
{
	rapi_buffer_t *buf = rapi_buffer_new();
	uint32_t value = 42;
	assert(rapi_buffer_write_optional_inout(buf, &value, sizeof(value)));

	bool present = false;
	uint32_t out_value = 0;
	assert(rapi_buffer_read_optional_u32(buf, &present, &out_value));
	assert(present);
	assert(out_value == 42);

	rapi_buffer_free(buf);
	printf("ok: optional inout/out u32 roundtrip (response-shaped)\n");
}

static void test_optional_absent(void)
{
	rapi_buffer_t *buf = rapi_buffer_new();
	assert(rapi_buffer_write_optional_inout(buf, NULL, 0));

	bool present = true;
	uint32_t out_value = 999;
	assert(rapi_buffer_read_optional_u32(buf, &present, &out_value));
	assert(!present);

	rapi_buffer_free(buf);
	printf("ok: absent optional\n");
}

/* write_optional_in() is the simpler request-side shape: presence, size,
 * data — no send_data flag, since an "in" parameter is either fully present
 * or absent. Confirm its wire bytes match that 3-field shape exactly. */
static void test_optional_in_wire_shape(void)
{
	rapi_buffer_t *buf = rapi_buffer_new();
	uint32_t value = 7;
	assert(rapi_buffer_write_optional_in(buf, &value, sizeof(value)));
	assert(rapi_buffer_size(buf) == 4 + 4 + 4); /* presence + size + data, no send_data flag */

	uint32_t presence = 0, size = 0, data = 0;
	assert(rapi_buffer_read_u32(buf, &presence));
	assert(rapi_buffer_read_u32(buf, &size));
	assert(rapi_buffer_read_u32(buf, &data));
	assert(presence == 1 && size == 4 && data == 7);

	rapi_buffer_free(buf);
	printf("ok: optional-in wire shape (presence+size+data, no send_data flag)\n");
}

static void test_response_header_success(void)
{
	rapi_buffer_t *buf = rapi_buffer_new();
	assert(rapi_buffer_write_u32(buf, 0)); /* result_1 == 0: protocol succeeded */
	assert(rapi_buffer_write_u32(buf, 0x1234)); /* pretend last_error follows */

	rapi_response_header_t hdr;
	assert(rapi_buffer_read_response_header(buf, &hdr));
	assert(!hdr.protocol_failed);

	uint32_t last_error = 0;
	assert(rapi_buffer_read_u32(buf, &last_error));
	assert(last_error == 0x1234);

	rapi_buffer_free(buf);
	printf("ok: response header (success path)\n");
}

static void test_response_header_protocol_failure(void)
{
	rapi_buffer_t *buf = rapi_buffer_new();
	assert(rapi_buffer_write_u32(buf, 1)); /* result_1 == 1: protocol failed */
	assert(rapi_buffer_write_u32(buf, 0x80004005)); /* E_FAIL as result_2 */

	rapi_response_header_t hdr;
	assert(rapi_buffer_read_response_header(buf, &hdr));
	assert(hdr.protocol_failed);
	assert((uint32_t)hdr.hresult == 0x80004005u);
	assert(rapi_buffer_remaining(buf) == 0); /* nothing else to read on this path */

	rapi_buffer_free(buf);
	printf("ok: response header (protocol failure path)\n");
}

/* End-to-end: send a framed message across a real socketpair and recv it
 * back out, exercising the length-prefix framing (not just the in-memory
 * marshaling helpers above). */
static void test_frame_over_socketpair(void)
{
	int fds[2];
	assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);

	rapi_buffer_t *out = rapi_buffer_new();
	assert(rapi_buffer_write_opcode(out, 0x05)); /* CeCreateFile */
	assert(rapi_buffer_write_u32(out, 0xCAFEBABEu));
	assert(rapi_buffer_send(fds[0], out));

	rapi_buffer_t *in = rapi_buffer_new();
	assert(rapi_buffer_recv(fds[1], in, 5));
	assert(rapi_buffer_size(in) == 8);

	uint32_t opcode = 0, param = 0;
	assert(rapi_buffer_read_u32(in, &opcode));
	assert(rapi_buffer_read_u32(in, &param));
	assert(opcode == 0x05);
	assert(param == 0xCAFEBABEu);

	rapi_buffer_free(out);
	rapi_buffer_free(in);
	close(fds[0]);
	close(fds[1]);
	printf("ok: frame send/recv over socketpair\n");
}

int main(void)
{
	test_u32_roundtrip();
	test_string_roundtrip();
	test_null_string();
	test_optional_inout_roundtrip();
	test_optional_absent();
	test_optional_in_wire_shape();
	test_response_header_success();
	test_response_header_protocol_failure();
	test_frame_over_socketpair();
	printf("All rapi_buffer tests passed.\n");
	return 0;
}
