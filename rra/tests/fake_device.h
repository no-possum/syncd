/* SPDX-License-Identifier: MIT */
/*
 * fake_device.h — a scripted stand-in for the device end of an RRA session,
 * shared by the rra tests. Header-only (static functions), test code only.
 *
 * WHERE THE BYTES COME FROM. Nothing here is a hardware capture: none exists
 * yet. The device-to-host shapes are the ones librra-0.14 PARSES
 * (rrac.c rrac_recv_reply_6f_c1 / rrac_recv_reply_70 / sync_command_notify_* /
 * rrac_recv_data), and the object framing the fake device emits is a
 * byte-for-byte port of librra's own sender (rrac_send_data), which was
 * cross-checked against the original code compiled verbatim (see the golden
 * arrays in test_rra_wire.c). Type ids, object ids and payloads are arbitrary
 * test values and are not claimed to resemble a real Jornada's.
 */
#ifndef SYNCD_RRA_FAKE_DEVICE_H
#define SYNCD_RRA_FAKE_DEVICE_H

#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "../protocol/rra_notify.h"
#include "../protocol/rra_types.h"
#include "../wire/rra_data.h"

#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define FD_MAX_TYPES 8
#define FD_MAX_OBJECTS 512
#define FD_LOG_MAX 64

static inline void fd_sleep_ms(int ms)
{
	struct timespec ts = { .tv_sec = ms / 1000, .tv_nsec = (long)(ms % 1000) * 1000000L };
	nanosleep(&ts, NULL);
}

static inline bool fd_write_all(int fd, const void *data, size_t len)
{
	const uint8_t *p = data;
	while (len) {
		ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
		if (n <= 0)
			return false;
		p += n;
		len -= (size_t)n;
	}
	return true;
}

/* One byte at a time with pauses: forces partial reads on the host. */
static inline bool fd_write_dribble(int fd, const void *data, size_t len)
{
	const uint8_t *p = data;
	for (size_t i = 0; i < len; i++) {
		if (!fd_write_all(fd, p + i, 1))
			return false;
		if (i % 3 == 0)
			fd_sleep_ms(1);
	}
	return true;
}

static inline bool fd_read_all(int fd, void *out, size_t len)
{
	uint8_t *p = out;
	while (len) {
		ssize_t n = recv(fd, p, len, 0);
		if (n <= 0)
			return false;
		p += n;
		len -= (size_t)n;
	}
	return true;
}

static inline bool fd_send_cmd(int fd, uint16_t command, const uint8_t *payload, size_t len, bool dribble)
{
	uint8_t *m = malloc(4 + len);
	rra_put_u16(m, command);
	rra_put_u16(m + 2, (uint16_t)len);
	if (len)
		memcpy(m + 4, payload, len);
	bool ok = dribble ? fd_write_dribble(fd, m, 4 + len) : fd_write_all(fd, m, 4 + len);
	free(m);
	return ok;
}

typedef struct {
	const char *name1, *name2;
	uint32_t id, count, total_size;
} fd_type_t;

/* The 0x6C reply to 0x6F/0x7C1 as librra's rrac_recv_reply_6f_c1 reads it. */
static inline size_t fd_build_types_reply(const fd_type_t *types, size_t n, uint8_t *out, size_t out_size)
{
	size_t len = RRA_TYPES_REPLY_HEADER_SIZE + n * RRA_TYPE_RECORD_SIZE;
	assert(len <= out_size);
	memset(out, 0, len);
	rra_put_u32(out, RRA_CMD_SYNCMGR);
	for (int i = 0; i < 7; i++)
		rra_put_u32(out + 4 + 4 * i, 0xA0 + (uint32_t)i); /* the 7 unknown words: arbitrary markers */
	rra_put_u32(out + 32, (uint32_t)n);
	for (size_t i = 0; i < n; i++) {
		uint8_t *r = out + RRA_TYPES_REPLY_HEADER_SIZE + i * RRA_TYPE_RECORD_SIZE;
		rra_put_u32(r, 0x51 + (uint32_t)i);
		for (size_t k = 0; types[i].name1[k] && k < RRA_TYPE_NAME1_UNITS - 1; k++)
			rra_put_u16(r + 4 + 2 * k, (uint8_t)types[i].name1[k]);
		for (size_t k = 0; types[i].name2[k] && k < RRA_TYPE_NAME2_UNITS - 1; k++)
			rra_put_u16(r + 204 + 2 * k, (uint8_t)types[i].name2[k]);
		rra_put_u32(r + 364, types[i].id);
		rra_put_u32(r + 368, types[i].count);
		rra_put_u32(r + 372, types[i].total_size);
		rra_put_u32(r + 376, 0x12345678);
		rra_put_u32(r + 380, 0x01c00000);
	}
	return len;
}

