/* SPDX-License-Identifier: MIT */
/*
 * fake_write_device.h — a STATEFUL stand-in for the device end of RRA
 * sessions, for the write-path tests. Unlike fake_device.h (one scripted read
 * session), its object store survives across sessions, so a test can write in
 * one session and look at the id lists of the next.
 *
 * WHAT IS REAL AND WHAT IS ASSUMED. No hardware capture of a write exists.
 *   - What the fake device EXPECTS from the host is checked against librra's
 *     bytes by the golden tests (test_rra_write_wire.c).
 *   - What it ANSWERS is what librra-0.14 expects to receive
 *     (syncmgr.c rra_syncmgr_put_multiple_objects / rra_syncmgr_delete_object):
 *       after an object:  0x65 (type, id the host sent, id assigned, 2 or 0x40)
 *       after 0x6F sub 6: 0x6C reply to 0x6F (11 further words, all unknown)
 *       after 0x66:       0x65 (type, id, id, 1 | 0x80000000)
 *     and NOTHING after a host 0x65.
 *   - Whether an acknowledgement clears "changed", whether a host-written
 *     object is reported "changed", and whether an update keeps the id are
 *     unknown for the Jornada; each is a knob so the tests cover both answers.
 */
#ifndef SYNCD_RRA_FAKE_WRITE_DEVICE_H
#define SYNCD_RRA_FAKE_WRITE_DEVICE_H

#include "fake_device.h"

#include <poll.h>

#define FWD_MAX_OBJECTS 64
#define FWD_FILE_TYPE 0x2712u /* arbitrary here; the host must find it by name */

typedef struct {
	uint32_t id;
	bool changed;
	uint8_t *data;
	size_t len;
} fwd_object_t;

typedef struct {
	/* the persistent store */
	fwd_object_t objects[FWD_MAX_OBJECTS];
	size_t count;
	uint32_t next_id;

	/* knobs: device behaviours that are unknown for the real hardware */
	bool ack_ignored;               /* a 0x65 acknowledgement does not clear "changed" */
	bool put_reports_unchanged;     /* host-written objects show as "unchanged" */
	bool renumber_on_update;        /* an update gets a new id */
	bool no_id_list_when_empty;     /* send no 0x69 id list for an empty store */
	bool notify_during_put;         /* send a 0x69 update about the object before the 0x65 */
	bool odd_flags;                 /* answer with flags librra would only warn about */
	bool rewrites_attributes;       /* stores the File attributes word as 0x21 instead of what was written */
	const char *store_type_name;    /* runtime name of the datastore that holds the objects; NULL = "File" */
	bool no_partner;                /* both partnership slots are empty */
	bool appends_property;          /* PIM stores: keeps the record but adds one property of its own (id 0x7777) */
	/* knobs: faults */
	bool error_on_put, error_on_ack, error_on_delete;
	bool answer_existing_id_on_new; /* claim the new object got the id of objects[0] */
	bool wrong_old_id_on_put;       /* the 0x65 names an id the host did not send */
	bool corrupt_stored_data;       /* flip a byte of what was written */
	bool delete_keeps_object;       /* answer the delete, keep the object */
	bool delete_answers_two_ids;    /* the 0x65 after a delete carries two different ids */
	bool delete_answers_other_id;   /* ... or names another object */
	bool drop_after_put_data;       /* close both channels after receiving an object */
	bool lose_object_before_session; int lose_in_session; /* remove the last object when that session starts */

	/* what the device saw, over all sessions */
	size_t sessions, acks, confirms, put_dones, deletes, puts_new, puts_update, gets, forbidden;
	uint32_t acked_ids[32];
	uint32_t confirmed_id;
	uint8_t last_cmd[64];
	size_t last_cmd_len;
	uint8_t last_put_raw[0x4000];   /* raw data-channel bytes of the last object */
	size_t last_put_raw_len;
	uint16_t last_put_stuff[8];
	size_t last_put_chunks;

	/* mid-session actions: each byte written to ctl[1] runs on_ctl on the device's thread */
	bool renotify_on_get;           /* once: announce the first requested object again while it is being fetched */
	bool notify_on_ack;             /* every acknowledgement raises a "changed" notice */
	bool have_ctl;
	int ctl[2];
	void (*on_ctl)(void *fwd, char what);

	int cmd_fd, data_fd;
	pthread_t thread;
} fwd_t;

static inline fwd_object_t *fwd_find(fwd_t *d, uint32_t id)
{
	for (size_t i = 0; i < d->count; i++)
		if (d->objects[i].id == id)
			return &d->objects[i];
	return NULL;
}

static inline void fwd_remove(fwd_t *d, uint32_t id)
{
	for (size_t i = 0; i < d->count; i++)
		if (d->objects[i].id == id) {
			free(d->objects[i].data);
			memmove(&d->objects[i], &d->objects[i + 1], (d->count - i - 1) * sizeof(d->objects[0]));
			d->count--;
			return;
		}
}

