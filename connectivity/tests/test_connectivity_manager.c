/* SPDX-License-Identifier: MIT */
/*
 * test_connectivity_manager.c — the connectivity manager without hardware:
 * fake providers (no pppd), the real address allocator / network manager with
 * the fake host firewall, and the duplicate-protection rules.
 */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "../manager/connectivity_manager.h"
#include "fake_host_firewall.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

/* ---- fake providers ---- */

typedef struct {
	syncd_transport_type_t type;
	const char *name;
	int opens, closes, waits;
	bool fail_open;
	bool never_ready;
	bool dead;                 /* is_alive() answer for every link of this provider */
	int slot_hint;             /* -1: none */
	char last_local[46], last_remote[46];
	char last_link_name[64];
} fake_ctx_t;

static connectivity_open_result_t fake_open(void *vctx, const connectivity_target_t *target, syncd_connection_t *out)
{
	fake_ctx_t *ctx = vctx;
	if (ctx->fail_open)
		return CONNECTIVITY_OPEN_EXITED_EARLY;
	ctx->opens++;
	memset(out, 0, sizeof(*out));
	out->type = ctx->type;
	snprintf(out->provider_id, sizeof(out->provider_id), "%s", ctx->name);
	snprintf(out->adapter_id, sizeof(out->adapter_id), "%s",
		target->adapter_id ? target->adapter_id : target->device_path ? target->device_path : "");
	if (target->device_path)
		snprintf(out->tty_path, sizeof(out->tty_path), "%s", target->device_path);
	snprintf(out->local_ip, sizeof(out->local_ip), "%s", target->local_ip ? target->local_ip : "10.9.9.1");
	snprintf(out->remote_ip, sizeof(out->remote_ip), "%s", target->remote_ip ? target->remote_ip : "10.9.9.2");
	snprintf(ctx->last_local, sizeof(ctx->last_local), "%s", out->local_ip);
	snprintf(ctx->last_remote, sizeof(ctx->last_remote), "%s", out->remote_ip);
	snprintf(ctx->last_link_name, sizeof(ctx->last_link_name), "%s", target->link_name ? target->link_name : "");
	out->provider_context = ctx;
	return CONNECTIVITY_OPEN_OK;
}

static bool fake_wait_ready(void *vctx, syncd_connection_t *conn, int timeout_seconds)
{
	fake_ctx_t *ctx = vctx;
	(void)timeout_seconds;
	ctx->waits++;
	if (ctx->never_ready)
		return false;
	snprintf(conn->interface_name, sizeof(conn->interface_name), "ppp7");
	conn->has_ip = true;
	return true;
}

static bool fake_is_alive(void *vctx, syncd_connection_t *conn)
{
	(void)conn;
	return !((fake_ctx_t *)vctx)->dead;
}

static void fake_close(void *vctx, syncd_connection_t *conn)
{
	((fake_ctx_t *)vctx)->closes++;
	conn->provider_context = NULL;
	conn->has_ip = false;
}

static int fake_slot_hint(void *vctx, const connectivity_target_t *target)
{
	(void)target;
	return ((fake_ctx_t *)vctx)->slot_hint;
}

static long fake_pid(void *vctx, const syncd_connection_t *conn)
{
	(void)vctx;
	(void)conn;
	return 4242;
}

static const connectivity_provider_ops_t g_fake_tty_ops = {
	.name = "fake-tty", .transport = SYNCD_TRANSPORT_USB_SERIAL,
	.capabilities = CONNECTIVITY_CAP_HAS_TTY | CONNECTIVITY_CAP_PPP_LINK,
	.open = fake_open, .wait_ready = fake_wait_ready, .is_alive = fake_is_alive, .close = fake_close,
	.address_slot_hint = fake_slot_hint, .process_id = fake_pid,
};

/* An IrCOMM-shaped provider: also a tty, registered second. No optional ops. */
static const connectivity_provider_ops_t g_fake_ir_ops = {
	.name = "fake-ircomm", .transport = SYNCD_TRANSPORT_IRDA_IRCOMM,
	.capabilities = CONNECTIVITY_CAP_HAS_TTY | CONNECTIVITY_CAP_PPP_LINK,
	.open = fake_open, .wait_ready = fake_wait_ready, .is_alive = fake_is_alive, .close = fake_close,
};

/* A netdev-only provider: no tty at all. */
static const connectivity_provider_ops_t g_fake_ip_ops = {
	.name = "fake-ip", .transport = SYNCD_TRANSPORT_IP,
	.capabilities = CONNECTIVITY_CAP_NATIVE_NETDEV,
	.open = fake_open, .is_alive = fake_is_alive, .close = fake_close,
};

