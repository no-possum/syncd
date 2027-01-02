/* SPDX-License-Identifier: MIT */
#include "rra_notify.h"

#include <stdlib.h>
#include <string.h>

const char *rra_id_state_str(rra_id_state_t state)
{
	switch (state) {
	case RRA_ID_UNCHANGED: return "unchanged";
	case RRA_ID_CHANGED: return "changed";
	case RRA_ID_DELETED: return "deleted";
	}
	return "?";
}

rra_status_t rra_notify_code(const rra_cmd_t *cmd, uint32_t *code)
{
	if (cmd->command != RRA_CMD_NOTIFY || cmd->size < 4)
		return RRA_ERR_PROTOCOL;
	*code = rra_get_u32(cmd->payload);
	return RRA_OK;
}

rra_status_t rra_notify_parse_partners(const rra_cmd_t *cmd, rra_partners_t *out)
{
	uint32_t code;
	/* librra COMMAND_69_2_SIZE = 7 u32; it tolerates (warns on) a longer payload. */
	if (rra_notify_code(cmd, &code) != RRA_OK || code != RRA_NOTIFY_PARTNERS || cmd->size < 28)
		return RRA_ERR_PROTOCOL;
	const uint8_t *p = cmd->payload + 4;
	for (int i = 0; i < 3; i++)
		out->unknown[i] = rra_get_u32(p + 4 * i);
	out->current = rra_get_u32(p + 12);
	out->ids[0] = rra_get_u32(p + 16);
	out->ids[1] = rra_get_u32(p + 20);
	return RRA_OK;
}

rra_status_t rra_notify_parse_ids(const rra_cmd_t *cmd, rra_notify_ids_t *out)
{
	uint32_t code;
	if (rra_notify_code(cmd, &code) != RRA_OK)
		return RRA_ERR_PROTOCOL;
	if (code != RRA_NOTIFY_UPDATE && code != RRA_NOTIFY_IDS_4 && code != RRA_NOTIFY_IDS_6)
		return RRA_ERR_PROTOCOL;
	if (cmd->size < 16)
		return RRA_ERR_PROTOCOL;
	uint32_t array_bytes = rra_get_u32(cmd->payload + 12);
	if (array_bytes % 4 != 0 || array_bytes > (uint32_t)cmd->size - 16)
		return RRA_ERR_PROTOCOL;
	out->code = code;
	out->type_id = rra_get_u32(cmd->payload + 4);
	out->changed = rra_get_u32(cmd->payload + 8);
	out->total = array_bytes / 4;
	out->ids_le = cmd->payload + 16;
	if (out->changed > out->total)
		return RRA_ERR_PROTOCOL;
	return RRA_OK;
}

void rra_inventory_init(rra_inventory_t *inv, uint32_t max_ids_per_type)
{
	memset(inv, 0, sizeof(*inv));
	inv->max_ids_per_type = max_ids_per_type;
}

void rra_inventory_free(rra_inventory_t *inv)
{
	if (!inv)
		return;
	for (size_t i = 0; i < inv->type_count; i++)
		free(inv->types[i].entries);
	free(inv->types);
	memset(inv, 0, sizeof(*inv));
}

const rra_type_inventory_t *rra_inventory_type(const rra_inventory_t *inv, uint32_t type_id)
{
	for (size_t i = 0; i < inv->type_count; i++)
		if (inv->types[i].type_id == type_id)
			return &inv->types[i];
	return NULL;
}

size_t rra_inventory_count_state(const rra_type_inventory_t *t, rra_id_state_t state)
{
	size_t n = 0;
	if (t)
		for (size_t i = 0; i < t->count; i++)
			if (t->entries[i].state == state)
				n++;
	return n;
}

