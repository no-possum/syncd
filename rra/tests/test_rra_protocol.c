/* SPDX-License-Identifier: MIT */
/* Discovery, subscription and notification handling against scripted replies
 * (socketpair; no ports). See fake_device.h for where the byte shapes come from. */
#include "fake_device.h"

#include "../protocol/rra_protocol.h"
#include "../wire/rra_io.h"

static rra_session_t *make_session(int *peer_cmd, int *peer_data)
{
	int c[2], d[2];
	assert(socketpair(AF_UNIX, SOCK_STREAM, 0, c) == 0);
	assert(socketpair(AF_UNIX, SOCK_STREAM, 0, d) == 0);
	rra_session_t *s = NULL;
	assert(rra_session_create(c[0], d[0], NULL, &s) == RRA_OK);
	s->io_timeout_ms = 400;
	*peer_cmd = c[1];
	*peer_data = d[1];
	return s;
}

static rra_cmd_t make_cmd(uint16_t command, const uint8_t *payload, size_t len)
{
	rra_cmd_t c = { .command = command, .size = (uint16_t)len, .payload = malloc(len ? len : 1) };
	if (len)
		memcpy(c.payload, payload, len);
	return c;
}

static const fd_type_t TYPES[] = {
	{ "Appointment", "Appointments", 0x2711, 3, 300 },
	{ "Contact", "Contacts", 0x2712, 5, 500 },
	{ "File", "Files", 0x2713, 2, 2048 },
	{ "Task", "Tasks", 0x2714, 1, 100 },
};