static fake_ctx_t g_tty = { .type = SYNCD_TRANSPORT_USB_SERIAL, .name = "fake-tty", .slot_hint = -1 };
static fake_ctx_t g_ir = { .type = SYNCD_TRANSPORT_IRDA_IRCOMM, .name = "fake-ircomm", .slot_hint = -1 };
static fake_ctx_t g_ip = { .type = SYNCD_TRANSPORT_IP, .name = "fake-ip", .slot_hint = -1 };

static void reset_fakes(void)
{
	g_tty = (fake_ctx_t){ .type = SYNCD_TRANSPORT_USB_SERIAL, .name = "fake-tty", .slot_hint = -1 };
	g_ir = (fake_ctx_t){ .type = SYNCD_TRANSPORT_IRDA_IRCOMM, .name = "fake-ircomm", .slot_hint = -1 };
	g_ip = (fake_ctx_t){ .type = SYNCD_TRANSPORT_IP, .name = "fake-ip", .slot_hint = -1 };
}

static connectivity_manager_t *make_manager(network_manager_t *nm)
{
	reset_fakes();
	connectivity_manager_t *m = connectivity_manager_create(nm);
	assert(m);
	assert(connectivity_manager_register_provider(m, &g_fake_tty_ops, &g_tty));
	assert(connectivity_manager_register_provider(m, &g_fake_ir_ops, &g_ir));
	assert(connectivity_manager_register_provider(m, &g_fake_ip_ops, &g_ip));
	assert(!connectivity_manager_register_provider(m, &g_fake_ip_ops, &g_ip)); /* duplicate name */
	return m;
}

/* ---- a network manager on a fake host (all services off: sync only) ---- */

typedef struct {
	char dir[64];
	char ip_forward[96], routes[96], resolv[96], state[96];
	fake_host_t host;
	network_hooks_t hooks;
} env_t;

static bool hook_iface_exists(void *ctx, const char *ifname)
{
	(void)ctx;
	(void)ifname;
	return true;
}

static bool hook_no_bridge(void *ctx)
{
	(void)ctx;
	return false;
}

static void write_file(const char *path, const char *text)
{
	FILE *fp = fopen(path, "w");
	assert(fp);
	fputs(text, fp);
	fclose(fp);
}

static network_manager_t *env_network(env_t *e)
{
	memset(e, 0, sizeof(*e));
	snprintf(e->dir, sizeof(e->dir), "/tmp/syncd_test_connmgr_XXXXXX");
	assert(mkdtemp(e->dir));
	snprintf(e->ip_forward, sizeof(e->ip_forward), "%s/ip_forward", e->dir);
	snprintf(e->routes, sizeof(e->routes), "%s/route", e->dir);
	snprintf(e->resolv, sizeof(e->resolv), "%s/resolv.conf", e->dir);
	snprintf(e->state, sizeof(e->state), "%s/state", e->dir);
	write_file(e->ip_forward, "0\n");
	write_file(e->routes, "Iface\tDestination\tGateway \tFlags\tRefCnt\tUse\tMetric\tMask\t\tMTU\tWindow\tIRTT\n");
	write_file(e->resolv, "nameserver 127.0.0.7\n");
	fh_init(&e->host);
	fh_add_chain(&e->host, "FORWARD", "ACCEPT");
	e->hooks = (network_hooks_t){
		.exec = fake_host_exec, .exec_ctx = &e->host,
		.ip_forward_path = e->ip_forward, .route_table_path = e->routes,
		.resolv_conf_path = e->resolv, .state_path = e->state,
		.iface_exists = hook_iface_exists, .container_bridge_present = hook_no_bridge,
		.tick_interval_seconds = -1, .firewall_check_interval_seconds = -1,
	};
	network_config_t c;
	network_config_defaults(&c);
	network_manager_t *nm = network_manager_create(&c, &e->hooks);
	assert(nm);
	return nm;
}

static void env_done(env_t *e)
{
	unlink(e->ip_forward);
	unlink(e->routes);
	unlink(e->resolv);
	unlink(e->state);
	rmdir(e->dir);
}

/* ---- tests ---- */

