/* SPDX-License-Identifier: MIT */
#include "rra_command.h"
#include "rra_io.h"

#include <stdlib.h>
#include <string.h>

uint16_t rra_get_u16(const uint8_t *p)
{
	return (uint16_t)(p[0] | (p[1] << 8));
}

uint32_t rra_get_u32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

void rra_put_u16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v & 0xff);
	p[1] = (uint8_t)(v >> 8);
}

void rra_put_u32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v & 0xff);
	p[1] = (uint8_t)((v >> 8) & 0xff);
	p[2] = (uint8_t)((v >> 16) & 0xff);
	p[3] = (uint8_t)(v >> 24);
}

void rra_cmd_free(rra_cmd_t *cmd)
{
	if (!cmd)
		return;
	free(cmd->payload);
	memset(cmd, 0, sizeof(*cmd));
}

static uint8_t *new_message(uint16_t command, size_t total)
{
	uint8_t *m = calloc(1, total);
	if (m) {
		rra_put_u16(m, command);
		rra_put_u16(m + 2, (uint16_t)(total - RRA_CMD_HEADER_SIZE));
	}
	return m;
}

rra_status_t rra_cmd_encode_discover(uint8_t **out, size_t *len)
{
	uint8_t *m = new_message(RRA_CMD_SYNCMGR, 8);
	if (!m)
		return RRA_ERR_NOMEM;
	rra_put_u32(m + 4, RRA_SYNCMGR_SUB_TYPES);
	*out = m;
	*len = 8;
	return RRA_OK;
}

/* [V librra Command_70_3_Header + rrac_send_70_3]:
 *   +4 size2 = total-8, +8 0xF0000001, +12 subcommand 3, +16 {2,0,0,0}, +32 count, +36 ids.
 * The meaning of 0xF0000001 and of the {2,0,0,0} words is unknown; they are
 * reproduced exactly. */
rra_status_t rra_cmd_encode_subscribe(const uint32_t *ignored, size_t count, uint8_t **out, size_t *len)
{
	if (count > RRA_SUBSCRIBE_MAX_IDS || (count && !ignored))
		return RRA_ERR_ARG;
	size_t total = 36 + 4 * count;
	uint8_t *m = new_message(RRA_CMD_EVENTS, total);
	if (!m)
		return RRA_ERR_NOMEM;
	rra_put_u32(m + 4, (uint32_t)(total - 8));
	rra_put_u32(m + 8, 0xf0000001u);
	rra_put_u32(m + 12, RRA_EVENTS_SUB_IGNORE);
	rra_put_u32(m + 16, 2);
	rra_put_u32(m + 32, (uint32_t)count);
	for (size_t i = 0; i < count; i++)
		rra_put_u32(m + 36 + 4 * i, ignored[i]);
	*out = m;
	*len = total;
	return RRA_OK;
}

/* [V librra Command_67_Header + rrac_send_67]: +4 unknown 0, +8 type, +12 count, +16 ids. */
rra_status_t rra_cmd_encode_get_objects(uint32_t type_id, const uint32_t *ids, size_t count, uint8_t **out,
	size_t *len)
{
	if (count == 0 || count > RRA_GET_OBJECTS_MAX_IDS || !ids)
		return RRA_ERR_ARG;
	size_t total = 16 + 4 * count;
	uint8_t *m = new_message(RRA_CMD_GET_OBJECTS, total);
	if (!m)
		return RRA_ERR_NOMEM;
	rra_put_u32(m + 8, type_id);
	rra_put_u32(m + 12, (uint32_t)count);
	for (size_t i = 0; i < count; i++)
		rra_put_u32(m + 16 + 4 * i, ids[i]);
	*out = m;
	*len = total;
	return RRA_OK;
}

static rra_status_t encode_words(uint16_t command, const uint32_t *words, size_t n, uint8_t **out, size_t *len)
{
	uint8_t *m = new_message(command, 4 + 4 * n);
	if (!m)
		return RRA_ERR_NOMEM;
	for (size_t i = 0; i < n; i++)
		rra_put_u32(m + 4 + 4 * i, words[i]);
	*out = m;
	*len = 4 + 4 * n;
	return RRA_OK;
}

static bool usable_object_id(uint32_t id)
{
	return id != 0 && id != 0xffffffffu;
}

/* [V librra Command_65 + rrac_send_65, called by rra_syncmgr_mark_object_unchanged
 * as (type, id, id, 0)]: +4 type, +8 id, +12 id, +16 flags. */
rra_status_t rra_cmd_encode_mark_unchanged(uint32_t type_id, uint32_t object_id, uint8_t **out, size_t *len)
{
	if (!usable_object_id(object_id) || !out || !len)
		return RRA_ERR_ARG;
	uint32_t w[4] = { type_id, object_id, object_id, 0 };
	return encode_words(RRA_CMD_NEGOTIATION, w, 4, out, len);
}