static void test_types_parse(void)
{
	static uint8_t buf[RRA_TYPES_REPLY_HEADER_SIZE + 5 * RRA_TYPE_RECORD_SIZE + 8];
	size_t len = fd_build_types_reply(TYPES, 4, buf, sizeof(buf));
	assert(len == 36 + 4 * 384);
	rra_limits_t lim;
	rra_limits_default(&lim);
	rra_cmd_t reply = make_cmd(RRA_CMD_REPLY, buf, len);
	rra_type_table_t t;

	assert(rra_types_parse_reply(&reply, &lim, &t) == RRA_OK && t.count == 4 && t.trailing_bytes == 0);
	assert(t.header_unknown[0] == 0xA0 && t.header_unknown[6] == 0xA6);
	assert(strcmp(t.types[2].name1, "File") == 0 && strcmp(t.types[2].name2, "Files") == 0);
	assert(t.types[2].id == 0x2713 && t.types[2].count == 2 && t.types[2].total_size == 2048);
	assert(t.types[2].filetime == 0x01c0000012345678ull && t.types[2].offset_00 == 0x53);

	/* runtime selection by NAME, never by a hardcoded id */
	const rra_type_t *file = rra_type_by_name(&t, RRA_TYPE_NAME_FILE);
	assert(file && file->id == 0x2713);
	assert(rra_type_by_name(&t, "file") == file && rra_type_by_name(&t, "FILES") == file); /* name2, any case */
	assert(rra_type_by_name(&t, "Fil") == NULL && rra_type_by_name(&t, "Inbox") == NULL && rra_type_by_name(&t, NULL) == NULL);
	assert(rra_type_by_id(&t, 0x2714) == &t.types[3] && rra_type_by_id(&t, 0x9999) == NULL);
	rra_type_table_free(&t);

	/* the same device with the types in another order and other ids still resolves File */
	fd_type_t shuffled[2] = { { "File", "Files", 0x00000007, 1, 1 }, { "Contact", "Contacts", 0x00000003, 1, 1 } };
	len = fd_build_types_reply(shuffled, 2, buf, sizeof(buf));
	rra_cmd_free(&reply);
	reply = make_cmd(RRA_CMD_REPLY, buf, len);
	assert(rra_types_parse_reply(&reply, &lim, &t) == RRA_OK);
	assert(rra_type_by_name(&t, "File")->id == 7);
	rra_type_table_free(&t);

	/* names that fill their fixed field with no terminator stay inside it */
	len = fd_build_types_reply(TYPES, 1, buf, sizeof(buf));
	for (int k = 0; k < RRA_TYPE_NAME1_UNITS; k++)
		rra_put_u16(buf + 36 + 4 + 2 * k, 'x');
	rra_cmd_free(&reply);
	reply = make_cmd(RRA_CMD_REPLY, buf, len);
	assert(rra_types_parse_reply(&reply, &lim, &t) == RRA_OK && strlen(t.types[0].name1) == 100);
	assert(strcmp(t.types[0].name2, "Appointments") == 0);
	rra_type_table_free(&t);

	/* zero types is a valid (if useless) answer */
	len = fd_build_types_reply(TYPES, 0, buf, sizeof(buf));
	rra_cmd_free(&reply);
	reply = make_cmd(RRA_CMD_REPLY, buf, len);
	assert(rra_types_parse_reply(&reply, &lim, &t) == RRA_OK && t.count == 0 && rra_type_by_name(&t, "File") == NULL);

	/* truncated: type_count promises more records than the payload holds */
	len = fd_build_types_reply(TYPES, 4, buf, sizeof(buf));
	rra_cmd_free(&reply);
	reply = make_cmd(RRA_CMD_REPLY, buf, len - 1);
	assert(rra_types_parse_reply(&reply, &lim, &t) == RRA_ERR_PROTOCOL && t.types == NULL);
	/* shorter than the fixed header */
	reply.size = 35;
	assert(rra_types_parse_reply(&reply, &lim, &t) == RRA_ERR_PROTOCOL);
	/* a hostile count */
	rra_put_u32(buf + 32, 0x00ffffff);
	rra_cmd_free(&reply);
	reply = make_cmd(RRA_CMD_REPLY, buf, len);
	assert(rra_types_parse_reply(&reply, &lim, &t) == RRA_ERR_LIMIT);
	/* a reply to some other command, or not a reply at all */
	len = fd_build_types_reply(TYPES, 4, buf, sizeof(buf));
	rra_put_u32(buf, 0x70);
	rra_cmd_free(&reply);
	reply = make_cmd(RRA_CMD_REPLY, buf, len);
	assert(rra_types_parse_reply(&reply, &lim, &t) == RRA_ERR_PROTOCOL);
	reply.command = RRA_CMD_NOTIFY;
	assert(rra_types_parse_reply(&reply, &lim, &t) == RRA_ERR_PROTOCOL);
	/* extra bytes after the last record are tolerated and reported */
	len = fd_build_types_reply(TYPES, 4, buf, sizeof(buf));
	rra_cmd_free(&reply);
	reply = make_cmd(RRA_CMD_REPLY, buf, len + 8);
	assert(rra_types_parse_reply(&reply, &lim, &t) == RRA_OK && t.trailing_bytes == 8);
	rra_type_table_free(&t);
	rra_cmd_free(&reply);
	printf("ok: datastore discovery parsing, File selected by runtime name, truncated/oversized/misaddressed replies rejected\n");
}

