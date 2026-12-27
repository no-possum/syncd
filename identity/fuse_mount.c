/* SPDX-License-Identifier: MIT */
#define _DEFAULT_SOURCE
#include "fuse_mount.h"
#include "../support/log.h"
#include "../support/secure.h"

#include <errno.h>
#include <fcntl.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

struct fuse_mount {
	pid_t pid;
	bool reaped; /* waitpid() has already collected the child (see fuse_mount_is_alive) */
	char mountpoint[256];
};

/*
 * Runs `fusermount3 <flag> <mountpoint>` and waits for it, with its stderr
 * silenced: this is only ever a cleanup attempt, and "not mounted" is an
 * acceptable answer that shouldn't look like an error to the user.
 */
static void run_fusermount(const char *flag, const char *mountpoint)
{
	pid_t pid = fork();
	if (pid == 0) {
		int devnull = open("/dev/null", O_WRONLY);
		if (devnull >= 0) {
			dup2(devnull, STDERR_FILENO);
			close(devnull);
		}
		execlp("fusermount3", "fusermount3", flag, mountpoint, (char *)NULL);
		_exit(127);
	} else if (pid > 0) {
		waitpid(pid, NULL, 0);
	} else {
		sr_warning("fork() for fusermount3 %s %s failed: %s", flag, mountpoint, strerror(errno));
	}
}

/*
 * A FUSE mount outlives the process that created it. If rapi-fuse crashed or
 * was killed without unmounting, the mountpoint is left "Transport endpoint
 * is not connected": stat() fails with ENOTCONN, and nothing can be mounted
 * over it or even listed until it is unmounted. Returns true if such a stale
 * mount was found (and a lazy unmount attempted).
 */
static bool clear_stale_mount(const char *mountpoint)
{
	struct stat st;
	if (stat(mountpoint, &st) == 0 || errno != ENOTCONN)
		return false;
	sr_warning("stale FUSE mount at %s (a previous rapi-fuse died without unmounting); unmounting it",
		mountpoint);
	run_fusermount("-uz", mountpoint);
	return true;
}

/* Same mkdir-p-for-a-directory-that-may-not-exist-yet pattern as
 * syncd/main.c's mkdir_p_for_profile_dir() and dccm's control-socket
 * setup, but 0755 rather than 0700: unlike those two (private daemon
 * state), everything under this path exists specifically so a non-root
 * desktop user can walk into it — see fuse_mount.h's note on why the
 * mountpoint now lives under /run/media/<user>/... instead of the
 * profile directory. The mount root's own permissions (set by
 * rapi_fuse.c's getattr()) are what actually gates access to the
 * device's files; this just needs to not block the walk down to them. */
static int mkdir_p(const char *path)
{
	char buf[512];
	snprintf(buf, sizeof(buf), "%s", path);

	for (char *p = buf + 1; *p; p++) {
		if (*p == '/') {
			*p = '\0';
			mkdir(buf, 0755); /* ignore EEXIST; the final mkdir below is the one whose result is checked */
			*p = '/';
		}
	}
	return (mkdir(buf, 0755) == 0 || errno == EEXIST) ? 0 : -1;
}

