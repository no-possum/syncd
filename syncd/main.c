/* SPDX-License-Identifier: MIT */
/*
 * syncd — daemon entry point.
 *
 * Two modes:
 *
 *   syncd --tty /dev/ttyUSB0 [--profile-dir DIR] [--connect-helper PATH] [--pppd PATH]
 *   syncd --scan [--profile-dir DIR] ...
 *       One-shot mode: exactly the flow that was first proven end-to-end
 *       against a real Jornada 728 (hotplug_scan -> pppd up -> IPCP wait ->
 *       a shared DCCM listener -> identity resolution -> interactive
 *       password retry -> keepalive loop until Ctrl+C; since Phase 3 run by
 *       device_session_run() through the connectivity manager). Kept
 *       unchanged in behavior — this is
 *       the manual/debug path, mirroring the original's standalone
 *       `synce-serial` tool for devices/situations that don't go through
 *       udev automatically.
 *
 *   syncd --daemon [--control-socket PATH] [--profile-dir DIR] ...
 *       Persistent mode: waits on a Unix control socket for ATTACH/REMOVE
 *       notifications (meant to come from a udev RUN+= shim forwarding
 *       $DEVPATH/$DEVNAME — see 85-synce_rules.in and synce-udev-serial.in
 *       for the reference shape this is meant to sit behind), and runs each
 *       attached device's session on its own thread so multiple devices can
 *       be held at once. See "Concurrency model" below.
 *
 * Concurrency model, and why it looks like this:
 *
 * ppp_link_open()/ppp_link_wait_for_address()/session_orchestrator_resolve()
 * are all synchronous, blocking calls with their own internal timeouts —
 * that's fine for one-shot mode (the process's only job), but calling any
 * of them directly from a single central event loop would stall every OTHER
 * device's handling for as long as one device's bring-up takes. Rather than
 * rewriting those already-proven-against-real-hardware primitives as a
 * non-blocking state machine (a much bigger, riskier change than "build the
 * daemon loop"), each attached device gets its own thread that runs the
 * exact same blocking sequence one-shot mode already proved out. The main
 * thread's only job in daemon mode is: accept control-socket notifications,
 * spawn/signal per-device threads, and handle graceful shutdown.
 *
 * One real race this introduces, and how it's handled: dccm_control.h's
 * shared-listener-plus-peer-IP-filtering design ("this project's current
 * approach") assumes only one negotiation is consuming the listener's
 * accept() queue at a time — dccm_listener_accept_from() will accept AND
 * CLOSE any connection from an unexpected peer, so two threads calling it
 * concurrently on the same shared listener could have one thread steal and
 * destroy another device's inbound callback. g_bringup_lock below
 * serializes just that phase (ppp_link_open through
 * session_orchestrator_resolve) across sessions; the long-lived keepalive
 * phase afterwards is fully independent per device (each has its own
 * accepted fd) and runs concurrently. The real fix is giving the shared
 * listener a single dedicated owner that demuxes accepted connections by
 * peer IP against a table of in-flight devices, rather than letting each
 * device's thread call accept-and-filter directly — not done here, to avoid
 * changing dccm_control.h's already-tested contract while getting the first
 * working multi-device daemon loop in place.
 *
 * Disconnect detection deliberately does NOT link libudev, matching
 * hotplug_scan.h's own documented reason for avoiding that dependency for
 * attach detection. A physically-removed device kills pppd's tty out from
 * under it, so ppp_link_is_alive() already tells us; dccm_control_conn_
 * ping_timed_out() and a DCCM-connection EOF are the other two organic
 * signals — together at least as reliable as the original's GUdevClient
 * remove-event (they also catch a wedged driver that never actually
 * unplugs). A REMOVE message on the control socket (once the udev shim
 * exists) is layered on top purely as a fast-path proactive-teardown
 * trigger, not the source of truth — this mirrors synce-device-manager.c's
 * own explicit preference for trusting direct monitoring over an external
 * script's signal, just with different substrate.
 *
 * NEED_PASSWORD in daemon mode: a session thread has no terminal to prompt
 * on, so it publishes itself as waiting in the session directory
 * (identity/session_directory.h) and waits --password-wait seconds for
 * `syncd password provide` to hand it one over the control socket
 * (syncd/control_server.h). No password in time, or too many wrong ones:
 * it disconnects, as before.
 *
 * `syncd <command>` (first argument a word, not an option) is the
 * housekeeping CLI — status, devices, passwords, partnerships, sync
 * preferences — and never starts a daemon: see cli/syncd_cli.c.
 *
 * RAPI (API_ROADMAP.md Milestone 2): once the DCCM control handshake
 * reaches CONNECTED/AUTHENTICATED, run_device_session() now opens the
 * port-990 rapi_session_t itself and runs a CeGetVersionEx probe — no
 * more manually launching rapi-get-version by hand after the fact. Reuses
 * whatever password/key the DCCM connection already negotiated
 * (dccm_control_conn_cached_password()/_pw_key()), per RE findings §5
 * item 2 (rapi_session.h: the port-990 password check is a SEPARATE
 * exchange from port 5679's, but with the same key). The rapi_session_t
 * is closed alongside the DCCM connection in the same teardown path; nothing
 * yet reads its liveness in the keepalive loop below (a dead RAPI session
 * with a still-healthy DCCM connection isn't detected until the next op
 * call fails) — a gap to close once rapi/ops has more than a health probe
 * worth polling.
 *
 * FUSE (Milestone 4): once M2's probe-and-close cycle above finishes,
 * run_device_session() spawns a `rapi-fuse` child process (identity/
 * fuse_mount.h — same fork+exec-and-own-the-pid pattern ppp_link.c already
 * applies to pppd) mounting the device read-only under
 * /run/media/<mount-user>/ (see resolve_mount_user() below), with
 * "-o allow_other" so the mount is actually readable by whoever that user
 * is and not just by root, which is who syncd itself runs as. This
 * is supervised: it is only attempted once a RAPI session can actually be
 * opened, the child must survive a short settle window, and if it dies (or
 * never gets going) the keepalive tick cleans up after it (including any
 * stale mount) and retries, throttled and bounded. Concurrent RAPI sessions
 * are confirmed on real hardware (a persistent rapi-fuse session alongside
 * rapi-cedb runs, 2026-10-13), so the mount no longer needs to wait for the
 * probe session to close. The RAPI session handed to the keepalive loop is
 * still not monitored beyond the supervised mount.
 *
 * Network services (networking guide Phase 2): the address pair for a link
 * now comes from the network manager's address allocator (legacy profile:
 * /dev/ttyUSB0 still gets 192.168.131.1 <-> 192.168.131.129, and pppd's
 * command line is unchanged). Once a device has reached CONNECTED/
 * AUTHENTICATED, its PPP interface is registered with the network manager
 * (connectivity/network/network_manager.h), which — only if configured, all
 * of it is off by default — enables forwarding, masquerading and DNS
 * forwarding for that device through Syncd-owned firewall state. None of that
 * lives in the PPP provider, and none of it can fail a session: a network
 * problem is logged as a degraded status and RAPI/FUSE carry on. Internet
 * sharing is deliberately not started before authentication, so a device
 * that never gets past the password prompt is not routed anywhere.
 *
 * Unified device-session lifecycle (networking guide Phase 3): this file is
 * now the supervisor only. What used to be run_device_session() here lives in
 * syncd/device_session.c, and everything it did to bring a link up and down
 * (address lease, pppd, IPCP wait, network-manager registration, teardown
 * order) is the connectivity manager's job (connectivity/manager/
 * connectivity_manager.h), which selects a provider for each candidate
 * instead of this file calling ppp_link_* directly. What stays here:
 * process setup, configuration, the control socket, session slots, the
 * terminal password prompt for one-shot mode, and shutdown. The "Concurrency
 * model" above still holds; g_bringup_lock moved with the code it protects
 * (see device_session.h for its exact scope, which now really is "link
 * establishment through identity resolution"). Two devices that turn out to
 * be the same device are caught after identity resolution: the second
 * session ends and the first is kept.
 *
 * See README.md for the build order this fits into and what's still
 * missing.
 */
