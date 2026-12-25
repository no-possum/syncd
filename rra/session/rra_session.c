/* SPDX-License-Identifier: MIT */
#include "rra_session.h"

#include <stdlib.h>
#include <string.h>
#include <unistd.h>

void rra_limits_default(rra_limits_t *limits)
{
	limits->max_object_bytes = 64u * 1024u * 1024u;
	limits->max_types = 64;
	limits->max_ids_per_type = 1000000;
	limits->strict_chunk_padding = false;
}

rra_status_t rra_session_create(int cmd_fd, int data_fd, const rra_limits_t *limits, rra_session_t **out)
{
	rra_session_t *s = (out && cmd_fd >= 0 && data_fd >= 0) ? calloc(1, sizeof(*s)) : NULL;
	if (!s) {
		if (cmd_fd >= 0)
			close(cmd_fd);
		if (data_fd >= 0)
			close(data_fd);
		if (out)
			*out = NULL;
		return (out && cmd_fd >= 0 && data_fd >= 0) ? RRA_ERR_NOMEM : RRA_ERR_ARG;
	}
	s->cmd_fd = cmd_fd;
	s->data_fd = data_fd;
	s->io_timeout_ms = RRA_DEFAULT_IO_TIMEOUT_MS;
	if (limits)
		s->limits = *limits;
	else
		rra_limits_default(&s->limits);
	*out = s;
	return RRA_OK;
}

void rra_session_set_trace(rra_session_t *s, rra_trace_fn trace, void *ctx)
{
	s->trace = trace;
	s->trace_ctx = ctx;
}

void rra_session_set_write_policy(rra_session_t *s, const rra_write_policy_t *policy)
{
	if (policy)
		s->write_policy = *policy;
	else
		memset(&s->write_policy, 0, sizeof(s->write_policy));
}

void rra_session_close(rra_session_t *s)
{
	if (!s)
		return;
	if (s->data_fd >= 0)
		close(s->data_fd);
	if (s->cmd_fd >= 0)
		close(s->cmd_fd);
	free(s);
}