static void test_notify_parse(void)
{
	rra_inventory_t inv;
	rra_inventory_init(&inv, 0);
	uint8_t p[64];

	/* partners */
	memset(p, 0, sizeof(p));
	rra_put_u32(p, RRA_NOTIFY_PARTNERS);
	rra_put_u32(p + 4, 0xC1);
	rra_put_u32(p + 16, 2);
	rra_put_u32(p + 20, 0x1111);
	rra_put_u32(p + 24, 0x2222);
	rra_cmd_t c = make_cmd(RRA_CMD_NOTIFY, p, 28);
	assert(rra_inventory_apply(&inv, &c) == RRA_OK && inv.have_partners);
	assert(inv.partners.current == 2 && inv.partners.ids[0] == 0x1111 && inv.partners.ids[1] == 0x2222 &&
		inv.partners.unknown[0] == 0xC1);
	c.size = 27; /* one byte short */
	rra_partners_t pt;
	assert(rra_notify_parse_partners(&c, &pt) == RRA_ERR_PROTOCOL);
	rra_cmd_free(&c);

	/* 0x04000000: ids {1,2,3,4,5}, changed = 2  ->  1,2,3 unchanged; 4,5 changed */
	uint32_t ids[5] = { 1, 2, 3, 4, 5 };
	memset(p, 0, sizeof(p));
	rra_put_u32(p, RRA_NOTIFY_IDS_4);
	rra_put_u32(p + 4, 0x2713);
	rra_put_u32(p + 8, 2);
	rra_put_u32(p + 12, 20);
	for (int i = 0; i < 5; i++)
		rra_put_u32(p + 16 + 4 * i, ids[i]);
	c = make_cmd(RRA_CMD_NOTIFY, p, 36);
	rra_notify_ids_t n;
	assert(rra_notify_parse_ids(&c, &n) == RRA_OK && n.total == 5 && n.changed == 2 && n.type_id == 0x2713);
	assert(rra_inventory_apply(&inv, &c) == RRA_OK);
	const rra_type_inventory_t *ti = rra_inventory_type(&inv, 0x2713);
	assert(ti && ti->count == 5 && ti->ids4_messages == 1);
	assert(rra_inventory_count_state(ti, RRA_ID_UNCHANGED) == 3 && rra_inventory_count_state(ti, RRA_ID_CHANGED) == 2);
	assert(ti->entries[2].id == 3 && ti->entries[2].state == RRA_ID_UNCHANGED);
	assert(ti->entries[3].id == 4 && ti->entries[3].state == RRA_ID_CHANGED);

	/* malformed id lists */
	rra_cmd_t bad = make_cmd(RRA_CMD_NOTIFY, p, 36);
	rra_put_u32(bad.payload + 12, 24); /* array runs past the payload */
	assert(rra_notify_parse_ids(&bad, &n) == RRA_ERR_PROTOCOL && rra_inventory_apply(&inv, &bad) == RRA_ERR_PROTOCOL);
	rra_put_u32(bad.payload + 12, 18); /* not a multiple of 4 */
	assert(rra_notify_parse_ids(&bad, &n) == RRA_ERR_PROTOCOL);
	rra_put_u32(bad.payload + 12, 20);
	rra_put_u32(bad.payload + 8, 6); /* more "changed" than ids */
	assert(rra_notify_parse_ids(&bad, &n) == RRA_ERR_PROTOCOL);
	rra_put_u32(bad.payload + 12, 0xfffffffc); /* overflow bait */
	assert(rra_notify_parse_ids(&bad, &n) == RRA_ERR_PROTOCOL);
	bad.size = 15; /* shorter than the fixed part */
	assert(rra_notify_parse_ids(&bad, &n) == RRA_ERR_PROTOCOL);
	rra_cmd_free(&bad);
	assert(rra_inventory_type(&inv, 0x2713)->count == 5); /* nothing was half-applied */
	rra_cmd_free(&c);

	/* 0x06000000 for the same type: id 2 now changed, id 6 new and unchanged (latest report wins) */
	memset(p, 0, sizeof(p));
	rra_put_u32(p, RRA_NOTIFY_IDS_6);
	rra_put_u32(p + 4, 0x2713);
	rra_put_u32(p + 8, 1);
	rra_put_u32(p + 12, 8);
	rra_put_u32(p + 16, 6);
	rra_put_u32(p + 20, 2);
	c = make_cmd(RRA_CMD_NOTIFY, p, 24);
	assert(rra_inventory_apply(&inv, &c) == RRA_OK);
	rra_cmd_free(&c);
	ti = rra_inventory_type(&inv, 0x2713);
	assert(ti->count == 6 && ti->ids6_messages == 1 && ti->entries[1].state == RRA_ID_CHANGED);
	assert(ti->entries[5].id == 6 && ti->entries[5].state == RRA_ID_UNCHANGED);

	/* 0x00000000 update: ids {3, 7}, changed = 1 -> 3 deleted, 7 changed */
	memset(p, 0, sizeof(p));
	rra_put_u32(p, RRA_NOTIFY_UPDATE);
	rra_put_u32(p + 4, 0x2713);
	rra_put_u32(p + 8, 1);
	rra_put_u32(p + 12, 8);
	rra_put_u32(p + 16, 3);
	rra_put_u32(p + 20, 7);
	c = make_cmd(RRA_CMD_NOTIFY, p, 24);
	assert(rra_inventory_apply(&inv, &c) == RRA_OK);
	rra_cmd_free(&c);
	ti = rra_inventory_type(&inv, 0x2713);
	assert(ti->update_messages == 1 && ti->entries[2].state == RRA_ID_DELETED);
	assert(rra_inventory_count_state(ti, RRA_ID_DELETED) == 1 && ti->count == 7);

	/* an empty id list still counts as "the device listed this type" */
	memset(p, 0, sizeof(p));
	rra_put_u32(p, RRA_NOTIFY_IDS_4);
	rra_put_u32(p + 4, 0x2714);
	c = make_cmd(RRA_CMD_NOTIFY, p, 16);
	assert(rra_inventory_apply(&inv, &c) == RRA_OK);
	rra_cmd_free(&c);
	assert(rra_inventory_type(&inv, 0x2714) && rra_inventory_type(&inv, 0x2714)->ids4_messages == 1 &&
		rra_inventory_type(&inv, 0x2714)->count == 0);
	assert(rra_inventory_type(&inv, 0x2712) == NULL);

	/* unknown notify code, negotiation, error, unknown command: counted, never fatal */
	memset(p, 0, sizeof(p));
	rra_put_u32(p, 0x08000000);
	c = make_cmd(RRA_CMD_NOTIFY, p, 8);
	assert(rra_inventory_apply(&inv, &c) == RRA_OK && inv.unknown_notify_codes == 1 && inv.last_unknown_notify_code == 0x08000000);
	rra_cmd_free(&c);
	rra_put_u32(p, 0x2713);
	rra_put_u32(p + 4, 10);
	rra_put_u32(p + 8, 11);
	c = make_cmd(RRA_CMD_NEGOTIATION, p, 16);
	assert(rra_inventory_apply(&inv, &c) == RRA_OK && inv.negotiation_messages == 1 && inv.last_negotiation.new_id == 11);
	rra_cmd_free(&c);
	c = make_cmd(0x77, p, 4);
	assert(rra_inventory_apply(&inv, &c) == RRA_OK && inv.unknown_commands == 1 && inv.last_unknown_command == 0x77);
	rra_cmd_free(&c);

	/* id cap */
	rra_inventory_t small;
	rra_inventory_init(&small, 3);
	memset(p, 0, sizeof(p));
	rra_put_u32(p, RRA_NOTIFY_IDS_4);
	rra_put_u32(p + 4, 1);
	rra_put_u32(p + 12, 16);
	for (int i = 0; i < 4; i++)
		rra_put_u32(p + 16 + 4 * i, 100 + (uint32_t)i);
	c = make_cmd(RRA_CMD_NOTIFY, p, 32);
	assert(rra_inventory_apply(&small, &c) == RRA_ERR_LIMIT);
	rra_cmd_free(&c);
	rra_inventory_free(&small);
	rra_inventory_free(&inv);
	printf("ok: notification parsing: partners, 0x04/0x06 id lists (unchanged then changed), update (deleted then changed), malformed lists rejected\n");
}

