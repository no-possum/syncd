/* SPDX-License-Identifier: MIT */
/*
 * ppp_link.h — brings up a PPP link over a serial or USB-serial tty, the
 * missing piece between "a candidate tty exists" and "transport/control's
 * DCCM connection has an IP to talk to" (architecture doc §2.3).
 *
 * Confirmed directly from source, Tier 1:
 *   - synceconnector.py.in's serial_get_devnum()/serial_get_address()/
 *     serial_start_device() — the exact pppd invocation and the
 *     device-number -> IP-address scheme.
 *   - synce-serial-chat.c — pppd's "connect" program: not a chat script at
 *     all, just a fixed 6-byte "CLIENT" / 12-byte "CLIENTSERVER" handshake
 *     (see serial_connect_helper.c, this module's from-scratch
 *     reimplementation of the same protocol).
 *
 * Confirmed pppd invocation shape (serial_start_device()):
 *   pppd <device> 115200 connect <connect-helper> <local_ip>:<remote_ip> \
 *        ms-dns <local_ip> nodefaultroute noauth local crtscts \
 *        linkname <linkname>
 *
 * Address scheme (serial_get_devnum()/serial_get_address()): a per-device
 * offset is extracted from the trailing digits of the tty's name (e.g. 0
 * for ttyUSB0), then local_ip = <base>.<devnum+1>, remote_ip =
 * <base>.<devnum+129>, with base defaulting to the original's "192.168.131"
 * (kept as the default here for compatibility, but a caller-supplied
 * parameter, not hardcoded — see rapi_link_open()'s base_network argument).
 *
 * Deliberate deviations from the reference, documented rather than silent:
 *   1. Real serial ports (ttyS*) get devnum+120 in the original, to avoid
 *      colliding with USB numbering — but its regex is matched against the
 *      full device path (e.g. "/dev/ttyS1"), which never actually starts
 *      with "ttyS" once the "/dev/" prefix is included, so that offset
 *      looks like it never fires in practice. This rewrite checks the
 *      basename instead, so the offset behaves as originally intended.
 *   2. pppd normally double-forks into the background once the link comes
 *      up (the original's serial_start_device() just waits for that first,
 *      short-lived process to exit 0 and calls it done). This module passes
 *      "nodetach" instead and keeps the pppd process as a direct child, so
 *      the daemon owns its lifecycle (can kill(pid, SIGTERM) directly) —
 *      matching the architecture's "daemon owns the connection" model
 *      rather than the original's pidfile-based bookkeeping.
 *   3. "Link is up" confirmation: ppp_link_open() itself only offers a
 *      grace-period heuristic (pppd still running after N seconds) — a
 *      real, stronger confirmation exists and is implemented separately as
 *      ppp_link_wait_for_address(), a direct port of the bind-probe
 *      technique confirmed in synce-device-manager.c's
 *      synce_device_manager_check_interface_cb(). See that function's own
 *      doc comment for the citation and exact mechanism. Call both: the
 *      grace period catches an immediate spawn/connect-script failure
 *      quickly, the bind-probe confirms IPCP actually completed.
 *
 * Also confirmed directly from synce-device-manager.c, and important
 * enough to flag prominently: for the legacy/serial path (this project's
 * actual target), the host does NOT send any trigger byte to wake the
 * device up — that only happens for RNDIS devices: the original calls
 * synce_trigger_connection() only "if (deventry->rndis)", logging
 * "NOT triggering connection" in the else branch otherwise. For a legacy
 * device, completing the RAS/PPP "dial-up" IS the trigger — the CE side
 * tries reaching the other end of the point-to-point link on its own once
 * IPCP is up. Anything built on top of this module for the legacy path
 * should NOT call transport/control's dccm_send_trigger() at all; it
 * should just have a listener ready and wait. (identity/
 * session_orchestrator.c has been updated accordingly — see its own note
 * on this.)
 *
 * Not yet handled: real hardware confirmed the device disconnects ~5s after
 * USB enumeration if nothing on the host side responds. Whatever calls
 * ppp_link_open() (the hotplug/identity-resolution layer, next after this)
 * needs to react to a new candidate tty promptly — this module doesn't
 * enforce that timing itself, it just needs to be fast when called.
 */
#ifndef SYNCD_PPP_LINK_H
#define SYNCD_PPP_LINK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

/* Default matching the original's DEFAULT_SERIAL_NETWORK. */
#define PPP_LINK_DEFAULT_BASE_NETWORK "192.168.131"

/* Extracts the trailing digit run from `device_path`'s basename (e.g. 0 for
 * "/dev/ttyUSB0"), adding 120 if the basename starts with "ttyS" (see
 * deviation §1 above). Returns -1 if no trailing digits are found. */
int ppp_serial_devnum(const char *device_path);

/* Fills local_ip/remote_ip (each must have room for at least 32 bytes, e.g.
 * "255.255.255.255\0") per the confirmed address scheme: <base>.<devnum+1>
 * and <base>.<devnum+129>. base_network defaults to
 * PPP_LINK_DEFAULT_BASE_NETWORK if NULL. */
