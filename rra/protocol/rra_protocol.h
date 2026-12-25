/* SPDX-License-Identifier: MIT */
/*
 * rra_protocol.h — the command-channel conversations of the read path:
 * discovery, subscription, and the event pump.
 *
 * Everything here sends through rra_cmd_send() and therefore through the
 * read-only gate. Device-originated commands that arrive while a reply is
 * awaited (0x69 notifications, 0x65 negotiation requests) are folded into the
 * caller's inventory rather than dropped or treated as errors.
 */
#ifndef SYNCD_RRA_PROTOCOL_H
#define SYNCD_RRA_PROTOCOL_H

#include "rra_notify.h"
#include "rra_types.h"

/* Waits for the 0x6C reply to `reply_to`. While waiting: 0x69/0x65 and unknown
 * commands go to `inv` (may be NULL: then they are discarded); a 0x6E is
 * RRA_ERR_DEVICE (*out_error filled, may be NULL); a 0x6C answering something
 * else is RRA_ERR_PROTOCOL. On RRA_OK the caller owns *out_reply. */
rra_status_t rra_expect_reply(rra_session_t *s, uint32_t reply_to, rra_inventory_t *inv, rra_cmd_t *out_reply,
	rra_error_packet_t *out_error);

/* 0x6F/0x7C1 round trip. On RRA_OK the caller owns `out` (rra_type_table_free). */
rra_status_t rra_discover_types(rra_session_t *s, rra_inventory_t *inv, rra_type_table_t *out);

typedef struct {
	uint32_t ignored_count;       /* types put on the ignore list */
	uint32_t wanted_found;        /* how many of the wanted ids exist in the table */
	uint16_t reply_size;          /* payload size of the 0x6C reply (librra expects 16) */
	uint32_t reply_words[3];      /* the undocumented words after reply_to, when present */
} rra_subscribe_info_t;

/* Subscribes to exactly `wanted_type_ids` by sending 0x70/3 with every OTHER
 * discovered type on the ignore list, then consumes the 0x6C reply to 0x70.
 * RRA_ERR_NOT_FOUND (nothing sent) if none of the wanted ids is in the table:
 * librra would send an ignore-everything request there, which is pointless. */
rra_status_t rra_subscribe_only(rra_session_t *s, const rra_type_table_t *table, const uint32_t *wanted_type_ids,
	size_t wanted_count, rra_inventory_t *inv, rra_subscribe_info_t *info);

/* Drains device events into `inv` until the command channel has been silent
 * for `idle_ms`, or `max_ms` have passed in total (*hit_max, may be NULL).
 * librra's rra-get-ids uses a 3 s idle window after subscribing. */
rra_status_t rra_pump_events(rra_session_t *s, rra_inventory_t *inv, int idle_ms, int max_ms, bool *hit_max);

#endif /* SYNCD_RRA_PROTOCOL_H */