/* [V librra rra_syncmgr_put_multiple_objects: rrac_send_65(type, id2, id2, 0x08000000)
 * when the device's 0x65 carried two different ids]. */
rra_status_t rra_cmd_encode_confirm_id(uint32_t type_id, uint32_t new_object_id, uint8_t **out, size_t *len)
{
	if (!usable_object_id(new_object_id) || !out || !len)
		return RRA_ERR_ARG;
	uint32_t w[4] = { type_id, new_object_id, new_object_id, RRA_NEG_FLAG_CONFIRM_ID };
	return encode_words(RRA_CMD_NEGOTIATION, w, 4, out, len);
}

/* [V librra rrac_send_6f(rrac, 6)]. */
rra_status_t rra_cmd_encode_put_done(uint8_t **out, size_t *len)
{
	if (!out || !len)
		return RRA_ERR_ARG;
	uint32_t w[1] = { RRA_SYNCMGR_SUB_PUT_DONE };
	return encode_words(RRA_CMD_SYNCMGR, w, 1, out, len);
}

/* [V librra Command_66 + rrac_send_66(type, id, flags = index 1)]:
 * +4 unknown 0, +8 type, +12 id, +16 flags. */
rra_status_t rra_cmd_encode_delete(uint32_t type_id, uint32_t object_id, uint8_t **out, size_t *len)
{
	if (!usable_object_id(object_id) || !out || !len)
		return RRA_ERR_ARG;
	uint32_t w[4] = { 0, type_id, object_id, RRA_DELETE_INDEX };
	return encode_words(RRA_CMD_OBJECT, w, 4, out, len);
}

rra_msg_class_t rra_cmd_classify(const uint8_t *m, size_t len)
{
	if (rra_cmd_is_read_only(m, len))
		return RRA_MSG_READ;
	if (!m || len < 8 || rra_get_u16(m + 2) != len - RRA_CMD_HEADER_SIZE)
		return RRA_MSG_REFUSED;
	switch (rra_get_u16(m)) {
	case RRA_CMD_NEGOTIATION:
		if (len != 20 || rra_get_u32(m + 8) != rra_get_u32(m + 12) || !usable_object_id(rra_get_u32(m + 8)))
			return RRA_MSG_REFUSED;
		if (rra_get_u32(m + 16) == 0)
			return RRA_MSG_WRITE_ACK;
		if (rra_get_u32(m + 16) == RRA_NEG_FLAG_CONFIRM_ID)
			return RRA_MSG_WRITE_PUT;
		return RRA_MSG_REFUSED;
	case RRA_CMD_SYNCMGR:
		return (len == 8 && rra_get_u32(m + 4) == RRA_SYNCMGR_SUB_PUT_DONE) ? RRA_MSG_WRITE_PUT : RRA_MSG_REFUSED;
	case RRA_CMD_OBJECT:
		return (len == 20 && rra_get_u32(m + 4) == 0 && usable_object_id(rra_get_u32(m + 12)) &&
			rra_get_u32(m + 16) == RRA_DELETE_INDEX) ? RRA_MSG_WRITE_DELETE : RRA_MSG_REFUSED;
	default:
		return RRA_MSG_REFUSED;
	}
}

bool rra_write_policy_allows(const rra_write_policy_t *policy, rra_msg_class_t cls)
{
	switch (cls) {
	case RRA_MSG_READ: return true;
	case RRA_MSG_WRITE_ACK: return policy && policy->allow_ack;
	case RRA_MSG_WRITE_PUT: return policy && policy->allow_put;
	case RRA_MSG_WRITE_DELETE: return policy && policy->allow_delete;
	case RRA_MSG_REFUSED: break;
	}
	return false;
}

bool rra_cmd_is_read_only(const uint8_t *m, size_t len)
{
	if (!m || len < 8 || len > RRA_CMD_HEADER_SIZE + 0xffffu)
		return false;
	if (rra_get_u16(m + 2) != len - RRA_CMD_HEADER_SIZE)
		return false;
	switch (rra_get_u16(m)) {
	case RRA_CMD_SYNCMGR:
		return len == 8 && rra_get_u32(m + 4) == RRA_SYNCMGR_SUB_TYPES;
	case RRA_CMD_EVENTS:
		return len >= 36 && rra_get_u32(m + 4) == len - 8 && rra_get_u32(m + 8) == 0xf0000001u &&
			rra_get_u32(m + 12) == RRA_EVENTS_SUB_IGNORE && rra_get_u32(m + 16) == 2 &&
			rra_get_u32(m + 20) == 0 && rra_get_u32(m + 24) == 0 && rra_get_u32(m + 28) == 0 &&
			(len - 36) % 4 == 0 && rra_get_u32(m + 32) == (len - 36) / 4;
	case RRA_CMD_GET_OBJECTS:
		return len >= 20 && rra_get_u32(m + 4) == 0 && (len - 16) % 4 == 0 &&
			rra_get_u32(m + 12) == (len - 16) / 4;
	default:
		return false;
	}
}