void ppp_link_addresses(int devnum, const char *base_network, char local_ip_out[32], char remote_ip_out[32]);

typedef struct ppp_link ppp_link_t;

typedef enum {
	PPP_LINK_OK,
	PPP_LINK_SPAWN_FAILED,   /* fork()/exec() itself failed */
	PPP_LINK_EXITED_EARLY,   /* pppd exited before the grace period elapsed — see .c for what that means */
} ppp_link_open_result_t;

/*
 * Brings up pppd on `device_path` using the addresses derived from
 * ppp_serial_devnum()/ppp_link_addresses() (base_network may be NULL for
 * the default), spawned with `linkname` and `connect_helper_path` (the
 * syncd-serial-connect-equivalent binary — see serial_connect_helper.c).
 * pppd_path may be NULL to search $PATH for "pppd".
 *
 * "Link is up" confirmation here is a grace-period heuristic: pppd is given
 * `grace_period_seconds` to still be running (not yet exited) before this
 * returns PPP_LINK_OK. That's necessary-but-not-sufficient for a real IPCP
 * negotiation having completed — it only rules out immediate spawn/connect-
 * script/permission failures. Treat local_ip/remote_ip as "what we told
 * pppd to use" (this is a static point-to-point link, not DHCP, so pppd
 * isn't choosing anything), not as confirmed-negotiated values, until
 * real-hardware testing can watch traffic actually flow over them.
 *
 * On any failure, *out_link is left NULL.
 */
ppp_link_open_result_t ppp_link_open(const char *device_path, const char *base_network, const char *linkname,
	const char *pppd_path, const char *connect_helper_path, int grace_period_seconds, ppp_link_t **out_link);

/*
 * Phase 2: same as ppp_link_open(), but with the address pair supplied by the
 * caller (leased from connectivity/network/address_allocator) instead of
 * being derived from the tty name. With the default pool and legacy profile
 * the pair for /dev/ttyUSB0 is the same 192.168.131.1/192.168.131.129, and
 * the pppd command line is byte-for-byte what ppp_link_open() produces.
 */
ppp_link_open_result_t ppp_link_open_with_addresses(const char *device_path, const char *local_ip,
	const char *remote_ip, const char *linkname, const char *pppd_path, int grace_period_seconds,
	ppp_link_t **out_link);

/* Name of the netdev carrying the link's local address (e.g. "ppp0"). Only
 * meaningful after ppp_link_wait_for_address() succeeded. false if not found. */
bool ppp_link_interface(const ppp_link_t *link, char *out_name, size_t out_size);

/* Sends SIGTERM to the owned pppd child and waits (bounded) for it to exit. */
void ppp_link_close(ppp_link_t *link);

/*
 * Polls (via repeated bind() attempts to `ip`, port 990) until the OS
 * reports that address as actually bindable, or `timeout_seconds` elapses.
 *
 * This directly reimplements the technique confirmed in
 * synce-device-manager.c's synce_device_manager_check_interface_cb(): the
 * original's real "has IPCP actually finished" signal is not a grace
 * period at all — it's simply "can I bind a TCP socket to the ppp-assigned
 * local address yet?" A failed bind (typically EADDRNOTAVAIL) means the
 * kernel hasn't installed that address on any interface; success means it
 * has. Port 990 specifically is what the original probes, so this does
 * the same rather than an arbitrary port — the moment the address is
 * installed, every port on it becomes bindable at once, but there's no
 * reason to diverge from the confirmed reference for no benefit.
 *
 * The original polls every 100ms with NO timeout at all — it waits
 * indefinitely for a device that may simply never finish connecting. This
 * function keeps the same 100ms interval but adds a bounded
 * `timeout_seconds`, since a daemon willing to block forever on one device
 * is a liveness risk this project isn't willing to accept silently. This
 * is a deliberate, documented deviation, not an oversight.
 *
 * This is a considerably stronger signal than ppp_link_open()'s own
 * grace-period heuristic and should be called after it, before treating a
 * link as genuinely ready for the identity-resolution layer.
 */
/* Same as ppp_link_wait_for_address(), but against an explicit port instead
 * of the fixed probe port (990). ppp_link_wait_for_address() is just this
 * with port=990 — mirrors rapi_session.h's rapi_session_open_at() pattern,
 * for the same reason: binding 990 requires root, which tests don't have. */
bool ppp_link_wait_for_address_at(const char *ip, uint16_t port, int timeout_seconds);

bool ppp_link_wait_for_address(const char *ip, int timeout_seconds);

const char *ppp_link_local_ip(const ppp_link_t *link);
const char *ppp_link_remote_ip(const ppp_link_t *link);
pid_t ppp_link_pid(const ppp_link_t *link);

/* True if the owned pppd child is still running (a non-blocking check —
 * does not reap a genuinely exited child if pppd exits after open()
 * succeeded; call ppp_link_close() to reap and release everything). */
bool ppp_link_is_alive(ppp_link_t *link);

#endif /* SYNCD_PPP_LINK_H */
