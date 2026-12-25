/* SPDX-License-Identifier: MIT */
/* The three device-mutating operations and the one-object read-back, against
 * the stateful fake device (fake_write_device.h: its answers are what librra
 * expects, not hardware captures). */
#include "fake_write_device.h"

#include "../replication/rra_write.h"

typedef struct {
	fwd_t dev;
	rra_session_t *s;
	rra_inventory_t inv;
} rig_t;

static const rra_write_policy_t ALL = { true, true, true };

static void rig_open(rig_t *r, const rra_write_policy_t *policy)
{
	int c[2], d[2];
	assert(socketpair(AF_UNIX, SOCK_STREAM, 0, c) == 0 && socketpair(AF_UNIX, SOCK_STREAM, 0, d) == 0);
	assert(rra_session_create(c[0], d[0], NULL, &r->s) == RRA_OK);
	r->s->io_timeout_ms = 1500;
	rra_session_set_write_policy(r->s, policy);
	rra_inventory_init(&r->inv, 0);
	fwd_start(&r->dev, c[1], d[1]);
}

static void rig_close(rig_t *r)
{
	rra_session_close(r->s);
	fwd_join(&r->dev);
	rra_inventory_free(&r->inv);
}

static void rig_init(rig_t *r)
{
	memset(r, 0, sizeof(*r));
	r->dev.next_id = 0x0f002000;
	fwd_add(&r->dev, 0x01001d3c, "first object", 12, true);
	fwd_add(&r->dev, 0x0f001d76, "second", 6, true);
}

/* lets the device thread process what was sent (acks have no reply to wait for) */
static void sync_with_device(rig_t *r)
{
	uint8_t *p = NULL;
	size_t n = 0;
	assert(rra_write_fetch_object(r->s, &r->inv, FWD_FILE_TYPE, 0x01001d3c, &p, &n, NULL, NULL) == RRA_OK);
	free(p);
}

static void test_read_only_session_sends_nothing(void)
{
	static rig_t r;
	rig_init(&r);
	rig_open(&r, NULL);
	rra_put_result_t put;
	rra_delete_result_t del;
	assert(rra_write_mark_unchanged(r.s, FWD_FILE_TYPE, 0x01001d3c) == RRA_ERR_READ_ONLY);
	assert(rra_write_put_object(r.s, &r.inv, FWD_FILE_TYPE, 0, RRA_OBJECT_FLAG_NEW, (const uint8_t *)"x", 1, &put) ==
		RRA_ERR_READ_ONLY);
	assert(!put.data_sent && put.detail[0]);
	assert(rra_write_put_object(r.s, &r.inv, FWD_FILE_TYPE, 0x01001d3c, RRA_OBJECT_FLAG_UPDATE, (const uint8_t *)"x", 1, &put) ==
		RRA_ERR_READ_ONLY);
	assert(rra_write_delete_object(r.s, &r.inv, FWD_FILE_TYPE, 0x01001d3c, &del) == RRA_ERR_READ_ONLY && !del.sent);
	assert(r.s->counters.refused_by_gate == 4 && r.s->counters.data_bytes_sent == 0);
	/* the read-back helper still works: it is a read */
	sync_with_device(&r);
	rig_close(&r);
	assert(r.dev.acks == 0 && r.dev.puts_new == 0 && r.dev.puts_update == 0 && r.dev.deletes == 0 && r.dev.forbidden == 0);
	assert(r.dev.count == 2 && r.dev.objects[0].changed && r.dev.objects[1].changed);
	fwd_free(&r.dev);
	printf("ok: with the default (read-only) policy every write operation is refused and the device sees nothing\n");
}