struct script {
	int fd;
	int step;
};

/* Device side for the conversation tests. */
static void *conversation(void *arg)
{
	struct script *sc = arg;
	static uint8_t reply[36 + 4 * 384];
	uint8_t hdr[4], payload[256];
	uint8_t r70[16] = { 0x70, 0, 0, 0, 0xB1, 0, 0, 0, 0xB2, 0, 0, 0, 0xB3, 0, 0, 0 };
	uint32_t ids[2] = { 0x10, 0x11 };

	/* 1: discovery, answered a byte at a time */
	assert(fd_read_all(sc->fd, hdr, 4) && fd_read_all(sc->fd, payload, rra_get_u16(hdr + 2)));
	assert(rra_get_u16(hdr) == 0x6f && rra_get_u32(payload) == 0x7c1);
	size_t len = fd_build_types_reply(TYPES, 4, reply, sizeof(reply));
	fd_send_cmd(sc->fd, RRA_CMD_REPLY, reply, len, true);

	/* 2: subscription; an id notification arrives BEFORE the reply */
	assert(fd_read_all(sc->fd, hdr, 4) && fd_read_all(sc->fd, payload, rra_get_u16(hdr + 2)));
	assert(rra_get_u16(hdr) == 0x70);
	/* the exclusion list must be every type except File, in discovery order */
	assert(rra_get_u32(payload + 8) == 3 && rra_get_u32(payload + 28) == 3);
	assert(rra_get_u32(payload + 32) == 0x2711 && rra_get_u32(payload + 36) == 0x2712 && rra_get_u32(payload + 40) == 0x2714);
	fd_send_notify_ids(sc->fd, RRA_NOTIFY_IDS_4, 0x2713, 1, ids, 2, false);
	fd_send_cmd(sc->fd, RRA_CMD_REPLY, r70, sizeof(r70), false);

	/* 3: events for the pump, with pauses shorter than the idle window */
	fd_sleep_ms(40);
	fd_send_partners(sc->fd, 1, 0xAAAA, 0);
	fd_sleep_ms(40);
	ids[0] = 0x12;
	fd_send_notify_ids(sc->fd, RRA_NOTIFY_IDS_6, 0x2713, 0, ids, 1, true);
	return NULL;
}