/* 0x69 id notification: `ids` = leading (unchanged or deleted) ids then changed ids. */
static inline bool fd_send_notify_ids(int fd, uint32_t code, uint32_t type_id, uint32_t changed, const uint32_t *ids,
	size_t total, bool dribble)
{
	size_t len = 16 + 4 * total;
	uint8_t *p = calloc(1, len);
	rra_put_u32(p, code);
	rra_put_u32(p + 4, type_id);
	rra_put_u32(p + 8, changed);
	rra_put_u32(p + 12, (uint32_t)(4 * total));
	for (size_t i = 0; i < total; i++)
		rra_put_u32(p + 16 + 4 * i, ids[i]);
	bool ok = fd_send_cmd(fd, RRA_CMD_NOTIFY, p, len, dribble);
	free(p);
	return ok;
}

static inline bool fd_send_partners(int fd, uint32_t current, uint32_t id1, uint32_t id2)
{
	uint8_t p[28] = { 0 };
	rra_put_u32(p, RRA_NOTIFY_PARTNERS);
	rra_put_u32(p + 16, current);
	rra_put_u32(p + 20, id1);
	rra_put_u32(p + 24, id2);
	return fd_send_cmd(fd, RRA_CMD_NOTIFY, p, sizeof(p), false);
}

static inline bool fd_send_data_header(int fd, uint32_t object_id, uint32_t type_id, uint32_t flags)
{
	uint8_t h[12];
	rra_put_u32(h, object_id);
	rra_put_u32(h + 4, type_id);
	rra_put_u32(h + 8, flags);
	return fd_write_all(fd, h, sizeof(h));
}

/* Port of librra rrac_send_data(): header, then chunks of at most `chunk_max`
 * (librra: 0x1000); non-final chunks carry stuff 0x0010, 0x0020, ...; the final
 * one 0xFFA0 | pad << 2; data is zero-padded to 4 bytes. */
static inline bool fd_send_object(int fd, uint32_t object_id, uint32_t type_id, uint32_t flags, const uint8_t *data,
	size_t size, size_t chunk_max, bool dribble)
{
	if (!fd_send_data_header(fd, object_id, type_id, flags))
		return false;
	size_t off = 0, left = size;
	uint16_t block = 0x0010;
	while (left) {
		size_t chunk = left < chunk_max ? left : chunk_max;
		size_t aligned = (chunk + 3) & ~(size_t)3;
		left -= chunk;
		uint16_t stuff = left ? block : (uint16_t)(0xffa0 | ((aligned - chunk) << 2));
		uint8_t frame[4 + 0x10000 + 4];
		rra_put_u16(frame, (uint16_t)chunk);
		rra_put_u16(frame + 2, stuff);
		memcpy(frame + 4, data + off, chunk);
		memset(frame + 4 + chunk, 0, aligned - chunk);
		if (!(dribble ? fd_write_dribble(fd, frame, 4 + aligned) : fd_write_all(fd, frame, 4 + aligned)))
			return false;
		off += chunk;
		block = (uint16_t)(block + 0x0010);
	}
	return true;
}

static inline bool fd_send_stop(int fd)
{
	return fd_send_data_header(fd, RRA_OBJECT_ID_STOP, 0, 0);
}

/* Deterministic payload for an object id: `size` bytes. */
static inline void fd_fill_payload(uint32_t object_id, uint8_t *out, size_t size)
{
	for (size_t i = 0; i < size; i++)
		out[i] = (uint8_t)((object_id * 31u + i * 7u + (i >> 8)) & 0xff);
}

/* ---------------- the scripted device ---------------- */

typedef struct {
	uint32_t id;
	size_t size;
	uint32_t flags;
} fd_object_t;

