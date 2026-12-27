/* SPDX-License-Identifier: MIT */
/*
 * fuse_mount.h — spawns/tears down a per-device rapi-fuse mount as part of
 * a device session's lifecycle, the same way ppp_link.c owns pppd's
 * process lifecycle. Lets syncd automatically present a connected
 * device's filesystem at a mountpoint the moment RAPI is confirmed up,
 * without any manual `rapi-fuse` invocation — Milestone 4's daemon
 * integration.
 *
 * Deliberately a separate child process (fork+exec of the already-built
 * rapi-fuse binary), not an in-process pthread calling fuse_main()
 * directly. Two reasons: (1) fuse_main() takes over the calling thread for
 * the mount's whole lifetime with its own signal-handling assumptions
 * baked in by libfuse — running it as a thread inside syncd risks fighting
 * syncd's own SIGINT/SIGTERM handling (see syncd/main.c's
 * handle_shutdown_signal()); (2) a crash or hang in the FUSE layer (a
 * newer, less hardware-proven code path than the rest of this project)
 * then can't take syncd itself down with it — the same isolation
 * reasoning ppp_link.c already applies to pppd.
 *
 * Sequencing note, directly because of API_ROADMAP_V2.md §6's flagged
 * concurrency risk: this should only be started AFTER syncd's own M2 RAPI
 * probe has opened, probed, and closed its session — never while it's
 * still open. That keeps this project's real-hardware-tested behavior
 * (never two RAPI connections open at once) intact; the mount's rapi-fuse
 * process then owns the one persistent RAPI session for as long as it's
 * mounted.
 */
#ifndef SYNCD_FUSE_MOUNT_H
#define SYNCD_FUSE_MOUNT_H

#include <stdbool.h>
#include <stdint.h>

typedef struct fuse_mount fuse_mount_t;

/*
 * Creates `mountpoint` (mkdir -p, 0755 — see fuse_mount.c) if it doesn't
 * exist, then forks and execs `rapi_fuse_path` against `device_ip`,
 * mounted there with "-o allow_other". `rapi_fuse_path` must be an
 * absolute path — pppd's connect-helper hit exactly this failure mode
 * before (see API_ROADMAP_V2.md §2 Finding A): a bare command name only
 * resolves via $PATH, and this project's libexec/bin install directories
 * aren't assumed to be on it.
 *
 * `allow_other` matters specifically because syncd runs as root (pppd
 * needs CAP_NET_ADMIN) while the mount's whole purpose is to be read by
 * whatever normal desktop user has the device docked. Without it, FUSE's
 * own kernel-level rule — independent of and layered on top of the Unix
 * permission bits rapi_fuse.c's getattr() reports — refuses every access
 * that isn't from the mounting UID, so a non-root file manager would get
 * "permission denied" no matter how the files' own mode bits look.
 * Because this module always calls rapi-fuse as root, that flag is
 * honored automatically; if something ever invokes rapi-fuse directly as
 * a non-root user with "-o allow_other" of its own, the kernel will
 * refuse it unless /etc/fuse.conf has user_allow_other set.
 *
 * Where `mountpoint` should point is the caller's call, but the
 * intended convention (see syncd/main.c) is /run/media/<user>/<name>,
 * not somewhere under root's own profile directory — GIO's unix-mount
 * monitor (what GNOME Files/Nautilus and most other file managers use to
 * notice new mounts) picks up any mount registered in the kernel's mount
 * table regardless of who mounted it, but the desktop user still needs
 * to be able to walk the path down to it, which a mount buried under
 * /root never allows no matter what allow_other does.
 *
 * `owner`: the only user (besides root) who may use the mount. The files are
 * shown as theirs with no access for anyone else, and default_permissions makes
 * the kernel enforce it. Unknown or NULL = root only.
 *
 * `read_write`: passed straight through as rapi-fuse's own "--read-write"
 * flag (see rapi_fuse.c's file header on why write support defaults off
 * there) — false gives exactly M4's original read-only behavior.
 *
 * Does not block waiting for the mount to become ready. A successfully
 * spawned process that itself later fails (e.g. the RAPI session couldn't
 * open) is detected via fuse_mount_is_alive() returning false shortly
 * after — this module doesn't add its own separate readiness polling on
 * top of that.
 *
 * Returns NULL only on a failure to even fork/mkdir (check errno/logs).
 */
/*
 * `password`/`pw_key`: the device's RAPI password (NULL or "" for none) and
 * the XOR key learned on the DCCM control connection. Without these a
 * password-protected device cannot be mounted at all, since rapi-fuse opens
 * its own port-990 session. They are handed to the child through an
 * inherited pipe (rapi-fuse's `--cred-fd N`), NEVER on argv (visible to ps)
 * and not through the environment: the parent writes
 *     password '\0' <key byte>
 * into the pipe and closes it; rapi-fuse reads it before opening its
 * session and zeroes its copy. The parent zeroes nothing it doesn't own —
 * the caller's `password` buffer stays the caller's responsibility.
 */
fuse_mount_t *fuse_mount_start(const char *rapi_fuse_path, const char *device_ip,
	const char *mountpoint, const char *owner, bool read_write, const char *password, uint8_t pw_key);

/* Non-blocking liveness check — true if the child rapi-fuse process is
 * still running. Does not confirm the mount is actually serving requests,
 * only that the process hasn't exited (mirrors ppp_link_is_alive()'s own
 * scope and limits). The first call that observes the child's exit reaps
 * it, so the handle is non-const; calling it again just returns false. */
bool fuse_mount_is_alive(fuse_mount_t *mount);

/* The mountpoint this handle owns (for logging by the caller). */
const char *fuse_mount_path(const fuse_mount_t *mount);

/*
 * Unmounts and tears down: SIGTERM to the rapi-fuse child, bounded wait.
 * libfuse installs its own SIGTERM handler that unmounts cleanly before
 * the process exits, so in the common case that's the whole story; an
 * explicit `fusermount3 -u` only runs as a fallback when the process
 * DIDN'T exit within that wait (see fuse_mount.c) — a FUSE mount can
 * outlive the process that created it, so something has to be able to
 * force it down if the clean path doesn't happen. Frees `mount`. Safe to
 * call on a `mount` whose process already exited by itself — in that case
 * it never signals the (possibly recycled) pid, and if the dead child left
 * a stale "Transport endpoint is not connected" mount behind, unmounts it.
 * fuse_mount_start() does the same clean-up for a stale mount left by an
 * earlier run of syncd itself.
 */
void fuse_mount_stop(fuse_mount_t *mount);

#endif /* SYNCD_FUSE_MOUNT_H */
