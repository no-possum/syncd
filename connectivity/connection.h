/*
 * connection.h — the transport-neutral description of an established
 * (or establishing) device link. Everything above the connectivity layer
 * (session_orchestrator, RAPI, RRA, the network manager) consumes this and
 * never needs to know whether the link is a USB-serial cradle, an IrCOMM
 * TTY, or a native netdev.
 *
 * Deliberate rules:
 *  - tty_path is OPTIONAL (empty for providers with no TTY). Nothing
 *    downstream may require it.
 *  - local_ip/remote_ip are what RAPI (remote) and RRA (local: it binds its
 *    listener on the PPP local address, port 5678) need. They are filled when
 *    the provider decides them, but only trustworthy once has_ip is true.
 *  - has_ip becomes true only after the provider's wait_ready() succeeded.
 *  - Device identity is NOT here: a nickname or TTY is not an identity. The
 *    registry's pseudo-GUID/partnership data stays authoritative.
 */
#ifndef SYNCE_REVISITED_CONNECTION_H
#define SYNCE_REVISITED_CONNECTION_H

#include <stdbool.h>
#include <stddef.h>

typedef enum {
	SYNCE_TRANSPORT_UNKNOWN = 0,
	SYNCE_TRANSPORT_USB_SERIAL,
	SYNCE_TRANSPORT_SERIAL,
	SYNCE_TRANSPORT_IRDA_IRCOMM, /* reserved: IrDA is scaffolded, not implemented */
	SYNCE_TRANSPORT_IRDA_IRNET,  /* reserved */
	SYNCE_TRANSPORT_IRDA_IRLAN,  /* reserved */
	SYNCE_TRANSPORT_IP,
} synce_transport_type_t;

typedef struct synce_connection {
	synce_transport_type_t type;
	char provider_id[64];     /* registry name of the provider that owns this connection */
	char adapter_id[128];     /* physical adapter (e.g. the tty or a USB path); informational */
	char interface_name[32];  /* netdev carrying the link, e.g. "ppp0"; set once ready */
	char tty_path[128];       /* "" when the provider has no TTY */
	char local_ip[46];        /* host side; RRA binds here */
	char remote_ip[46];       /* device side; RAPI connects here */
	bool has_ip;              /* link verified up and addresses installed */
	void *provider_context;   /* owned by the provider; opaque to everyone else */
} synce_connection_t;

const char *synce_transport_name(synce_transport_type_t type);

/* Short human/registry-friendly description, e.g. "usb-serial:/dev/ttyUSB0".
 * Suitable for device_profile_t.transport_hint. Always NUL-terminates. */
void synce_connection_describe(const synce_connection_t *conn, char *out, size_t out_size);

#endif