typedef enum {
	FD_NORMAL = 0,
	FD_DEVICE_ERROR,   /* answer this object with a 0x6E on the command channel, send no data */
	FD_SKIP,           /* silently leave this object out */
	FD_WRONG_TYPE,     /* send it with a different type id */
	FD_TRUNCATE,       /* close the data channel in the middle of this object */
	FD_SEND_TWICE,     /* send it two times */
} fd_misbehaviour_t;

typedef struct {
	int cmd_fd, data_fd;

	fd_type_t types[FD_MAX_TYPES];
	size_t type_count;

	uint32_t objects_type;               /* the type the objects below belong to */
	fd_object_t objects[FD_MAX_OBJECTS];
	size_t object_count;
	size_t changed_count;                /* the LAST changed_count objects are reported "changed" */

	/* knobs */
	bool dribble;                        /* send everything a byte at a time */
	bool send_partners;
	bool split_inventory;                /* unchanged ids in a 0x04 message, changed ids in a 0x06 one */
	bool no_inventory;                   /* never send an id list */
	bool notify_before_reply;            /* send a 0x69 BEFORE the 0x6C reply to 0x70 */
	bool send_negotiation;               /* send a 0x65 during retrieval */
	bool send_extra_object;              /* append an object nobody asked for */
	bool no_stop;                        /* never send the STOP marker */
	bool bad_types_reply;                /* answer 0x6F with a reply to the wrong command */
	bool error_on_discover;              /* answer 0x6F with a 0x6E */
	uint32_t deleted_ids[8];             /* reported via a 0x00000000 update notification */
	size_t deleted_count;
	size_t chunk_max;                    /* 0 = 0x1000 */
	uint32_t misbehave_id;
	fd_misbehaviour_t misbehave;

	/* what the device saw */
	uint16_t seen_cmd[FD_LOG_MAX];
	uint32_t seen_sub[FD_LOG_MAX];
	size_t seen_count;
	size_t forbidden;                    /* commands outside the read-only allow-list */
	size_t data_bytes_from_host;         /* anything at all on the data channel */
	uint32_t ignored[FD_MAX_TYPES * 4];
	size_t ignored_count;
	size_t get_requests;
	size_t ids_requested;
	uint8_t last_message[512];
	size_t last_message_len;

	pthread_t thread;
} fake_device_t;

static inline const fd_object_t *fd_find_object(const fake_device_t *d, uint32_t id)
{
	for (size_t i = 0; i < d->object_count; i++)
		if (d->objects[i].id == id)
			return &d->objects[i];
	return NULL;
}

static inline void fd_send_inventory(fake_device_t *d)
{
	uint32_t ids[FD_MAX_OBJECTS];
	size_t unchanged = d->object_count - d->changed_count;
	for (size_t i = 0; i < d->object_count; i++)
		ids[i] = d->objects[i].id;
	if (d->send_partners)
		fd_send_partners(d->cmd_fd, 1, 0x11223344, 0);
	if (d->no_inventory)
		return;
	if (d->split_inventory) {
		fd_send_notify_ids(d->cmd_fd, RRA_NOTIFY_IDS_4, d->objects_type, 0, ids, unchanged, d->dribble);
		fd_send_notify_ids(d->cmd_fd, RRA_NOTIFY_IDS_6, d->objects_type, (uint32_t)d->changed_count, ids + unchanged,
			d->changed_count, d->dribble);
	} else {
		fd_send_notify_ids(d->cmd_fd, RRA_NOTIFY_IDS_4, d->objects_type, (uint32_t)d->changed_count, ids,
			d->object_count, d->dribble);
	}
	if (d->deleted_count)
		fd_send_notify_ids(d->cmd_fd, RRA_NOTIFY_UPDATE, d->objects_type, 0, d->deleted_ids, d->deleted_count, false);
}

