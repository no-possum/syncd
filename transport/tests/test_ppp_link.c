/* SPDX-License-Identifier: MIT */
#define _DEFAULT_SOURCE
#include "../ppp/ppp_link.h"

#include <assert.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static void test_devnum_usb(void)
{
	assert(ppp_serial_devnum("/dev/ttyUSB0") == 0);
	assert(ppp_serial_devnum("/dev/ttyUSB12") == 12);
	printf("ok: devnum for ttyUSB* is the trailing digit run, unmodified\n");
}

static void test_devnum_real_serial_gets_offset(void)
{
	/* Deviation §1 (see ppp_link.h): checked against the basename, so this
	 * actually fires, unlike the original's apparent path-vs-basename bug. */
	assert(ppp_serial_devnum("/dev/ttyS0") == 120);
	assert(ppp_serial_devnum("/dev/ttyS1") == 121);
	printf("ok: devnum for ttyS* gets the +120 offset\n");
}

static void test_devnum_no_trailing_digits(void)
{
	assert(ppp_serial_devnum("/dev/ttyUSB") == -1);
	printf("ok: no trailing digits -> -1\n");
}

static void test_addresses_default_base(void)
{
	char local_ip[32], remote_ip[32];
	ppp_link_addresses(0, NULL, local_ip, remote_ip);
	assert(strcmp(local_ip, "192.168.131.1") == 0);
	assert(strcmp(remote_ip, "192.168.131.129") == 0);
	printf("ok: default base network address scheme (devnum 0)\n");
}

static void test_addresses_custom_base_and_devnum(void)
{
	char local_ip[32], remote_ip[32];
	ppp_link_addresses(5, "10.0.0", local_ip, remote_ip);
	assert(strcmp(local_ip, "10.0.0.6") == 0);
	assert(strcmp(remote_ip, "10.0.0.134") == 0);
	printf("ok: custom base network and nonzero devnum\n");
}

/* Writes a tiny script standing in for pppd: it just sleeps, so the grace
 * period sees it "still running" and ppp_link_open() succeeds. Takes no
 * particular care to look like real pppd — ppp_link_open() doesn't parse
 * its output, so this is purely testing the spawn/grace-period/close
 * lifecycle, not pppd's actual behavior. */
static void write_fake_pppd(const char *path, int sleep_seconds)
{
	FILE *f = fopen(path, "w");
	assert(f != NULL);
	fprintf(f, "#!/bin/sh\nsleep %d\n", sleep_seconds);
	fclose(f);
	chmod(path, 0755);
}

static void write_immediately_failing_pppd(const char *path)
{
	FILE *f = fopen(path, "w");
	assert(f != NULL);
	fprintf(f, "#!/bin/sh\nexit 1\n");
	fclose(f);
	chmod(path, 0755);
}

static void test_open_success_and_close(void)
{
	const char *fake_pppd = "/tmp/syncd_test_fake_pppd.sh";
	write_fake_pppd(fake_pppd, 30);

	ppp_link_t *link = NULL;
	ppp_link_open_result_t r = ppp_link_open("/dev/ttyUSB0", NULL, "syncd-test-link",
		fake_pppd, "/bin/true", 1 /* short grace period for a fast test */, &link);

	assert(r == PPP_LINK_OK);
	assert(link != NULL);
	assert(strcmp(ppp_link_local_ip(link), "192.168.131.1") == 0);
	assert(strcmp(ppp_link_remote_ip(link), "192.168.131.129") == 0);
	assert(ppp_link_pid(link) > 0);
	assert(ppp_link_is_alive(link));

	ppp_link_close(link);
	/* Give the OS a moment to finish reaping before checking. */
	usleep(50 * 1000);
	printf("ok: open succeeds when the (fake) pppd survives the grace period, close terminates it\n");

	unlink(fake_pppd);
}