static inline fwd_object_t *fwd_add(fwd_t *d, uint32_t id, const void *data, size_t len, bool changed)
{
	assert(d->count < FWD_MAX_OBJECTS);
	fwd_object_t *o = &d->objects[d->count++];
	o->id = id;
	o->changed = changed;
	o->len = len;
	o->data = malloc(len ? len : 1);
	memcpy(o->data, data, len);
	return o;
}

static inline void fwd_free(fwd_t *d)
{
	for (size_t i = 0; i < d->count; i++)
		free(d->objects[i].data);
	d->count = 0;
}

static inline void fwd_send_negotiation(fwd_t *d, uint32_t type, uint32_t id1, uint32_t id2, uint32_t flags)
{
	uint8_t p[16];
	rra_put_u32(p, type);
	rra_put_u32(p + 4, id1);
	rra_put_u32(p + 8, id2);
	rra_put_u32(p + 12, flags);
	fd_send_cmd(d->cmd_fd, RRA_CMD_NEGOTIATION, p, sizeof(p), false);
}

static inline void fwd_send_error(fwd_t *d, uint32_t type, uint32_t id, uint32_t hr)
{
	uint8_t p[16];
	rra_put_u32(p, type);
	rra_put_u32(p + 4, id);
	rra_put_u32(p + 8, hr);
	rra_put_u32(p + 12, 0);
	fd_send_cmd(d->cmd_fd, RRA_CMD_ERROR, p, sizeof(p), false);
}

static inline void fwd_send_inventory(fwd_t *d)
{
	fd_send_partners(d->cmd_fd, 1, d->no_partner ? 0 : 0x7a04054c, 0);
	if (d->count == 0 && d->no_id_list_when_empty)
		return;
	/* one id list, unchanged ids first, then the changed ones (as observed on
	 * hardware: a single 0x06000000 message per type) */
	uint32_t ids[FWD_MAX_OBJECTS];
	size_t n = 0, changed = 0;
	for (size_t i = 0; i < d->count; i++)
		if (!d->objects[i].changed)
			ids[n++] = d->objects[i].id;
	for (size_t i = 0; i < d->count; i++)
		if (d->objects[i].changed) {
			ids[n++] = d->objects[i].id;
			changed++;
		}
	fd_send_notify_ids(d->cmd_fd, RRA_NOTIFY_IDS_6, FWD_FILE_TYPE, (uint32_t)changed, ids, n, false);
}

/* An object arrived on the data channel: header, then chunks until the last-chunk bit. */
static inline bool fwd_receive_object(fwd_t *d)
{
	uint8_t hdr[12];
	if (!fd_read_all(d->data_fd, hdr, sizeof(hdr)))
		return false;
	uint32_t id = rra_get_u32(hdr), type = rra_get_u32(hdr + 4), flags = rra_get_u32(hdr + 8);
	static _Thread_local uint8_t body[1 << 20];
	size_t total = 0;
	d->last_put_raw_len = 0;
	d->last_put_chunks = 0;
	memcpy(d->last_put_raw, hdr, sizeof(hdr));
	d->last_put_raw_len = sizeof(hdr);
	for (;;) {
		uint8_t ch[4];
		if (!fd_read_all(d->data_fd, ch, 4))
			return false;
		uint16_t size = rra_get_u16(ch), stuff = rra_get_u16(ch + 2);
		size_t aligned = ((size_t)size + 3) & ~(size_t)3;
		assert(total + aligned <= sizeof(body));
		if (!fd_read_all(d->data_fd, body + total, aligned))
			return false;
		if (d->last_put_raw_len + 4 + aligned <= sizeof(d->last_put_raw)) {
			memcpy(d->last_put_raw + d->last_put_raw_len, ch, 4);
			memcpy(d->last_put_raw + d->last_put_raw_len + 4, body + total, aligned);
			d->last_put_raw_len += 4 + aligned;
		}
		if (d->last_put_chunks < 8)
			d->last_put_stuff[d->last_put_chunks] = stuff;
		d->last_put_chunks++;
		total += size;
		if (stuff & RRA_CHUNK_FLAG_LAST)
			break;
	}
	if (d->drop_after_put_data)
		return false;
	if (type != FWD_FILE_TYPE || d->error_on_put) {
		fwd_send_error(d, type, id, 0x80004005u);
		return true;
	}
	if (d->corrupt_stored_data && total)
		body[total - 1] ^= 0x55;
	if (d->rewrites_attributes && total >= 4)
		rra_put_u32(body, 0x21);
	if (d->appends_property && total >= 8 && total + 6 <= sizeof(body)) {
		rra_put_u32(body, rra_get_u32(body) + 1);
		static const uint8_t extra[6] = { 0x02, 0x00, 0x77, 0x77, 0x01, 0x00 }; /* propid 0x77770002 (I2) = 1 */
		memcpy(body + total, extra, 6);
		total += 6;
	}
	uint32_t answer_flags = d->odd_flags ? 0x12340000u : flags;
	if (flags == RRA_OBJECT_FLAG_NEW && id == 0) {
		d->puts_new++;
		uint32_t new_id = d->next_id++;
		if (d->answer_existing_id_on_new && d->count)
			new_id = d->objects[0].id;
		else
			fwd_add(d, new_id, body, total, !d->put_reports_unchanged);
		if (d->notify_during_put)
			fd_send_notify_ids(d->cmd_fd, RRA_NOTIFY_UPDATE, FWD_FILE_TYPE, 1, &new_id, 1, false);
		fwd_send_negotiation(d, type, d->wrong_old_id_on_put ? 0x999 : 0, new_id, answer_flags);
	} else if (flags == RRA_OBJECT_FLAG_UPDATE && fwd_find(d, id)) {
		d->puts_update++;
		uint32_t new_id = id;
		if (d->renumber_on_update) {
			new_id = d->next_id++;
			fwd_remove(d, id);
			fwd_add(d, new_id, body, total, !d->put_reports_unchanged);
		} else {
			fwd_object_t *o = fwd_find(d, id);
			free(o->data);
			o->data = malloc(total ? total : 1);
			memcpy(o->data, body, total);
			o->len = total;
			o->changed = !d->put_reports_unchanged;
		}
		fwd_send_negotiation(d, type, id, new_id, answer_flags);
	} else {
		fwd_send_error(d, type, id, 0x80070002u);
	}
	return true;
}

