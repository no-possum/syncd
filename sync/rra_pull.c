/* SPDX-License-Identifier: MIT */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "rra_pull.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <string.h>
#include <sys/socket.h>

struct activation {
	rapi_session_t *rapi;
	const rra_pull_options_t *options;
	rra_pull_report_t *report;
};

static rra_status_t activate(void *ctx)
{
	struct activation *a = ctx;
	a->report->activation_attempted = true;
	a->report->activation_status = sys_request_replication(a->rapi, a->options->launch_repllog,
		a->options->launch_wait_seconds > 0 ? a->options->launch_wait_seconds : 5,
		&a->report->start_replication_result, &a->report->activation_last_error);
	return a->report->activation_status == SYS_OK ? RRA_OK : RRA_ERR_DEVICE;
}

void rra_pull_report_free(rra_pull_report_t *report)
{
	if (!report)
		return;
	rra_transaction_report_free(&report->tx);
	memset(report, 0, sizeof(*report));
}

rra_status_t rra_pull_run(rapi_session_t *rapi, const rra_pull_options_t *options, rra_pull_report_t *report)
{
	if (!report)
		return RRA_ERR_ARG;
	memset(report, 0, sizeof(*report));
	if (!rapi || !options || !options->plan)
		return report->tx.status = RRA_ERR_ARG;
	struct activation a = { .rapi = rapi, .options = options, .report = report };
	return rra_transaction_run(&options->endpoint, activate, &a, options->plan, &report->tx);
}

bool rra_pull_addresses_from_rapi(const rapi_session_t *rapi, char *local_ip, size_t local_size, char *device_ip,
	size_t device_size)
{
	int fd = rapi_session_fd(rapi);
	struct sockaddr_in local, peer;
	socklen_t llen = sizeof(local), plen = sizeof(peer);
	if (fd < 0 || getsockname(fd, (struct sockaddr *)&local, &llen) != 0 ||
		getpeername(fd, (struct sockaddr *)&peer, &plen) != 0)
		return false;
	if (local.sin_family != AF_INET || peer.sin_family != AF_INET)
		return false;
	return inet_ntop(AF_INET, &local.sin_addr, local_ip, (socklen_t)local_size) &&
		inet_ntop(AF_INET, &peer.sin_addr, device_ip, (socklen_t)device_size);
}
