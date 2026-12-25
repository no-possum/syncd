/* SPDX-License-Identifier: MIT */
/*
 * rra_command.h — the RRA command channel: framing, the host commands the
 * library may send, and the gate every one of them passes through.
 *
 * Wire format [V librra rrac_packet.h CommandHeader, rrac.c rrac_recv_any]:
 *     u16 command, u16 size (little-endian), then `size` payload bytes.
 *
 * READ-ONLY GATE. rra_cmd_send() is the ONLY function in the library that
 * writes to the command channel, and it refuses anything that is not exactly
 * one of:
 *     0x6F sub 0x7C1   datastore type discovery   (librra rrac_send_6f)
 *     0x70 sub 3       subscription / ignore list (librra rrac_send_70_3)
 *     0x67             request objects            (librra rrac_send_67)
 *
 * WRITE MESSAGES (RRA write milestone, docs/design/RRA_WRITE_DESIGN.md). Four more
 * messages have encoders. The gate lets one through ONLY when it is
 * byte-for-byte the shape librra sends AND the session's write policy
 * (rra_session.h, everything off by default) allows its class:
 *     0x65 type,id,id,0            "mark unchanged"     class ACK     (librra rra_syncmgr_mark_object_unchanged)
 *     0x65 type,id,id,0x08000000   id confirmation      class PUT     (librra rra_syncmgr_put_multiple_objects)
 *     0x6F sub 6                   end of a put         class PUT     (same function)
 *     0x66 0,type,id,1             delete an object     class DELETE  (librra rra_syncmgr_delete_object)
 * Anything else (0x6F sub 0x10, 0x70 sub 2, a 0x65 with other flags or two
 * different ids, ...) has no encoder and is refused even if hand-built.
 * Objects themselves travel on the data channel: see rra_data_send_object.
 */
#ifndef SYNCD_RRA_COMMAND_H
#define SYNCD_RRA_COMMAND_H

#include "../session/rra_session.h"

#define RRA_CMD_HEADER_SIZE 4

#define RRA_CMD_NEGOTIATION 0x65u /* device -> host: id negotiation; host -> device: a WRITE (policy-gated) */
#define RRA_CMD_OBJECT      0x66u /* WRITE: delete (policy-gated) */
#define RRA_CMD_GET_OBJECTS 0x67u
#define RRA_CMD_NOTIFY      0x69u
#define RRA_CMD_REPLY       0x6cu
#define RRA_CMD_ERROR       0x6eu
#define RRA_CMD_SYNCMGR     0x6fu
#define RRA_CMD_EVENTS      0x70u

#define RRA_SYNCMGR_SUB_TYPES 0x7c1u /* [V] "0x7c1 is sent by ActiveSync 3.7.1" (syncmgr.c:114) */
#define RRA_EVENTS_SUB_IGNORE 3u
#define RRA_SYNCMGR_SUB_PUT_DONE 6u      /* [V] librra syncmgr.c SEND_COMMAND_6F_6, after the objects of a put */
#define RRA_NEG_FLAG_CONFIRM_ID 0x08000000u /* [V] librra: host 0x65 after the device assigned a different id */
#define RRA_DELETE_INDEX 1u              /* [V] librra rra_syncmgr_delete_object: "index = 1", sent as the 0x66 flags word */
#define RRA_DELETE_REPLY_FLAG 0x80000000u /* [V] librra expects the device's 0x65 flags to be index | 0x80000000 */
#define RRA_OBJECT_FLAG_NEW 0x02u        /* [V] librra RRA_SYNCMGR_NEW_OBJECT: data-header flags of a new object */
#define RRA_OBJECT_FLAG_UPDATE 0x40u     /* [V] librra RRA_SYNCMGR_UPDATE_OBJECT */

/* A received command. `payload` is owned (free with rra_cmd_free) and is NULL
 * when size == 0. */
typedef struct {
	uint16_t command;
	uint16_t size;
	uint8_t *payload;
} rra_cmd_t;

void rra_cmd_free(rra_cmd_t *cmd);

/* Little-endian field access into a payload the caller has bounds-checked. */
uint16_t rra_get_u16(const uint8_t *p);
uint32_t rra_get_u32(const uint8_t *p);
void rra_put_u16(uint8_t *p, uint16_t v);
void rra_put_u32(uint8_t *p, uint32_t v);

/* --- encoders: each returns a complete message (header + payload), malloc'd --- */

