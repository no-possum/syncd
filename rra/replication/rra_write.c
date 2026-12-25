/* SPDX-License-Identifier: MIT */
#include "rra_write.h"
#include "../wire/rra_io.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Sends an encoded message and frees it. Takes the buffer by pointer so the
 * encoder call is sequenced before the send (never pass the encoder call and
 * its outputs as arguments of the same call). */
static rra_status_t send_encoded(rra_session_t *s, rra_status_t encode_status, uint8_t **msg, const size_t *len)
{
	if (encode_status != RRA_OK)
		return encode_status;
	rra_status_t st = rra_cmd_send(s, *msg, *len);
	free(*msg);
	*msg = NULL;
	return st;
}

rra_status_t rra_write_mark_unchanged(rra_session_t *s, uint32_t type_id, uint32_t object_id)
{
	if (!s)
		return RRA_ERR_ARG;
	uint8_t *msg = NULL;
	size_t len = 0;
	return send_encoded(s, rra_cmd_encode_mark_unchanged(type_id, object_id, &msg, &len), &msg, &len);
}

/*
 * Waits for the device's 0x65 about `type_id`. Everything else that arrives
 * goes to the inventory, except a 0x6E for this type, which ends the wait with
 * RRA_ERR_DEVICE. librra's rrac_recv_65 simply fails on any other packet; the
 * Jornada may well send 0x69 updates about the very object being written
 * while a subscription is active, so those are tolerated here.
 */
