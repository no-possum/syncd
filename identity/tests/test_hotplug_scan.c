/* SPDX-License-Identifier: MIT */
#define _DEFAULT_SOURCE
#include "../hotplug_scan.h"

#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char test_root[] = "/tmp/syncd_test_sysfs_XXXXXX";

/* Builds a synthetic tree shaped like /sys/class/tty:
 *   <root>/<tty_name>/device/driver -> a symlink whose target's basename is
 * `driver_name`. Mirrors exactly what hotplug_scan() inspects on a real
 * system, without needing real hardware, root, or udev. */
static void make_fake_tty(const char *root, const char *tty_name, const char *driver_name)
{
	char cmd[512];
	/* The symlink target only needs the right basename — the rest of the
	 * path doesn't have to resemble a real sysfs bus path for this test,
	 * since hotplug_scan() only ever looks at the basename (matching what
	 * `DRIVERS=="..."` does in udev's own rule engine). */
	snprintf(cmd, sizeof(cmd),
		"mkdir -p '%s/%s/device' && ln -sf '../../../bus/fake/drivers/%s' '%s/%s/device/driver'",
		root, tty_name, driver_name, root, tty_name);
	assert(system(cmd) == 0);
}

static void make_fake_tty_no_driver(const char *root, const char *tty_name)
{
	/* A virtual tty with no "device" directory at all (e.g. tty0, ptmx on a
	 * real system) — must be skipped, not treated as an error. */
	char cmd[512];
	snprintf(cmd, sizeof(cmd), "mkdir -p '%s/%s'", root, tty_name);
	assert(system(cmd) == 0);
}

static void reset_test_root(void)
{
	static bool created;
	if (!created) {
		assert(mkdtemp(test_root));
		created = true;
	}
	char cmd[256];
	snprintf(cmd, sizeof(cmd), "rm -rf '%s' && mkdir -p '%s'", test_root, test_root);
	assert(system(cmd) == 0);
}

static void test_finds_matching_driver(void)
{
	reset_test_root();
	make_fake_tty(test_root, "ttyUSB0", "ipaq");
	make_fake_tty(test_root, "ttyUSB1", "cdc_acm"); /* different driver — should NOT match */
	make_fake_tty_no_driver(test_root, "tty0");

	const char *drivers[] = { "ipaq" };
	hotplug_candidate_t results[HOTPLUG_SCAN_MAX_RESULTS];
	int count = hotplug_scan(test_root, drivers, 1, results, HOTPLUG_SCAN_MAX_RESULTS);

	assert(count == 1);
	assert(strcmp(results[0].tty_path, "/dev/ttyUSB0") == 0);
	assert(strcmp(results[0].driver_name, "ipaq") == 0);

	printf("ok: finds a tty bound to a matching driver, ignores others and virtual ttys\n");
}

static void test_multiple_driver_names(void)
{
	reset_test_root();
	make_fake_tty(test_root, "ttyUSB0", "ipaq");
	make_fake_tty(test_root, "ttyACM0", "visor"); /* a different PDA-class USB-serial driver */
	make_fake_tty(test_root, "ttyUSB1", "ftdi_sio"); /* unrelated — should not match */

	/* Matching against a list of driver names generalizes past "only ipaq",
	 * without hardcoding any specific vendor/product ID either way. */
	const char *drivers[] = { "ipaq", "visor" };
	hotplug_candidate_t results[HOTPLUG_SCAN_MAX_RESULTS];
	int count = hotplug_scan(test_root, drivers, 2, results, HOTPLUG_SCAN_MAX_RESULTS);

	assert(count == 2);
	bool found_ipaq = false, found_visor = false;
	for (int i = 0; i < count; i++) {
		if (strcmp(results[i].driver_name, "ipaq") == 0)
			found_ipaq = true;
		if (strcmp(results[i].driver_name, "visor") == 0)
			found_visor = true;
	}
	assert(found_ipaq && found_visor);

	printf("ok: matches against a list of driver names, not just one\n");
}

static void test_no_matches(void)
{
	reset_test_root();
	make_fake_tty(test_root, "ttyUSB0", "ftdi_sio");

	const char *drivers[] = { "ipaq" };
	hotplug_candidate_t results[HOTPLUG_SCAN_MAX_RESULTS];
	int count = hotplug_scan(test_root, drivers, 1, results, HOTPLUG_SCAN_MAX_RESULTS);

	assert(count == 0);
	printf("ok: no matching driver -> zero candidates, not an error\n");
}

static void test_nonexistent_dir_is_an_error(void)
{
	const char *drivers[] = { "ipaq" };
	hotplug_candidate_t results[HOTPLUG_SCAN_MAX_RESULTS];
	int count = hotplug_scan("/tmp/syncd_test_sysfs_does_not_exist", drivers, 1, results, HOTPLUG_SCAN_MAX_RESULTS);
	assert(count == -1);
	printf("ok: a genuinely missing scan directory is reported as an error\n");
}

int main(void)
{
	test_finds_matching_driver();
	test_multiple_driver_names();
	test_no_matches();
	test_nonexistent_dir_is_an_error();
	printf("All hotplug_scan tests passed.\n");
	return 0;
}