static void test_ack(void)
{
	static rig_t r;
	rig_init(&r);
	rra_write_policy_t ack_only = { .allow_ack = true };
	rig_open(&r, &ack_only);
	assert(rra_write_mark_unchanged(r.s, FWD_FILE_TYPE, 0x0f001d76) == RRA_OK);
	assert(rra_write_mark_unchanged(r.s, FWD_FILE_TYPE, 0) == RRA_ERR_ARG);
	sync_with_device(&r);
	assert(r.dev.acks == 1 && r.dev.acked_ids[0] == 0x0f001d76);
	assert(!fwd_find(&r.dev, 0x0f001d76)->changed && fwd_find(&r.dev, 0x01001d3c)->changed);
	assert(r.s->counters.acks_sent == 1 && r.s->counters.data_bytes_sent == 0);
	/* ack-only policy: puts and deletes stay refused */
	rra_put_result_t put;
	assert(rra_write_put_object(r.s, &r.inv, FWD_FILE_TYPE, 0, RRA_OBJECT_FLAG_NEW, (const uint8_t *)"x", 1, &put) ==
		RRA_ERR_READ_ONLY);
	assert(rra_write_delete_object(r.s, &r.inv, FWD_FILE_TYPE, 0x01001d3c, NULL) == RRA_ERR_READ_ONLY);

	/* a device that objects: the 0x6E shows up in the inventory during the settle pump */
	r.dev.error_on_ack = true;
	assert(rra_write_mark_unchanged(r.s, FWD_FILE_TYPE, 0x01001d3c) == RRA_OK);
	assert(rra_pump_events(r.s, &r.inv, 200, 2000, NULL) == RRA_OK);
	assert(r.inv.error_messages == 1 && r.inv.last_error.object_id == 0x01001d3c && r.inv.last_error.hresult == 0x80004005u);
	rig_close(&r);
	assert(r.dev.puts_new == 0 && r.dev.deletes == 0 && r.dev.forbidden == 0);
	fwd_free(&r.dev);
	printf("ok: acknowledge sends librra's 0x65 and returns without waiting; a device 0x6E is visible to the caller\n");
}