#define _DEFAULT_SOURCE
#include "device_session.h"
#include "../cli/syncd_cli.h"
#include "../connectivity/manager/connectivity_manager.h"
#include "../connectivity/network/network_manager.h"
#include "../connectivity/providers/usb_serial/usb_serial_provider.h"
#include "../identity/device_registry.h"
#include "../identity/profile_dir.h"
#include "../identity/hotplug_scan.h"
#include "../identity/session_directory.h"
#include "../support/log.h"
#include "../support/secure.h"
#include "../transport/control/dccm_control.h"
#include "../udev/syncd_control_socket.h"
#include "control_server.h"
#include "../api/api_runtime.h"
#include "../dav/dav_runtime.h"
#include "device_api.h"
#include "device_ops.h"
#include "operations.h"
#include "session_service.h"
#include "sync_service.h"
#include "../support/version_flag.h"

#include <fcntl.h>
#include <errno.h>
#include <sys/types.h>
#include <time.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <poll.h>
#include <termios.h>
#include <unistd.h>

static volatile sig_atomic_t g_shutdown_requested = 0;

static void handle_shutdown_signal(int sig)
{
	(void)sig;
	g_shutdown_requested = 1;
}

/* Recursively creates `path` (like `mkdir -p`), since the profile
 * directory (typically under $HOME) may not exist on a fresh setup and
 * device_registry.c itself deliberately doesn't create directories — it's
 * a pure store, not a setup tool. */
static int mkdir_p_for_profile_dir(const char *path)
{
	char buf[512];
	snprintf(buf, sizeof(buf), "%s", path);

	for (char *p = buf + 1; *p; p++) {
		if (*p == '/') {
			*p = '\0';
			mkdir(buf, 0700); /* ignore EEXIST; report nothing here, caller checks the final mkdir */
			*p = '/';
		}
	}
	return mkdir(buf, 0700) == 0 || errno == EEXIST ? 0 : -1;
}

/* Chooses the device-profile (and cached-password) directory: /var/lib/syncd/devices for root,
 * $HOME/.syncd/devices for anyone else. It does not depend on $HOME or $SUDO_USER for root, so the
 * same daemon uses the same directory whether it was started from a shell with sudo or by systemd.
 * See identity/profile_dir.h. Never /tmp: this directory holds cached device passwords. If the
 * chosen directory can't be created, main() fails rather than limping on. */
static void default_profile_dir(char *out, size_t out_size)
{
	profile_dir_default(geteuid() == 0, getenv("HOME"), out, out_size);
}

static void default_control_socket_path(char *out, size_t out_size)
{
	/* Fixed, well-known path rather than something under $HOME/profile_dir
	 * -- the udev notify shim runs inside udev's own minimal, sanitized
	 * environment where $HOME isn't reliably set the same way (or at all)
	 * as it is for a manually-run `sudo ./syncd --daemon`, so the two ends
	 * need to agree on a location that depends on neither's environment.
	 * See udev/syncd_control_socket.h. */
	snprintf(out, out_size, "%s", SYNCD_CONTROL_SOCKET_DEFAULT);
}

/* Reads a password from the terminal without echoing it, POSIX termios —
 * portable, no dependency on glibc's getpass() (deprecated/removed on some
 * libc implementations). */
static bool read_password_no_echo(char *out, size_t out_size)
{
	struct termios original, silent;
	if (tcgetattr(STDIN_FILENO, &original) != 0)
		return false;

	silent = original;
	silent.c_lflag &= ~ECHO;
	tcsetattr(STDIN_FILENO, TCSAFLUSH, &silent);

	printf("Password: ");
	fflush(stdout);
	bool ok = fgets(out, (int)out_size, stdin) != NULL;
	printf("\n");

	tcsetattr(STDIN_FILENO, TCSAFLUSH, &original);

	if (ok) {
		size_t len = strlen(out);
		while (len > 0 && (out[len - 1] == '\n' || out[len - 1] == '\r'))
			out[--len] = '\0';
	}
	return ok;
}

/* --- shared daemon state (daemon mode only) --- */

#define MAX_SESSIONS 16

typedef struct {
	bool in_use;
	char devpath[256];  /* udev DEVPATH — the session-identity key for REMOVE matching */
	char tty_path[128]; /* udev DEVNAME */
	pthread_t thread;
	volatile sig_atomic_t stop_requested;
	/* An ATTACH arrived while this slot was still winding down from a REMOVE
	 * (the Jornada's USB re-enumerates within seconds of dropping). It used
	 * to be dropped as "already active", so the device's real re-attach was
	 * lost; now the session thread restarts itself once it has exited. */
	volatile sig_atomic_t reattach_pending;
	/* Where this session is in the unified lifecycle, and — once identity
	 * resolution has run — which device it turned out to be. Written by the
	 * session thread's state hook under g_sessions_lock; for diagnostics. */
	device_session_state_t state;
	char device_name[128];
	char pseudo_guid[39];
	char transport[32];
} device_session_t;

static device_session_t g_sessions[MAX_SESSIONS];
static pthread_mutex_t g_sessions_lock = PTHREAD_MUTEX_INITIALIZER;

