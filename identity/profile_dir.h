/* SPDX-License-Identifier: MIT */
/*
 * Where the device profiles (and the cached device passwords in them) live.
 *
 * One rule, shared by the daemon and the command-line tool so they cannot disagree:
 *
 *   root (the daemon, `sudo syncd ...`, a systemd service):  /var/lib/syncd/devices
 *   any other user (a development run, `syncd --direct`):    $HOME/.syncd/devices
 *
 * The answer never depends on $HOME or $SUDO_USER for root. Earlier versions used
 * $HOME/.synce-revisited/devices whenever sudo had set $HOME, and the system path
 * otherwise, so the same daemon silently used a different directory (and forgot every device and
 * its cached password) depending on whether it was started from a shell or by systemd.
 *
 * Never /tmp: this directory holds credentials.
 */
#ifndef SYNCD_PROFILE_DIR_H
#define SYNCD_PROFILE_DIR_H

#include <stdbool.h>
#include <stddef.h>

#define PROFILE_DIR_SYSTEM "/var/lib/syncd/devices"

/* The directory for a process that is (is_root) root or not, with $HOME as given (may be NULL).
 * A non-root process without $HOME gets PROFILE_DIR_SYSTEM, which it will probably not be able to
 * create: the caller reports that, it is not silently redirected to /tmp. */
void profile_dir_default(bool is_root, const char *home, char *out, size_t out_size);

#define PROFILE_DIR_LEGACY_MAX 6

/* Directories an earlier version may have used that still hold something and differ from `chosen`:
 * /var/lib/synce-revisited/devices, $HOME/.synce-revisited/devices, /root/...,  and the home of
 * $SUDO_USER (sudo_user may be NULL). Fills found[] (each 512 bytes) and returns the count. */
size_t profile_dir_legacy(const char *chosen, const char *home, const char *sudo_user,
	char found[][512], size_t max);

/* Logs what is needed when profiles exist in an old place: a warning (with the exact command to
 * copy them) when `chosen` is empty or missing, a notice when both hold profiles. Returns the number
 * of legacy directories found. Reads $HOME and $SUDO_USER from the environment. */
size_t profile_dir_report_legacy(const char *chosen);

#endif