static void test_put(void)
{
	static rig_t r;
	rig_init(&r);
	rig_open(&r, &ALL);
	rra_put_result_t put;

	/* new object: id 0 out, device assigns one, host confirms it, 0x6F/6 round trip */
	const uint8_t *body = (const uint8_t *)"brand new object";
	assert(rra_write_put_object(r.s, &r.inv, FWD_FILE_TYPE, 0, RRA_OBJECT_FLAG_NEW, body, 16, &put) == RRA_OK);
	assert(put.data_sent && put.sent_length == 16 && put.negotiation_received && put.new_id == 0x0f002000);
	assert(put.negotiation.type_id == FWD_FILE_TYPE && put.negotiation.old_id == 0 && put.negotiation.flags == 2);
	assert(put.id_changed && put.id_confirm_sent && put.flags_as_expected && !put.device_error);
	assert(put.put_done_sent && put.put_done_replied && put.put_done_reply_size == 48 && put.put_done_reply_words[0] == 0xC0 &&
		put.put_done_reply_words[10] == 0xCA);
	assert(r.dev.puts_new == 1 && r.dev.confirms == 1 && r.dev.confirmed_id == 0x0f002000 && r.dev.put_dones == 1);
	fwd_object_t *o = fwd_find(&r.dev, 0x0f002000);
	assert(o && o->len == 16 && memcmp(o->data, body, 16) == 0);
	assert(r.dev.last_put_chunks == 1 && r.dev.last_put_stuff[0] == 0xffa0 && r.dev.last_put_raw_len == 12 + 4 + 16);
	assert(rra_get_u32(r.dev.last_put_raw) == 0 && rra_get_u32(r.dev.last_put_raw + 8) == RRA_OBJECT_FLAG_NEW);

	/* update in place: same id back, so no id confirmation */
	static uint8_t big[0x1801];
	fd_fill_payload(7, big, sizeof(big));
	assert(rra_write_put_object(r.s, &r.inv, FWD_FILE_TYPE, 0x0f002000, RRA_OBJECT_FLAG_UPDATE, big, sizeof(big), &put) == RRA_OK);
	assert(put.new_id == 0x0f002000 && !put.id_changed && !put.id_confirm_sent && put.negotiation.flags == 0x40);
	assert(r.dev.puts_update == 1 && r.dev.confirms == 1 && r.dev.put_dones == 2);
	o = fwd_find(&r.dev, 0x0f002000);
	assert(o->len == sizeof(big) && memcmp(o->data, big, sizeof(big)) == 0);
	assert(r.dev.last_put_chunks == 2 && r.dev.last_put_stuff[0] == 0x0010 && r.dev.last_put_stuff[1] == (0xffa0 | (3 << 2)));

	/* the device re-numbers on update: the host confirms the new id */
	r.dev.renumber_on_update = true;
	assert(rra_write_put_object(r.s, &r.inv, FWD_FILE_TYPE, 0x0f002000, RRA_OBJECT_FLAG_UPDATE, body, 16, &put) == RRA_OK);
	assert(put.id_changed && put.new_id == 0x0f002001 && put.id_confirm_sent && r.dev.confirmed_id == 0x0f002001 &&
		r.dev.confirms == 2);
	r.dev.renumber_on_update = false;

	/* a notification about the object arrives before the 0x65: folded into the inventory, not an error */
	r.dev.notify_during_put = true;
	assert(rra_write_put_object(r.s, &r.inv, FWD_FILE_TYPE, 0, RRA_OBJECT_FLAG_NEW, body, 16, &put) == RRA_OK);
	const rra_type_inventory_t *ti = rra_inventory_type(&r.inv, FWD_FILE_TYPE);
	assert(ti && ti->update_messages == 1 && put.new_id == 0x0f002002);
	r.dev.notify_during_put = false;

	/* flags librra would only warn about: reported, not fatal */
	r.dev.odd_flags = true;
	assert(rra_write_put_object(r.s, &r.inv, FWD_FILE_TYPE, 0x0f002002, RRA_OBJECT_FLAG_UPDATE, body, 16, &put) == RRA_OK);
	assert(!put.flags_as_expected && put.negotiation.flags == 0x12340000u);
	r.dev.odd_flags = false;

	/* argument errors never reach the wire */
	uint64_t sent = r.s->counters.data_bytes_sent;
	assert(rra_write_put_object(r.s, &r.inv, FWD_FILE_TYPE, 0x0f002002, RRA_OBJECT_FLAG_NEW, body, 16, &put) == RRA_ERR_ARG);
	assert(rra_write_put_object(r.s, &r.inv, FWD_FILE_TYPE, 0, RRA_OBJECT_FLAG_UPDATE, body, 16, &put) == RRA_ERR_ARG);
	assert(rra_write_put_object(r.s, &r.inv, FWD_FILE_TYPE, 0, RRA_OBJECT_FLAG_NEW, body, 0, &put) == RRA_ERR_ARG);
	assert(r.s->counters.data_bytes_sent == sent && !put.data_sent);

	/* device error: reported, 0x6F/6 is NOT sent, and the session stays usable */
	size_t dones = r.dev.put_dones;
	r.dev.error_on_put = true;
	assert(rra_write_put_object(r.s, &r.inv, FWD_FILE_TYPE, 0, RRA_OBJECT_FLAG_NEW, body, 16, &put) == RRA_ERR_DEVICE);
	assert(put.data_sent && put.device_error && put.error.hresult == 0x80004005u && !put.put_done_sent && put.detail[0]);
	r.dev.error_on_put = false;
	sync_with_device(&r);
	assert(r.dev.put_dones == dones);
	/* updating an id the device does not have: its 0x6E, not a hang */
	assert(rra_write_put_object(r.s, &r.inv, FWD_FILE_TYPE, 0x0badbad0, RRA_OBJECT_FLAG_UPDATE, body, 16, &put) == RRA_ERR_DEVICE);

	/* the device answers about a different id: protocol error, nothing further sent */
	r.dev.wrong_old_id_on_put = true;
	assert(rra_write_put_object(r.s, &r.inv, FWD_FILE_TYPE, 0, RRA_OBJECT_FLAG_NEW, body, 16, &put) == RRA_ERR_PROTOCOL);
	assert(put.negotiation_received && !put.id_confirm_sent && !put.put_done_sent);
	sync_with_device(&r);
	assert(r.dev.put_dones == dones && r.dev.forbidden == 0);
	rig_close(&r);
	fwd_free(&r.dev);

	/* the device goes away mid-put */
	rig_init(&r);
	r.dev.drop_after_put_data = true;
	rig_open(&r, &ALL);
	rra_status_t st = rra_write_put_object(r.s, &r.inv, FWD_FILE_TYPE, 0, RRA_OBJECT_FLAG_NEW, body, 16, &put);
	assert((st == RRA_ERR_CLOSED || st == RRA_ERR_IO) && put.data_sent && !put.negotiation_received);
	rig_close(&r);
	fwd_free(&r.dev);

	/* a device that never answers: bounded by the I/O timeout */
	int c[2], d[2];
	assert(socketpair(AF_UNIX, SOCK_STREAM, 0, c) == 0 && socketpair(AF_UNIX, SOCK_STREAM, 0, d) == 0);
	rra_session_t *s = NULL;
	assert(rra_session_create(c[0], d[0], NULL, &s) == RRA_OK);
	s->io_timeout_ms = 150;
	rra_session_set_write_policy(s, &ALL);
	assert(rra_write_put_object(s, NULL, FWD_FILE_TYPE, 0, RRA_OBJECT_FLAG_NEW, body, 16, &put) == RRA_ERR_TIMEOUT);
	assert(put.data_sent && !put.negotiation_received && !put.put_done_sent);
	assert(rra_write_delete_object(s, NULL, FWD_FILE_TYPE, 5, NULL) == RRA_ERR_TIMEOUT);
	rra_session_close(s);
	close(c[1]);
	close(d[1]);
	printf("ok: put follows librra's sequence (object, device 0x65, id confirmation when re-numbered, 0x6F/6 + reply); errors are bounded and reported\n");
}