fuse_mount_t *fuse_mount_start(const char *rapi_fuse_path, const char *device_ip,
	const char *mountpoint, const char *owner, bool read_write, const char *password, uint8_t pw_key)
{
	clear_stale_mount(mountpoint); /* from an earlier crash; harmless no-op otherwise */

	if (mkdir_p(mountpoint) != 0) {
		sr_error("failed to create mountpoint %s: %s", mountpoint, strerror(errno));
		return NULL;
	}

	/* Credential pipe (see fuse_mount.h). Both ends start close-on-exec so
	 * that no OTHER child forked by this multithreaded daemon (another
	 * device's pppd, say) can inherit them; only the read end is made
	 * inheritable, inside this child, just before exec. */
	bool have_creds = password && password[0] != '\0';
	int cred_pipe[2] = { -1, -1 };
	if (have_creds) {
		if (pipe(cred_pipe) != 0) {
			sr_error("pipe() for credential handoff failed: %s", strerror(errno));
			return NULL;
		}
		fcntl(cred_pipe[0], F_SETFD, FD_CLOEXEC);
		fcntl(cred_pipe[1], F_SETFD, FD_CLOEXEC);
	}

	/* looked up here because getpwnam_r() is not safe between fork() and exec() */
	uid_t uid = 0;
	gid_t gid = 0;
	struct passwd pw, *found = NULL;
	char pwbuf[4096];
	if (owner && getpwnam_r(owner, &pw, pwbuf, sizeof(pwbuf), &found) == 0 && found) {
		uid = pw.pw_uid;
		gid = pw.pw_gid;
	} else if (owner) {
		sr_warning("mount owner '%s' not found; only root can use %s", owner, mountpoint);
	}
	char mount_options[160];
	snprintf(mount_options, sizeof(mount_options),
		"allow_other,default_permissions,uid=%u,gid=%u,umask=077,"
		"attr_timeout=15,entry_timeout=15,negative_timeout=15", (unsigned)uid, (unsigned)gid);

	pid_t pid = fork();
	if (pid < 0) {
		sr_error("fork() failed: %s", strerror(errno));
		if (have_creds) {
			close(cred_pipe[0]);
			close(cred_pipe[1]);
		}
		return NULL;
	}

	if (pid == 0) {
		/* Child: rapi-fuse runs fuse_main() with "-f" (foreground) — that's
		 * exactly right here too, since THIS fork is syncd's own
		 * backgrounding of it, matching how ppp_link.c forks pppd once
		 * rather than relying on pppd's own daemonization.
		 *
		 * "-o allow_other": without this, FUSE's own kernel-level rule —
		 * separate from and on top of the Unix permission bits
		 * rapi_fuse.c's getattr() reports — restricts every access to the
		 * mounting UID only. Since syncd runs as root (pppd needs
		 * CAP_NET_ADMIN to bring up the ppp interface) but the whole point
		 * of this mount is for a normal desktop user to read it, that
		 * restriction has to be lifted explicitly. Passing allow_other
		 * needs no /etc/fuse.conf change here specifically because the
		 * process asking for it is root; a non-root caller of rapi-fuse
		 * (e.g. testing it by hand as yourself) would need
		 * user_allow_other set in /etc/fuse.conf for the same flag to be
		 * honored — see fuse_mount.h.
		 *
		 * "--read-write" and "--cred-fd" are rapi-fuse's own flags, not
		 * libfuse's. Omitting --read-write reproduces the read-only
		 * behavior exactly; omitting --cred-fd means "no password". */
		char cred_fd_arg[16];
		const char *argv[10];
		int n = 0;
		argv[n++] = rapi_fuse_path;
		argv[n++] = device_ip;
		argv[n++] = mountpoint;
		argv[n++] = "-o";
		/* attr/entry/negative timeouts: every uncached getattr costs two RAPI
		 * round trips (FindFirst + FindClose) over a ~11 KB/s serial PPP link,
		 * and a file manager opening the mount issues hundreds of them within
		 * seconds (observed: ~1000 packets). A short kernel-side cache
		 * absorbs that; changes made on the device itself show up within the
		 * timeout. */
		argv[n++] = mount_options;
		if (read_write)
			argv[n++] = "--read-write";
		if (have_creds) {
			close(cred_pipe[1]);
			fcntl(cred_pipe[0], F_SETFD, 0); /* survive exec */
			snprintf(cred_fd_arg, sizeof(cred_fd_arg), "%d", cred_pipe[0]);
			argv[n++] = "--cred-fd";
			argv[n++] = cred_fd_arg;
		}
		argv[n] = NULL;

		execv(rapi_fuse_path, (char *const *)argv);
		fprintf(stderr, "syncd: execv(%s) failed: %s\n", rapi_fuse_path, strerror(errno));
		_exit(127);
	}

	if (have_creds) {
		/* Write while still holding the READ end ourselves, so a child that
		 * already died can't turn this write into a SIGPIPE for the whole
		 * daemon (one-shot mode doesn't ignore SIGPIPE). A pipe buffers far
		 * more than the ~130 bytes involved, so this never blocks. */
		size_t pw_len = strlen(password);
		uint8_t payload[260];
		bool ok = pw_len + 2 <= sizeof(payload);
		if (ok) {
			memcpy(payload, password, pw_len);
			payload[pw_len] = '\0';
			payload[pw_len + 1] = pw_key;
			size_t total = pw_len + 2, written = 0;
			while (written < total) {
				ssize_t w = write(cred_pipe[1], payload + written, total - written);
				if (w < 0) {
					if (errno == EINTR)
						continue;
					ok = false;
					break;
				}
				written += (size_t)w;
			}
		}
		sr_secure_zero(payload, sizeof(payload));
		close(cred_pipe[1]); /* EOF for the child's read loop */
		close(cred_pipe[0]);
		if (!ok) {
			sr_error("failed to hand credentials to rapi-fuse; aborting mount");
			kill(pid, SIGTERM);
			waitpid(pid, NULL, 0);
			return NULL;
		}
	}

	fuse_mount_t *mount = calloc(1, sizeof(*mount));
	if (!mount) {
		kill(pid, SIGTERM);
		waitpid(pid, NULL, 0);
		return NULL;
	}
	mount->pid = pid;
	snprintf(mount->mountpoint, sizeof(mount->mountpoint), "%s", mountpoint);

	sr_info("rapi-fuse mounting %s at %s (pid %d%s)", device_ip, mountpoint, (int)pid,
		have_creds ? ", credentials passed via pipe" : "");
	return mount;
}

