/* SPDX-License-Identifier: MIT */
/* The whole transaction over real TCP on loopback: listener -> activation hook ->
 * two connections back -> read -> raw capture store -> cleanup. Port 19921. */
#include "fake_device.h"

#include "../replication/rra_report.h"
#include "../replication/rra_transaction.h"
#include "../store/rra_store.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>

#define TEST_PORT 19921

static int open_fd_count(void)
{
	int n = 0;
	for (int fd = 0; fd < 256; fd++)
		if (fcntl(fd, F_GETFD) != -1)
			n++;
	return n;
}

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

typedef struct {
	fake_device_t dev;
	int calls;
	bool listener_was_ready;   /* could the "device" connect at the moment of activation? */
	bool refuse;               /* the hook reports failure (CeStartReplication failed) */
	bool connect_nothing;      /* activation "succeeds" but the device never dials */
	bool connect_only_command;
	int late_fd;
} activation_t;

/* Stands in for "CeStartReplication over RAPI": by the time this runs the
 * listener must already accept connections, so the device dials in from here. */
static rra_status_t activate(void *ctx)
{
	activation_t *a = ctx;
	a->calls++;
	if (a->refuse)
		return RRA_ERR_DEVICE;
	if (a->connect_nothing)
		return RRA_OK;
	int cmd = dial(TEST_PORT);
	a->listener_was_ready = cmd >= 0;
	if (cmd < 0)
		return RRA_ERR_IO;
	if (a->connect_only_command) {
		a->late_fd = cmd;
		return RRA_OK;
	}
	int data = dial(TEST_PORT);
	assert(data >= 0);
	a->dev.cmd_fd = cmd;   /* first connection = command channel */
	a->dev.data_fd = data; /* second connection = data channel */
	fd_start(&a->dev);
	return RRA_OK;
}

static char g_root[256];

