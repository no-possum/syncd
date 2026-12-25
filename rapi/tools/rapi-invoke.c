/* SPDX-License-Identifier: MIT */
/*
 * rapi-invoke — call an exported function in a device-side DLL via
 * CeRapiInvoke (opcode 0x45). Standalone: opens its own port-990
 * connection. See docs/architecture/RAPI.md.
 *
 * Usage:
 *   rapi-invoke <device_ip> <dll> <function> [options]
 *
 *   --hex HEXBYTES    input payload as hex ("0a0b0c")
 *   --text STRING     input payload as the raw bytes of STRING (no NUL)
 *   --repeat N        (buffered) run the call N times on one connection
 *   --stream          stream mode: after the ack, hexdump whatever the
 *                     device sends until it goes quiet or closes
 *   --send HEXBYTES   (stream) write these bytes to the stream first
 *   --then-version    (stream) after --send, read exactly that many echoed
 *                     bytes, hand the connection back from the stream and
 *                     issue an ordinary CeGetVersionEx on it. Only valid for
 *                     functions that echo what they were sent and return
 *                     (like invokeme.dll's PingStream).
 *   --timeout SECS    per-receive timeout (default 30)
 *   --password-fd N | -W   device password source (fd, or no-echo prompt;
 *                       $SYNCD_PASSWORD also works) — never argv
 *   -k KEY              the pw_key from the DCCM handshake, if a password is set
 *   -P PASSWORD         DEPRECATED, insecure: visible to ps. Warns; to be removed
 *
 * <dll> may use either separator style; quote backslashes in the shell:
 *   '\Windows\invokeme.dll'
 */
#define _DEFAULT_SOURCE
#include "../ops/invoke_ops.h"
#include "../ops/version_ops.h"
#include "../../support/log.h"
#include "tool_creds.h"
#include "../../support/version_flag.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void hexdump(const char *label, const uint8_t *p, size_t n)
{
	printf("  %s (%zu bytes):", label, n);
	for (size_t i = 0; i < n; i++)
		printf("%s%02x", (i % 16 == 0) ? "\n    " : " ", p[i]);
	printf("\n");
}

static uint8_t *parse_hex(const char *s, size_t *out_len)
{
	size_t n = strlen(s);
	if (n % 2)
		return NULL;
	uint8_t *buf = malloc(n / 2 + 1);
	for (size_t i = 0; i < n / 2; i++) {
		if (!isxdigit((unsigned char)s[2 * i]) || !isxdigit((unsigned char)s[2 * i + 1])) {
			free(buf);
			return NULL;
		}
		char pair[3] = { s[2 * i], s[2 * i + 1], 0 };
		buf[i] = (uint8_t)strtoul(pair, NULL, 16);
	}
	*out_len = n / 2;
	return buf;
}

static int run_buffered(const char *ip, const char *password, uint8_t key, const char *dll, const char *fn,
	const uint8_t *input, size_t input_len, int repeat, int timeout)
{
	rapi_session_t *s = NULL;
	if (rapi_session_open(ip, password, key, &s) != RAPI_SESSION_OK) {
		fprintf(stderr, "failed to open RAPI session to %s\n", ip);
		return 1;
	}

	int rc = 0;
	for (int n = 1; n <= repeat && rc == 0; n++) {
		rapi_invoke_result_t r;
		if (!rapi_op_invoke_buffered(s, dll, fn, input, (uint32_t)input_len, timeout, &r)) {
			fprintf(stderr, "[%d/%d] CeRapiInvoke(%s, %s) failed (I/O or malformed reply)\n", n, repeat, dll, fn);
			rc = 1;
			break;
		}
		printf("[%d/%d] CeRapiInvoke(%s, %s)\n", n, repeat, dll, fn);
		if (!r.executed) {
			printf("  not executed (function or DLL not found)\n");
		} else {
			printf("  last_error:   0x%08x\n", r.last_error);
			printf("  return value: 0x%08x\n", (uint32_t)r.return_value);
			if (r.output_len)
				hexdump("output", r.output, r.output_len);
		}
		rapi_invoke_result_free(&r);
	}

	rapi_session_close(s);
	return rc;
}