static inline bool fd_serve_get(fake_device_t *d, const uint8_t *payload, size_t size)
{
	uint32_t type_id = rra_get_u32(payload + 4);
	uint32_t count = rra_get_u32(payload + 8);
	assert(size == 12 + 4 * (size_t)count);
	d->get_requests++;
	d->ids_requested += count;
	size_t chunk_max = d->chunk_max ? d->chunk_max : 0x1000;
	static uint8_t buf[1 << 20];

	if (d->send_negotiation) {
		uint8_t neg[16];
		rra_put_u32(neg, type_id);
		rra_put_u32(neg + 4, 0x100);
		rra_put_u32(neg + 8, 0x200);
		rra_put_u32(neg + 12, 0);
		fd_send_cmd(d->cmd_fd, RRA_CMD_NEGOTIATION, neg, sizeof(neg), false);
	}
	for (uint32_t i = 0; i < count; i++) {
		uint32_t id = rra_get_u32(payload + 12 + 4 * (size_t)i);
		const fd_object_t *o = fd_find_object(d, id);
		assert(o && o->size <= sizeof(buf));
		fd_fill_payload(id, buf, o->size);
		fd_misbehaviour_t mode = (id == d->misbehave_id) ? d->misbehave : FD_NORMAL;
		if (mode == FD_SKIP)
			continue;
		if (mode == FD_DEVICE_ERROR) {
			uint8_t err[16];
			rra_put_u32(err, type_id);
			rra_put_u32(err + 4, id);
			rra_put_u32(err + 8, 0x80004005u);
			rra_put_u32(err + 12, 0);
			fd_send_cmd(d->cmd_fd, RRA_CMD_ERROR, err, sizeof(err), false);
			continue;
		}
		if (mode == FD_TRUNCATE) {
			uint8_t part[12 + 4 + 2];
			rra_put_u32(part, id);
			rra_put_u32(part + 4, type_id);
			rra_put_u32(part + 8, 0);
			rra_put_u16(part + 12, 100);
			rra_put_u16(part + 14, 0xffa0);
			part[16] = 1;
			part[17] = 2;
			fd_write_all(d->data_fd, part, sizeof(part));
			shutdown(d->data_fd, SHUT_WR);
			return false;
		}
		if (!fd_send_object(d->data_fd, id, mode == FD_WRONG_TYPE ? type_id + 1 : type_id, o->flags, buf, o->size,
				chunk_max, d->dribble))
			return false;
		if (mode == FD_SEND_TWICE)
			fd_send_object(d->data_fd, id, type_id, o->flags, buf, o->size, chunk_max, false);
	}
	if (d->send_extra_object) {
		uint8_t extra[4] = { 9, 9, 9, 9 };
		fd_send_object(d->data_fd, 0x0badf00d, type_id, 0, extra, sizeof(extra), chunk_max, false);
	}
	if (!d->no_stop)
		fd_send_stop(d->data_fd);
	return true;
}

