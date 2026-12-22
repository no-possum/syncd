#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "../ppp/ppp_session.h"
#include "../manager/provider_registry.h"
#include "../providers/usb_serial/usb_serial_provider.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define ARGS_FILE "/tmp/synce_test_ppp_session.args"
#define TEST_PORT 19911

static void write_script(const char *path, const char *body)
{
	FILE *f = fopen(path, "w");
	assert(f);
	fprintf(f, "#!/bin/sh\n%s\n", body);
	fclose(f);
	chmod(path, 0755);
}

static char *slurp_line(const char *path)
{
	static char buf[512];
	FILE *f = fopen(path, "r");
	assert(f);
	assert(fgets(buf, sizeof(buf), f));
	fclose(f);
	buf[strcspn(buf, "\n")] = '\0';
	return buf;
}

static double now_s(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

/* ---- ppp_session ---- */

static void test_argv_order_matches_the_proven_invocation(void)
{
	const char *fake = "/tmp/synce_test_fake_pppd_args.sh";
	unlink(ARGS_FILE);
	write_script(fake, "echo \"$@\" > " ARGS_FILE "\nexec sleep 30");

	ppp_config_t c;
	memset(&c, 0, sizeof(c));
	c.pppd_path = fake;
	c.device_path = "/dev/ttyUSB0";
	c.speed = "115200";
	c.local_ip = "192.168.131.1";
	c.remote_ip = "192.168.131.129";
	c.dns_ip = "192.168.131.1";
	c.link_name = "t";
	c.peer_name = "synce-revisited";
	const char *extra[] = { "debug", NULL };
	c.extra_args = extra;
	c.grace_period_seconds = 1;

	ppp_session_t *s = NULL;
	assert(ppp_session_open(&c, &s) == PPP_SESSION_OK);
	assert(strcmp(slurp_line(ARGS_FILE),
		"/dev/ttyUSB0 115200 192.168.131.1:192.168.131.129 ms-dns 192.168.131.1 linkname t call synce-revisited debug") == 0);
	assert(strcmp(ppp_session_local_ip(s), "192.168.131.1") == 0);
	assert(ppp_session_is_alive(s) && ppp_session_pid(s) > 0);
	assert(ppp_session_interface(s)[0] == '\0'); /* unknown until ready */
	ppp_session_close(s);
	unlink(fake);
	unlink(ARGS_FILE);
	printf("ok: pppd argument order is identical to the hardware-proven invocation\n");
}

static void test_bad_config_and_early_exit(void)
{
	ppp_session_t *s = NULL;
	ppp_config_t c;
	memset(&c, 0, sizeof(c));
	c.local_ip = "10.0.0.1"; /* remote missing */
	assert(ppp_session_open(&c, &s) == PPP_SESSION_BAD_CONFIG && !s);
	assert(ppp_session_open(NULL, &s) == PPP_SESSION_BAD_CONFIG);

	const char *fake = "/tmp/synce_test_fake_pppd_fail2.sh";
	write_script(fake, "exit 1");
	memset(&c, 0, sizeof(c));
	c.pppd_path = fake;
	c.grace_period_seconds = 1;
	assert(ppp_session_open(&c, &s) == PPP_SESSION_EXITED_EARLY && !s);

	memset(&c, 0, sizeof(c));
	c.pppd_path = "/nonexistent/pppd";
	c.grace_period_seconds = 1;
	assert(ppp_session_open(&c, &s) == PPP_SESSION_EXITED_EARLY && !s); /* exec failure exits 127 */
	unlink(fake);
	printf("ok: unpaired addresses rejected; early/failed exec reported, never success\n");
}

static void test_close_escalates_to_sigkill(void)
{
	const char *fake = "/tmp/synce_test_fake_pppd_stubborn.sh";
	write_script(fake, "trap '' TERM\nwhile :; do sleep 1; done");
	ppp_config_t c;
	memset(&c, 0, sizeof(c));
	c.pppd_path = fake;
	c.grace_period_seconds = 1;
	ppp_session_t *s = NULL;
	assert(ppp_session_open(&c, &s) == PPP_SESSION_OK);
	pid_t pid = ppp_session_pid(s);
	double t0 = now_s();
	ppp_session_close(s); /* must not hang on a pppd that ignores SIGTERM */
	assert(now_s() - t0 < 8.0);
	assert(kill(pid, 0) != 0); /* gone and reaped */
	unlink(fake);
	printf("ok: a pppd that ignores SIGTERM is killed after the bounded wait\n");
}

static void test_wait_ready_paths(void)
{
	assert(ppp_session_wait_for_address_at("127.0.0.5", TEST_PORT, 2));
	assert(!ppp_session_wait_for_address_at("203.0.113.42", TEST_PORT, 1));

	/* A pppd that dies after the grace period: wait_ready must notice, not
	 * burn the whole timeout. */
	const char *fake = "/tmp/synce_test_fake_pppd_dies.sh";
	write_script(fake, "sleep 2\nexit 0");
	ppp_config_t c;
	memset(&c, 0, sizeof(c));
	c.pppd_path = fake;
	c.local_ip = "203.0.113.42";
	c.remote_ip = "203.0.113.43";
	c.grace_period_seconds = 1;
	ppp_session_t *s = NULL;
	assert(ppp_session_open(&c, &s) == PPP_SESSION_OK);
	double t0 = now_s();
	assert(!ppp_session_wait_ready_at(s, TEST_PORT, 20));
	assert(now_s() - t0 < 8.0);
	ppp_session_close(s);
	unlink(fake);

	/* Ready path + interface discovery against loopback. */
	write_script(fake, "exec sleep 30");
	c.local_ip = "127.0.0.1";
	c.remote_ip = "127.0.0.2";
	assert(ppp_session_open(&c, &s) == PPP_SESSION_OK);
	assert(ppp_session_wait_ready_at(s, TEST_PORT, 3));
	assert(strcmp(ppp_session_interface(s), "lo") == 0);
	ppp_session_close(s);
	unlink(fake);

	char name[32];
	assert(!ppp_session_resolve_interface("203.0.113.42", name, sizeof(name)));
	assert(!ppp_session_resolve_interface("not-an-ip", name, sizeof(name)));
	printf("ok: readiness probe, early bail-out on a dead pppd, interface discovery\n");
}

/* ---- registry + descriptor ---- */

static void test_registry_and_descriptor(void)
{
	connectivity_registry_reset();
	usb_serial_config_t cfg;
	usb_serial_config_defaults(&cfg);
	assert(connectivity_registry_register(usb_serial_provider_ops(), &cfg));
	assert(!connectivity_registry_register(usb_serial_provider_ops(), &cfg)); /* duplicate name */
	assert(!connectivity_registry_register(NULL, NULL));
	assert(connectivity_registry_count() == 1);
	assert(connectivity_registry_find(USB_SERIAL_PROVIDER_NAME)->context == &cfg);
	assert(connectivity_registry_find("irda-ircomm") == NULL); /* scaffolded, not registered */
	assert(connectivity_registry_find_by_transport(SYNCE_TRANSPORT_USB_SERIAL));
	assert(connectivity_registry_find_by_transport(SYNCE_TRANSPORT_IRDA_IRCOMM) == NULL);
	assert(connectivity_registry_at(1) == NULL);

	synce_connection_t c;
	memset(&c, 0, sizeof(c));
	char buf[64];
	synce_connection_describe(&c, buf, sizeof(buf));
	assert(strcmp(buf, "unknown:?") == 0);
	c.type = SYNCE_TRANSPORT_USB_SERIAL;
	snprintf(c.tty_path, sizeof(c.tty_path), "/dev/ttyUSB0");
	synce_connection_describe(&c, buf, sizeof(buf));
	assert(strcmp(buf, "usb-serial:/dev/ttyUSB0") == 0);
	c.type = SYNCE_TRANSPORT_IRDA_IRCOMM;
	c.tty_path[0] = '\0';
	snprintf(c.interface_name, sizeof(c.interface_name), "ppp1");
	synce_connection_describe(&c, buf, sizeof(buf));
	assert(strcmp(buf, "irda-ircomm:ppp1") == 0); /* no tty required downstream */
	connectivity_registry_reset();
	printf("ok: provider registry (dups/lookup) and transport-neutral descriptor (no tty required)\n");
}

/* ---- usb-serial provider ---- */

static void test_usb_serial_addressing_and_open(void)
{
	assert(usb_serial_devnum("/dev/ttyUSB0") == 0);
	assert(usb_serial_devnum("/dev/ttyUSB12") == 12);
	assert(usb_serial_devnum("/dev/ttyS1") == 121);
	assert(usb_serial_devnum("/dev/ttyUSB") == -1);
	char l[32], r[32];
	usb_serial_addresses(0, NULL, l, r);
	assert(strcmp(l, "192.168.131.1") == 0 && strcmp(r, "192.168.131.129") == 0);
	usb_serial_addresses(5, "10.0.0", l, r);
	assert(strcmp(l, "10.0.0.6") == 0 && strcmp(r, "10.0.0.134") == 0);

	const char *fake = "/tmp/synce_test_fake_pppd_usb.sh";
	unlink(ARGS_FILE);
	write_script(fake, "echo \"$@\" > " ARGS_FILE "\nexec sleep 30");

	usb_serial_config_t cfg;
	usb_serial_config_defaults(&cfg);
	cfg.pppd_path = fake;
	cfg.grace_period_seconds = 1;
	const connectivity_provider_ops_t *ops = usb_serial_provider_ops();
	assert(ops->capabilities & CONNECTIVITY_CAP_NEEDS_CONNECT_HELPER);

	synce_connection_t conn;
	connectivity_target_t bad = { .device_path = "/dev/ttyUSB" };
	assert(ops->open(&cfg, &bad, &conn) == CONNECTIVITY_OPEN_BAD_TARGET);
	connectivity_target_t none = { 0 };
	assert(ops->open(&cfg, &none, &conn) == CONNECTIVITY_OPEN_BAD_TARGET);

	connectivity_target_t t = { .adapter_id = "usb-1.2", .device_path = "/dev/ttyUSB0", .link_name = "synce-test" };
	assert(ops->open(&cfg, &t, &conn) == CONNECTIVITY_OPEN_OK);
	assert(conn.type == SYNCE_TRANSPORT_USB_SERIAL);
	assert(strcmp(conn.provider_id, "usb-serial") == 0 && strcmp(conn.adapter_id, "usb-1.2") == 0);
	assert(strcmp(conn.tty_path, "/dev/ttyUSB0") == 0);
	assert(strcmp(conn.local_ip, "192.168.131.1") == 0 && strcmp(conn.remote_ip, "192.168.131.129") == 0);
	assert(!conn.has_ip && conn.interface_name[0] == '\0'); /* not verified until wait_ready */
	assert(ops->is_alive(&cfg, &conn));
	assert(strcmp(slurp_line(ARGS_FILE),
		"/dev/ttyUSB0 115200 192.168.131.1:192.168.131.129 ms-dns 192.168.131.1 linkname synce-test call synce-revisited") == 0);
	ops->close(&cfg, &conn);
	assert(conn.provider_context == NULL && !conn.has_ip);

	/* Phase 2: the address pair comes from the allocator via the target. With
	 * the legacy pair for ttyUSB0, pppd's command line is byte-identical. */
	unlink(ARGS_FILE);
	connectivity_target_t leased = { .device_path = "/dev/ttyUSB0", .link_name = "synce-test",
		.local_ip = "192.168.131.1", .remote_ip = "192.168.131.129" };
	assert(ops->open(&cfg, &leased, &conn) == CONNECTIVITY_OPEN_OK);
	assert(strcmp(slurp_line(ARGS_FILE),
		"/dev/ttyUSB0 115200 192.168.131.1:192.168.131.129 ms-dns 192.168.131.1 linkname synce-test call synce-revisited") == 0);
	ops->close(&cfg, &conn);

	/* A different leased pair is used as given (and ms-dns follows the host side),
	 * even for a tty whose name carries no number. */
	unlink(ARGS_FILE);
	connectivity_target_t other = { .device_path = "/dev/ttyACM", .link_name = "synce-test",
		.local_ip = "192.168.131.2", .remote_ip = "192.168.131.130" };
	assert(ops->open(&cfg, &other, &conn) == CONNECTIVITY_OPEN_OK);
	assert(strcmp(conn.local_ip, "192.168.131.2") == 0 && strcmp(conn.remote_ip, "192.168.131.130") == 0);
	assert(strcmp(slurp_line(ARGS_FILE),
		"/dev/ttyACM 115200 192.168.131.2:192.168.131.130 ms-dns 192.168.131.2 linkname synce-test call synce-revisited") == 0);
	ops->close(&cfg, &conn);

	/* Half a pair is a caller bug, not something to guess around. */
	connectivity_target_t half = { .device_path = "/dev/ttyUSB0", .local_ip = "192.168.131.1" };
	assert(ops->open(&cfg, &half, &conn) == CONNECTIVITY_OPEN_BAD_TARGET);

	unlink(fake);
	unlink(ARGS_FILE);
	printf("ok: usb-serial provider keeps the 192.168.131.x scheme, fills the descriptor, defers has_ip to wait_ready\n");
	printf("ok: allocator-supplied address pairs are used verbatim; the legacy pair yields the identical pppd argv\n");
}

int main(void)
{
	test_argv_order_matches_the_proven_invocation();
	test_bad_config_and_early_exit();
	test_close_escalates_to_sigkill();
	test_wait_ready_paths();
	test_registry_and_descriptor();
	test_usb_serial_addressing_and_open();
	printf("All connectivity tests passed.\n");
	return 0;
}