static void test_conversations(void)
{
	int pc, pd;
	rra_session_t *s = make_session(&pc, &pd);
	s->io_timeout_ms = 5000;
	struct script sc = { .fd = pc };
	pthread_t th;
	pthread_create(&th, NULL, conversation, &sc);

	rra_inventory_t inv;
	rra_inventory_init(&inv, 0);
	rra_type_table_t types;
	assert(rra_discover_types(s, &inv, &types) == RRA_OK && types.count == 4);

	uint32_t wanted = rra_type_by_name(&types, "File")->id;
	rra_subscribe_info_t info;
	assert(rra_subscribe_only(s, &types, &wanted, 1, &inv, &info) == RRA_OK);
	assert(info.ignored_count == 3 && info.wanted_found == 1 && info.reply_size == 16);
	assert(info.reply_words[0] == 0xB1 && info.reply_words[1] == 0xB2 && info.reply_words[2] == 0xB3);
	/* the notification that overtook the reply was kept, not lost */
	assert(rra_inventory_type(&inv, 0x2713) && rra_inventory_type(&inv, 0x2713)->count == 2);

	bool hit_max = true;
	int64_t t0 = rra_now_ms();
	assert(rra_pump_events(s, &inv, 300, 5000, &hit_max) == RRA_OK && !hit_max);
	int64_t took = rra_now_ms() - t0;
	pthread_join(th, NULL);
	assert(took >= 300 && took < 3000);
	assert(inv.have_partners && inv.partners.ids[0] == 0xAAAA);
	const rra_type_inventory_t *ti = rra_inventory_type(&inv, 0x2713);
	assert(ti->count == 3 && ti->ids4_messages == 1 && ti->ids6_messages == 1);
	assert(s->counters.cmd_messages_sent == 2);

	/* subscribing to something that is not in the table sends nothing */
	uint32_t ghost = 0xdead;
	assert(rra_subscribe_only(s, &types, &ghost, 1, &inv, &info) == RRA_ERR_NOT_FOUND);
	assert(s->counters.cmd_messages_sent == 2);

	/* the pump's hard cap */
	hit_max = false;
	t0 = rra_now_ms();
	assert(rra_pump_events(s, &inv, 5000, 120, &hit_max) == RRA_OK && hit_max);
	assert(rra_now_ms() - t0 < 2000);

	rra_type_table_free(&types);
	rra_inventory_free(&inv);
	close(pc);
	close(pd);
	rra_session_close(s);
	printf("ok: discovery + subscription conversation: exclusion list = every type but File, reply handled, overtaking notification kept, event pump bounded\n");
}