static rra_status_t wait_negotiation(rra_session_t *s, rra_inventory_t *inv, uint32_t type_id, rra_negotiation_t *neg,
	bool *device_error, rra_error_packet_t *error)
{
	int64_t deadline = rra_deadline_in(s->io_timeout_ms);
	for (;;) {
		rra_cmd_t cmd;
		rra_status_t st = rra_cmd_recv(s, deadline, &cmd);
		if (st != RRA_OK)
			return st;
		if (cmd.command == RRA_CMD_NEGOTIATION) {
			st = rra_cmd_parse_negotiation(&cmd, neg);
			rra_cmd_free(&cmd);
			return st;
		}
		rra_error_packet_t err;
		if (cmd.command == RRA_CMD_ERROR && rra_cmd_parse_error(&cmd, &err) == RRA_OK && err.type_id == type_id) {
			*device_error = true;
			*error = err;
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

rra_status_t rra_write_put_object(rra_session_t *s, rra_inventory_t *inv, uint32_t type_id, uint32_t object_id,
	uint32_t flags, const uint8_t *payload, size_t length, rra_put_result_t *r)
{
	rra_put_result_t local;
	if (!r)
		r = &local;
	memset(r, 0, sizeof(*r));
	if (!s)
		return RRA_ERR_ARG;
	r->sent_id = object_id;
	r->sent_flags = flags;

#define PUT_FAIL(st_, ...) do { snprintf(r->detail, sizeof(r->detail), __VA_ARGS__); return (st_); } while (0)

	/* librra drains pending events before a put; anything already queued on
	 * the command channel belongs to the inventory, not to this exchange. */
	rra_status_t st = inv ? rra_pump_events(s, inv, 0, 0, NULL) : RRA_OK;
	if (st != RRA_OK)
		PUT_FAIL(st, "draining pending events before the put: %s", rra_status_str(st));

	st = rra_data_send_object(s, object_id, type_id, flags, payload, length);
	if (st != RRA_OK)
		PUT_FAIL(st, "writing the object to the data channel: %s", rra_status_str(st));
	r->data_sent = true;
	r->sent_length = length;

	st = wait_negotiation(s, inv, type_id, &r->negotiation, &r->device_error, &r->error);
	if (st == RRA_ERR_DEVICE)
		PUT_FAIL(st, "device error 0x%08x for object 0x%08x", r->error.hresult, r->error.object_id);
	if (st != RRA_OK)
		PUT_FAIL(st, "waiting for the device's id answer (0x65): %s", rra_status_str(st));
	r->negotiation_received = true;
	r->new_id = r->negotiation.new_id;
	r->id_changed = r->negotiation.new_id != r->negotiation.old_id;
	r->flags_as_expected = r->negotiation.flags == RRA_OBJECT_FLAG_NEW || r->negotiation.flags == RRA_OBJECT_FLAG_UPDATE;
	if (r->negotiation.type_id != type_id || r->negotiation.old_id != object_id)
		PUT_FAIL(RRA_ERR_PROTOCOL, "device's 0x65 was %08x %08x %08x %08x; expected type 0x%08x and first id 0x%08x",
			r->negotiation.type_id, r->negotiation.old_id, r->negotiation.new_id, r->negotiation.flags, type_id, object_id);

	uint8_t *msg = NULL;
	size_t len = 0;
	if (r->id_changed) {
		st = send_encoded(s, rra_cmd_encode_confirm_id(type_id, r->new_id, &msg, &len), &msg, &len);
		if (st != RRA_OK)
			PUT_FAIL(st, "confirming the new id 0x%08x: %s", r->new_id, rra_status_str(st));
		r->id_confirm_sent = true;
	}

	msg = NULL;
	st = send_encoded(s, rra_cmd_encode_put_done(&msg, &len), &msg, &len);
	if (st != RRA_OK)
		PUT_FAIL(st, "sending 0x6F/6: %s", rra_status_str(st));
	r->put_done_sent = true;

	rra_cmd_t reply;
	rra_error_packet_t err;
	memset(&err, 0, sizeof(err));
	st = rra_expect_reply(s, RRA_CMD_SYNCMGR, inv, &reply, &err);
	if (st == RRA_ERR_DEVICE) {
		r->device_error = true;
		r->error = err;
		PUT_FAIL(st, "device error 0x%08x in answer to 0x6F/6", err.hresult);
	}
	if (st != RRA_OK)
		PUT_FAIL(st, "waiting for the reply to 0x6F/6: %s", rra_status_str(st));
	r->put_done_replied = true;
	r->put_done_reply_size = reply.size;
	for (size_t i = 0; i < 11 && reply.size >= 8 + 4 * i; i++)
		r->put_done_reply_words[i] = rra_get_u32(reply.payload + 4 + 4 * i);
	rra_cmd_free(&reply);
	return RRA_OK;
#undef PUT_FAIL
}

rra_status_t rra_write_delete_object(rra_session_t *s, rra_inventory_t *inv, uint32_t type_id, uint32_t object_id,
	rra_delete_result_t *r)
{
	rra_delete_result_t local;
	if (!r)
		r = &local;
	memset(r, 0, sizeof(*r));
	if (!s)
		return RRA_ERR_ARG;

#define DEL_FAIL(st_, ...) do { snprintf(r->detail, sizeof(r->detail), __VA_ARGS__); return (st_); } while (0)

	rra_status_t st = inv ? rra_pump_events(s, inv, 0, 0, NULL) : RRA_OK;
	if (st != RRA_OK)
		DEL_FAIL(st, "draining pending events before the delete: %s", rra_status_str(st));

	uint8_t *msg = NULL;
	size_t len = 0;
	st = send_encoded(s, rra_cmd_encode_delete(type_id, object_id, &msg, &len), &msg, &len);
	if (st != RRA_OK)
		DEL_FAIL(st, "sending the delete (0x66): %s", rra_status_str(st));
	r->sent = true;

	st = wait_negotiation(s, inv, type_id, &r->reply, &r->device_error, &r->error);
	if (st == RRA_ERR_DEVICE)
		DEL_FAIL(st, "device error 0x%08x for object 0x%08x", r->error.hresult, r->error.object_id);
	if (st != RRA_OK)
		DEL_FAIL(st, "waiting for the device's answer (0x65) to the delete: %s", rra_status_str(st));
	r->reply_received = true;
	r->flags_as_expected = r->reply.flags == (RRA_DELETE_INDEX | RRA_DELETE_REPLY_FLAG);
	if (r->reply.old_id != r->reply.new_id)
		DEL_FAIL(RRA_ERR_PROTOCOL, "device's 0x65 carries two different ids (0x%08x, 0x%08x)", r->reply.old_id,
			r->reply.new_id);
	if (r->reply.type_id != type_id || r->reply.old_id != object_id)
		DEL_FAIL(RRA_ERR_VERIFY, "device's 0x65 names type 0x%08x id 0x%08x, the delete was for type 0x%08x id 0x%08x",
			r->reply.type_id, r->reply.old_id, type_id, object_id);
	return RRA_OK;
#undef DEL_FAIL
}

rra_status_t rra_write_fetch_object(rra_session_t *s, rra_inventory_t *inv, uint32_t type_id, uint32_t object_id,
	uint8_t **payload, size_t *length, uint32_t *flags, rra_error_packet_t *error)
{
	if (!s || !payload || !length)
		return RRA_ERR_ARG;
	*payload = NULL;
	*length = 0;

	uint8_t *msg = NULL;
	size_t len = 0;
	rra_status_t st = send_encoded(s, rra_cmd_encode_get_objects(type_id, &object_id, 1, &msg, &len), &msg, &len);
	if (st != RRA_OK)
		return st;

	bool got = false, device_error = false;
	for (;;) {
		int64_t deadline = rra_deadline_in(s->io_timeout_ms);
		int which = 0;
		st = rra_io_wait_readable2(s->data_fd, s->cmd_fd, deadline, &which);
		if (st != RRA_OK)
			break;
		if (which == 1) {
			rra_cmd_t cmd;
			st = rra_cmd_recv(s, deadline, &cmd);
			if (st != RRA_OK)
				break;
			rra_error_packet_t err;
			if (cmd.command == RRA_CMD_ERROR && rra_cmd_parse_error(&cmd, &err) == RRA_OK && err.type_id == type_id &&
				err.object_id == object_id) {
				device_error = true;
				if (error)
					*error = err;
			} else if (inv) {
				st = rra_inventory_apply(inv, &cmd);
			}
			rra_cmd_free(&cmd);
			if (st != RRA_OK)
				break;
			continue;
		}
		rra_data_header_t hdr;
		st = rra_data_recv_header(s, deadline, &hdr);
		if (st != RRA_OK)
			break;
		if (hdr.object_id == RRA_OBJECT_ID_STOP)
			break;
		if (got || hdr.object_id != object_id || hdr.type_id != type_id) {
			st = RRA_ERR_PROTOCOL;
			break;
		}
		st = rra_data_recv_body(s, rra_deadline_in(s->io_timeout_ms), payload, length, NULL);
		if (st != RRA_OK)
			break;
		got = true;
		if (flags)
			*flags = hdr.flags;
	}
	/* STOP arrived without the object. The data channel is read in preference
	 * to the command channel, so the 0x6E explaining why may still be queued
	 * or a moment behind: give it a short grace period (as rra_read.c does). */
	if (st == RRA_OK && !got && !device_error) {
		int64_t grace = rra_deadline_in(250);
		while (!device_error && rra_io_wait_readable(s->cmd_fd, grace) == RRA_OK) {
			rra_cmd_t cmd;
			st = rra_cmd_recv(s, rra_deadline_in(s->io_timeout_ms), &cmd);
			if (st != RRA_OK)
				break;
			rra_error_packet_t err;
			if (cmd.command == RRA_CMD_ERROR && rra_cmd_parse_error(&cmd, &err) == RRA_OK && err.type_id == type_id &&
				err.object_id == object_id) {
				device_error = true;
				if (error)
					*error = err;
			} else if (inv) {
				st = rra_inventory_apply(inv, &cmd);
			}
			rra_cmd_free(&cmd);
			if (st != RRA_OK)
				break;
		}
	}
	if (st != RRA_OK) {
		free(*payload);
		*payload = NULL;
		*length = 0;
		return st;
	}
	if (got)
		return RRA_OK;
	return device_error ? RRA_ERR_DEVICE : RRA_ERR_NOT_FOUND;
}