static int g_dccm_listener = -1;
static char g_profile_dir[512];
static const char *g_config_path; /* --config PATH, NULL = the default; the public API reads [api] and [store] from it */
/* SYNCD_SERIAL_CONNECT_PATH is baked in by CMakeLists.txt as the absolute
 * installed path (CMAKE_INSTALL_FULL_LIBEXECDIR/syncd/
 * syncd-serial-connect), the same way udev/85-syncd.rules.in
 * bakes in syncd-udev-notify's path — pppd's "connect" program is run
 * through /bin/sh -c, which only searches $PATH, and a libexec directory
 * is deliberately NOT on $PATH (it's not meant to be run by a user
 * directly), so a bare command name here silently fails to resolve except
 * by accident (e.g. running syncd from inside the build tree with that
 * directory manually added). Falls back to the bare name — relying on
 * $PATH, same as before — only for a manual, non-CMake build (see
 * README.md's `gcc` invocation), where there's no install step to bake a
 * path in from. --connect-helper still overrides either way. */
#ifndef SYNCD_SERIAL_CONNECT_PATH
#define SYNCD_SERIAL_CONNECT_PATH "syncd-serial-connect"
#endif
static const char *g_connect_helper = SYNCD_SERIAL_CONNECT_PATH; /* accepted for compatibility; the peers
                                                                    * file names the helper pppd runs */
static const char *g_pppd_path = NULL; /* NULL -> the usb-serial provider searches $PATH for "pppd" */

/* Connectivity manager: owns provider selection and every link's lifecycle
 * (address lease, pppd, readiness, network registration, teardown,
 * duplicate-device claims). Created in main() once g_network exists. The
 * usb-serial provider is the only one registered so far; IrDA providers
 * register after it when they exist (registration order = preference). */
static connectivity_manager_t *g_connectivity = NULL;
static usb_serial_config_t g_usb_serial_config;

/* Network services (address allocator + optional forwarding/NAT/DNS). Created
 * in main() from /etc/syncd/syncd.conf (or --config) plus the --net-* flags.
 * NULL only if it could not be created, in which case links fall back to
 * the pre-Phase-2 tty-derived addressing and no network services. Sessions
 * reach it through the connectivity manager. */
static network_manager_t *g_network = NULL;
static network_config_t g_net_config;

/* --no-rapi-probe: lets a real-hardware run isolate whether Milestone 2's
 * automatic RAPI session is what's implicated in a DCCM control connection
 * dying shortly after connecting (see the header comment above and the
 * 2026-09-25 real-Jornada-720 log this was added in response to) — run
 * once with this set and once without, same device, to see whether the
 * control connection's lifetime changes. Defaults on (the whole point of
 * Milestone 2 is that this doesn't need a flag in normal use). */
static bool g_rapi_probe_enabled = true;

/* RAPI_FUSE_PATH: same absolute-path-baked-in-by-CMake reasoning as
 * SYNCD_SERIAL_CONNECT_PATH above — rapi-fuse is fork+exec'd directly
 * (execl(), no shell), which resolves a bare command name via $PATH only,
 * and this project's install bindir isn't assumed to be on it. Falls back
 * to the bare name for a manual, non-CMake build. --fuse-path overrides
 * either way. */
#ifndef RAPI_FUSE_PATH
#define RAPI_FUSE_PATH "rapi-fuse"
#endif
static const char *g_rapi_fuse_path = RAPI_FUSE_PATH;

/* --no-fuse-mount: the FUSE layer is the newest, least hardware-proven
 * piece in this chain (see the header comment's M4 paragraph) — this is
 * the escape hatch for isolating it the same way --no-rapi-probe isolates
 * the M2 probe, without needing to rebuild to test with it disabled.
 * Defaults on for the same reason --no-rapi-probe defaults enabled: the
 * point of automatic integration is that no flag is needed in normal
 * use. */
static bool g_fuse_mount_enabled = true;

/* --fuse-read-only: the inverse of this file's earlier --fuse-read-write
 * opt-in. CeCreateDirectory/CeRemoveDirectory are now confirmed against a
 * real Jornada 720 (2026-09-26) — mkdir and rmdir through the mount both
 * round-tripped cleanly. The rest of file_ops.h's M5 verbs
 * (CeWriteFile/CeSetEndOfFile/CeMoveFile/CeCopyFile/CeSetFileAttributes)
 * were unexercised at that point; all of them have since been confirmed on
 * real hardware (2026-10-07). --fuse-read-only stays available to opt out. */
static bool g_fuse_read_write = true;

/* Real-hardware finding, 2026-09-26: with the mountpoint under
 * g_profile_dir (i.e. /root/.synce-revisited/... when run via sudo, which
 * is how this has been tested), the mount was reachable by root but
 * invisible and unreadable to whatever normal desktop user actually has
 * the device docked — /root itself is 0700, so no amount of permission
 * fixing on the mount's own files helps until something in the path down
 * to it is walkable by that user. --mount-user names who the mount should
 * be discoverable to; it defaults to $SUDO_USER (set by sudo itself, which
 * is how this project is actually being run today) and falls back to
 * "root" — i.e. today's already-broken behavior — only when neither is
 * available (e.g. a systemd-launched daemon with no sudo invoker at all).
 * A real fix for that case is out of scope here; it would mean asking
 * logind who owns the active graphical session rather than an env var. */
static const char *g_mount_user = NULL; /* resolved in main() once argv parsing has had a chance to override it */

static void resolve_mount_user(char *out, size_t out_size)
{
	if (g_mount_user) {
		snprintf(out, out_size, "%s", g_mount_user);
		return;
	}
	const char *sudo_user = getenv("SUDO_USER");
	snprintf(out, out_size, "%s", (sudo_user && sudo_user[0]) ? sudo_user : "root");
}

/* --rapi-wait: how long (seconds) to keep retrying a refused port-990
 * connection right after the DCCM handshake before giving up on the initial
 * probe. Real-hardware finding: the device's RAPI listener is not always up
 * the instant DCCM connects, and on at least one occasion stayed down for
 * longer than the old fixed 3-second window. The mount is NOT abandoned when
 * this expires — the supervision loop in run_device_session() keeps checking
 * and starts it as soon as the port answers. 0 means a single attempt. */
static int g_rapi_wait_seconds = 20;

/* --attach-settle: pause before a queued re-attach. The device needs time to
 * finish tearing down the previous ActiveSync/RAS session; reconnecting
 * immediately has coincided with the device's RAPI listener never coming
 * back. Tunable so the effect can be measured rather than guessed at. */
static int g_attach_settle_seconds = 10;

/* --password-wait: how long a daemon session whose device is locked waits
 * for `syncd password provide` before disconnecting. 0 restores the old
 * behaviour (disconnect at once). */