static inline bool fwd_handle_command(fwd_t *d)
{
	static _Thread_local uint8_t payload[0x10000];
	uint8_t hdr[4];
	if (!fd_read_all(d->cmd_fd, hdr, 4))
		return false;
	uint16_t command = rra_get_u16(hdr), size = rra_get_u16(hdr + 2);
	if (size && !fd_read_all(d->cmd_fd, payload, size))
		return false;
	if (4 + (size_t)size <= sizeof(d->last_cmd)) {
		memcpy(d->last_cmd, hdr, 4);
		memcpy(d->last_cmd + 4, payload, size);
		d->last_cmd_len = 4 + (size_t)size;
	}

	if (command == RRA_CMD_SYNCMGR && size == 4 && rra_get_u32(payload) == RRA_SYNCMGR_SUB_TYPES) {
		size_t bytes = 0;
		for (size_t i = 0; i < d->count; i++)
			bytes += d->objects[i].len;
		fd_type_t types[4] = {
			{ "MicrosoftTable", "MicrosoftTable", 0x2710, 0, 0 },
			{ "File", "File", FWD_FILE_TYPE, (uint32_t)d->count, (uint32_t)bytes },
			{ "Contact", "Contact", 0x2715, 3, 1460 },
			{ "Appointment", "Appointment", 0x2716, 2, 1000 },
		};
		if (d->store_type_name) {
			/* the object store answers to another name; the placeholder row of that name steps aside */
			for (int k = 2; k < 4; k++)
				if (strcmp(types[k].name1, d->store_type_name) == 0)
					types[k].name1 = types[k].name2 = "Unused";
			types[1].name1 = types[1].name2 = d->store_type_name;
		}
		static _Thread_local uint8_t reply[RRA_TYPES_REPLY_HEADER_SIZE + 4 * RRA_TYPE_RECORD_SIZE];
		size_t len = fd_build_types_reply(types, 4, reply, sizeof(reply));
		fd_send_cmd(d->cmd_fd, RRA_CMD_REPLY, reply, len, false);
	} else if (command == RRA_CMD_SYNCMGR && size == 4 && rra_get_u32(payload) == RRA_SYNCMGR_SUB_PUT_DONE) {
		d->put_dones++;
		uint8_t reply[48] = { 0 };
		rra_put_u32(reply, RRA_CMD_SYNCMGR);
		for (int i = 0; i < 11; i++)
			rra_put_u32(reply + 4 + 4 * i, 0xC0 + (uint32_t)i); /* 11 unknown words: arbitrary markers */
		fd_send_cmd(d->cmd_fd, RRA_CMD_REPLY, reply, sizeof(reply), false);
	} else if (command == RRA_CMD_EVENTS && size >= 32 && rra_get_u32(payload + 8) == RRA_EVENTS_SUB_IGNORE) {
		uint8_t reply[16] = { 0 };
		rra_put_u32(reply, RRA_CMD_EVENTS);
		fd_send_cmd(d->cmd_fd, RRA_CMD_REPLY, reply, sizeof(reply), false);
		fwd_send_inventory(d);
	} else if (command == RRA_CMD_GET_OBJECTS && size >= 16) {
		uint32_t type = rra_get_u32(payload + 4), count = rra_get_u32(payload + 8);
		d->gets++;
		for (uint32_t i = 0; i < count; i++) {
			uint32_t id = rra_get_u32(payload + 12 + 4 * (size_t)i);
			fwd_object_t *o = fwd_find(d, id);
			if (d->renotify_on_get) {
				d->renotify_on_get = false;
				fd_send_notify_ids(d->cmd_fd, RRA_NOTIFY_UPDATE, FWD_FILE_TYPE, 1, &id, 1, false);
			}
			if (!o || type != FWD_FILE_TYPE)
				fwd_send_error(d, type, id, 0x80070002u);
			else
				fd_send_object(d->data_fd, id, type, 0, o->data, o->len, 0x1000, false);
		}
		fd_send_stop(d->data_fd);
	} else if (command == RRA_CMD_NEGOTIATION && size == 16 && rra_get_u32(payload + 4) == rra_get_u32(payload + 8) &&
		rra_get_u32(payload + 12) == 0) {
		uint32_t id = rra_get_u32(payload + 4);
		if (d->acks < 32)
			d->acked_ids[d->acks] = id;
		d->acks++;
		fwd_object_t *o = fwd_find(d, id);
		if (d->error_on_ack || !o)
			fwd_send_error(d, rra_get_u32(payload), id, 0x80004005u);
		else if (!d->ack_ignored)
			o->changed = false;
		if (d->notify_on_ack && o)
			fd_send_notify_ids(d->cmd_fd, RRA_NOTIFY_UPDATE, FWD_FILE_TYPE, 1, &id, 1, false);
		/* librra expects no answer to an acknowledgement */
	} else if (command == RRA_CMD_NEGOTIATION && size == 16 && rra_get_u32(payload + 4) == rra_get_u32(payload + 8) &&
		rra_get_u32(payload + 12) == RRA_NEG_FLAG_CONFIRM_ID) {
		d->confirms++;
		d->confirmed_id = rra_get_u32(payload + 4);
	} else if (command == RRA_CMD_OBJECT && size == 16 && rra_get_u32(payload) == 0 &&
		rra_get_u32(payload + 12) == RRA_DELETE_INDEX) {
		uint32_t type = rra_get_u32(payload + 4), id = rra_get_u32(payload + 8);
		d->deletes++;
		if (d->error_on_delete || !fwd_find(d, id)) {
			fwd_send_error(d, type, id, 0x80070002u);
		} else {
			if (!d->delete_keeps_object)
				fwd_remove(d, id);
			fwd_send_negotiation(d, type, d->delete_answers_other_id ? id + 1 : id,
				(d->delete_answers_two_ids || d->delete_answers_other_id) ? id + 1 : id,
				d->odd_flags ? 0x7 : (RRA_DELETE_INDEX | RRA_DELETE_REPLY_FLAG));
		}
	} else {
		d->forbidden++;
	}
	return true;
}