static rra_type_inventory_t *slot_for(rra_inventory_t *inv, uint32_t type_id)
{
	for (size_t i = 0; i < inv->type_count; i++)
		if (inv->types[i].type_id == type_id)
			return &inv->types[i];
	rra_type_inventory_t *grown = realloc(inv->types, (inv->type_count + 1) * sizeof(*grown));
	if (!grown)
		return NULL;
	inv->types = grown;
	rra_type_inventory_t *t = &inv->types[inv->type_count++];
	memset(t, 0, sizeof(*t));
	t->type_id = type_id;
	return t;
}

static rra_status_t set_state(rra_inventory_t *inv, rra_type_inventory_t *t, uint32_t id, rra_id_state_t state)
{
	if (inv->on_id)
		inv->on_id(inv->on_id_ctx, t->type_id, id, state);
	for (size_t i = 0; i < t->count; i++) {
		if (t->entries[i].id == id) {
			t->entries[i].state = state;
			return RRA_OK;
		}
	}
	if (inv->max_ids_per_type && t->count >= inv->max_ids_per_type)
		return RRA_ERR_LIMIT;
	if (t->count == t->cap) {
		size_t cap = t->cap ? t->cap * 2 : 64;
		rra_inventory_entry_t *grown = realloc(t->entries, cap * sizeof(*grown));
		if (!grown)
			return RRA_ERR_NOMEM;
		t->entries = grown;
		t->cap = cap;
	}
	t->entries[t->count].id = id;
	t->entries[t->count].state = state;
	t->count++;
	return RRA_OK;
}

static rra_status_t apply_ids(rra_inventory_t *inv, const rra_cmd_t *cmd)
{
	rra_notify_ids_t n;
	rra_status_t st = rra_notify_parse_ids(cmd, &n);
	if (st != RRA_OK)
		return st;
	rra_type_inventory_t *t = slot_for(inv, n.type_id);
	if (!t)
		return RRA_ERR_NOMEM;
	if (n.code == RRA_NOTIFY_IDS_4)
		t->ids4_messages++;
	else if (n.code == RRA_NOTIFY_IDS_6)
		t->ids6_messages++;
	else
		t->update_messages++;

	uint32_t leading = n.total - n.changed;
	rra_id_state_t leading_state = (n.code == RRA_NOTIFY_UPDATE) ? RRA_ID_DELETED : RRA_ID_UNCHANGED;
	for (uint32_t i = 0; i < n.total; i++) {
		st = set_state(inv, t, rra_get_u32(n.ids_le + 4 * (size_t)i), i < leading ? leading_state : RRA_ID_CHANGED);
		if (st != RRA_OK)
			return st;
	}
	return RRA_OK;
}

rra_status_t rra_inventory_apply(rra_inventory_t *inv, const rra_cmd_t *cmd)
{
	switch (cmd->command) {
	case RRA_CMD_NOTIFY: {
		uint32_t code;
		if (rra_notify_code(cmd, &code) != RRA_OK)
			return RRA_ERR_PROTOCOL;
		if (code == RRA_NOTIFY_PARTNERS) {
			rra_status_t st = rra_notify_parse_partners(cmd, &inv->partners);
			if (st == RRA_OK)
				inv->have_partners = true;
			return st;
		}
		if (code == RRA_NOTIFY_UPDATE || code == RRA_NOTIFY_IDS_4 || code == RRA_NOTIFY_IDS_6)
			return apply_ids(inv, cmd);
		inv->unknown_notify_codes++;
		inv->last_unknown_notify_code = code;
		return RRA_OK;
	}
	case RRA_CMD_NEGOTIATION:
		/* librra: "We are supposed to reply!" when old_id != new_id. Replying is a
		 * write (0x65), so this milestone records the request and stays silent. */
		inv->negotiation_messages++;
		rra_cmd_parse_negotiation(cmd, &inv->last_negotiation);
		return RRA_OK;
	case RRA_CMD_ERROR:
		inv->error_messages++;
		rra_cmd_parse_error(cmd, &inv->last_error);
		return RRA_OK;
	default:
		inv->unknown_commands++;
		inv->last_unknown_command = cmd->command;
		return RRA_OK;
	}
}
