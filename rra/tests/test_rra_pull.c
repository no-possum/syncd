/* SPDX-License-Identifier: MIT */
/* sync/rra_pull: the RAPI-backed activation. A fake RAPI server (port 19922)
 * answers CeStartReplication (opcode 0x38); on success it makes the fake RRA
 * device dial the RRA listener (port 19923), the way repllog.exe would. */
#include "fake_device.h"

#include "../../sync/rra_pull.h"

#include <arpa/inet.h>
#include <netinet/in.h>

#define RAPI_TEST_PORT 19922
#define RRA_TEST_PORT 19923

typedef struct {
	int listen_fd;
	uint32_t result;          /* what 0x38 answers */
	fake_device_t dev;
	bool device_started;
	bool listener_ready_at_activation;
	int opcodes_seen;
	uint32_t last_opcode;
} rapi_fake_t;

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

static void *rapi_server(void *arg)
{
	rapi_fake_t *f = arg;
	int conn = accept(f->listen_fd, NULL, NULL);
	assert(conn >= 0);
	for (;;) {
		uint8_t hdr[4], body[64];
		if (!fd_read_all(conn, hdr, 4))
			break;
		uint32_t size = rra_get_u32(hdr);
		assert(size >= 4 && size <= sizeof(body) && fd_read_all(conn, body, size));
		f->opcodes_seen++;
		f->last_opcode = rra_get_u32(body);
		assert(f->last_opcode == 0x38 && size == 4); /* the only RAPI call rra_pull makes */

		if ((int32_t)f->result >= 0) {
			/* repllog's side effect: connect back to the host, command channel first */
			int cmd = dial(RRA_TEST_PORT);
			f->listener_ready_at_activation = cmd >= 0;
			if (cmd >= 0) {
				int data = dial(RRA_TEST_PORT);
				assert(data >= 0);
				f->dev.cmd_fd = cmd;
				f->dev.data_fd = data;
				fd_start(&f->dev);
				f->device_started = true;
			}
		}
		uint8_t reply[12];
		rra_put_u32(reply, 8);
		rra_put_u32(reply + 4, 0);         /* RAPI result_1: call succeeded */
		rra_put_u32(reply + 8, f->result); /* the HRESULT from repllog's window procedure */
		assert(fd_write_all(conn, reply, sizeof(reply)));
	}
	close(conn);
	return NULL;
}

static rra_status_t count_only(void *ctx, const rra_object_t *o)
{
	(void)o;
	(*(int *)ctx)++;
	return RRA_OK;
}

static rra_status_t run_once(uint32_t result, rra_pull_report_t *rep, rapi_fake_t *f, int *objects)
{
	memset(f, 0, sizeof(*f));
	f->result = result;
	fd_default_types(&f->dev, 0);
	fd_add_object(&f->dev, 0x01000300, 300, 0);
	fd_add_object(&f->dev, 0x01000301, 5, 0);

	f->listen_fd = socket(AF_INET, SOCK_STREAM, 0);
	int one = 1;
	setsockopt(f->listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	struct sockaddr_in addr = { .sin_family = AF_INET, .sin_port = htons(RAPI_TEST_PORT) };
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	assert(bind(f->listen_fd, (struct sockaddr *)&addr, sizeof(addr)) == 0 && listen(f->listen_fd, 1) == 0);
	pthread_t th;
	pthread_create(&th, NULL, rapi_server, f);

	rapi_session_t *rapi = NULL;
	assert(rapi_session_open_at("127.0.0.1", RAPI_TEST_PORT, NULL, 0, &rapi) == RAPI_SESSION_OK);

	char local[46], device[46];
	assert(rra_pull_addresses_from_rapi(rapi, local, sizeof(local), device, sizeof(device)));
	assert(strcmp(local, "127.0.0.1") == 0 && strcmp(device, "127.0.0.1") == 0);

	rra_stream_request_t stream = { .datastore = "File", .fetch_objects = true };
	rra_read_plan_t plan;
	rra_read_plan_default(&plan);
	plan.streams = &stream;
	plan.stream_count = 1;
	plan.notify_idle_ms = 150;
	plan.sink = count_only;
	plan.sink_ctx = objects;
	*objects = 0;

	rra_pull_options_t opt;
	memset(&opt, 0, sizeof(opt));
	opt.endpoint.local_ip = local;
	opt.endpoint.device_ip = device;
	opt.endpoint.port = RRA_TEST_PORT;
	opt.endpoint.accept_timeout_ms = 500;
	opt.endpoint.io_timeout_ms = 2000;
	opt.plan = &plan;

	rra_status_t st = rra_pull_run(rapi, &opt, rep);
	rapi_session_close(rapi);
	pthread_join(th, NULL);
	close(f->listen_fd);
	if (f->device_started)
		fd_join(&f->dev);
	return st;
}

int main(void)
{
	static rapi_fake_t f;
	rra_pull_report_t rep;
	int objects;

	/* S_OK from repllog: the device connects back and the transaction runs */
	assert(run_once(0, &rep, &f, &objects) == RRA_OK);
	assert(rep.activation_attempted && rep.activation_status == SYS_OK && rep.start_replication_result == 0);
	assert(f.listener_ready_at_activation); /* the RRA listener was up when 0x38 was handled */
	assert(f.opcodes_seen == 1);            /* exactly one RAPI call: no registry or file access */
	assert(rep.tx.stage == RRA_TX_DONE && rep.tx.read.streams[0].retrieved == 2 && objects == 2);
	assert(fd_saw_only_read_commands(&f.dev));
	rra_pull_report_free(&rep);
	printf("ok: RAPI activation (0x38 = S_OK) with the listener already up, then a complete read; one RAPI call in total\n");

	/* any non-negative result counts as success (existing FAILED() semantics preserved) */
	assert(run_once(1, &rep, &f, &objects) == RRA_OK && rep.start_replication_result == 1 && objects == 2);
	rra_pull_report_free(&rep);

	/* E_FAIL: repllog.exe is not running. Without launch_repllog nothing is started on the device. */
	assert(run_once(SYS_E_FAIL, &rep, &f, &objects) == RRA_ERR_DEVICE);
	assert(rep.activation_status == SYS_ERR_DEVICE && rep.start_replication_result == SYS_E_FAIL);
	assert(rep.tx.stage == RRA_TX_ACTIVATE && !rep.tx.accept.command_accepted && f.opcodes_seen == 1 && objects == 0);
	rra_pull_report_free(&rep);

	/* another failure HRESULT */
	assert(run_once(0x8000ffffu, &rep, &f, &objects) == RRA_ERR_DEVICE && rep.start_replication_result == 0x8000ffffu);
	rra_pull_report_free(&rep);

	assert(rra_pull_run(NULL, NULL, &rep) == RRA_ERR_ARG);
	printf("ok: a failed CeStartReplication aborts before any accept; repllog.exe is never launched unless asked\n");
	return 0;
}
