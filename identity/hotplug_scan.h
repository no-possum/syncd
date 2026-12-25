/* SPDX-License-Identifier: MIT */
/*
 * hotplug_scan.h — finds candidate tty devices without hardcoding a USB
 * vendor/product ID, matching the "deliberately dumb candidate device"
 * design this project's architecture doc calls for and mirroring what the
 * original SynCE's udev rule actually does (`DRIVERS=="ipaq"`, a match on
 * *which kernel driver claimed the device*, not on specific hardware IDs —
 * confirmed directly from 85-synce_rules.in).
 *
 * This module reimplements that same match without linking libudev: for
 * each tty under /sys/class/tty, it follows the ".../device/driver" symlink
 * (present for any tty bound to a real driver, not just USB-serial ones)
 * and checks whether its basename is one of the caller-supplied driver
 * names (default: {"ipaq"}). That symlink's target basename is exactly
 * what `DRIVERS=="ipaq"` matches against in udev's own rule engine — same
 * signal, different mechanism, chosen so this doesn't need
 * libudev-dev as a build dependency, and testable against a synthetic
 * directory tree instead of a real one.
 *
 * This intentionally does NOT attempt to distinguish "is this the same
 * physical device as before" — that's identity resolution
 * (device_registry.h), a separate concern once a control connection is
 * actually up. This module only answers "is there a tty here that a
 * CE3/HPC2000-class device's driver would plausibly have created."
 *
 * Manual override: not every valid connection goes through a driver this
 * module recognizes — the original's own `synce-serial` tool exists
 * precisely because "some serial devices will not be picked up
 * automatically... eg those on a serial to usb bridge" (its own usage
 * text). This module's scan is the automatic half of that same two-path
 * design; the manual half is just "pass any tty path directly to whatever
 * calls transport/ppp" — there's no scanning logic needed for that path,
 * so no function here for it.
 */
#ifndef SYNCD_HOTPLUG_SCAN_H
#define SYNCD_HOTPLUG_SCAN_H

#include <stdbool.h>

#define HOTPLUG_SCAN_DEFAULT_DRIVER "ipaq"
#define HOTPLUG_SCAN_MAX_RESULTS 32

typedef struct {
	char tty_path[128];     /* e.g. "/dev/ttyUSB0" */
	char driver_name[64];   /* whichever of the requested driver names matched */
} hotplug_candidate_t;

/*
 * Scans `sysfs_class_tty_dir` (normally "/sys/class/tty"; a parameter, not
 * hardcoded, so this is testable against a synthetic tree — see
 * test_hotplug_scan.c) for ttys whose bound driver's name is one of
 * `driver_names` (an array of `driver_count` C strings). Writes up to
 * `max_results` matches into `out_candidates` and returns the count found,
 * or -1 on an error reading the directory itself (an individual tty entry
 * that can't be inspected is skipped, not a hard failure — a device
 * disappearing mid-scan, or a permissions quirk on one entry, shouldn't
 * blind the scan to everything else).
 */
int hotplug_scan(const char *sysfs_class_tty_dir, const char **driver_names, int driver_count,
	hotplug_candidate_t *out_candidates, int max_results);

#endif /* SYNCD_HOTPLUG_SCAN_H */