static int run_stream(const char *ip, const char *password, uint8_t key, const char *dll, const char *fn,
	const uint8_t *input, size_t input_len, const uint8_t *send_bytes, size_t send_len, bool then_version,
	int timeout)
{
	if (then_version && (!send_bytes || send_len == 0)) {
		fprintf(stderr, "--then-version needs --send\n");
		return 2;
	}

	rapi_invoke_stream_t *st = NULL;
	uint32_t ack = 0;
	rapi_invoke_stream_result_t r = rapi_invoke_stream_open(ip, password, key, dll, fn, input,
		(uint32_t)input_len, timeout, &st, &ack);
	if (r != RAPI_INVOKE_STREAM_OK) {
		fprintf(stderr, "stream open failed: result=%d ack=0x%08x\n", r, ack);
		return 1;
	}
	printf("CeRapiInvoke(%s, %s) stream open\n", dll, fn);

	if (send_bytes && !rapi_invoke_stream_write(st, send_bytes, send_len)) {
		fprintf(stderr, "write failed\n");
		rapi_invoke_stream_close(st);
		return 1;
	}

	if (then_version) {
		uint8_t *echo = malloc(send_len);
		if (rapi_invoke_stream_read(st, echo, send_len, timeout > 5 ? 5 : timeout) != RAPI_STREAM_OK) {
			fprintf(stderr, "did not get the %zu echoed bytes\n", send_len);
			free(echo);
			rapi_invoke_stream_close(st);
			return 1;
		}
		hexdump("echoed", echo, send_len);
		free(echo);

		rapi_session_t *back = rapi_invoke_stream_detach(st);
		rapi_version_info_t v;
		int rc = 1;
		if (rapi_op_get_version_ex(back, &v, NULL)) {
			printf("  ordinary CeGetVersionEx on the same connection: CE %u.%u build %u\n",
				v.major_version, v.minor_version, v.build_number);
			rapi_version_info_free(&v);
			rc = 0;
		} else {
			fprintf(stderr, "  CeGetVersionEx after the stream failed\n");
		}
		rapi_session_close(back);
		return rc;
	}

	for (;;) {
		uint8_t buf[4096];
		size_t got = 0;
		rapi_stream_status_t s = rapi_invoke_stream_read_some(st, buf, sizeof(buf), timeout > 5 ? 5 : timeout, &got);
		if (s != RAPI_STREAM_OK) {
			printf("  stream %s\n", s == RAPI_STREAM_TIMEOUT ? "quiet (timeout)" : "closed by device");
			break;
		}
		hexdump("received", buf, got);
	}
	rapi_invoke_stream_close(st);
	return 0;
}

int main(int argc, char **argv)
{
	if (version_flag(argc, argv, "rapi-invoke"))
		return 0;
	if (argc < 4) {
		fprintf(stderr, "usage: %s <device_ip> <dll> <function> [--hex H | --text S] [--repeat N] "
			"[--stream [--send H] [--then-version]] [--timeout N] %s\n", argv[0], tool_creds_usage());
		return 2;
	}
	const char *ip = argv[1], *dll = argv[2], *fn = argv[3];
	uint8_t *input = NULL, *send_bytes = NULL;
	size_t input_len = 0, send_len = 0;
	bool stream = false, then_version = false;
	int repeat = 1, timeout = 30;
	tool_creds_t creds;
	tool_creds_init(&creds);

	for (int i = 4; i < argc; i++) {
		int cr = tool_creds_parse_option(&creds, argc, argv, &i);
		if (cr < 0)
			return 2;
		if (cr > 0)
			continue;
		if (!strcmp(argv[i], "--hex") && i + 1 < argc) {
			input = parse_hex(argv[++i], &input_len);
			if (!input) { fprintf(stderr, "bad --hex\n"); return 2; }
		} else if (!strcmp(argv[i], "--text") && i + 1 < argc) {
			input = (uint8_t *)strdup(argv[++i]);
			input_len = strlen((char *)input);
		} else if (!strcmp(argv[i], "--repeat") && i + 1 < argc) {
			repeat = atoi(argv[++i]);
			if (repeat < 1) repeat = 1;
		} else if (!strcmp(argv[i], "--stream")) {
			stream = true;
		} else if (!strcmp(argv[i], "--send") && i + 1 < argc) {
			send_bytes = parse_hex(argv[++i], &send_len);
			if (!send_bytes) { fprintf(stderr, "bad --send\n"); return 2; }
		} else if (!strcmp(argv[i], "--then-version")) {
			then_version = true;
		} else if (!strcmp(argv[i], "--timeout") && i + 1 < argc) {
			timeout = atoi(argv[++i]);
		} else {
			fprintf(stderr, "unknown argument '%s'\n", argv[i]);
			return 2;
		}
	}

	if (!tool_creds_resolve(&creds))
		return 1;
	const char *password = tool_creds_password(&creds);
	uint8_t key = creds.key;

	int rc = stream
		? run_stream(ip, password, key, dll, fn, input, input_len, send_bytes, send_len, then_version, timeout)
		: run_buffered(ip, password, key, dll, fn, input, input_len, repeat, timeout);

	tool_creds_wipe(&creds);
	free(input);
	free(send_bytes);
	return rc;
}
