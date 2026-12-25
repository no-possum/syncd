/* SPDX-License-Identifier: MIT */
/*
 * ppp_link.c — COMPATIBILITY SHIM over the connectivity layer.
 *
 * The real implementation moved: generic PPP process management is
 * connectivity/ppp/ppp_session.c; everything specific to the USB-serial
 * cradle (tty numbering, address scheme, 115200, the syncd peer and
 * connect helper) is connectivity/providers/usb_serial/. This file keeps the
 * old ppp_link_* API alive so syncd/main.c and test_ppp_link.c work unchanged
 * during the migration. New code should use the provider interface.
 *
 * connect_helper_path remains unused, as it already was: the peers file bakes
 * the installed helper path in (see ppp_link.h's deviation §4).
 */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "ppp_link.h"
#include "../../connectivity/ppp/ppp_session.h"
#include "../../connectivity/providers/provider.h"
#include "../../connectivity/providers/usb_serial/usb_serial_provider.h"

#include <stdlib.h>
#include <string.h>

struct ppp_link {
	syncd_connection_t conn;
};

int ppp_serial_devnum(const char *device_path)
{
	return usb_serial_devnum(device_path);
}

void ppp_link_addresses(int devnum, const char *base_network, char local_ip_out[32], char remote_ip_out[32])
{
	usb_serial_addresses(devnum, base_network, local_ip_out, remote_ip_out);
}

static ppp_link_open_result_t open_common(const char *device_path, const char *base_network,
	const char *local_ip, const char *remote_ip, const char *linkname, const char *pppd_path,
	int grace_period_seconds, ppp_link_t **out_link)
{
	*out_link = NULL;

	usb_serial_config_t cfg;
	usb_serial_config_defaults(&cfg);
	cfg.pppd_path = pppd_path;
	if (base_network)
		cfg.base_network = base_network;
	cfg.grace_period_seconds = grace_period_seconds;

	connectivity_target_t target = { .adapter_id = NULL, .device_path = device_path, .link_name = linkname,
		.local_ip = local_ip, .remote_ip = remote_ip };

	ppp_link_t *link = calloc(1, sizeof(*link));
	if (!link)
		return PPP_LINK_SPAWN_FAILED;

	switch (usb_serial_provider_ops()->open(&cfg, &target, &link->conn)) {
	case CONNECTIVITY_OPEN_OK:
		*out_link = link;
		return PPP_LINK_OK;
	case CONNECTIVITY_OPEN_EXITED_EARLY:
		free(link);
		return PPP_LINK_EXITED_EARLY;
	default:
		free(link);
		return PPP_LINK_SPAWN_FAILED;
	}
}

ppp_link_open_result_t ppp_link_open(const char *device_path, const char *base_network, const char *linkname,
	const char *pppd_path, const char *connect_helper_path, int grace_period_seconds, ppp_link_t **out_link)
{
	(void)connect_helper_path;
	return open_common(device_path, base_network, NULL, NULL, linkname, pppd_path, grace_period_seconds, out_link);
}

ppp_link_open_result_t ppp_link_open_with_addresses(const char *device_path, const char *local_ip,
	const char *remote_ip, const char *linkname, const char *pppd_path, int grace_period_seconds,
	ppp_link_t **out_link)
{
	if (!local_ip || !remote_ip) {
		*out_link = NULL;
		return PPP_LINK_SPAWN_FAILED;
	}
	return open_common(device_path, NULL, local_ip, remote_ip, linkname, pppd_path, grace_period_seconds, out_link);
}

bool ppp_link_interface(const ppp_link_t *link, char *out_name, size_t out_size)
{
	return link && ppp_session_resolve_interface(link->conn.local_ip, out_name, out_size);
}

void ppp_link_close(ppp_link_t *link)
{
	if (!link)
		return;
	usb_serial_provider_ops()->close(NULL, &link->conn);
	free(link);
}

bool ppp_link_wait_for_address_at(const char *ip, uint16_t port, int timeout_seconds)
{
	return ppp_session_wait_for_address_at(ip, port, timeout_seconds);
}

bool ppp_link_wait_for_address(const char *ip, int timeout_seconds)
{
	return ppp_session_wait_for_address_at(ip, PPP_SESSION_PROBE_PORT, timeout_seconds);
}

const char *ppp_link_local_ip(const ppp_link_t *link)  { return link->conn.local_ip; }
const char *ppp_link_remote_ip(const ppp_link_t *link) { return link->conn.remote_ip; }

pid_t ppp_link_pid(const ppp_link_t *link)
{
	return ppp_session_pid(link->conn.provider_context);
}

bool ppp_link_is_alive(ppp_link_t *link)
{
	return usb_serial_provider_ops()->is_alive(NULL, &link->conn);
}