static void test_selection(void)
{
	connectivity_manager_t *m = make_manager(NULL);

	connectivity_candidate_t by_name = { .provider = "fake-ircomm", .device_path = "/dev/ircomm0" };
	assert(connectivity_manager_select(m, &by_name)->ops == &g_fake_ir_ops);

	connectivity_candidate_t by_transport = { .transport = SYNCD_TRANSPORT_IP, .adapter_id = "eth-usb" };
	assert(connectivity_manager_select(m, &by_transport)->ops == &g_fake_ip_ops);

	/* Only a tty is known: registration order decides, and the USB-shaped
	 * provider was registered first ("prefer USB"). */
	connectivity_candidate_t bare_tty = { .device_path = "/dev/ttyUSB0" };
	assert(connectivity_manager_select(m, &bare_tty)->ops == &g_fake_tty_ops);

	connectivity_candidate_t unknown_name = { .provider = "nope", .device_path = "/dev/ttyUSB0" };
	assert(connectivity_manager_select(m, &unknown_name) == NULL);
	connectivity_candidate_t unregistered = { .transport = SYNCD_TRANSPORT_IRDA_IRLAN };
	assert(connectivity_manager_select(m, &unregistered) == NULL);
	connectivity_candidate_t nothing = { 0 };
	assert(connectivity_manager_select(m, &nothing) == NULL);

	connectivity_link_t *link = (connectivity_link_t *)1;
	assert(connectivity_manager_open(m, &unregistered, &link) == CONNECTIVITY_CONNECT_NO_PROVIDER && link == NULL);
	assert(connectivity_manager_snapshot(m, NULL, 0) == 0);

	connectivity_manager_destroy(m);
	printf("ok: provider selection by name, by transport, and tty fallback in registration order\n");
}

static void test_lifecycle_without_network_manager(void)
{
	connectivity_manager_t *m = make_manager(NULL);

	connectivity_candidate_t c = { .transport = SYNCD_TRANSPORT_USB_SERIAL, .adapter_id = "/devices/usb1/1-1",
		.device_path = "/dev/ttyUSB0" };
	connectivity_link_t *link = NULL;
	assert(connectivity_manager_open(m, &c, &link) == CONNECTIVITY_CONNECT_OK && link);
	/* No allocator: the provider's own (legacy) addresses, default linkname. */
	assert(strcmp(g_tty.last_local, "10.9.9.1") == 0);
	assert(strcmp(g_tty.last_link_name, CONNECTIVITY_DEFAULT_LINK_NAME) == 0);

	const syncd_connection_t *conn = connectivity_link_connection(link);
	assert(conn->type == SYNCD_TRANSPORT_USB_SERIAL && !conn->has_ip);
	assert(strcmp(conn->adapter_id, "/devices/usb1/1-1") == 0 && strcmp(conn->tty_path, "/dev/ttyUSB0") == 0);
	assert(strcmp(connectivity_link_key(link), "/dev/ttyUSB0") == 0);
	assert(connectivity_link_process_id(link) == 4242);
	assert(connectivity_link_is_alive(link));

	connectivity_link_info_t info[4];
	assert(connectivity_manager_snapshot(m, info, 4) == 1);
	assert(info[0].state == CONNECTIVITY_LINK_OPENING && info[0].connection.provider_context == NULL);

	/* Adapter-level duplicate protection. */
	connectivity_link_t *second = NULL;
	assert(connectivity_manager_open(m, &c, &second) == CONNECTIVITY_CONNECT_BUSY && !second);
	assert(g_tty.opens == 1);

	assert(connectivity_manager_wait_ready(m, link, 1));
	assert(conn->has_ip && strcmp(conn->interface_name, "ppp7") == 0);
	assert(connectivity_manager_snapshot(m, info, 4) == 1 && info[0].state == CONNECTIVITY_LINK_READY);

	/* No network manager: nothing to register, and that is not an error. */
	assert(connectivity_manager_network_up(m, link, NULL) == -2);

	connectivity_manager_close(m, link);
	assert(g_tty.closes == 1 && connectivity_manager_snapshot(m, NULL, 0) == 0);

	/* The adapter is free again. */
	assert(connectivity_manager_open(m, &c, &link) == CONNECTIVITY_CONNECT_OK);
	g_tty.never_ready = true;
	assert(!connectivity_manager_wait_ready(m, link, 1));
	connectivity_manager_close(m, link);
	connectivity_manager_close(m, NULL);

	/* A provider without wait_ready/process_id, and a candidate without a tty. */
	connectivity_candidate_t ip = { .transport = SYNCD_TRANSPORT_IP, .adapter_id = "usb0" };
	assert(connectivity_manager_open(m, &ip, &link) == CONNECTIVITY_CONNECT_OK);
	assert(strcmp(connectivity_link_key(link), "usb0") == 0);
	assert(connectivity_link_connection(link)->tty_path[0] == '\0');
	assert(connectivity_link_process_id(link) == -1);
	assert(connectivity_manager_wait_ready(m, link, 1) && connectivity_link_connection(link)->has_ip);
	connectivity_manager_close(m, link);

	connectivity_candidate_t anonymous = { .transport = SYNCD_TRANSPORT_IP };
	assert(connectivity_manager_open(m, &anonymous, &link) == CONNECTIVITY_CONNECT_ERROR && !link);

	connectivity_manager_destroy(m);
	printf("ok: open / busy adapter / wait_ready / close, with and without a tty, no network manager\n");
}

