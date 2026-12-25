/* SPDX-License-Identifier: MIT */
#define _DEFAULT_SOURCE
#include "hotplug_scan.h"
#include "../support/log.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static bool driver_name_matches(const char *link_target, const char **driver_names, int driver_count,
	char *out_matched_name, size_t out_matched_name_size)
{
	const char *slash = strrchr(link_target, '/');
	const char *basename = slash ? slash + 1 : link_target;

	for (int i = 0; i < driver_count; i++) {
		if (strcmp(basename, driver_names[i]) == 0) {
			strncpy(out_matched_name, basename, out_matched_name_size - 1);
			out_matched_name[out_matched_name_size - 1] = '\0';
			return true;
		}
	}
	return false;
}

int hotplug_scan(const char *sysfs_class_tty_dir, const char **driver_names, int driver_count,
	hotplug_candidate_t *out_candidates, int max_results)
{
	DIR *dir = opendir(sysfs_class_tty_dir);
	if (!dir) {
		sr_error("opendir(%s) failed: %s", sysfs_class_tty_dir, strerror(errno));
		return -1;
	}

	int count = 0;
	struct dirent *entry;
	while (count < max_results && (entry = readdir(dir)) != NULL) {
		if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
			continue;

		char driver_link_path[320];
		snprintf(driver_link_path, sizeof(driver_link_path), "%s/%s/device/driver",
			sysfs_class_tty_dir, entry->d_name);

		char link_target[256];
		ssize_t n = readlink(driver_link_path, link_target, sizeof(link_target) - 1);
		if (n < 0)
			continue; /* no device/driver symlink (virtual tty, or not bound) — not an error, just not a candidate */
		link_target[n] = '\0';

		char matched_driver[64];
		if (!driver_name_matches(link_target, driver_names, driver_count, matched_driver, sizeof(matched_driver)))
			continue;

		hotplug_candidate_t *candidate = &out_candidates[count];
		/* snprintf truncation here is safe by construction (it can only
		 * ever shorten an implausibly long sysfs entry name, never
		 * overflow) — GCC's format-truncation check can't see that the
		 * worst case is still bounded and safe, hence the narrow
		 * suppression instead of an ever-larger buffer. */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wformat-truncation"
		snprintf(candidate->tty_path, sizeof(candidate->tty_path), "/dev/%s", entry->d_name);
#pragma GCC diagnostic pop
		strncpy(candidate->driver_name, matched_driver, sizeof(candidate->driver_name) - 1);
		candidate->driver_name[sizeof(candidate->driver_name) - 1] = '\0';
		count++;

		sr_info("hotplug candidate: %s (driver=%s)", candidate->tty_path, candidate->driver_name);
	}

	closedir(dir);
	return count;
}