static inline void *fd_thread(void *arg)
{
	fake_device_t *d = arg;
	static _Thread_local uint8_t payload[0x10000];
	for (;;) {
		uint8_t hdr[4];
		if (!fd_read_all(d->cmd_fd, hdr, 4))
			break;
		uint16_t command = rra_get_u16(hdr), size = rra_get_u16(hdr + 2);
		if (size && !fd_read_all(d->cmd_fd, payload, size))
			break;
		if (d->seen_count < FD_LOG_MAX) {
			d->seen_cmd[d->seen_count] = command;
			d->seen_sub[d->seen_count] = (command == RRA_CMD_SYNCMGR && size >= 4) ? rra_get_u32(payload)
				: (command == RRA_CMD_EVENTS && size >= 12) ? rra_get_u32(payload + 8) : 0;
			d->seen_count++;
		}
		if (4 + (size_t)size <= sizeof(d->last_message)) {
			memcpy(d->last_message, hdr, 4);
			memcpy(d->last_message + 4, payload, size);
			d->last_message_len = 4 + (size_t)size;
		}

		if (command == RRA_CMD_SYNCMGR && size == 4 && rra_get_u32(payload) == RRA_SYNCMGR_SUB_TYPES) {
			static _Thread_local uint8_t reply[RRA_TYPES_REPLY_HEADER_SIZE + FD_MAX_TYPES * RRA_TYPE_RECORD_SIZE];
			if (d->error_on_discover) {
				uint8_t err[16] = { 0 };
				rra_put_u32(err + 8, 0x80070005u);
				fd_send_cmd(d->cmd_fd, RRA_CMD_ERROR, err, sizeof(err), false);
				continue;
			}
			size_t len = fd_build_types_reply(d->types, d->type_count, reply, sizeof(reply));
			if (d->bad_types_reply)
				rra_put_u32(reply, RRA_CMD_EVENTS);
			fd_send_cmd(d->cmd_fd, RRA_CMD_REPLY, reply, len, d->dribble);
		} else if (command == RRA_CMD_EVENTS && size >= 32 && rra_get_u32(payload + 8) == RRA_EVENTS_SUB_IGNORE) {
			uint32_t count = rra_get_u32(payload + 28);
			d->ignored_count = 0;
			for (uint32_t i = 0; i < count && i < FD_MAX_TYPES * 4; i++)
				d->ignored[d->ignored_count++] = rra_get_u32(payload + 32 + 4 * (size_t)i);
			uint8_t reply[16] = { 0 };
			rra_put_u32(reply, RRA_CMD_EVENTS);
			rra_put_u32(reply + 4, 0xB1);
			rra_put_u32(reply + 8, 0xB2);
			rra_put_u32(reply + 12, 0xB3);
			if (d->notify_before_reply) {
				fd_send_inventory(d);
				fd_send_cmd(d->cmd_fd, RRA_CMD_REPLY, reply, sizeof(reply), d->dribble);
			} else {
				fd_send_cmd(d->cmd_fd, RRA_CMD_REPLY, reply, sizeof(reply), d->dribble);
				fd_send_inventory(d);
			}
		} else if (command == RRA_CMD_GET_OBJECTS && size >= 16) {
			if (!fd_serve_get(d, payload, size))
				break;
		} else {
			d->forbidden++;
		}
	}
	/* Drain the data channel: the host must never have written to it. */
	struct timeval tv = { .tv_sec = 0, .tv_usec = 300000 };
	setsockopt(d->data_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	uint8_t junk[256];
	ssize_t n;
	while ((n = recv(d->data_fd, junk, sizeof(junk), 0)) > 0)
		d->data_bytes_from_host += (size_t)n;
	close(d->cmd_fd);
	close(d->data_fd);
	return NULL;
}

/* Fills a default device: types Appointment/Contact/File/Task with File = 0x2713. */
static inline void fd_default_types(fake_device_t *d, uint32_t file_count)
{
	static const fd_type_t defaults[] = {
		{ "Appointment", "Appointments", 0x2711, 3, 300 },
		{ "Contact", "Contacts", 0x2712, 5, 500 },
		{ "File", "Files", 0x2713, 0, 0 },
		{ "Task", "Tasks", 0x2714, 1, 100 },
	};
	memcpy(d->types, defaults, sizeof(defaults));
	d->type_count = 4;
	d->types[2].count = file_count;
	d->objects_type = 0x2713;
}

static inline void fd_add_object(fake_device_t *d, uint32_t id, size_t size, uint32_t flags)
{
	assert(d->object_count < FD_MAX_OBJECTS);
	d->objects[d->object_count].id = id;
	d->objects[d->object_count].size = size;
	d->objects[d->object_count].flags = flags;
	d->object_count++;
	d->types[2].count = (uint32_t)d->object_count;
}

static inline void fd_start(fake_device_t *d)
{
	assert(pthread_create(&d->thread, NULL, fd_thread, d) == 0);
}

static inline void fd_join(fake_device_t *d)
{
	pthread_join(d->thread, NULL);
}

/* True when every command the device received is one of the three read commands. */
static inline bool fd_saw_only_read_commands(const fake_device_t *d)
{
	if (d->forbidden || d->data_bytes_from_host)
		return false;
	for (size_t i = 0; i < d->seen_count; i++) {
		bool ok = (d->seen_cmd[i] == RRA_CMD_SYNCMGR && d->seen_sub[i] == RRA_SYNCMGR_SUB_TYPES) ||
			(d->seen_cmd[i] == RRA_CMD_EVENTS && d->seen_sub[i] == RRA_EVENTS_SUB_IGNORE) ||
			d->seen_cmd[i] == RRA_CMD_GET_OBJECTS;
		if (!ok)
			return false;
	}
	return true;
}

#endif /* SYNCD_RRA_FAKE_DEVICE_H */