static void test_addresses_and_network_registration(void)
{
	env_t e;
	network_manager_t *nm = env_network(&e);
	address_allocator_t *alloc = network_manager_allocator(nm);
	connectivity_manager_t *m = make_manager(nm);

	/* ttyUSB0 with the provider's legacy hint keeps the Jornada's proven pair. */
	g_tty.slot_hint = 0;
	connectivity_candidate_t c0 = { .transport = SYNCD_TRANSPORT_USB_SERIAL, .device_path = "/dev/ttyUSB0" };
	connectivity_link_t *l0 = NULL;
	assert(connectivity_manager_open(m, &c0, &l0) == CONNECTIVITY_CONNECT_OK);
	assert(strcmp(connectivity_link_connection(l0)->local_ip, "192.168.131.1") == 0);
	assert(strcmp(connectivity_link_connection(l0)->remote_ip, "192.168.131.129") == 0);
	address_lease_t lease;
	assert(address_allocator_lookup(alloc, "/dev/ttyUSB0", &lease)); /* same owner key as Phase 2 */

	/* A provider with no hint gets the lowest free slot. */
	connectivity_candidate_t c1 = { .transport = SYNCD_TRANSPORT_IRDA_IRCOMM, .device_path = "/dev/ircomm0" };
	connectivity_link_t *l1 = NULL;
	assert(connectivity_manager_open(m, &c1, &l1) == CONNECTIVITY_CONNECT_OK);
	assert(strcmp(connectivity_link_connection(l1)->local_ip, "192.168.131.2") == 0);
	assert(strcmp(connectivity_link_connection(l1)->remote_ip, "192.168.131.130") == 0);
	assert(address_allocator_active(alloc) == 2);

	/* Network registration needs a ready link (an interface name). */
	assert(connectivity_manager_network_up(m, l0, NULL) == -2);
	assert(connectivity_manager_wait_ready(m, l0, 1));
	network_link_status_t st;
	assert(connectivity_manager_network_up(m, l0, &st) == 0 && st.registered);
	assert(network_manager_link_count(nm) == 1);
	assert(network_manager_link_status(nm, "/dev/ttyUSB0", &st)); /* same id as Phase 2 */
	connectivity_link_info_t info[4];
	assert(connectivity_manager_snapshot(m, info, 4) == 2);

	/* Teardown: network registration, provider link and lease all go. */
	connectivity_manager_close(m, l0);
	assert(network_manager_link_count(nm) == 0);
	assert(address_allocator_active(alloc) == 1 && !address_allocator_lookup(alloc, "/dev/ttyUSB0", &lease));
	connectivity_manager_close(m, l1);
	assert(address_allocator_active(alloc) == 0);

	/* A failed open leaves no lease and no table entry behind. */
	g_tty.fail_open = true;
	connectivity_link_t *bad = NULL;
	assert(connectivity_manager_open(m, &c0, &bad) == CONNECTIVITY_CONNECT_OPEN_FAILED && !bad);
	assert(address_allocator_active(alloc) == 0 && connectivity_manager_snapshot(m, NULL, 0) == 0);
	g_tty.fail_open = false;
	assert(connectivity_manager_open(m, &c0, &bad) == CONNECTIVITY_CONNECT_OK);
	connectivity_manager_close(m, bad);

	connectivity_manager_destroy(m);
	network_manager_destroy(nm);
	env_done(&e);
	printf("ok: allocator leases keyed as in Phase 2 (ttyUSB0 -> .1/.129), network registration, ordered teardown\n");
}