static inline void *fwd_thread(void *arg)
{
	fwd_t *d = arg;
	for (;;) {
		struct pollfd p[3] = { { .fd = d->cmd_fd, .events = POLLIN }, { .fd = d->data_fd, .events = POLLIN },
			{ .fd = d->have_ctl ? d->ctl[0] : -1, .events = POLLIN } };
		if (poll(p, 3, -1) <= 0)
			break;
		if (p[2].revents & POLLIN) {
			char what;
			if (read(d->ctl[0], &what, 1) != 1 || what == 'X')
				break; /* X: the link drops */
			d->on_ctl(d, what);
			continue;
		}
		if (p[0].revents & (POLLIN | POLLHUP | POLLERR)) {
			if (!fwd_handle_command(d))
				break;
			continue;
		}
		if (p[1].revents & (POLLIN | POLLHUP | POLLERR))
			if (!fwd_receive_object(d))
				break;
	}
	close(d->cmd_fd);
	close(d->data_fd);
	return NULL;
}

/* Starts serving one session on the given (device-side) descriptors. */
static inline void fwd_start(fwd_t *d, int cmd_fd, int data_fd)
{
	d->sessions++;
	if (d->lose_object_before_session && (int)d->sessions == d->lose_in_session && d->count)
		fwd_remove(d, d->objects[d->count - 1].id);
	d->cmd_fd = cmd_fd;
	d->data_fd = data_fd;
	assert(pthread_create(&d->thread, NULL, fwd_thread, d) == 0);
}

static inline void fwd_join(fwd_t *d)
{
	pthread_join(d->thread, NULL);
}

#endif /* SYNCD_RRA_FAKE_WRITE_DEVICE_H */
