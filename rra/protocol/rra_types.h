/* SPDX-License-Identifier: MIT */
/*
 * rra_types.h — datastore ("object type") discovery.
 *
 * [V librra syncmgr.c rra_syncmgr_retrieve_types, rrac.c rrac_recv_reply_6f_c1]
 * Request 0x6F sub 0x7C1; the answer is a 0x6C reply to 0x6F:
 *     u32 reply_to (0x6F), u32 unknown[7], u32 type_count,
 *     then type_count records of RRA_TYPE_RECORD_SIZE bytes:
 *         u32 offset_00 (unknown), WCHAR name1[100], WCHAR name2[80],
 *         u32 id, u32 count, u32 total_size, FILETIME (8 bytes)
 * Type ids are assigned at runtime by the device: never hardcode them, select
 * by name (rra_type_by_name).
 */
#ifndef SYNCD_RRA_TYPES_H
#define SYNCD_RRA_TYPES_H

#include "../wire/rra_command.h"

#define RRA_TYPES_REPLY_HEADER_SIZE 36
#define RRA_TYPE_RECORD_SIZE 384
#define RRA_TYPE_NAME1_UNITS 100
#define RRA_TYPE_NAME2_UNITS 80

#define RRA_TYPE_NAME_FILE "File" /* [V] librra RRA_SYNCMGR_TYPE_FILE; ROM registry Objects\File */

typedef struct {
	uint32_t id;
	uint32_t count;       /* objects in the store, as advertised */
	uint32_t total_size;  /* bytes, as advertised */
	uint64_t filetime;    /* raw FILETIME; 0 if none */
	uint32_t offset_00;   /* unknown leading word, preserved */
	char name1[RRA_TYPE_NAME1_UNITS * 3 + 1]; /* UTF-8 */
	char name2[RRA_TYPE_NAME2_UNITS * 3 + 1];
} rra_type_t;

typedef struct {
	rra_type_t *types; /* owned */
	size_t count;
	uint32_t header_unknown[7]; /* the 7 undocumented words, preserved for the report */
	size_t trailing_bytes;      /* payload bytes beyond the last record (expected 0) */
} rra_type_table_t;

void rra_type_table_free(rra_type_table_t *table);

/* Pure parser for the 0x6C reply. RRA_ERR_PROTOCOL if it is not a reply to
 * 0x6F or is truncated; RRA_ERR_LIMIT if type_count exceeds limits->max_types. */
rra_status_t rra_types_parse_reply(const rra_cmd_t *reply, const rra_limits_t *limits, rra_type_table_t *out);

/* First type whose name1 or name2 equals `name`, ASCII case-insensitively
 * (librra rra_syncmgr_type_from_name). NULL if none. */
const rra_type_t *rra_type_by_name(const rra_type_table_t *table, const char *name);
const rra_type_t *rra_type_by_id(const rra_type_table_t *table, uint32_t id);

#endif /* SYNCD_RRA_TYPES_H */
