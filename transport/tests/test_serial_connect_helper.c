/* SPDX-License-Identifier: MIT */
#define _DEFAULT_SOURCE
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

/* Spawns `helper_path` with its stdin/stdout redirected to pipes we control,
 * writes `input` to its stdin, reads back up to `expected_output_len` bytes
 * from its stdout, and returns its exit status. Mirrors exactly how pppd
 * wires a "connect" program to the tty (stdin/stdout, not argv). */
static int run_helper(const char *helper_path, const char *input, size_t input_len,
	char *output, size_t expected_output_len)
{
	int in_pipe[2], out_pipe[2]; /* in_pipe: parent->child, out_pipe: child->parent */
	assert(pipe(in_pipe) == 0);
	assert(pipe(out_pipe) == 0);

	pid_t pid = fork();
	assert(pid >= 0);

	if (pid == 0) {
		dup2(in_pipe[0], STDIN_FILENO);
		dup2(out_pipe[1], STDOUT_FILENO);
		close(in_pipe[0]);
		close(in_pipe[1]);
		close(out_pipe[0]);
		close(out_pipe[1]);
		execl(helper_path, helper_path, (char *)NULL);
		_exit(127);
	}

	close(in_pipe[0]);
	close(out_pipe[1]);

	size_t written = 0;
	while (written < input_len) {
		ssize_t n = write(in_pipe[1], input + written, input_len - written);
		assert(n > 0);
		written += (size_t)n;
	}
	close(in_pipe[1]); /* EOF on the child's stdin once we're done sending */

	size_t got = 0;
	while (got < expected_output_len) {
		ssize_t n = read(out_pipe[0], output + got, expected_output_len - got);
		if (n <= 0)
			break;
		got += (size_t)n;
	}
	close(out_pipe[0]);

	int status;
	waitpid(pid, &status, 0);
	return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static void test_correct_handshake(const char *helper_path)
{
	char output[13] = { 0 };
	int rc = run_helper(helper_path, "CLIENT", 6, output, 12);
	assert(rc == 0);
	assert(memcmp(output, "CLIENTSERVER", 12) == 0);
	printf("ok: correct handshake produces CLIENTSERVER and exit 0\n");
}

static void test_wrong_input_rejected(const char *helper_path)
{
	char output[13] = { 0 };
	int rc = run_helper(helper_path, "WRONG!", 6, output, 12);
	assert(rc == 1);
	assert(output[0] == '\0'); /* nothing written back */
	printf("ok: wrong 6-byte input is rejected with exit 1, no reply sent\n");
}

int main(int argc, char **argv)
{
	/* Path to the built syncd-serial-connect binary. CMake passes this as
	 * $<TARGET_FILE:syncd-serial-connect> (see CMakeLists.txt); falls back
	 * to a same-directory relative path for a manual `gcc` build/run. */
	const char *helper_path = argc > 1 ? argv[1] : "./syncd-serial-connect";

	test_correct_handshake(helper_path);
	test_wrong_input_rejected(helper_path);
	printf("All serial_connect_helper tests passed.\n");
	return 0;
}
