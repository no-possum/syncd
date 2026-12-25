/* SPDX-License-Identifier: MIT */
/*
 * rra_write.h — the device-mutating RRA operations, one function per librra
 * operation (docs/design/RRA_WRITE_DESIGN.md):
 *
 *   rra_write_mark_unchanged   librra rra_syncmgr_mark_object_unchanged   policy: allow_ack
 *   rra_write_put_object       librra rra_syncmgr_put_single_object       policy: allow_put
 *   rra_write_delete_object    librra rra_syncmgr_delete_object           policy: allow_delete
 *   rra_write_fetch_object     one-object 0x67 read, used to verify a put (read-only)
 *
 * (librra's "purge deleted ids" and "register added ids" never talk to the
 * device: they maintain a host-side id list. They live in store/rra_idset.h.)
 *
 * Every byte sent goes through the gate (wire/rra_command.h) or through
 * rra_data_send_object, so with the default all-off write policy each
 * function here returns RRA_ERR_READ_ONLY without sending anything.
 *
 * NOTHING HERE IS AUTOMATIC. The read path never acknowledges; an orchestrator
 * calls rra_write_mark_unchanged with an explicit id only after it has durably
 * kept the object, and puts/deletes come from its own work list.
 *
 * STATUS OF THE WIRE KNOWLEDGE. The host->device bytes are librra-0.14's,
 * pinned by golden tests. What the DEVICE answers is known only from what
 * librra expects to receive (written for later Windows CE versions); it has
 * not been seen from the Jornada 720. Each result struct therefore records the
 * raw answer next to the "is this what librra expects" verdict, and deviations
 * that librra only warns about are reported, not treated as failures.
 */
#ifndef SYNCD_RRA_WRITE_H
#define SYNCD_RRA_WRITE_H

#include "../protocol/rra_protocol.h"
#include "../wire/rra_data.h"

/*
 * Tells the device object `object_id` is in sync: 0x65 (type, id, id, 0).
 * librra sends this and expects NO answer, so this returns as soon as the
 * message is written. To see whether the device objects (a 0x6E), follow with
 * rra_pump_events() and compare inventory->error_messages before and after.
 * Whether the acknowledgement actually clears the "changed" state is only
 * visible in the id lists of a LATER session.
 */
rra_status_t rra_write_mark_unchanged(rra_session_t *s, uint32_t type_id, uint32_t object_id);

typedef struct {
	uint32_t sent_id;             /* 0 for a new object */
	uint32_t sent_flags;          /* RRA_OBJECT_FLAG_NEW or RRA_OBJECT_FLAG_UPDATE */
	size_t sent_length;           /* payload bytes written (the exact bytes are the caller's buffer) */
	bool data_sent;               /* the object was completely written to the data channel */
	bool negotiation_received;    /* the device's 0x65 arrived */
	rra_negotiation_t negotiation; /* raw: type, old id, new id, flags */
	uint32_t new_id;              /* the id the device says the object now has (negotiation.new_id) */
	bool id_changed;              /* new_id != sent_id */
	bool id_confirm_sent;         /* host 0x65 (new,new,0x08000000) was sent because the id changed */
	bool flags_as_expected;       /* device flags were 2 or 0x40 (librra only warns otherwise) */
	bool put_done_sent;           /* 0x6F sub 6 */
	bool put_done_replied;        /* its 0x6C reply arrived */
	uint16_t put_done_reply_size; /* payload size of that reply (librra's disabled struct suggests 48) */
	uint32_t put_done_reply_words[11]; /* the words after reply_to, as many as were present */
	bool device_error;            /* a 0x6E for this type arrived instead */
	rra_error_packet_t error;
	char detail[160];             /* human-readable reason when the status is not RRA_OK */
} rra_put_result_t;

/*
 * Writes one object and completes librra's put sequence:
 *   1. object on the data channel (rra_data_send_object; see there for the
 *      id/flags rules: NEW needs id 0, UPDATE needs a real id)
 *   2. wait for the device's 0x65 (type, id we sent, id it assigned, flags)
 *   3. if the two ids differ, send 0x65 (new, new, 0x08000000)
 *   4. send 0x6F sub 6 and wait for the 0x6C reply to 0x6F
 * Unrelated device messages that arrive meanwhile are folded into `inv`
 * (may be NULL). Always fills `result`.
 *
 * RRA_ERR_DEVICE    the device answered 0x6E; nothing further was sent
 * RRA_ERR_PROTOCOL  the 0x65 named another type or another old id
 * anything else but RRA_OK: the session should be closed.
 */
rra_status_t rra_write_put_object(rra_session_t *s, rra_inventory_t *inv, uint32_t type_id, uint32_t object_id,
	uint32_t flags, const uint8_t *payload, size_t length, rra_put_result_t *result);

typedef struct {
	bool sent;                    /* the 0x66 left the host */
	bool reply_received;          /* the device's 0x65 arrived */
	rra_negotiation_t reply;      /* raw */
	bool flags_as_expected;       /* flags == 1 | 0x80000000 (librra only warns otherwise) */
	bool device_error;
	rra_error_packet_t error;
	char detail[160];
} rra_delete_result_t;

/*
 * Deletes one object ON THE DEVICE: 0x66 (0, type, id, 1), then waits for the
 * device's 0x65. librra requires the two ids in that answer to be equal
 * (RRA_ERR_PROTOCOL otherwise); this also requires them to be the id that was
 * deleted and the type to match (RRA_ERR_VERIFY otherwise).
 */
rra_status_t rra_write_delete_object(rra_session_t *s, rra_inventory_t *inv, uint32_t type_id, uint32_t object_id,
	rra_delete_result_t *result);

/*
 * Reads ONE object back (0x67 with a single id, then the object and the STOP
 * marker from the data channel). Read-only; exists so a put can be verified
 * without fetching the whole datastore. On RRA_OK *payload is malloc'd.
 * RRA_ERR_NOT_FOUND: the device sent STOP without the object.
 * RRA_ERR_DEVICE: it answered 0x6E for it (*error filled when non-NULL).
 */
rra_status_t rra_write_fetch_object(rra_session_t *s, rra_inventory_t *inv, uint32_t type_id, uint32_t object_id,
	uint8_t **payload, size_t *length, uint32_t *flags, rra_error_packet_t *error);

#endif /* SYNCD_RRA_WRITE_H */