static void test_duplicate_device_protection(void)
{
	connectivity_manager_t *m = make_manager(NULL);

	char id[CONNECTIVITY_DEVICE_ID_MAX], other_id[CONNECTIVITY_DEVICE_ID_MAX];
	connectivity_device_id("Jornada", "{03000000-0000-C201-0000-000034120000}", id, sizeof(id));
	connectivity_device_id("Other720", "{03000000-0000-C201-0000-000034120000}", other_id, sizeof(other_id));
	assert(strcmp(id, other_id) != 0); /* same pseudo GUID, different name: different devices */

	connectivity_candidate_t usb = { .transport = SYNCD_TRANSPORT_USB_SERIAL, .device_path = "/dev/ttyUSB0" };
	connectivity_candidate_t ir = { .transport = SYNCD_TRANSPORT_IRDA_IRCOMM, .device_path = "/dev/ircomm0" };
	connectivity_candidate_t usb2 = { .transport = SYNCD_TRANSPORT_USB_SERIAL, .device_path = "/dev/ttyUSB1" };
	connectivity_link_t *a = NULL, *b = NULL, *c = NULL;
	assert(connectivity_manager_open(m, &usb, &a) == CONNECTIVITY_CONNECT_OK);
	assert(connectivity_manager_open(m, &ir, &b) == CONNECTIVITY_CONNECT_OK);
	assert(connectivity_manager_open(m, &usb2, &c) == CONNECTIVITY_CONNECT_OK);

	connectivity_link_info_t holder;
	assert(connectivity_manager_claim_device(m, a, "", "x", NULL) == CONNECTIVITY_CLAIM_ERROR);
	assert(connectivity_manager_claim_device(m, a, id, "Jornada", &holder) == CONNECTIVITY_CLAIM_OK);
	assert(connectivity_manager_claim_device(m, a, id, "Jornada", &holder) == CONNECTIVITY_CLAIM_OK); /* idempotent */

	/* The same device shows up over IrDA while its USB session is healthy:
	 * the existing connection wins, and remembers the alternative. */
	assert(connectivity_manager_claim_device(m, b, id, "Jornada", &holder) == CONNECTIVITY_CLAIM_DUPLICATE);
	assert(strcmp(holder.key, "/dev/ttyUSB0") == 0 && holder.connection.type == SYNCD_TRANSPORT_USB_SERIAL);
	assert(!connectivity_manager_claim_takeover(m, b, id, "Jornada")); /* never from a healthy holder */
	connectivity_link_info_t info[4];
	assert(connectivity_manager_snapshot(m, info, 4) == 3);
	bool saw_alternative = false;
	for (int i = 0; i < 3; i++)
		if (strcmp(info[i].key, "/dev/ttyUSB0") == 0) {
			assert(strcmp(info[i].device_id, id) == 0 && strcmp(info[i].device_name, "Jornada") == 0);
			saw_alternative = strcmp(info[i].alternative, "irda-ircomm:/dev/ircomm0") == 0;
		}
	assert(saw_alternative);

	/* A different device is unaffected. */
	assert(connectivity_manager_claim_device(m, c, other_id, "Other720", &holder) == CONNECTIVITY_CLAIM_OK);

	/* The USB link dies (unplugged) but its session has not torn down yet:
	 * the newcomer is told to wait, and may take over afterwards. */
	g_tty.dead = true;
	assert(connectivity_manager_claim_device(m, b, id, "Jornada", &holder) == CONNECTIVITY_CLAIM_HOLDER_CLOSING);
	assert(connectivity_manager_claim_takeover(m, b, id, "Jornada"));
	g_tty.dead = false;

	/* The old holder finally closes; that must not release the new claim. */
	connectivity_manager_close(m, a);
	connectivity_link_t *again = NULL;
	assert(connectivity_manager_open(m, &usb, &again) == CONNECTIVITY_CONNECT_OK);
	assert(connectivity_manager_claim_device(m, again, id, "Jornada", &holder) == CONNECTIVITY_CLAIM_DUPLICATE);
	assert(strcmp(holder.key, "/dev/ircomm0") == 0);

	/* Once the holder closes normally the identity is free. */
	connectivity_manager_close(m, b);
	assert(connectivity_manager_claim_device(m, again, id, "Jornada", &holder) == CONNECTIVITY_CLAIM_OK);

	connectivity_manager_close(m, again);
	connectivity_manager_close(m, c);
	assert(connectivity_manager_snapshot(m, NULL, 0) == 0);
	connectivity_manager_destroy(m);
	printf("ok: one session per device: healthy holder kept, alternative recorded, dead holder superseded\n");
}

int main(void)
{
	test_selection();
	test_lifecycle_without_network_manager();
	test_addresses_and_network_registration();
	test_duplicate_device_protection();
	printf("All connectivity manager tests passed.\n");
	return 0;
}
