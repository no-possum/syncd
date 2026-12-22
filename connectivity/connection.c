#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "connection.h"

#include <stdio.h>

const char *synce_transport_name(synce_transport_type_t type)
{
	switch (type) {
	case SYNCE_TRANSPORT_USB_SERIAL:  return "usb-serial";
	case SYNCE_TRANSPORT_SERIAL:      return "serial";
	case SYNCE_TRANSPORT_IRDA_IRCOMM: return "irda-ircomm";
	case SYNCE_TRANSPORT_IRDA_IRNET:  return "irda-irnet";
	case SYNCE_TRANSPORT_IRDA_IRLAN:  return "irda-irlan";
	case SYNCE_TRANSPORT_IP:          return "ip";
	case SYNCE_TRANSPORT_UNKNOWN:     break;
	}
	return "unknown";
}

void synce_connection_describe(const synce_connection_t *conn, char *out, size_t out_size)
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
	snprintf(out, out_size, "%s:%s", synce_transport_name(conn->type), where);
}