static int g_password_wait_seconds = 120;
#define PASSWORD_MAX_ATTEMPTS 3

/*
 * One-shot mode's answer to "the device wants a password": prompt on the
 * terminal, up to 3 attempts — a reasonable UX default; nothing in the
 * reference implementation prescribes a specific retry count. This is the
 * device session's obtain_password hook (see device_session.h); daemon
 * sessions have no terminal and use await_password_from_cli() below instead.
 */
static bool prompt_for_password(void *hook_ctx, const device_session_info_t *info, char *accepted,
	size_t accepted_size)
{
	(void)hook_ctx;
	for (int attempt = 0; attempt < 3; attempt++) {
		printf("[%s] device '%s' requires a password.\n", info->label, info->profile->name);
		char password[128];
		if (!read_password_no_echo(password, sizeof(password))) {
			fprintf(stderr, "[%s] failed to read password\n", info->label);
			sr_secure_zero(password, sizeof(password));
			return false;
		}

		bool correct = false;
		if (!dccm_control_conn_provide_password(info->control, password, &correct)) {
			fprintf(stderr, "[%s] I/O error while sending password\n", info->label);
			sr_secure_zero(password, sizeof(password));
			return false;
		}
		if (correct) {
			snprintf(accepted, accepted_size, "%s", password); /* device_session persists and wipes it */
			sr_secure_zero(password, sizeof(password));
			return true;
		}
		sr_secure_zero(password, sizeof(password));
		printf("[%s] incorrect password, try again (%d attempt(s) left).\n", info->label, 2 - attempt);
	}
	return false;
}

/*
 * Daemon mode's answer to the same question: publish the session as LOCKED
 * in the session directory and wait --password-wait seconds for
 * `syncd password provide` to hand a password over the control socket
 * (syncd/control_server.h). hook_ctx is the session's slot.
 */
static bool await_password_from_cli(void *hook_ctx, const device_session_info_t *info, char *accepted,
	size_t accepted_size);

/* Keeps the session directory (what `syncd status` and the housekeeping CLI
 * see) in step with a session's lifecycle. Called from both modes' state hooks. */
static void directory_state_hook(const device_session_info_t *info)
{
	if ((info->state == DEVICE_SESSION_AUTHENTICATED || info->state == DEVICE_SESSION_READY) &&
			info->profile && info->connection && info->control)
		session_directory_publish_profile(info->label, info->profile, info->connection->local_ip,
			info->connection->remote_ip, dccm_control_conn_pw_key(info->control), SESSION_STATE_READY);
	else if (info->state == DEVICE_SESSION_CLOSING || info->state == DEVICE_SESSION_CLOSED)
		session_directory_remove(info->label);
	/* public API: device.state / device.connected / device.disconnected events */
	syncd_api_runtime_device_state(info->label, device_session_state_name(info->state),
		info->profile ? info->profile->name : NULL, info->connection ? info->connection->local_ip : NULL,
		info->connection ? info->connection->remote_ip : NULL);
	session_service_device_state(info->label, device_session_state_name(info->state),
		info->profile ? info->profile->name : NULL, info->connection ? info->connection->local_ip : NULL,
		info->connection ? info->connection->remote_ip : NULL);
	if (info->state == DEVICE_SESSION_CLOSING || info->state == DEVICE_SESSION_CLOSED)
		operations_session_gone(info->label);
	/* sync engine: automatic run on "ready", cancel on "closing" */
	sync_service_device_state(info->label, device_session_state_name(info->state),
		info->profile ? info->profile->name : NULL);
}

static void one_shot_state_hook(void *hook_ctx, const device_session_info_t *info)
{
	(void)hook_ctx;
	directory_state_hook(info);
}

/* session.reconnect: the slot winds down as if the device had been removed and
 * starts again like a re-attach that arrived meanwhile (see session_thread_main). */
static session_reconnect_result_t reconnect_session(const char *session_id)
{
	session_reconnect_result_t r = SESSION_RECONNECT_NO_SESSION;
	pthread_mutex_lock(&g_sessions_lock);
	for (int i = 0; i < MAX_SESSIONS; i++) {
		device_session_t *slot = &g_sessions[i];
		if (!slot->in_use || strcmp(slot->tty_path, session_id) != 0)
			continue;
		if (slot->stop_requested || g_shutdown_requested) {
			r = SESSION_RECONNECT_BUSY;
			break;
		}
		sr_info("[%s] restarting the session on request", slot->tty_path);
		slot->reattach_pending = 1;
		slot->stop_requested = 1;
		r = SESSION_RECONNECT_OK;
		break;
	}
	pthread_mutex_unlock(&g_sessions_lock);
	return r;
}

/* The public API's device side: jobs, sessions, sync, device operations. All
 * of it needs the API; without it each part stays off. */
static void start_api_services(bool daemon)
{
	session_service_sources_t sources = {.connectivity = g_connectivity, .network = g_network,
		.reconnect = daemon ? reconnect_session : NULL};
	operations_start(); /* first: the others queue their work there */
	session_service_start(&sources);
	sync_service_start(g_profile_dir, g_config_path);
	device_api_start(g_profile_dir);
	device_ops_start(g_profile_dir, g_config_path);
}

/* Before syncd_api_runtime_stop(). */
static void stop_api_services(void)
{
	operations_stop();
	sync_service_stop();
	session_service_stop();
}

/* Resolved once in main(); the string device sessions mount under. */
static char g_mount_user_resolved[128];

/* The settings every device session shares, taken from the globals above.
 * The hooks differ per mode and are filled in by the callers. */
static void fill_session_config(device_session_config_t *config)
{
	device_session_config_defaults(config);
	config->connectivity = g_connectivity;
	config->dccm_listener = g_dccm_listener;
	config->profile_dir = g_profile_dir;
	config->network = g_network;
	config->rapi_probe_enabled = g_rapi_probe_enabled;
	config->rapi_wait_seconds = g_rapi_wait_seconds;
	config->fuse_mount_enabled = g_fuse_mount_enabled;
	config->fuse_read_write = g_fuse_read_write;
	config->rapi_fuse_path = g_rapi_fuse_path;
	config->mount_user = g_mount_user_resolved;
	config->shutdown_requested = &g_shutdown_requested;
}

/* A tty handed to us by udev, --scan or --tty. udev's rule and the scan both
 * match the USB-serial (ipaq) driver; a bare --tty leaves the transport open
 * and the connectivity manager picks the first provider that drives a tty. */
static void fill_tty_candidate(connectivity_candidate_t *candidate, syncd_transport_type_t transport,
	const char *adapter_id, const char *tty_path)
{
	memset(candidate, 0, sizeof(*candidate));
	candidate->transport = transport;
	candidate->adapter_id = adapter_id;
	candidate->device_path = tty_path;
}

