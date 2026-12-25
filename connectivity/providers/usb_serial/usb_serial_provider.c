/* SPDX-License-Identifier: MIT */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "usb_serial_provider.h"
#include "../../ppp/ppp_session.h"
#include "../../../support/log.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The peers file this project installs as /etc/ppp/peers/<name>; CMake bakes
 * the name in so it is spelled in exactly one place (see CMakeLists.txt). */
#ifndef USB_SERIAL_PEER_NAME
#define USB_SERIAL_PEER_NAME "syncd"
#endif

static const char *basename_of(const char *path)
{
	const char *slash = strrchr(path, '/');
	return slash ? slash + 1 : path;
}

int usb_serial_devnum(const char *device_path)
{
	const char *base = basename_of(device_path);
	size_t len = strlen(base), end = len;
	while (end > 0 && isdigit((unsigned char)base[end - 1]))
		end--;
	if (end == len)
		return -1;
	int devnum = atoi(base + end);
	/* Deviation from the original (documented in ppp_link.h §1): matched on the
	 * basename, so the ttyS +120 offset actually fires. */
	if (strncmp(base, "ttyS", 4) == 0)
		devnum += 120;
	return devnum;
}

void usb_serial_addresses(int devnum, const char *base_network, char local_ip_out[32], char remote_ip_out[32])
{
	if (!base_network)
		base_network = USB_SERIAL_DEFAULT_BASE_NETWORK;
	snprintf(local_ip_out, 32, "%s.%d", base_network, devnum + 1);
	snprintf(remote_ip_out, 32, "%s.%d", base_network, devnum + 129);
}

void usb_serial_config_defaults(usb_serial_config_t *c)
{
	memset(c, 0, sizeof(*c));
	c->base_network = USB_SERIAL_DEFAULT_BASE_NETWORK;
	c->link_name = "syncd";
	c->peer_name = USB_SERIAL_PEER_NAME;
	c->speed = "115200";
	c->grace_period_seconds = 3;
}