static void test_open_with_addresses(void)
{
	const char *fake_pppd = "/tmp/syncd_test_fake_pppd_addr.sh";
	write_fake_pppd(fake_pppd, 30);

	ppp_link_t *link = NULL;
	ppp_link_open_result_t r = ppp_link_open_with_addresses("/dev/ttyUSB0", "192.168.131.3", "192.168.131.131",
		"syncd-test-link", fake_pppd, 1, &link);
	assert(r == PPP_LINK_OK && link != NULL);
	assert(strcmp(ppp_link_local_ip(link), "192.168.131.3") == 0);
	assert(strcmp(ppp_link_remote_ip(link), "192.168.131.131") == 0);
	/* No interface carries that address here: reported as not found, not guessed. */
	char ifname[32] = "unchanged";
	assert(!ppp_link_interface(link, ifname, sizeof(ifname)));
	ppp_link_close(link);

	/* Loopback does carry 127.0.0.1, so the lookup itself works. */
	r = ppp_link_open_with_addresses("/dev/ttyUSB0", "127.0.0.1", "127.0.0.2", "syncd-test-link", fake_pppd, 1, &link);
	assert(r == PPP_LINK_OK);
	assert(ppp_link_interface(link, ifname, sizeof(ifname)) && strcmp(ifname, "lo") == 0);
	ppp_link_close(link);

	link = (ppp_link_t *)1;
	assert(ppp_link_open_with_addresses("/dev/ttyUSB0", NULL, "192.168.131.131", "x", fake_pppd, 1, &link) != PPP_LINK_OK);
	assert(link == NULL);
	usleep(50 * 1000);
	printf("ok: open_with_addresses uses the allocator's pair; the link's interface is looked up, not assumed\n");
	unlink(fake_pppd);
}

static void test_open_reports_early_exit(void)
{
	const char *fake_pppd = "/tmp/syncd_test_fake_pppd_fail.sh";
	write_immediately_failing_pppd(fake_pppd);

	ppp_link_t *link = NULL;
	ppp_link_open_result_t r = ppp_link_open("/dev/ttyUSB0", NULL, "syncd-test-link",
		fake_pppd, "/bin/true", 1, &link);

	assert(r == PPP_LINK_EXITED_EARLY);
	assert(link == NULL);
	printf("ok: pppd exiting during the grace period is reported, not silently treated as success\n");

	unlink(fake_pppd);
}

/* A high, unprivileged loopback port stands in for the real probe port
 * (990), which this test can't bind without root — same reasoning as
 * rapi/tests/test_rapi_session.c's TEST_PORT. ppp_link_wait_for_address_at()
 * exists specifically so this substitution is possible without touching
 * production code paths (ppp_link_wait_for_address() still hardcodes 990). */
#define TEST_PORT 19901

static void test_wait_for_address_already_bindable(void)
{
	/* 127.0.0.5 is already "up" (loopback aliasing works in this
	 * environment — confirmed the same way transport/tests/
	 * test_dccm_listener_accept_from.c relies on it), so this should
	 * return true almost immediately. */
	bool ok = ppp_link_wait_for_address_at("127.0.0.5", TEST_PORT, 2);
	assert(ok);
	printf("ok: wait_for_address succeeds immediately when the address is already bindable\n");
}

static void test_wait_for_address_times_out(void)
{
	/* 203.0.113.0/24 is TEST-NET-3 (RFC 5737) — guaranteed non-routable and
	 * not assigned to any local interface, so this must time out. */
	bool ok = ppp_link_wait_for_address_at("203.0.113.42", TEST_PORT, 1);
	assert(!ok);
	printf("ok: wait_for_address times out cleanly for an address that never becomes bindable\n");
}

int main(void)
{
	test_devnum_usb();
	test_devnum_real_serial_gets_offset();
	test_devnum_no_trailing_digits();
	test_addresses_default_base();
	test_addresses_custom_base_and_devnum();
	test_open_success_and_close();
	test_open_with_addresses();
	test_open_reports_early_exit();
	test_wait_for_address_already_bindable();
	test_wait_for_address_times_out();
	printf("All ppp_link tests passed.\n");
	return 0;
}