/* --- daemon mode --- */

typedef struct {
	device_session_t *slot;
	char tty_path[128];
} session_ctx_t;

/* Device-session state hook for daemon sessions: mirrors the lifecycle
 * state (and, once known, the device identity) into the session's slot. */
static void slot_state_hook(void *hook_ctx, const device_session_info_t *info)
{
	device_session_t *slot = hook_ctx;
	directory_state_hook(info);
	pthread_mutex_lock(&g_sessions_lock);
	slot->state = info->state;
	if (info->connection)
		snprintf(slot->transport, sizeof(slot->transport), "%s", syncd_transport_name(info->connection->type));
	if (info->profile) {
		snprintf(slot->device_name, sizeof(slot->device_name), "%s", info->profile->name);
		snprintf(slot->pseudo_guid, sizeof(slot->pseudo_guid), "%s", info->profile->pseudo_guid);
	}
	if (info->state == DEVICE_SESSION_CLOSED) {
		slot->device_name[0] = '\0';
		slot->pseudo_guid[0] = '\0';
		slot->transport[0] = '\0';
	}
	pthread_mutex_unlock(&g_sessions_lock);
}

static bool await_password_from_cli(void *hook_ctx, const device_session_info_t *info, char *accepted,
	size_t accepted_size)
{
	device_session_t *slot = hook_ctx;
	if (g_password_wait_seconds <= 0 || !info->profile || !info->control)
		return false; /* --password-wait 0: disconnect at once, as before */

	/* control_server works on its own copy; device_session persists the
	 * accepted password itself, so no registry directory is passed here. */
	device_profile_t profile = *info->profile;
	syncd_api_runtime_password_needed(info->label, profile.name); /* public API: device.password_needed */
	bool ok = control_server_await_password(info->label, info->control, &profile,
		info->connection ? info->connection->local_ip : NULL,
		info->connection ? info->connection->remote_ip : NULL, NULL,
		g_password_wait_seconds, PASSWORD_MAX_ATTEMPTS, &slot->stop_requested, &g_shutdown_requested);
	if (ok)
		snprintf(accepted, accepted_size, "%s", profile.cached_password);
	sr_secure_zero(&profile, sizeof(profile));
	return ok;
}

static void *session_thread_main(void *arg)
{
	session_ctx_t *ctx = arg;
	device_session_t *slot = ctx->slot;
	char tty_path[128];
	snprintf(tty_path, sizeof(tty_path), "%s", ctx->tty_path);
	free(ctx);

	char devpath[256];
	pthread_mutex_lock(&g_sessions_lock);
	snprintf(devpath, sizeof(devpath), "%s", slot->devpath);
	pthread_mutex_unlock(&g_sessions_lock);

	for (;;) {
		device_session_config_t config;
		fill_session_config(&config);
		config.on_state = slot_state_hook;
		config.obtain_password = await_password_from_cli; /* no terminal: `syncd password provide` */
		config.hook_ctx = slot;

		connectivity_candidate_t candidate;
		fill_tty_candidate(&candidate, SYNCD_TRANSPORT_USB_SERIAL, devpath, tty_path);
		device_session_run(&config, &candidate, &slot->stop_requested);

		pthread_mutex_lock(&g_sessions_lock);
		bool again = slot->reattach_pending && !g_shutdown_requested;
		if (again) {
			slot->reattach_pending = 0;
			slot->stop_requested = 0;
			snprintf(tty_path, sizeof(tty_path), "%s", slot->tty_path);
		} else {
			slot->in_use = false;
		}
		pthread_mutex_unlock(&g_sessions_lock);
		if (!again)
			break;

		sr_info("[%s] re-attach queued during teardown; settling %ds before restarting",
			tty_path, g_attach_settle_seconds);
		for (int waited = 0; waited < g_attach_settle_seconds * 10; waited++) {
			if (g_shutdown_requested || slot->stop_requested)
				break;
			usleep(100 * 1000);
		}

		/* A REMOVE during the settle means the device is gone again. */
		pthread_mutex_lock(&g_sessions_lock);
		bool abandon = g_shutdown_requested || slot->stop_requested;
		if (abandon)
			slot->in_use = false;
		pthread_mutex_unlock(&g_sessions_lock);
		if (abandon)
			break;
	}
	return NULL;
}

