/* SPDX-License-Identifier: MIT */
/*
 * syncd-serial-connect — pppd's "connect" program for a CE3/HPC2000-class
 * device's serial link.
 *
 * From-scratch reimplementation of synce-serial-chat.c, confirmed to be
 * byte-for-byte the same protocol: read exactly 6 bytes and expect them to
 * spell "CLIENT", then write exactly 12 bytes spelling "CLIENTSERVER".
 * pppd runs this with the tty wired to stdin/stdout before starting LCP
 * negotiation on the same fd — it is NOT a real chat script (no
 * expect/send pairs, no regex), just this one fixed exchange mimicking
 * whatever the CE side's RAS/ActiveSync serial handshake expects to see.
 *
 * No arguments are read or needed (matching the original, which prints a
 * usage message and exits 1 if any are given — kept here for the same
 * reason: catches a caller passing this where a positional pppd argument
 * was expected instead).
 */
#include <stdio.h>
#include <string.h>
#include <syslog.h>
#include <unistd.h>

static const char kExpected[] = "CLIENT";
#define EXPECTED_SIZE 6 /* strlen("CLIENT"), kept explicit rather than derived so a change to
                          * kExpected's literal can't silently change the wire contract */

static const char kReply[] = "CLIENTSERVER";
#define REPLY_SIZE 12

int main(int argc, char **argv)
{
	if (argc != 1) {
		fprintf(stderr,
			"%s: pppd's connect program for a Syncd serial link. "
			"Expects to read '%s' on stdin and replies '%s' on stdout. "
			"Takes no arguments.\n",
			argv[0], kExpected, kReply);
		return 1;
	}

	openlog("syncd-serial-connect", 0, LOG_DAEMON);

	char buffer[EXPECTED_SIZE + 1];
	memset(buffer, 0, sizeof(buffer));

	ssize_t total_read = 0;
	while (total_read < EXPECTED_SIZE) {
		ssize_t n = read(STDIN_FILENO, buffer + total_read, EXPECTED_SIZE - total_read);
		if (n < 0) {
			syslog(LOG_INFO, "read() failed after %zd of %d bytes", total_read, EXPECTED_SIZE);
			return 1;
		}
		if (n == 0) {
			syslog(LOG_INFO, "EOF after %zd of %d bytes: '%s'", total_read, EXPECTED_SIZE, buffer);
			return 1;
		}
		total_read += n;
	}

	if (memcmp(buffer, kExpected, EXPECTED_SIZE) != 0) {
		syslog(LOG_INFO, "expected '%s' but got '%s'", kExpected, buffer);
		return 1;
	}

	ssize_t total_written = 0;
	while (total_written < REPLY_SIZE) {
		ssize_t n = write(STDOUT_FILENO, kReply + total_written, REPLY_SIZE - total_written);
		if (n < 0) {
			syslog(LOG_INFO, "write() failed after %zd of %d bytes", total_written, REPLY_SIZE);
			return 1;
		}
		total_written += n;
	}

	return 0;
}
