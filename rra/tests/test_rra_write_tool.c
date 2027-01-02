/* SPDX-License-Identifier: MIT */
/* The rra-write binary, end to end, against a fake RAPI server (port 19925)
 * and the stateful fake RRA device (which dials the tool's listener on port
 * 19926 each time CeStartReplication arrives, as repllog.exe would).
 * Usage: test_rra_write_tool <path to rra-write> */
#include "fake_write_device.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>

#define RAPI_TEST_PORT 19925
#define RRA_TEST_PORT 19926

static fwd_t g_dev;
static int g_listen_fd = -1;
static int g_rapi_calls;
static const char *g_tool;

static int dial(uint16_t port)
{
	int fd = socket(AF_INET, SOCK_STREAM, 0);
	struct sockaddr_in dst = { .sin_family = AF_INET, .sin_port = htons(port) };
	inet_pton(AF_INET, "127.0.0.1", &dst.sin_addr);
	if (connect(fd, (struct sockaddr *)&dst, sizeof(dst)) != 0) {
		close(fd);
		return -1;
	}
	return fd;
}

/* Accepts RAPI connections one after another; each may carry one 0x38. */
static void *rapi_server(void *arg)
{
	(void)arg;
	for (;;) {
		int conn = accept(g_listen_fd, NULL, NULL);
		if (conn < 0)
			break;
		bool started = false;
		for (;;) {
			uint8_t hdr[4], body[64];
			if (!fd_read_all(conn, hdr, 4))
				break;
			uint32_t size = rra_get_u32(hdr);
			assert(size >= 4 && size <= sizeof(body) && fd_read_all(conn, body, size));
			assert(rra_get_u32(body) == 0x38 && size == 4); /* the only RAPI call the tool makes */
			g_rapi_calls++;
			int cmd = dial(RRA_TEST_PORT);
			int data = cmd >= 0 ? dial(RRA_TEST_PORT) : -1;
			assert(cmd >= 0 && data >= 0); /* the tool's listener was up before 0x38 */
			fwd_start(&g_dev, cmd, data);
			started = true;
			uint8_t reply[12];
			rra_put_u32(reply, 8);
			rra_put_u32(reply + 4, 0);
			rra_put_u32(reply + 8, 0);
			assert(fd_write_all(conn, reply, sizeof(reply)));
		}
		close(conn);
		if (started)
			fwd_join(&g_dev);
	}
	return NULL;
}

/* Runs the tool with the given extra arguments; returns its exit status and
 * captures stdout+stderr into `out`. */
static int run_tool(char *out, size_t out_size, const char *const *extra)
{
	const char *argv[32];
	int n = 0;
	argv[n++] = g_tool;
	argv[n++] = "127.0.0.1";
	for (; *extra; extra++)
		argv[n++] = *extra;
	static const char *common[] = { "--rapi-port", "19925", "--port", "19926", "--idle", "1", "--settle", "50", "--pause", "50",
		"--accept-timeout", "3", NULL };
	for (const char *const *c = common; *c; c++)
		argv[n++] = *c;
	argv[n] = NULL;

	int pipefd[2];
	assert(pipe(pipefd) == 0);
	pid_t pid = fork();
	assert(pid >= 0);
	if (pid == 0) {
		dup2(pipefd[1], 1);
		dup2(pipefd[1], 2);
		close(pipefd[0]);
		close(pipefd[1]);
		close(g_listen_fd);
		unsetenv("SYNCD_PASSWORD");
		execv(g_tool, (char *const *)argv);
		_exit(127);
	}
	close(pipefd[1]);
	size_t used = 0;
	ssize_t got;
	while ((got = read(pipefd[0], out + used, out_size - 1 - used)) > 0)
		used += (size_t)got;
	out[used] = '\0';
	close(pipefd[0]);
	int status = 0;
	assert(waitpid(pid, &status, 0) == pid);
	if (!WIFEXITED(status))
		fprintf(stderr, "tool died on signal %d; it said:\n%s\n", WTERMSIG(status), out);
	assert(WIFEXITED(status));
	return WEXITSTATUS(status);
}

