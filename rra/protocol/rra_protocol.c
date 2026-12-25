/* SPDX-License-Identifier: MIT */
#include "rra_protocol.h"
#include "../wire/rra_io.h"

#include <stdlib.h>
#include <string.h>

rra_status_t rra_expect_reply(rra_session_t *s, uint32_t reply_to, rra_inventory_t *inv, rra_cmd_t *out_reply,
	rra_error_packet_t *out_error)
{
	int64_t deadline = rra_deadline_in(s->io_timeout_ms);
	for (;;) {
		rra_cmd_t cmd;
		rra_status_t st = rra_cmd_recv(s, deadline, &cmd);
		if (st != RRA_OK)
			return st;
		if (cmd.command == RRA_CMD_REPLY) {
			uint32_t got;
			if (rra_cmd_reply_to(&cmd, &got) != RRA_OK || got != reply_to) {
				rra_cmd_free(&cmd);
				return RRA_ERR_PROTOCOL;
			}
			*out_reply = cmd;
			return RRA_OK;
		}
		if (cmd.command == RRA_CMD_ERROR) {
			rra_error_packet_t err;
			memset(&err, 0, sizeof(err));
			rra_cmd_parse_error(&cmd, &err);
			if (out_error)
				*out_error = err;
			if (inv)
				rra_inventory_apply(inv, &cmd);
			rra_cmd_free(&cmd);
			return RRA_ERR_DEVICE;
		}
		st = inv ? rra_inventory_apply(inv, &cmd) : RRA_OK;
		rra_cmd_free(&cmd);
		if (st != RRA_OK)
			return st;
	}
}

rra_status_t rra_discover_types(rra_session_t *s, rra_inventory_t *inv, rra_type_table_t *out)
{
	memset(out, 0, sizeof(*out));
	uint8_t *msg = NULL;
	size_t len = 0;
	rra_status_t st = rra_cmd_encode_discover(&msg, &len);
	if (st != RRA_OK)
		return st;
	st = rra_cmd_send(s, msg, len);
	free(msg);
	if (st != RRA_OK)
		return st;

	rra_cmd_t reply;
	st = rra_expect_reply(s, RRA_CMD_SYNCMGR, inv, &reply, NULL);
	if (st != RRA_OK)
		return st;
	st = rra_types_parse_reply(&reply, &s->limits, out);
	rra_cmd_free(&reply);
	return st;
}

rra_status_t rra_subscribe_only(rra_session_t *s, const rra_type_table_t *table, const uint32_t *wanted,
	size_t wanted_count, rra_inventory_t *inv, rra_subscribe_info_t *info)
{
	rra_subscribe_info_t local;
	if (!info)
		info = &local;
	memset(info, 0, sizeof(*info));
	if (!table || (wanted_count && !wanted))
		return RRA_ERR_ARG;

	uint32_t *ignored = calloc(table->count ? table->count : 1, sizeof(*ignored));
	if (!ignored)
		return RRA_ERR_NOMEM;
	size_t n = 0;
	for (size_t i = 0; i < table->count; i++) {
		bool is_wanted = false;
		for (size_t w = 0; w < wanted_count; w++)
			if (wanted[w] == table->types[i].id)
				is_wanted = true;
		if (is_wanted)
			info->wanted_found++;
		else
			ignored[n++] = table->types[i].id;
	}
	info->ignored_count = (uint32_t)n;
	if (info->wanted_found == 0) {
		free(ignored);
		return RRA_ERR_NOT_FOUND;
	}

	uint8_t *msg = NULL;
	size_t len = 0;
	rra_status_t st = rra_cmd_encode_subscribe(ignored, n, &msg, &len);
	free(ignored);
	if (st != RRA_OK)
		return st;
	st = rra_cmd_send(s, msg, len);
	free(msg);
	if (st != RRA_OK)
		return st;

	rra_cmd_t reply;
	st = rra_expect_reply(s, RRA_CMD_EVENTS, inv, &reply, NULL);
	if (st != RRA_OK)
		return st;
	info->reply_size = reply.size;
	for (int i = 0; i < 3 && reply.size >= 8 + 4 * i; i++)
		info->reply_words[i] = rra_get_u32(reply.payload + 4 + 4 * i);
	rra_cmd_free(&reply);
	return RRA_OK;
}

rra_status_t rra_pump_events(rra_session_t *s, rra_inventory_t *inv, int idle_ms, int max_ms, bool *hit_max)
{
	int64_t hard = rra_deadline_in(max_ms);
	if (hit_max)
		*hit_max = false;
	for (;;) {
		int64_t idle = rra_deadline_in(idle_ms);
		bool capped = idle >= hard;
		rra_status_t st = rra_io_wait_readable(s->cmd_fd, capped ? hard : idle);
		if (st == RRA_ERR_TIMEOUT) {
			if (capped && hit_max && idle > hard)
				*hit_max = true;
			return RRA_OK;
		}
		if (st != RRA_OK)
			return st;
		rra_cmd_t cmd;
		st = rra_cmd_recv(s, rra_deadline_in(s->io_timeout_ms), &cmd);
		if (st != RRA_OK)
			return st;
		st = rra_inventory_apply(inv, &cmd);
		rra_cmd_free(&cmd);
		if (st != RRA_OK)
			return st;
	}
}