bool fuse_mount_is_alive(fuse_mount_t *mount)
{
	if (!mount)
		return false;
	if (mount->reaped)
		return false;
	pid_t r = waitpid(mount->pid, NULL, WNOHANG);
	if (r == 0)
		return true;
	/* Exited (or already gone). Remember that we've collected it so that
	 * fuse_mount_stop() never signals a pid the kernel may since have
	 * handed to some unrelated process. */
	mount->reaped = true;
	return false;
}

const char *fuse_mount_path(const fuse_mount_t *mount)
{
	return mount ? mount->mountpoint : NULL;
}

void fuse_mount_stop(fuse_mount_t *mount)
{
	if (!mount)
		return;

	/* libfuse installs its own SIGTERM handler (fuse_set_signal_handlers())
	 * that makes fuse_main() unmount cleanly before the process exits — so
	 * if the child actually exits within this wait window, it has already
	 * done the real unmount, and running fusermount3 -u again afterward
	 * has nothing left to act on. */
	bool exited_cleanly = false;
	if (!mount->reaped) {
		if (kill(mount->pid, SIGTERM) == 0) {
			for (int i = 0; i < 20; i++) {
				pid_t r = waitpid(mount->pid, NULL, WNOHANG);
				if (r == mount->pid) {
					mount->reaped = true;
					exited_cleanly = true;
					break;
				}
				struct timespec interval = { .tv_sec = 0, .tv_nsec = 100 * 1000 * 1000 };
				nanosleep(&interval, NULL);
			}
		} else if (errno == ESRCH) {
			mount->reaped = true; /* already gone before we even signaled it */
		}
	}

	if (!exited_cleanly) {
		/* Either the child died on its own earlier (it may not have
		 * unmounted — a crash leaves a stale "Transport endpoint is not
		 * connected" mount), or it ignored SIGTERM past our wait. A FUSE
		 * mount can outlive the process that created it, so something has
		 * to force it down. A stale mount is unmounted lazily; the
		 * didn't-exit case gets the ordinary unmount. */
		if (mount->reaped)
			clear_stale_mount(mount->mountpoint);
		else
			run_fusermount("-u", mount->mountpoint);
	}

	free(mount);
}
