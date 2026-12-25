/* SPDX-License-Identifier: MIT */
/*
 * usb_serial_provider.h — the CE3/HPC2000 USB-serial (ipaq) cradle provider.
 *
 * Owns everything that is specific to this transport and used to be baked
 * into ppp_link.c: tty-name -> device-number -> address scheme (including the
 * ttyS +120 offset), the 115200 serial speed, the "syncd" pppd peer
 * (which carries noauth/connect/crtscts/nodetach/noipv6 and the legacy
 * CLIENT/CLIENTSERVER connect helper), and the ms-dns hand-off of the host's
 * PPP address as the device's DNS server (IPCP, the standard mechanism).
 *
 * Addresses: since Phase 2 the address allocator (connectivity/network/
 * address_allocator.h) is the source of address pairs. The caller passes the
 * leased pair in connectivity_target_t.local_ip/remote_ip, using
 * usb_serial_devnum() only as the allocator's legacy slot hint, so the Jornada
 * keeps 192.168.131.1 <-> 192.168.131.129. usb_serial_addresses() remains as
 * the fallback for callers that pass no pair (the old ppp_link_open()).
 *
 * No forwarding, NAT or DNS-service code lives here or in ppp_session: those
 * are network_manager's job, applied to the established link.
 */
#ifndef SYNCD_USB_SERIAL_PROVIDER_H
#define SYNCD_USB_SERIAL_PROVIDER_H

#include "../provider.h"

#define USB_SERIAL_PROVIDER_NAME "usb-serial"
#define USB_SERIAL_DEFAULT_BASE_NETWORK "192.168.131"

typedef struct {
	const char *pppd_path;     /* NULL -> "pppd" */
	const char *base_network;  /* NULL -> USB_SERIAL_DEFAULT_BASE_NETWORK */
	const char *link_name;     /* default pppd linkname when the target gives none */
	const char *peer_name;     /* NULL -> compile-time default (see .c) */
	const char *speed;         /* NULL -> "115200" */
	int grace_period_seconds;  /* <=0 -> 3 */
} usb_serial_config_t;

void usb_serial_config_defaults(usb_serial_config_t *config);

/* Register with connectivity_registry_register(usb_serial_provider_ops(), &config);
 * the config must outlive the registration. */
const connectivity_provider_ops_t *usb_serial_provider_ops(void);

/* Trailing digit run of the tty basename (+120 for ttyS*); -1 if none. */
int usb_serial_devnum(const char *device_path);

/* <base>.<devnum+1> / <base>.<devnum+129>; each buffer needs 32 bytes. */
void usb_serial_addresses(int devnum, const char *base_network, char local_ip_out[32], char remote_ip_out[32]);

#endif