static int run_daemon(const char *control_socket_path)
{
	signal(SIGINT, handle_shutdown_signal);
	signal(SIGTERM, handle_shutdown_signal);
	signal(SIGPIPE, SIG_IGN); /* a session's peer closing shouldn't kill the daemon */

	g_dccm_listener = dccm_listener_create(NULL); /* NULL: one shared listener across all devices, filtered
	                                                * by peer IP per session — see dccm_control.h */
	if (g_dccm_listener < 0) {
		fprintf(stderr, "failed to create shared DCCM listener on port %d\n", DCCM_PORT);
		return 1;
	}

	/* Ensure the socket's parent directory exists — mirrors --profile-dir's
	 * own mkdir -p handling in main(). A real systemd unit should prefer
	 * RuntimeDirectory=syncd instead (tmpfs-backed, auto-cleaned
	 * on stop/crash — see udev/syncd_control_socket.h); this just keeps a
	 * manual `sudo ./syncd --daemon` working without extra setup. */
	{
		char socket_dir[512];
		snprintf(socket_dir, sizeof(socket_dir), "%s", control_socket_path);
		char *slash = strrchr(socket_dir, '/');
		if (slash) {
			*slash = '\0';
			if (socket_dir[0] && mkdir_p_for_profile_dir(socket_dir) != 0)
				sr_warning("could not ensure control socket directory exists: %s", socket_dir);
		}
	}

	unlink(control_socket_path);
	int ctrl_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (ctrl_fd < 0) {
		fprintf(stderr, "socket(AF_UNIX) failed: %s\n", strerror(errno));
		close(g_dccm_listener);
		return 1;
	}

	struct sockaddr_un addr;
	memset(&addr, 0, sizeof(addr));
	addr.sun_family = AF_UNIX;
	snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", control_socket_path);
	if (bind(ctrl_fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
		fprintf(stderr, "failed to bind control socket %s: %s\n", control_socket_path, strerror(errno));
		close(ctrl_fd);
		close(g_dccm_listener);
		return 1;
	}
	chmod(control_socket_path, 0600); /* root-only for now — a multiplexed client protocol is a later phase */
	if (listen(ctrl_fd, 8) != 0) {
		fprintf(stderr, "listen() on control socket failed: %s\n", strerror(errno));
		close(ctrl_fd);
		close(g_dccm_listener);
		return 1;
	}

	printf("syncd daemon: control socket at %s, DCCM listener on port %d\n", control_socket_path, DCCM_PORT);
	/* The public API (api.sock) and the canonical store. Optional: if it
	 * cannot start, the reason is logged and everything else carries on. */
	syncd_api_runtime_start(g_config_path, g_profile_dir);
	device_ops_set_control_socket(control_socket_path);
	start_api_services(true);
	syncd_dav_runtime_start(g_config_path); /* CalDAV/CardDAV on the store; off unless [services.dav] enabled */
	printf("Waiting for ATTACH/REMOVE notifications (expects a udev shim forwarding $DEVPATH/$DEVNAME)...\n");

	while (!g_shutdown_requested) {
		struct pollfd pfd = { .fd = ctrl_fd, .events = POLLIN };
		int rc = poll(&pfd, 1, 1000); /* 1s tick so g_shutdown_requested actually gets checked */
		if (rc < 0) {
			if (errno == EINTR)
				continue;
			sr_error("poll() on control socket failed: %s", strerror(errno));
			break;
		}
		if (rc == 0 || !(pfd.revents & POLLIN))
			continue;

		int client = accept(ctrl_fd, NULL, NULL);
		if (client < 0)
			continue;
		fcntl(client, F_SETFD, FD_CLOEXEC);

		char line[512];
		ssize_t n = read(client, line, sizeof(line) - 1);
		if (n <= 0) {
			close(client);
			continue;
		}
		/* Query verbs from the `syncd <command>` CLI (STATUS, PASSWORD, PING)
		 * are answered on the same connection; ATTACH/REMOVE stay one-way. */
		bool was_query = control_server_try_handle(client, line, (size_t)n, g_profile_dir);
		close(client);
		if (was_query) {
			sr_secure_zero(line, sizeof(line)); /* a PASSWORD request carries a secret */
			continue;
		}
		line[n] = '\0';
		char *nl = strchr(line, '\n');
		if (nl)
			*nl = '\0';

		char verb[16] = "", devpath[256] = "", devname[128] = "";
		if (sscanf(line, "%15s %255s %127s", verb, devpath, devname) < 2) {
			sr_warning("control socket: malformed message '%s'", line);
			continue;
		}

		if (strcmp(verb, "ATTACH") == 0) {
			pthread_mutex_lock(&g_sessions_lock);
			bool duplicate = false;
			int free_slot = -1;
			for (int i = 0; i < MAX_SESSIONS; i++) {
				if (g_sessions[i].in_use && strcmp(g_sessions[i].devpath, devpath) == 0) {
					duplicate = true;
					break;
				}
				if (!g_sessions[i].in_use && free_slot < 0)
					free_slot = i;
			}
			if (duplicate) {
				device_session_t *dup = NULL;
				for (int i = 0; i < MAX_SESSIONS; i++)
					if (g_sessions[i].in_use && strcmp(g_sessions[i].devpath, devpath) == 0)
						dup = &g_sessions[i];
				if (dup && dup->stop_requested) {
					snprintf(dup->tty_path, sizeof(dup->tty_path), "%s", devname);
					dup->reattach_pending = 1;
					sr_info("control socket: ATTACH for %s while its previous session is still stopping — "
						"queued for restart", devpath);
				} else {
					sr_warning("control socket: ATTACH for already-active devpath %s, ignoring", devpath);
				}
				pthread_mutex_unlock(&g_sessions_lock);
				continue;
			}
			if (free_slot < 0) {
				sr_error("control socket: ATTACH for %s dropped, all %d session slots busy",
					devpath, MAX_SESSIONS);
				pthread_mutex_unlock(&g_sessions_lock);
				continue;
			}

			device_session_t *slot = &g_sessions[free_slot];
			slot->in_use = true;
			slot->stop_requested = 0;
			slot->reattach_pending = 0;
			slot->state = DEVICE_SESSION_CANDIDATE;
			slot->device_name[0] = slot->pseudo_guid[0] = slot->transport[0] = '\0';
			snprintf(slot->devpath, sizeof(slot->devpath), "%s", devpath);
			snprintf(slot->tty_path, sizeof(slot->tty_path), "%s", devname);
			pthread_mutex_unlock(&g_sessions_lock);

			session_ctx_t *ctx = malloc(sizeof(*ctx));
			ctx->slot = slot;
			snprintf(ctx->tty_path, sizeof(ctx->tty_path), "%s", devname);
			if (pthread_create(&slot->thread, NULL, session_thread_main, ctx) != 0) {
				sr_error("failed to spawn session thread for %s", devname);
				free(ctx);
				pthread_mutex_lock(&g_sessions_lock);
				slot->in_use = false;
				pthread_mutex_unlock(&g_sessions_lock);
				continue;
			}
			pthread_detach(slot->thread);
			sr_info("control socket: ATTACH %s (%s) -> session slot %d", devname, devpath, free_slot);

		} else if (strcmp(verb, "REMOVE") == 0) {
			pthread_mutex_lock(&g_sessions_lock);
			for (int i = 0; i < MAX_SESSIONS; i++) {
				if (g_sessions[i].in_use && strcmp(g_sessions[i].devpath, devpath) == 0) {
					sr_info("control socket: REMOVE %s -> signaling session slot %d to stop", devpath, i);
					g_sessions[i].stop_requested = 1;
					g_sessions[i].reattach_pending = 0; /* the device is gone again */
				}
			}
			pthread_mutex_unlock(&g_sessions_lock);
		} else {
			sr_warning("control socket: unrecognized verb '%s'", verb);
		}
	}

	printf("\nShutting down: signaling any active session(s) and waiting...\n");
	pthread_mutex_lock(&g_sessions_lock);
	for (int i = 0; i < MAX_SESSIONS; i++)
		g_sessions[i].stop_requested = 1;
	pthread_mutex_unlock(&g_sessions_lock);

	/* Threads are detached (fire-and-forget from pthread's point of view),
	 * so give them a bounded grace window to notice stop_requested and
	 * tear down (pppd SIGTERM + wait, DCCM conn close) before this process
	 * exits out from under them, rather than joining indefinitely. */
	for (int waited = 0; waited < 10; waited++) {
		pthread_mutex_lock(&g_sessions_lock);
		bool any_active = false;
		for (int i = 0; i < MAX_SESSIONS; i++)
			if (g_sessions[i].in_use)
				any_active = true;
		pthread_mutex_unlock(&g_sessions_lock);
		if (!any_active)
			break;
		sleep(1);
	}

	syncd_dav_runtime_stop(); /* before the API: it serves the API's store */
	stop_api_services();
	syncd_api_runtime_stop();
	close(g_dccm_listener);
	close(ctrl_fd);
	unlink(control_socket_path);
	return 0;
}

/* --- one-shot mode (--tty / --scan) --- */

static int run_one_shot(const char *tty_path, syncd_transport_type_t transport)
{
	signal(SIGINT, handle_shutdown_signal);
	signal(SIGTERM, handle_shutdown_signal); /* so `kill` also tears down firewall state cleanly */

	g_dccm_listener = dccm_listener_create(NULL);
	if (g_dccm_listener < 0) {
		fprintf(stderr, "failed to create DCCM listener on port %d\n", DCCM_PORT);
		return 1;
	}

	device_session_config_t config;
	fill_session_config(&config);
	config.obtain_password = prompt_for_password; /* interactive password prompt on stdin */
	config.on_state = one_shot_state_hook;

	/* Lets `syncd status` / `syncd partnership ...` find this session too. */
	bool serving_queries = control_server_start_query_thread(SYNCD_CONTROL_SOCKET_DEFAULT, g_profile_dir);
	if (syncd_api_runtime_start(g_config_path, g_profile_dir)) { /* refuses quietly if a daemon already serves api.sock */
		start_api_services(false);
		syncd_dav_runtime_start(g_config_path);
	}

	connectivity_candidate_t candidate;
	fill_tty_candidate(&candidate, transport, NULL, tty_path);
	int rc = device_session_run(&config, &candidate, NULL) == DEVICE_SESSION_ENDED ? 0 : 1;

	syncd_dav_runtime_stop();
	stop_api_services();
	syncd_api_runtime_stop();
	if (serving_queries)
		control_server_stop_query_thread();
	close(g_dccm_listener);
	return rc;
}

int main(int argc, char **argv)
{
	if (version_flag(argc, argv, "syncd"))
		return 0;
	if (argc == 2 && !strcmp(argv[1], "version")) {
		printf("syncd %s\n", SYNCD_VERSION);
		return 0;
	}
	setvbuf(stdout, NULL, _IOLBF, 0); /* line-buffered: keep prints interleaved sanely with stderr logs during live debugging */

	/* `syncd status`, `syncd partnership list`, ...: a word (not an option)
	 * first means the housekeeping CLI, which never starts a daemon. */
	if (argc > 1 && argv[1][0] != '-')
		return syncd_cli_main(argc, argv);

	const char *tty_path = NULL;
	bool scan = false;
	bool daemon_mode = false;
	char profile_dir[512];
	default_profile_dir(profile_dir, sizeof(profile_dir));
	char control_socket_path[512];
	control_socket_path[0] = '\0'; /* filled in after profile_dir is finalized, unless --control-socket overrides it */

	/* Network configuration: defaults, then the config file (--config PATH,
	 * else /etc/syncd/syncd.conf if it exists), then --net-* flags on top. */
	network_config_defaults(&g_net_config);
	{
		const char *config_path = NULL;
		for (int i = 1; i + 1 < argc; i++)
			if (strcmp(argv[i], "--config") == 0)
				config_path = argv[i + 1];
		g_config_path = config_path;
		char cfg_err[256];
		int cfg_rc = network_config_load_file(&g_net_config, config_path ? config_path : NETWORK_DEFAULT_CONFIG_PATH,
			cfg_err, sizeof(cfg_err));
		if (cfg_rc < 0 || (cfg_rc == 1 && config_path)) {
			fprintf(stderr, "configuration error: %s\n", cfg_rc < 0 ? cfg_err : "file given with --config does not exist");
			return 2;
		}
		if (cfg_rc == 0)
			printf("Configuration: %s\n", config_path ? config_path : NETWORK_DEFAULT_CONFIG_PATH);
	}

	for (int i = 1; i < argc; i++) {
		char net_err[200];
		if (strcmp(argv[i], "--config") == 0 && i + 1 < argc) {
			i++; /* already loaded above */
		} else if (strcmp(argv[i], "--net-share") == 0) {
			/* Internet sharing in one flag: forwarding + masquerade + DNS. */
			g_net_config.forwarding = g_net_config.masquerade = g_net_config.dns_forwarding = true;
		} else if (strcmp(argv[i], "--net-forward") == 0) {
			g_net_config.forwarding = true;
		} else if (strcmp(argv[i], "--net-masquerade") == 0) {
			g_net_config.forwarding = g_net_config.masquerade = true;
		} else if (strcmp(argv[i], "--net-dns") == 0) {
			g_net_config.dns_forwarding = true;
		} else if (strcmp(argv[i], "--net-upstream") == 0 && i + 1 < argc) {
			if (!network_config_set(&g_net_config, "network.forwarding.upstream_interface", argv[++i],
					net_err, sizeof(net_err))) {
				fprintf(stderr, "--net-upstream: %s\n", net_err);
				return 2;
			}
		} else if (strcmp(argv[i], "--net-dns-upstream") == 0 && i + 1 < argc) {
			if (!network_config_set(&g_net_config, "network.forwarding.dns_upstreams", argv[++i],
					net_err, sizeof(net_err))) {
				fprintf(stderr, "--net-dns-upstream: %s\n", net_err);
				return 2;
			}
		} else if (strcmp(argv[i], "--net-set") == 0 && i + 1 < argc) {
			/* Any [network...] setting, e.g. --net-set network.firewall.bridge_chain=FORWARD */
			char kv[200];
			snprintf(kv, sizeof(kv), "%s", argv[++i]);
			char *eq = strchr(kv, '=');
			if (!eq || strncmp(kv, "network.", 8) != 0) {
				fprintf(stderr, "--net-set expects network.<key>=<value>\n");
				return 2;
			}
			*eq = '\0';
			if (!network_config_set(&g_net_config, kv, eq + 1, net_err, sizeof(net_err))) {
				fprintf(stderr, "--net-set: %s\n", net_err);
				return 2;
			}
		} else if (strcmp(argv[i], "--tty") == 0 && i + 1 < argc) {
			tty_path = argv[++i];
		} else if (strcmp(argv[i], "--scan") == 0) {
			scan = true;
		} else if (strcmp(argv[i], "--daemon") == 0) {
			daemon_mode = true;
		} else if (strcmp(argv[i], "--control-socket") == 0 && i + 1 < argc) {
			snprintf(control_socket_path, sizeof(control_socket_path), "%s", argv[++i]);
		} else if (strcmp(argv[i], "--profile-dir") == 0 && i + 1 < argc) {
			snprintf(profile_dir, sizeof(profile_dir), "%s", argv[++i]);
		} else if (strcmp(argv[i], "--connect-helper") == 0 && i + 1 < argc) {
			g_connect_helper = argv[++i];
		} else if (strcmp(argv[i], "--pppd") == 0 && i + 1 < argc) {
			g_pppd_path = argv[++i];
		} else if (strcmp(argv[i], "--no-rapi-probe") == 0) {
			g_rapi_probe_enabled = false;
		} else if (strcmp(argv[i], "--rapi-wait") == 0 && i + 1 < argc) {
			g_rapi_wait_seconds = atoi(argv[++i]);
			if (g_rapi_wait_seconds < 0)
				g_rapi_wait_seconds = 0;
		} else if (strcmp(argv[i], "--password-wait") == 0 && i + 1 < argc) {
			g_password_wait_seconds = atoi(argv[++i]);
			if (g_password_wait_seconds < 0)
				g_password_wait_seconds = 0;
		} else if (strcmp(argv[i], "--attach-settle") == 0 && i + 1 < argc) {
			g_attach_settle_seconds = atoi(argv[++i]);
			if (g_attach_settle_seconds < 0)
				g_attach_settle_seconds = 0;
		} else if (strcmp(argv[i], "--no-fuse-mount") == 0) {
			g_fuse_mount_enabled = false;
		} else if (strcmp(argv[i], "--fuse-path") == 0 && i + 1 < argc) {
			g_rapi_fuse_path = argv[++i];
		} else if (strcmp(argv[i], "--mount-user") == 0 && i + 1 < argc) {
			g_mount_user = argv[++i];
		} else if (strcmp(argv[i], "--fuse-read-only") == 0) {
			g_fuse_read_write = false;
		} else {
			fprintf(stderr, "usage: %s (--tty PATH | --scan | --daemon [--control-socket PATH]) "
				"[--profile-dir DIR] [--connect-helper PATH] [--pppd PATH] [--no-rapi-probe] [--rapi-wait SECONDS] [--attach-settle SECONDS] "
				"[--no-fuse-mount] [--fuse-path PATH] [--mount-user NAME] [--fuse-read-only] [--password-wait SECONDS]\n"
				"       network: [--config FILE] [--net-share | --net-forward --net-masquerade --net-dns] "
				"[--net-upstream IFACE] [--net-dns-upstream IP[,IP]] [--net-set network.KEY=VALUE]\n"
				"       housekeeping commands: %s help\n"
				"       version: %s --version\n", argv[0], argv[0], argv[0]);
			return 2;
		}
	}

	if (!tty_path && !scan && !daemon_mode) {
		fprintf(stderr, "must pass --tty PATH, --scan, or --daemon\n");
		return 2;
	}
	if (daemon_mode && (tty_path || scan)) {
		fprintf(stderr, "--daemon doesn't take --tty/--scan — attach notifications come from the control socket\n");
		return 2;
	}

	printf("Profile directory: %s\n", profile_dir);
	if (mkdir_p_for_profile_dir(profile_dir) != 0) {
		/* Fatal: every device bring-up would otherwise get all the way
		 * through PPP + DCCM before failing to persist its identity. */
		fprintf(stderr, "cannot create or use profile directory %s: %s\n"
			"(pass --profile-dir DIR, or run as a user/service that can write there)\n",
			profile_dir, strerror(errno));
		return 1;
	}
	snprintf(g_profile_dir, sizeof(g_profile_dir), "%s", profile_dir);
	/* profiles in an older place would otherwise be forgotten silently */
	profile_dir_report_legacy(profile_dir);

	/* Network manager: always created (it owns the address allocator even when
	 * no network service is enabled). Stale firewall state from a crashed run
	 * is cleaned up before any device can attach. */
	g_network = network_manager_create(&g_net_config, NULL);
	if (!g_network) {
		sr_warning("network manager could not be created; using tty-derived addresses and no network services");
	} else {
		network_manager_startup_reconcile(g_network);
		printf("Network: pool %s (%s), forwarding=%s masquerade=%s dns=%s%s\n", g_net_config.address_pool,
			g_net_config.legacy_addressing ? "legacy" : "pool",
			g_net_config.enabled && g_net_config.forwarding ? "on" : "off",
			g_net_config.enabled && g_net_config.forwarding && g_net_config.masquerade ? "on" : "off",
			g_net_config.enabled && g_net_config.dns_forwarding ? "on" : "off",
			g_net_config.manage_rules ? "" : " (firewall rules unmanaged)");
	}

	/* Connectivity manager + providers. Sessions go through this for every
	 * link; nothing below this point touches pppd or the allocator directly. */
	resolve_mount_user(g_mount_user_resolved, sizeof(g_mount_user_resolved));
	(void)g_connect_helper;
	g_connectivity = connectivity_manager_create(g_network);
	usb_serial_config_defaults(&g_usb_serial_config);
	g_usb_serial_config.pppd_path = g_pppd_path;
	if (!g_connectivity ||
	    !connectivity_manager_register_provider(g_connectivity, usb_serial_provider_ops(), &g_usb_serial_config)) {
		fprintf(stderr, "failed to set up the connectivity manager\n");
		network_manager_destroy(g_network);
		return 1;
	}

	if (daemon_mode) {
		if (control_socket_path[0] == '\0')
			default_control_socket_path(control_socket_path, sizeof(control_socket_path));
		int daemon_rc = run_daemon(control_socket_path);
		connectivity_manager_destroy(g_connectivity);
		g_connectivity = NULL;
		network_manager_destroy(g_network); /* safety net: releases anything a session thread left */
		g_network = NULL;
		return daemon_rc;
	}

	char scanned_tty[128];
	if (scan) {
		const char *drivers[] = { HOTPLUG_SCAN_DEFAULT_DRIVER };
		hotplug_candidate_t candidates[HOTPLUG_SCAN_MAX_RESULTS];
		int count = hotplug_scan("/sys/class/tty", drivers, 1, candidates, HOTPLUG_SCAN_MAX_RESULTS);
		if (count <= 0) {
			fprintf(stderr, "no candidate tty found via hotplug_scan (driver=%s)\n", HOTPLUG_SCAN_DEFAULT_DRIVER);
			return 1;
		}
		if (count > 1)
			sr_warning("found %d candidates, using the first (%s) — multi-device selection isn't built yet",
				count, candidates[0].tty_path);
		snprintf(scanned_tty, sizeof(scanned_tty), "%s", candidates[0].tty_path);
		tty_path = scanned_tty;
	}

	printf("Using tty: %s\n", tty_path);
	int one_shot_rc = run_one_shot(tty_path, scan ? SYNCD_TRANSPORT_USB_SERIAL : SYNCD_TRANSPORT_UNKNOWN);
	connectivity_manager_destroy(g_connectivity);
	g_connectivity = NULL;
	network_manager_destroy(g_network);
	g_network = NULL;
	return one_shot_rc;
}