static void test_delete_and_fetch(void)
{
	static rig_t r;
	rig_init(&r);
	rig_open(&r, &ALL);
	rra_delete_result_t del;
	uint8_t *p = NULL;
	size_t n = 0;
	uint32_t flags = 99;
	rra_error_packet_t err;

	assert(rra_write_fetch_object(r.s, &r.inv, FWD_FILE_TYPE, 0x0f001d76, &p, &n, &flags, NULL) == RRA_OK);
	assert(n == 6 && memcmp(p, "second", 6) == 0 && flags == 0);
	free(p);
	memset(&err, 0, sizeof(err));
	assert(rra_write_fetch_object(r.s, &r.inv, FWD_FILE_TYPE, 0x0000dead, &p, &n, NULL, &err) == RRA_ERR_DEVICE);
	assert(p == NULL && err.object_id == 0x0000dead && err.hresult == 0x80070002u);

	assert(rra_write_delete_object(r.s, &r.inv, FWD_FILE_TYPE, 0x0f001d76, &del) == RRA_OK);
	assert(del.sent && del.reply_received && del.flags_as_expected && del.reply.old_id == 0x0f001d76 &&
		del.reply.new_id == 0x0f001d76 && del.reply.flags == 0x80000001u);
	assert(r.dev.deletes == 1 && !fwd_find(&r.dev, 0x0f001d76) && fwd_find(&r.dev, 0x01001d3c) && r.s->counters.deletes_sent == 1);
	static const uint8_t golden_delete[] = { 0x66, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x12, 0x27, 0x00, 0x00, 0x76, 0x1d,
		0x00, 0x0f, 0x01, 0x00, 0x00, 0x00 };
	assert(r.dev.last_cmd_len == sizeof(golden_delete) && memcmp(r.dev.last_cmd, golden_delete, sizeof(golden_delete)) == 0);

	/* deleting it again: the device's error, reported */
	assert(rra_write_delete_object(r.s, &r.inv, FWD_FILE_TYPE, 0x0f001d76, &del) == RRA_ERR_DEVICE);
	assert(del.sent && del.device_error && !del.reply_received && del.detail[0]);
	assert(rra_write_delete_object(r.s, &r.inv, FWD_FILE_TYPE, 0, &del) == RRA_ERR_ARG && !del.sent);
	assert(rra_write_delete_object(r.s, &r.inv, FWD_FILE_TYPE, 0xffffffffu, &del) == RRA_ERR_ARG);

	fwd_add(&r.dev, 0x0f003000, "a", 1, false);
	fwd_add(&r.dev, 0x0f003001, "b", 1, false);
	fwd_add(&r.dev, 0x0f003002, "c", 1, false);
	r.dev.odd_flags = true;
	assert(rra_write_delete_object(r.s, &r.inv, FWD_FILE_TYPE, 0x0f003000, &del) == RRA_OK && !del.flags_as_expected);
	r.dev.odd_flags = false;
	r.dev.delete_answers_two_ids = true;
	assert(rra_write_delete_object(r.s, &r.inv, FWD_FILE_TYPE, 0x0f003001, &del) == RRA_ERR_PROTOCOL);
	r.dev.delete_answers_two_ids = false;
	r.dev.delete_answers_other_id = true;
	assert(rra_write_delete_object(r.s, &r.inv, FWD_FILE_TYPE, 0x0f003002, &del) == RRA_ERR_VERIFY && del.reply_received);
	rig_close(&r);
	assert(r.dev.forbidden == 0);
	fwd_free(&r.dev);
	printf("ok: delete sends librra's 0x66 and checks the device's 0x65; one-object read-back works and reports a missing object\n");
}

int main(void)
{
	test_read_only_session_sends_nothing();
	test_ack();
	test_put();
	test_delete_and_fetch();
	return 0;
}