/* 0x6F / 0x7C1. 8 bytes. */
rra_status_t rra_cmd_encode_discover(uint8_t **out, size_t *len);

/* 0x70 / 3 with the type ids to IGNORE. 36 + 4*count bytes. */
rra_status_t rra_cmd_encode_subscribe(const uint32_t *ignored_type_ids, size_t count, uint8_t **out, size_t *len);

/* 0x67 for `count` (>= 1) object ids of one type. 16 + 4*count bytes. */
rra_status_t rra_cmd_encode_get_objects(uint32_t type_id, const uint32_t *object_ids, size_t count, uint8_t **out,
	size_t *len);

/* --- write encoders (see the header comment; each is exactly 20 or 8 bytes) --- */

/* 0x65 type,id,id,0. `object_id` must not be 0 or 0xFFFFFFFF. */
rra_status_t rra_cmd_encode_mark_unchanged(uint32_t type_id, uint32_t object_id, uint8_t **out, size_t *len);
/* 0x65 type,new_id,new_id,0x08000000. */
rra_status_t rra_cmd_encode_confirm_id(uint32_t type_id, uint32_t new_object_id, uint8_t **out, size_t *len);
/* 0x6F sub 6. */
rra_status_t rra_cmd_encode_put_done(uint8_t **out, size_t *len);
/* 0x66 0,type,id,1. */
rra_status_t rra_cmd_encode_delete(uint32_t type_id, uint32_t object_id, uint8_t **out, size_t *len);

/* Largest id count that fits each message (the size field is 16 bits). */
#define RRA_SUBSCRIBE_MAX_IDS   ((0xffffu - 32u) / 4u)
#define RRA_GET_OBJECTS_MAX_IDS ((0xffffu - 12u) / 4u)

/* --- the gate --- */

/* True only for a well-formed instance of one of the three read messages. */
bool rra_cmd_is_read_only(const uint8_t *message, size_t len);

typedef enum {
	RRA_MSG_REFUSED = 0, /* not a message this library ever sends */
	RRA_MSG_READ,        /* one of the three read messages: always allowed */
	RRA_MSG_WRITE_ACK,   /* needs write_policy.allow_ack */
	RRA_MSG_WRITE_PUT,   /* needs write_policy.allow_put */
	RRA_MSG_WRITE_DELETE /* needs write_policy.allow_delete */
} rra_msg_class_t;

/* Classifies a complete message by its exact bytes. */
rra_msg_class_t rra_cmd_classify(const uint8_t *message, size_t len);

/* Whether `policy` lets a message of class `cls` out. */
bool rra_write_policy_allows(const rra_write_policy_t *policy, rra_msg_class_t cls);

/* Sends a complete message on the command channel, or returns
 * RRA_ERR_READ_ONLY without writing a single byte when the message is not a
 * known shape or the session's write policy does not allow its class. */
rra_status_t rra_cmd_send(rra_session_t *s, const uint8_t *message, size_t len);

/* --- receive --- */

/* Receives one command. `deadline_ms` (absolute, rra_now_ms() based) covers
 * header AND payload. RRA_ERR_TIMEOUT with nothing consumed if no byte arrived;
 * a message that stalls part-way is RRA_ERR_TIMEOUT too but leaves the channel
 * unusable (callers treat any failure here as fatal for the session). */
rra_status_t rra_cmd_recv(rra_session_t *s, int64_t deadline_ms, rra_cmd_t *out);

/* 0x6C: the command this is a reply to (first u32). RRA_ERR_PROTOCOL if `cmd`
 * is not a 0x6C or is shorter than 4 bytes. */
rra_status_t rra_cmd_reply_to(const rra_cmd_t *cmd, uint32_t *reply_to);

/* 0x6E error packet [V librra Packet_6e]. */
typedef struct {
	uint32_t type_id;
	uint32_t object_id;
	uint32_t hresult;
	uint32_t unknown;
} rra_error_packet_t;
rra_status_t rra_cmd_parse_error(const rra_cmd_t *cmd, rra_error_packet_t *out);

/* 0x65 from the device [V librra sync_command_negotiation_get]. */
typedef struct {
	uint32_t type_id;
	uint32_t old_id;
	uint32_t new_id;
	uint32_t flags;
} rra_negotiation_t;
rra_status_t rra_cmd_parse_negotiation(const rra_cmd_t *cmd, rra_negotiation_t *out);

#endif /* SYNCD_RRA_COMMAND_H */
