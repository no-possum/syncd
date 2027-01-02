/* SPDX-License-Identifier: MIT */
/*
 * rra_notify.h — 0x69 notifications and the object-id inventory built from them.
 *
 * [V librra rrac.h/rrac.c sync_command_notify_*; syncmgr.c rra_syncmgr_on_notify_ids]
 * Payload starts with a u32 notify code:
 *   0x02000000 partners : u32 unknown[3], u32 current (1 or 2; 0 = none), u32 partner_ids[2]
 *   0x00000000 update   : u32 type_id, u32 changed, u32 array_bytes, ids...
 *                         the first (total - changed) ids are DELETED, the rest CHANGED
 *   0x04000000, 0x06000000 id lists : same header,
 *                         the first (total - changed) ids are UNCHANGED, the rest CHANGED
 * where total = array_bytes / 4. What distinguishes 0x04000000 from 0x06000000
 * is unknown.
 *
 * Whether the id lists that follow a subscription are a COMPLETE inventory of
 * the datastore is a strong inference (librra and sync-engine both rely on it),
 * not a verified fact. See docs/design/RRA_M1_DESIGN.md section 4.5. Nothing here
 * assumes it: the inventory is "what the device reported".
 */
#ifndef SYNCD_RRA_NOTIFY_H
#define SYNCD_RRA_NOTIFY_H

#include "../wire/rra_command.h"

#define RRA_NOTIFY_UPDATE   0x00000000u
#define RRA_NOTIFY_PARTNERS 0x02000000u
#define RRA_NOTIFY_IDS_4    0x04000000u
#define RRA_NOTIFY_IDS_6    0x06000000u

typedef struct {
	uint32_t unknown[3];
	uint32_t current;   /* index of the current partnership: 1 or 2; anything else = none */
	uint32_t ids[2];
} rra_partners_t;

typedef struct {
	uint32_t code;
	uint32_t type_id;
	uint32_t changed;       /* count of trailing ids that are "changed" */
	uint32_t total;         /* ids in the message */
	const uint8_t *ids_le;  /* points into the command payload: total little-endian u32 */
} rra_notify_ids_t;

/* The notify code of a 0x69. RRA_ERR_PROTOCOL if not a 0x69 or shorter than 4 bytes. */
rra_status_t rra_notify_code(const rra_cmd_t *cmd, uint32_t *code);
rra_status_t rra_notify_parse_partners(const rra_cmd_t *cmd, rra_partners_t *out);
/* For codes 0x00000000 / 0x04000000 / 0x06000000. Validates every length:
 * array_bytes a multiple of 4, ids inside the payload, changed <= total. */
rra_status_t rra_notify_parse_ids(const rra_cmd_t *cmd, rra_notify_ids_t *out);

typedef enum { RRA_ID_UNCHANGED = 0, RRA_ID_CHANGED = 1, RRA_ID_DELETED = 2 } rra_id_state_t;
const char *rra_id_state_str(rra_id_state_t state);

typedef struct {
	uint32_t id;
	rra_id_state_t state; /* the most recent report wins */
} rra_inventory_entry_t;

typedef struct {
	uint32_t type_id;
	rra_inventory_entry_t *entries; /* owned, in order of first report */
	size_t count, cap;
	unsigned ids4_messages, ids6_messages, update_messages;
} rra_type_inventory_t;

typedef struct {
	rra_type_inventory_t *types; /* owned */
	size_t type_count;
	uint32_t max_ids_per_type;   /* 0 = unlimited */
	bool have_partners;
	rra_partners_t partners;
	unsigned negotiation_messages; /* 0x65 received (never answered) */
	rra_negotiation_t last_negotiation;
	unsigned error_messages;       /* 0x6E received outside an object fetch */
	rra_error_packet_t last_error;
	unsigned unknown_notify_codes; /* 0x69 with a code not listed above */
	uint32_t last_unknown_notify_code;
	unsigned unknown_commands;     /* any other command */
	uint16_t last_unknown_command;
	/* Optional. Told about every id a notification names, also when the state
	 * it reports is the one already held: the inventory keeps only the latest
	 * state, which cannot show that an object changed AGAIN. */
	void (*on_id)(void *ctx, uint32_t type_id, uint32_t object_id, rra_id_state_t state);
	void *on_id_ctx;
} rra_inventory_t;

void rra_inventory_init(rra_inventory_t *inv, uint32_t max_ids_per_type);
void rra_inventory_free(rra_inventory_t *inv);

/* The per-type slot, or NULL if that type was never mentioned. */
const rra_type_inventory_t *rra_inventory_type(const rra_inventory_t *inv, uint32_t type_id);
size_t rra_inventory_count_state(const rra_type_inventory_t *t, rra_id_state_t state);

/* Folds one device-originated command (0x69, 0x65, 0x6E or anything else) into
 * the inventory. Malformed notifications are RRA_ERR_PROTOCOL; unknown
 * commands and codes are counted, not errors. NEVER sends anything. */
rra_status_t rra_inventory_apply(rra_inventory_t *inv, const rra_cmd_t *cmd);

#endif /* SYNCD_RRA_NOTIFY_H */