int main(void)
{
	snprintf(g_root, sizeof(g_root), "/tmp/rra-tx-test-XXXXXX");
	assert(mkdtemp(g_root));
	int baseline = open_fd_count();

	rra_stream_request_t stream = { .datastore = "File", .fetch_objects = true };
	rra_read_plan_t plan;
	rra_read_plan_default(&plan);
	plan.streams = &stream;
	plan.stream_count = 1;
	plan.notify_idle_ms = 150;
	rra_store_t store;
	assert(rra_store_open(&store, g_root, "fake-jornada", true, 0x11223344) == RRA_OK);
	plan.sink = rra_store_sink;
	plan.sink_ctx = &store;

	rra_endpoint_t ep = { .local_ip = "127.0.0.1", .device_ip = "127.0.0.1", .port = TEST_PORT, .accept_timeout_ms = 400,
		.io_timeout_ms = 2000 };
	rra_transaction_report_t rep;
	static activation_t a;

	/* --- the required first transaction, persisted --- */
	memset(&a, 0, sizeof(a));
	fd_default_types(&a.dev, 0);
	static const size_t sizes[] = { 7, 0x1000, 0x2345, 1 };
	for (uint32_t i = 0; i < 4; i++)
		fd_add_object(&a.dev, 0x01000100 + i, sizes[i], i);
	a.dev.changed_count = 1;
	a.dev.send_partners = true;
	assert(rra_transaction_run(&ep, activate, &a, &plan, &rep) == RRA_OK);
	fd_join(&a.dev);
	assert(a.calls == 1 && a.listener_was_ready); /* listener ready BEFORE activation */
	assert(rep.stage == RRA_TX_DONE && rep.accept.command_accepted && rep.accept.data_accepted);
	assert(rra_report_all_ok(&rep) && rep.read.streams[0].persisted == 4);
	static uint8_t expect[0x3000];
	for (uint32_t i = 0; i < 4; i++) {
		uint8_t *back;
		size_t len;
		rra_store_entry_t e;
		assert(rra_store_read(&store, "File", 0x01000100 + i, &back, &len, &e) == RRA_OK);
		fd_fill_payload(0x01000100 + i, expect, sizes[i]);
		assert(len == sizes[i] && memcmp(back, expect, len) == 0);
		assert(e.type_id == 0x2713 && e.flags == i && e.partner_id == 0x11223344 && strcmp(e.device, "fake-jornada") == 0);
		char sha[RRA_SHA256_HEX_SIZE];
		rra_sha256_hex(expect, sizes[i], sha);
		assert(strcmp(sha, e.sha256) == 0);
		free(back);
	}
	assert(fd_saw_only_read_commands(&a.dev) && a.dev.data_bytes_from_host == 0);
	/* the report renders without tripping over anything */
	FILE *sink = fopen("/dev/null", "w");
	rra_report_print(sink, &rep, true);
	fclose(sink);
	rra_transaction_report_free(&rep);
	printf("ok: end-to-end over TCP: listener ready before activation, two channels, 4 File objects stored and verified by SHA-256\n");

	/* --- activation refused: no accept is attempted, nothing leaks --- */
	memset(&a, 0, sizeof(a));
	a.refuse = true;
	assert(rra_transaction_run(&ep, activate, &a, &plan, &rep) == RRA_ERR_DEVICE);
	assert(rep.stage == RRA_TX_ACTIVATE && a.calls == 1 && !rep.accept.command_accepted);
	rra_transaction_report_free(&rep);

	/* --- device never connects back --- */
	memset(&a, 0, sizeof(a));
	a.connect_nothing = true;
	assert(rra_transaction_run(&ep, activate, &a, &plan, &rep) == RRA_ERR_TIMEOUT);
	assert(rep.stage == RRA_TX_ACCEPT && !rep.accept.command_accepted);
	sink = fopen("/dev/null", "w");
	rra_report_print(sink, &rep, false);
	fclose(sink);
	rra_transaction_report_free(&rep);

	/* --- command channel only --- */
	memset(&a, 0, sizeof(a));
	a.connect_only_command = true;
	assert(rra_transaction_run(&ep, activate, &a, &plan, &rep) == RRA_ERR_TIMEOUT);
	assert(rep.stage == RRA_TX_ACCEPT && rep.accept.command_accepted && !rep.accept.data_accepted);
	close(a.late_fd);
	rra_transaction_report_free(&rep);

	/* --- listener cannot bind: the device is never activated --- */
	memset(&a, 0, sizeof(a));
	rra_endpoint_t bad = ep;
	bad.local_ip = "203.0.113.77";
	assert(rra_transaction_run(&bad, activate, &a, &plan, &rep) == RRA_ERR_BIND);
	assert(rep.stage == RRA_TX_LISTEN && a.calls == 0 && rep.bind_errno != 0);
	rra_transaction_report_free(&rep);

	/* --- connections from the wrong address are not a session --- */
	memset(&a, 0, sizeof(a));
	fd_default_types(&a.dev, 0);
	rra_endpoint_t wrong_peer = ep;
	wrong_peer.device_ip = "127.0.0.9";
	a.connect_only_command = true; /* one connection from 127.0.0.1, which is NOT the expected device */
	assert(rra_transaction_run(&wrong_peer, activate, &a, &plan, &rep) == RRA_ERR_TIMEOUT);
	assert(rep.accept.rejected_peers == 1 && !rep.accept.command_accepted);
	close(a.late_fd);
	rra_transaction_report_free(&rep);

	/* --- the device dies mid-transaction: error reported, everything closed --- */
	memset(&a, 0, sizeof(a));
	fd_default_types(&a.dev, 0);
	fd_add_object(&a.dev, 0x01000200, 64, 0);
	fd_add_object(&a.dev, 0x01000201, 6000, 0);
	a.dev.misbehave_id = 0x01000201;
	a.dev.misbehave = FD_TRUNCATE;
	assert(rra_transaction_run(&ep, activate, &a, &plan, &rep) == RRA_ERR_CLOSED);
	fd_join(&a.dev);
	assert(rep.stage == RRA_TX_READ && rep.read.stage == RRA_STAGE_RETRIEVE && rep.read.streams[0].persisted == 1);
	assert(rra_store_verify(&store, "File", 0x01000200, NULL) == RRA_OK);
	assert(rra_store_verify(&store, "File", 0x01000201, NULL) == RRA_ERR_NOT_FOUND); /* no partial object */
	assert(!rra_report_all_ok(&rep));
	rra_transaction_report_free(&rep);

	/* --- bad arguments --- */
	assert(rra_transaction_run(NULL, activate, &a, &plan, &rep) == RRA_ERR_ARG);
	assert(rra_transaction_run(&ep, NULL, &a, &plan, &rep) == RRA_ERR_ARG);

	/* the port is free again, and no descriptor leaked on any path */
	rra_listener_t *l;
	assert(rra_listener_open("127.0.0.1", TEST_PORT, &l, NULL) == RRA_OK);
	rra_listener_close(l);
	assert(open_fd_count() == baseline);
	printf("ok: activation refusal, no connection, command-only, bind failure, wrong peer and mid-transfer loss all fail cleanly with every socket closed\n");

	char cmd[300];
	snprintf(cmd, sizeof(cmd), "rm -rf '%s'", g_root);
	if (system(cmd) != 0)
		fprintf(stderr, "note: could not remove %s\n", g_root);
	return 0;
}
