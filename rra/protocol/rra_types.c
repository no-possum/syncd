/* SPDX-License-Identifier: MIT */
#include "rra_types.h"

#include "../../support/wstr.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

void rra_type_table_free(rra_type_table_t *table)
{
	if (!table)
		return;
	free(table->types);
	memset(table, 0, sizeof(*table));
}

/* Fixed-width UTF-16LE field -> UTF-8, stopping at the first NUL or the field end. */
static void field_to_utf8(const uint8_t *field, size_t units, char *out, size_t out_size)
{
	wchar16_t tmp[RRA_TYPE_NAME1_UNITS];
	size_t n = 0;
	while (n < units && n < RRA_TYPE_NAME1_UNITS) {
		uint16_t u = rra_get_u16(field + 2 * n);
		if (!u)
			break;
		tmp[n++] = u;
	}
	out[0] = '\0';
	char *utf8 = wstr_to_utf8(tmp, n);
	if (utf8) {
		snprintf(out, out_size, "%s", utf8);
		free(utf8);
	}
}

rra_status_t rra_types_parse_reply(const rra_cmd_t *reply, const rra_limits_t *limits, rra_type_table_t *out)
{
	memset(out, 0, sizeof(*out));
	uint32_t reply_to;
	if (rra_cmd_reply_to(reply, &reply_to) != RRA_OK || reply_to != RRA_CMD_SYNCMGR)
		return RRA_ERR_PROTOCOL;
	if (reply->size < RRA_TYPES_REPLY_HEADER_SIZE)
		return RRA_ERR_PROTOCOL;

	const uint8_t *p = reply->payload;
	for (int i = 0; i < 7; i++)
		out->header_unknown[i] = rra_get_u32(p + 4 + 4 * i);
	uint32_t count = rra_get_u32(p + 32);
	if (limits && count > limits->max_types)
		return RRA_ERR_LIMIT;
	size_t need = RRA_TYPES_REPLY_HEADER_SIZE + (size_t)count * RRA_TYPE_RECORD_SIZE;
	if (reply->size < need)
		return RRA_ERR_PROTOCOL;
	out->trailing_bytes = reply->size - need;

	if (count) {
		out->types = calloc(count, sizeof(*out->types));
		if (!out->types)
			return RRA_ERR_NOMEM;
	}
	for (uint32_t i = 0; i < count; i++) {
		const uint8_t *r = p + RRA_TYPES_REPLY_HEADER_SIZE + (size_t)i * RRA_TYPE_RECORD_SIZE;
		rra_type_t *t = &out->types[i];
		t->offset_00 = rra_get_u32(r);
		field_to_utf8(r + 4, RRA_TYPE_NAME1_UNITS, t->name1, sizeof(t->name1));
		field_to_utf8(r + 4 + 2 * RRA_TYPE_NAME1_UNITS, RRA_TYPE_NAME2_UNITS, t->name2, sizeof(t->name2));
		const uint8_t *tail = r + 4 + 2 * RRA_TYPE_NAME1_UNITS + 2 * RRA_TYPE_NAME2_UNITS;
		t->id = rra_get_u32(tail);
		t->count = rra_get_u32(tail + 4);
		t->total_size = rra_get_u32(tail + 8);
		t->filetime = (uint64_t)rra_get_u32(tail + 12) | ((uint64_t)rra_get_u32(tail + 16) << 32);
	}
	out->count = count;
	return RRA_OK;
}

const rra_type_t *rra_type_by_name(const rra_type_table_t *table, const char *name)
{
	if (!table || !name)
		return NULL;
	for (size_t i = 0; i < table->count; i++)
		if (strcasecmp(name, table->types[i].name1) == 0 || strcasecmp(name, table->types[i].name2) == 0)
			return &table->types[i];
	return NULL;
}

const rra_type_t *rra_type_by_id(const rra_type_table_t *table, uint32_t id)
{
	if (!table)
		return NULL;
	for (size_t i = 0; i < table->count; i++)
		if (table->types[i].id == id)
			return &table->types[i];
	return NULL;
}