static connectivity_open_result_t usb_open(void *vctx, const connectivity_target_t *target, syncd_connection_t *out)
{
	usb_serial_config_t defaults;
	usb_serial_config_defaults(&defaults);
	const usb_serial_config_t *cfg = vctx ? (const usb_serial_config_t *)vctx : &defaults;

	memset(out, 0, sizeof(*out));
	if (!target || !target->device_path || !target->device_path[0]) {
		sr_error("usb-serial: no device path in target");
		return CONNECTIVITY_OPEN_BAD_TARGET;
	}
	char local_ip[32], remote_ip[32];
	if ((target->local_ip != NULL) != (target->remote_ip != NULL)) {
		sr_error("usb-serial: target local_ip and remote_ip must be given together");
		return CONNECTIVITY_OPEN_BAD_TARGET;
	}
	if (target->local_ip) {
		/* Address pair handed down by the address allocator (the normal path
		 * from Phase 2 on). With the default pool and legacy profile this is
		 * the very same pair the tty-derived scheme below produces. */
		if (strlen(target->local_ip) >= sizeof(local_ip) || strlen(target->remote_ip) >= sizeof(remote_ip)) {
			sr_error("usb-serial: target address too long");
			return CONNECTIVITY_OPEN_BAD_TARGET;
		}
		snprintf(local_ip, sizeof(local_ip), "%s", target->local_ip);
		snprintf(remote_ip, sizeof(remote_ip), "%s", target->remote_ip);
	} else {
		/* Legacy fallback: tty number -> address (callers without an allocator). */
		int devnum = usb_serial_devnum(target->device_path);
		if (devnum < 0) {
			sr_error("could not determine a device number from '%s'", target->device_path);
			return CONNECTIVITY_OPEN_BAD_TARGET;
		}
		usb_serial_addresses(devnum, cfg->base_network, local_ip, remote_ip);
	}

	ppp_config_t pc;
	memset(&pc, 0, sizeof(pc));
	pc.pppd_path = cfg->pppd_path;
	pc.device_path = target->device_path;
	pc.speed = cfg->speed ? cfg->speed : "115200";
	pc.local_ip = local_ip;
	pc.remote_ip = remote_ip;
	pc.dns_ip = local_ip; /* the device resolves through the host's PPP address (IPCP ms-dns) */
	pc.link_name = target->link_name ? target->link_name : cfg->link_name;
	pc.peer_name = cfg->peer_name ? cfg->peer_name : USB_SERIAL_PEER_NAME;
	pc.grace_period_seconds = cfg->grace_period_seconds > 0 ? cfg->grace_period_seconds : 3;

	ppp_session_t *session = NULL;
	switch (ppp_session_open(&pc, &session)) {
	case PPP_SESSION_OK:
		break;
	case PPP_SESSION_EXITED_EARLY:
		return CONNECTIVITY_OPEN_EXITED_EARLY;
	case PPP_SESSION_BAD_CONFIG:
		return CONNECTIVITY_OPEN_BAD_TARGET;
	default:
		return CONNECTIVITY_OPEN_SPAWN_FAILED;
	}

	out->type = SYNCD_TRANSPORT_USB_SERIAL;
	snprintf(out->provider_id, sizeof(out->provider_id), "%s", USB_SERIAL_PROVIDER_NAME);
	snprintf(out->adapter_id, sizeof(out->adapter_id), "%s",
		target->adapter_id ? target->adapter_id : target->device_path);
	snprintf(out->tty_path, sizeof(out->tty_path), "%s", target->device_path);
	snprintf(out->local_ip, sizeof(out->local_ip), "%s", local_ip);
	snprintf(out->remote_ip, sizeof(out->remote_ip), "%s", remote_ip);
	out->has_ip = false; /* only after wait_ready(): these are what we TOLD pppd, not yet verified */
	out->provider_context = session;
	return CONNECTIVITY_OPEN_OK;
}

static bool usb_wait_ready(void *ctx, syncd_connection_t *conn, int timeout_seconds)
{
	(void)ctx;
	ppp_session_t *s = conn->provider_context;
	if (!s || !ppp_session_wait_ready(s, timeout_seconds))
		return false;
	snprintf(conn->interface_name, sizeof(conn->interface_name), "%s", ppp_session_interface(s));
	conn->has_ip = true;
	return true;
}

static bool usb_is_alive(void *ctx, syncd_connection_t *conn)
{
	(void)ctx;
	return ppp_session_is_alive(conn->provider_context);
}

static void usb_close(void *ctx, syncd_connection_t *conn)
{
	(void)ctx;
	ppp_session_close(conn->provider_context);
	conn->provider_context = NULL;
	conn->has_ip = false;
}

static int usb_address_slot_hint(void *ctx, const connectivity_target_t *target)
{
	(void)ctx;
	if (!target || !target->device_path)
		return -1;
	return usb_serial_devnum(target->device_path);
}

static long usb_process_id(void *ctx, const syncd_connection_t *conn)
{
	(void)ctx;
	return conn && conn->provider_context ? (long)ppp_session_pid(conn->provider_context) : -1;
}

static const connectivity_provider_ops_t g_ops = {
	.name = USB_SERIAL_PROVIDER_NAME,
	.transport = SYNCD_TRANSPORT_USB_SERIAL,
	.capabilities = CONNECTIVITY_CAP_HAS_TTY | CONNECTIVITY_CAP_PPP_LINK | CONNECTIVITY_CAP_NEEDS_CONNECT_HELPER,
	.open = usb_open,
	.wait_ready = usb_wait_ready,
	.is_alive = usb_is_alive,
	.close = usb_close,
	.address_slot_hint = usb_address_slot_hint,
	.process_id = usb_process_id,
};

const connectivity_provider_ops_t *usb_serial_provider_ops(void)
{
	return &g_ops;
}