/* Like run_tool, but sends SIGINT once the tool has printed `marker`, then collects the rest. */
static int run_tool_interrupted(char *out, size_t out_size, const char *const *extra, const char *marker)
{
	const char *argv[32];
	int n = 0;
	argv[n++] = g_tool;
	argv[n++] = "127.0.0.1";
	for (; *extra; extra++)
		argv[n++] = *extra;
	static const char *common[] = { "--rapi-port", "19925", "--port", "19926", "--idle", "1", "--settle", "50", "--pause", "400",
		"--accept-timeout", "3", NULL };
	for (const char *const *c = common; *c; c++)
		argv[n++] = *c;
	argv[n] = NULL;

	int pipefd[2];
	assert(pipe(pipefd) == 0);
	pid_t pid = fork();
	assert(pid >= 0);
	if (pid == 0) {
		dup2(pipefd[1], 1);
		dup2(pipefd[1], 2);
		close(pipefd[0]);
		close(pipefd[1]);
		close(g_listen_fd);
		unsetenv("SYNCD_PASSWORD");
		execv(g_tool, (char *const *)argv);
		_exit(127);
	}
	close(pipefd[1]);
	size_t used = 0;
	bool sent = false;
	ssize_t got;
	while ((got = read(pipefd[0], out + used, out_size - 1 - used)) > 0) {
		used += (size_t)got;
		out[used] = '\0';
		if (!sent && strstr(out, marker)) {
			kill(pid, SIGINT);
			sent = true;
		}
	}
	out[used] = '\0';
	close(pipefd[0]);
	assert(sent);
	int status = 0;
	assert(waitpid(pid, &status, 0) == pid);
	if (!WIFEXITED(status))
		fprintf(stderr, "tool died on signal %d; it said:\n%s\n", WTERMSIG(status), out);
	assert(WIFEXITED(status));
	return WEXITSTATUS(status);
}

static bool file_exists(const char *path)
{
	struct stat st;
	return stat(path, &st) == 0;
}

static void reset_device(void)
{
	fwd_free(&g_dev);
	memset(&g_dev, 0, sizeof(g_dev));
	g_dev.next_id = 0x0f002000;
	fwd_add(&g_dev, 0x01001d3c, "CAPT0001 stand-in", 17, true);
	fwd_add(&g_dev, 0x0f001f45, "CAPT0000 stand-in", 17, true);
	fwd_add(&g_dev, 0x0f001d76, "BIO stand-in", 12, true);
	g_rapi_calls = 0;
}

#define ARGS(...) (const char *const[]){ __VA_ARGS__, NULL }