/* One reply (or closure) to whatever the host sends first. */
struct one_reply {
	int fd;
	uint16_t command;
	uint8_t payload[64];
	size_t len;
	bool close_instead;
	bool silent;
};

static void *one_reply_thread(void *arg)
{
	struct one_reply *o = arg;
	uint8_t hdr[4], payload[64];
	if (!fd_read_all(o->fd, hdr, 4) || !fd_read_all(o->fd, payload, rra_get_u16(hdr + 2)))
		return NULL;
	if (o->close_instead)
		shutdown(o->fd, SHUT_RDWR);
	else if (!o->silent)
		fd_send_cmd(o->fd, o->command, o->payload, o->len, false);
	return NULL;
}

static rra_status_t discover_against(struct one_reply *o, rra_error_packet_t *err)
{
	int pc, pd;
	rra_session_t *s = make_session(&pc, &pd);
	o->fd = pc;
	pthread_t th;
	pthread_create(&th, NULL, one_reply_thread, o);
	uint8_t *msg;
	size_t len;
	assert(rra_cmd_encode_discover(&msg, &len) == RRA_OK && rra_cmd_send(s, msg, len) == RRA_OK);
	free(msg);
	rra_cmd_t reply;
	memset(&reply, 0, sizeof(reply));
	rra_status_t st = rra_expect_reply(s, RRA_CMD_SYNCMGR, NULL, &reply, err);
	rra_cmd_free(&reply);
	pthread_join(th, NULL);
	close(pc);
	close(pd);
	rra_session_close(s);
	return st;
}

static void test_unexpected_replies(void)
{
	rra_error_packet_t err;

	/* a 0x6C that answers a different command */
	struct one_reply wrong = { .command = RRA_CMD_REPLY, .len = 16 };
	rra_put_u32(wrong.payload, 0x70);
	assert(discover_against(&wrong, &err) == RRA_ERR_PROTOCOL);

	/* a 0x6C too short to say what it answers */
	struct one_reply tiny = { .command = RRA_CMD_REPLY, .len = 2 };
	assert(discover_against(&tiny, &err) == RRA_ERR_PROTOCOL);

	/* the device answers with an error packet */
	struct one_reply e = { .command = RRA_CMD_ERROR, .len = 16 };
	rra_put_u32(e.payload + 8, 0x80070005u);
	memset(&err, 0, sizeof(err));
	assert(discover_against(&e, &err) == RRA_ERR_DEVICE && err.hresult == 0x80070005u);

	/* the device hangs up instead of answering */
	struct one_reply gone = { .close_instead = true };
	assert(discover_against(&gone, &err) == RRA_ERR_CLOSED);

	/* the device never answers */
	struct one_reply mute = { .silent = true };
	assert(discover_against(&mute, &err) == RRA_ERR_TIMEOUT);

	/* a malformed notification while waiting is a protocol error, not ignored */
	int pc, pd;
	rra_session_t *s = make_session(&pc, &pd);
	uint8_t bad[16] = { 0 };
	rra_put_u32(bad, RRA_NOTIFY_IDS_4);
	rra_put_u32(bad + 12, 400);
	fd_send_cmd(pc, RRA_CMD_NOTIFY, bad, sizeof(bad), false);
	rra_inventory_t inv;
	rra_inventory_init(&inv, 0);
	rra_cmd_t reply;
	assert(rra_expect_reply(s, RRA_CMD_SYNCMGR, &inv, &reply, NULL) == RRA_ERR_PROTOCOL);
	rra_inventory_free(&inv);
	close(pc);
	close(pd);
	rra_session_close(s);
	printf("ok: unexpected replies: wrong reply_to, short reply, 0x6E, closure and silence each give a distinct error\n");
}

int main(void)
{
	test_types_parse();
	test_notify_parse();
	test_conversations();
	test_unexpected_replies();
	return 0;
}