rra_status_t rra_cmd_send(rra_session_t *s, const uint8_t *message, size_t len)
{
	if (!s)
		return RRA_ERR_ARG;
	rra_msg_class_t cls = rra_cmd_classify(message, len);
	if (!rra_write_policy_allows(&s->write_policy, cls)) {
		s->counters.refused_by_gate++;
		return RRA_ERR_READ_ONLY;
	}
	rra_status_t st = rra_io_write_full(s->cmd_fd, message, len, rra_deadline_in(s->io_timeout_ms));
	if (st != RRA_OK)
		return st;
	s->counters.cmd_messages_sent++;
	s->counters.cmd_bytes_sent += len;
	if (cls == RRA_MSG_WRITE_ACK)
		s->counters.acks_sent++;
	else if (cls == RRA_MSG_WRITE_DELETE)
		s->counters.deletes_sent++;
	else if (cls == RRA_MSG_WRITE_PUT) {
		if (rra_get_u16(message) == RRA_CMD_SYNCMGR)
			s->counters.commits_sent++;
		else
			s->counters.id_confirms_sent++;
	}
	if (s->trace)
		s->trace(s->trace_ctx, RRA_DIR_SENT, RRA_CH_COMMAND, "command", message, len);
	return RRA_OK;
}

rra_status_t rra_cmd_recv(rra_session_t *s, int64_t deadline_ms, rra_cmd_t *out)
{
	uint8_t header[RRA_CMD_HEADER_SIZE];
	memset(out, 0, sizeof(*out));

	rra_status_t st = rra_io_read_full(s->cmd_fd, header, sizeof(header), deadline_ms, NULL);
	if (st != RRA_OK)
		return st;
	out->command = rra_get_u16(header);
	out->size = rra_get_u16(header + 2);

	/* The size field is 16 bits, so the allocation is bounded at 64 KiB by the
	 * wire format itself; no separate limit is needed. */
	uint8_t *whole = malloc(RRA_CMD_HEADER_SIZE + (size_t)out->size);
	if (!whole)
		return RRA_ERR_NOMEM;
	memcpy(whole, header, sizeof(header));
	if (out->size) {
		st = rra_io_read_full(s->cmd_fd, whole + RRA_CMD_HEADER_SIZE, out->size, deadline_ms, NULL);
		if (st != RRA_OK) {
			free(whole);
			memset(out, 0, sizeof(*out));
			return st;
		}
		out->payload = malloc(out->size);
		if (!out->payload) {
			free(whole);
			memset(out, 0, sizeof(*out));
			return RRA_ERR_NOMEM;
		}
		memcpy(out->payload, whole + RRA_CMD_HEADER_SIZE, out->size);
	}
	s->counters.cmd_messages_received++;
	s->counters.cmd_bytes_received += RRA_CMD_HEADER_SIZE + (size_t)out->size;
	if (s->trace)
		s->trace(s->trace_ctx, RRA_DIR_RECEIVED, RRA_CH_COMMAND, "command", whole,
			RRA_CMD_HEADER_SIZE + (size_t)out->size);
	free(whole);
	return RRA_OK;
}

rra_status_t rra_cmd_reply_to(const rra_cmd_t *cmd, uint32_t *reply_to)
{
	if (cmd->command != RRA_CMD_REPLY || cmd->size < 4)
		return RRA_ERR_PROTOCOL;
	*reply_to = rra_get_u32(cmd->payload);
	return RRA_OK;
}

rra_status_t rra_cmd_parse_error(const rra_cmd_t *cmd, rra_error_packet_t *out)
{
	if (cmd->command != RRA_CMD_ERROR || cmd->size < 16)
		return RRA_ERR_PROTOCOL;
	out->type_id = rra_get_u32(cmd->payload);
	out->object_id = rra_get_u32(cmd->payload + 4);
	out->hresult = rra_get_u32(cmd->payload + 8);
	out->unknown = rra_get_u32(cmd->payload + 12);
	return RRA_OK;
}

rra_status_t rra_cmd_parse_negotiation(const rra_cmd_t *cmd, rra_negotiation_t *out)
{
	if (cmd->command != RRA_CMD_NEGOTIATION || cmd->size < 16)
		return RRA_ERR_PROTOCOL;
	out->type_id = rra_get_u32(cmd->payload);
	out->old_id = rra_get_u32(cmd->payload + 4);
	out->new_id = rra_get_u32(cmd->payload + 8);
	out->flags = rra_get_u32(cmd->payload + 12);
	return RRA_OK;
}
