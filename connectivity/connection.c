/* SPDX-License-Identifier: MIT */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "connection.h"

#include <stdio.h>

const char *syncd_transport_name(syncd_transport_type_t type)
{
	switch (type) {
	case SYNCD_TRANSPORT_USB_SERIAL:  return "usb-serial";
	case SYNCD_TRANSPORT_SERIAL:      return "serial";
	case SYNCD_TRANSPORT_IRDA_IRCOMM: return "irda-ircomm";
	case SYNCD_TRANSPORT_IRDA_IRNET:  return "irda-irnet";
	case SYNCD_TRANSPORT_IRDA_IRLAN:  return "irda-irlan";
	case SYNCD_TRANSPORT_IP:          return "ip";
	case SYNCD_TRANSPORT_UNKNOWN:     break;
	}
	return "unknown";
}

void syncd_connection_describe(const syncd_connection_t *conn, char *out, size_t out_size)
{
	if (!out || out_size == 0)
		return;
	if (!conn) {
		snprintf(out, out_size, "unknown");
		return;
	}
	const char *where = conn->tty_path[0] ? conn->tty_path
		: conn->interface_name[0] ? conn->interface_name
		: conn->adapter_id[0] ? conn->adapter_id : "?";
	snprintf(out, out_size, "%s:%s", syncd_transport_name(conn->type), where);
}