int main(int argc, char **argv)
{
	assert(argc == 2);
	g_tool = argv[1];
	static char out[65536];

	/* the tool's scratch-object journal goes to a temporary cache directory */
	char cache[] = "/tmp/rra-write-tool-cache-XXXXXX";
	assert(mkdtemp(cache));
	setenv("XDG_CACHE_HOME", cache, 1);
	char journal[300];
	snprintf(journal, sizeof(journal), "%s/syncd/selftest-pending", cache);

	g_listen_fd = socket(AF_INET, SOCK_STREAM, 0);
	int one = 1;
	setsockopt(g_listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	struct sockaddr_in addr = { .sin_family = AF_INET, .sin_port = htons(RAPI_TEST_PORT) };
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	assert(bind(g_listen_fd, (struct sockaddr *)&addr, sizeof(addr)) == 0 && listen(g_listen_fd, 4) == 0);
	pthread_t th;
	pthread_create(&th, NULL, rapi_server, NULL);

	/* --- without the switches nothing even connects --- */
	reset_device();
	assert(run_tool(out, sizeof(out), ARGS("ack")) == 2 && strstr(out, "--allow-ack"));
	assert(run_tool(out, sizeof(out), ARGS("selftest")) == 2 && strstr(out, "--allow-write --allow-delete"));
	assert(run_tool(out, sizeof(out), ARGS("selftest", "--allow-write")) == 2);
	assert(run_tool(out, sizeof(out), ARGS("selftest", "--allow-delete")) == 2);
	assert(run_tool(out, sizeof(out), ARGS("delete", "--stream", "File", "--id", "0x0f001d76")) == 2 && strstr(out, "--allow-delete"));
	assert(run_tool(out, sizeof(out), ARGS("delete", "--allow-delete", "--stream", "File")) == 2);
	assert(run_tool(out, sizeof(out), ARGS("delete", "--allow-delete", "--id", "0x0f001d76")) == 2); /* no default stream for delete */
	assert(run_tool(out, sizeof(out), ARGS("delete", "--allow-delete", "--stream", "File", "--id", "1", "--id", "2")) == 2);
	assert(run_tool(out, sizeof(out), ARGS("selftest", "--allow-write", "--allow-delete", "--id", "5")) == 2);
	assert(run_tool(out, sizeof(out), ARGS("frobnicate", "--allow-write")) == 2);
	assert(g_rapi_calls == 0 && g_dev.sessions == 0);
	printf("ok: rra-write refuses to start any command without its --allow-* switch (no connection is made)\n");

	/* --- ack: every changed object, then a check session --- */
	assert(run_tool(out, sizeof(out), ARGS("ack", "--allow-ack", "--list")) == 0);
	assert(strstr(out, "RESULT: CLEARED") && strstr(out, "0x0f001d76 changed    yes    unchanged"));
	assert(g_rapi_calls == 2 && g_dev.sessions == 2 && g_dev.acks == 3 && g_dev.puts_new == 0 && g_dev.deletes == 0 &&
		g_dev.forbidden == 0);
	reset_device();
	g_dev.ack_ignored = true;
	assert(run_tool(out, sizeof(out), ARGS("ack", "--allow-ack", "--id", "0x0f001d76", "--fetch-first")) == 0);
	assert(strstr(out, "RESULT: NOT CLEARED") && g_dev.acks == 1 && g_dev.gets == 1);
	reset_device();
	assert(run_tool(out, sizeof(out), ARGS("ack", "--allow-ack", "--id", "0x0bad0bad")) == 1);
	assert(strstr(out, "nothing was sent") && g_dev.acks == 0);
	printf("ok: rra-write ack: acknowledges, reconnects, prints CLEARED / NOT CLEARED\n");

	/* --- selftest --- */
	reset_device();
	char trace[] = "/tmp/rra-write-tool-trace-XXXXXX";
	int tfd = mkstemp(trace);
	assert(tfd >= 0);
	close(tfd);
	assert(run_tool(out, sizeof(out), ARGS("selftest", "--allow-write", "--allow-delete", "--trace", trace)) == 0);
	assert(strstr(out, "RESULT: PASS") && strstr(out, "0 failed, 5 session(s)") && !strstr(out, "ATTENTION"));
	/* the scratch object is announced the moment it exists, and its journal entry is gone after the delete */
	assert(strstr(out, "scratch object created on the device: \"syncd-selftest-") && strstr(out, "object id 0x0f002000"));
	assert(strstr(out, "cleanup --allow-delete") && !file_exists(journal));
	assert(g_rapi_calls == 5 && g_dev.sessions == 5 && g_dev.puts_new == 1 && g_dev.puts_update == 1 && g_dev.acks == 1 &&
		g_dev.deletes == 1 && g_dev.count == 3 && g_dev.forbidden == 0);
	FILE *tf = fopen(trace, "r");
	static char tbuf[1 << 20];
	size_t tn = fread(tbuf, 1, sizeof(tbuf) - 1, tf);
	tbuf[tn] = '\0';
	fclose(tf);
	unlink(trace);
	assert(strstr(tbuf, "# ---- session 5 ----") && strstr(tbuf, "host->dev DATA object-header") &&
		strstr(tbuf, "host->dev CMD  command len=20") && strstr(tbuf, "dev->host CMD  command"));

	/* --- pim-selftest: the same five sessions with a scratch Task record --- */
	assert(run_tool(out, sizeof(out), ARGS("pim-selftest", "--allow-write", "--allow-delete")) == 2 && strstr(out, "--stream Contact"));
	assert(run_tool(out, sizeof(out), ARGS("pim-selftest", "--allow-write", "--allow-delete", "--stream", "File")) == 2);
	assert(run_tool(out, sizeof(out), ARGS("pim-selftest", "--stream", "Task")) == 2 && strstr(out, "--allow-write --allow-delete"));
	reset_device();
	g_dev.store_type_name = "Task";
	g_rapi_calls = 0;
	assert(run_tool(out, sizeof(out), ARGS("pim-selftest", "--allow-write", "--allow-delete", "--stream", "Task")) == 0);
	assert(strstr(out, "RESULT: PASS") && strstr(out, "0 failed, 5 session(s)") && !strstr(out, "ATTENTION"));
	assert(strstr(out, "--- device returned after update") && strstr(out, "| STATUS:COMPLETED") && strstr(out, "each passed this test on a Jornada 720") && !strstr(out, "UNVERIFIED"));
	assert(g_rapi_calls == 5 && g_dev.puts_new == 1 && g_dev.puts_update == 1 && g_dev.deletes == 1 && g_dev.count == 3 &&
		g_dev.forbidden == 0);
	printf("ok: rra-write pim-selftest: a scratch Task record through create, update and delete\n");

	/* a leftover: exit 3, with the id and the delete command spelled out */
	reset_device();
	g_dev.error_on_delete = true;
	assert(run_tool(out, sizeof(out), ARGS("selftest", "--allow-write", "--allow-delete")) == 3);
	assert(strstr(out, "RESULT: FAIL") && strstr(out, "ATTENTION") && strstr(out, "delete --allow-delete --stream File --id 0x0f002000"));
	assert(g_dev.count == 4);
	assert(strstr(out, "rra-write 127.0.0.1 cleanup --allow-delete"));
	printf("ok: rra-write selftest: PASS over five sessions with a trace; a leftover object is flagged with exit status 3\n");

	/* the journal still holds the leftover: a new self-test refuses to start, cleanup removes it */
	{
		FILE *jf = fopen(journal, "r");
		assert(jf);
		char jl[400] = "";
		assert(fgets(jl, sizeof(jl), jf));
		fclose(jf);
		assert(strstr(jl, "127.0.0.1\tFile\t0x0f002000\tsyncd-selftest-"));
	}
	size_t puts_before = g_dev.puts_new;
	assert(run_tool(out, sizeof(out), ARGS("selftest", "--allow-write", "--allow-delete")) == 2);
	assert(strstr(out, "An earlier self-test left a scratch object") && strstr(out, "0x0f002000") && g_dev.puts_new == puts_before);
	assert(run_tool(out, sizeof(out), ARGS("cleanup")) == 2 && strstr(out, "--allow-delete"));
	g_dev.error_on_delete = false;
	assert(run_tool(out, sizeof(out), ARGS("cleanup", "--allow-delete")) == 0);
	assert(strstr(out, "no longer listed") && strstr(out, "1 journal entry cleared, 0 failed"));
	assert(g_dev.count == 3 && !fwd_find(&g_dev, 0x0f002000) && !file_exists(journal));
	assert(run_tool(out, sizeof(out), ARGS("cleanup", "--allow-delete")) == 0 && strstr(out, "nothing to clean up"));
	/* an entry whose object is already gone from the device is cleared without sending anything */
	{
		FILE *jf = fopen(journal, "w");
		assert(jf);
		fprintf(jf, "127.0.0.1\tFile\t0x0f00beef\tsyncd-selftest-gone.txt\t1\n");
		fclose(jf);
	}
	size_t deletes_before = g_dev.deletes;
	assert(run_tool(out, sizeof(out), ARGS("cleanup", "--allow-delete")) == 0);
	assert(strstr(out, "nothing was sent") && g_dev.deletes == deletes_before && !file_exists(journal));
	printf("ok: rra-write cleanup: removes journaled leftovers; a new self-test refuses to start while one is pending\n");

	/* Ctrl-C after the scratch object exists: no update, the object is deleted, the journal is clean */
	reset_device();
	assert(run_tool_interrupted(out, sizeof(out), ARGS("selftest", "--allow-write", "--allow-delete"), "scratch object created") == 1);
	assert(strstr(out, "interrupted: finishing the current step") && strstr(out, "RESULT: INTERRUPTED") && !strstr(out, "ATTENTION"));
	assert(g_dev.puts_new == 1 && g_dev.puts_update == 0 && g_dev.deletes == 1 && g_dev.count == 3 && !file_exists(journal));
	printf("ok: rra-write selftest: Ctrl-C deletes the scratch object and leaves no journal entry\n");

	/* a second leftover for the delete command below */
	reset_device();
	g_dev.error_on_delete = true;
	assert(run_tool(out, sizeof(out), ARGS("selftest", "--allow-write", "--allow-delete")) == 3);
	assert(g_dev.count == 4 && file_exists(journal));

	/* --- delete: remove that leftover by id --- */
	g_dev.error_on_delete = false;
	g_rapi_calls = 0;
	assert(run_tool(out, sizeof(out), ARGS("delete", "--allow-delete", "--stream", "File", "--id", "0x0f002000")) == 0);
	assert(strstr(out, "no longer listed") && g_dev.count == 3 && !fwd_find(&g_dev, 0x0f002000) && g_rapi_calls == 2);
	assert(!file_exists(journal));
	size_t deletes = g_dev.deletes;
	assert(run_tool(out, sizeof(out), ARGS("delete", "--allow-delete", "--stream", "File", "--id", "0x0f002000")) == 1);
	assert(strstr(out, "nothing was sent") && g_dev.deletes == deletes);
	assert(fwd_find(&g_dev, 0x01001d3c) && fwd_find(&g_dev, 0x0f001f45) && fwd_find(&g_dev, 0x0f001d76));
	printf("ok: rra-write delete: removes one listed object by id and confirms; an unlisted id sends nothing\n");

	shutdown(g_listen_fd, SHUT_RDWR);
	close(g_listen_fd);
	pthread_join(th, NULL);
	fwd_free(&g_dev);
	return 0;
}
