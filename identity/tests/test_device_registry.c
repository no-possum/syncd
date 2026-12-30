/* SPDX-License-Identifier: MIT */
#define _DEFAULT_SOURCE
#include "../device_registry.h"

#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static char test_dir[] = "/tmp/syncd_test_registry_XXXXXX";

static void reset_test_dir(void)
{
	static bool created;
	if (!created) {
		assert(mkdtemp(test_dir));
		created = true;
	}
	char cmd[256];
	snprintf(cmd, sizeof(cmd), "rm -rf '%s' && mkdir -p '%s'", test_dir, test_dir);
	assert(system(cmd) == 0);
}

static void test_new_profile_roundtrip(void)
{
	reset_test_dir();

	device_profile_t profile;
	memset(&profile, 0, sizeof(profile));
	strcpy(profile.name, "Jornada728");
	strcpy(profile.platform_name, "H/PC Pro");
	strcpy(profile.model_name, "HP Jornada 728");
	profile.os_major = 3;
	profile.os_minor = 0;
	profile.cpu_type = 450;
	profile.current_partner_id = 0x1234;
	strcpy(profile.pseudo_guid, "{00000000-0003-0000-C201-000000000000}");
	strcpy(profile.last_local_ip, "192.168.131.1");
	strcpy(profile.last_remote_ip, "192.168.131.129");
	strcpy(profile.transport_hint, "/dev/ttyUSB0");
	profile.last_seen = 1700000000;

	device_registry_upsert_result_t r = device_registry_upsert(test_dir, &profile);
	assert(r == DEVICE_REGISTRY_NEW);

	device_profile_t loaded;
	memset(&loaded, 0, sizeof(loaded));
	assert(device_registry_load(test_dir, "Jornada728", &loaded));
	assert(strcmp(loaded.name, "Jornada728") == 0);
	assert(strcmp(loaded.platform_name, "H/PC Pro") == 0);
	assert(loaded.os_major == 3);
	assert(loaded.cpu_type == 450);
	assert(loaded.current_partner_id == 0x1234);
	assert(strcmp(loaded.pseudo_guid, "{00000000-0003-0000-C201-000000000000}") == 0);
	assert(strcmp(loaded.last_remote_ip, "192.168.131.129") == 0);
	assert(loaded.last_seen == 1700000000);

	/* File permissions: 0600, per the file header's hardening note. */
	struct stat st;
	char path[512];
	snprintf(path, sizeof(path), "%s/Jornada728.profile", test_dir);
	assert(stat(path, &st) == 0);
	assert((st.st_mode & 0777) == 0600);

	printf("ok: new profile write/load round trip, correct permissions\n");
}

static void test_load_missing_profile_fails(void)
{
	reset_test_dir();
	device_profile_t loaded;
	assert(!device_registry_load(test_dir, "NoSuchDevice", &loaded));
	printf("ok: loading a nonexistent profile fails cleanly\n");
}

static void test_update_same_guid(void)
{
	reset_test_dir();

	device_profile_t profile;
	memset(&profile, 0, sizeof(profile));
	strcpy(profile.name, "Jornada728");
	strcpy(profile.pseudo_guid, "{same-guid}");
	strcpy(profile.cached_password, "hunter2");
	strcpy(profile.last_remote_ip, "192.168.131.129");
	assert(device_registry_upsert(test_dir, &profile) == DEVICE_REGISTRY_NEW);

	/* A later reconnect: same guid, new remote IP (e.g. reconnected on a
	 * different tty and got a different devnum), no password supplied this
	 * time (should be preserved from the existing record). */
	device_profile_t update;
	memset(&update, 0, sizeof(update));
	strcpy(update.name, "Jornada728");
	strcpy(update.pseudo_guid, "{same-guid}");
	strcpy(update.last_remote_ip, "192.168.131.130");

	device_registry_upsert_result_t r = device_registry_upsert(test_dir, &update);
	assert(r == DEVICE_REGISTRY_UPDATED);

	device_profile_t loaded;
	assert(device_registry_load(test_dir, "Jornada728", &loaded));
	assert(strcmp(loaded.last_remote_ip, "192.168.131.130") == 0);
	assert(strcmp(loaded.cached_password, "hunter2") == 0); /* preserved */

	printf("ok: update with matching pseudo_guid preserves the cached password\n");
}

static void test_name_collision_different_guid(void)
{
	reset_test_dir();

	device_profile_t first;
	memset(&first, 0, sizeof(first));
	strcpy(first.name, "MyPDA");
	strcpy(first.pseudo_guid, "{guid-A}");
	assert(device_registry_upsert(test_dir, &first) == DEVICE_REGISTRY_NEW);

	device_profile_t second;
	memset(&second, 0, sizeof(second));
	strcpy(second.name, "MyPDA"); /* same name, different physical device */
	strcpy(second.pseudo_guid, "{guid-B}");

	device_registry_upsert_result_t r = device_registry_upsert(test_dir, &second);
	assert(r == DEVICE_REGISTRY_NAME_COLLISION);

	/* The original record must be untouched. */
	device_profile_t loaded;
	assert(device_registry_load(test_dir, "MyPDA", &loaded));
	assert(strcmp(loaded.pseudo_guid, "{guid-A}") == 0);

	printf("ok: name collision with a different pseudo_guid is flagged, not silently merged\n");
}

static void test_clear_password(void)
{
	reset_test_dir();

	device_profile_t profile;
	memset(&profile, 0, sizeof(profile));
	strcpy(profile.name, "Jornada728");
	strcpy(profile.pseudo_guid, "{same-guid}");
	strcpy(profile.cached_password, "stale-pw");
	strcpy(profile.last_remote_ip, "192.168.131.129");
	profile.os_major = 3;
	assert(device_registry_upsert(test_dir, &profile) == DEVICE_REGISTRY_NEW);

	assert(device_registry_clear_password(test_dir, "Jornada728"));

	device_profile_t loaded;
	assert(device_registry_load(test_dir, "Jornada728", &loaded));
	assert(loaded.cached_password[0] == '\0');
	/* Everything else must be untouched. */
	assert(strcmp(loaded.pseudo_guid, "{same-guid}") == 0);
	assert(strcmp(loaded.last_remote_ip, "192.168.131.129") == 0);
	assert(loaded.os_major == 3);

	/* The whole point: a later routine refresh (which carries no password)
	 * must NOT resurrect the cleared one — upsert only preserves what's
	 * still stored. */
	device_profile_t refresh;
	memset(&refresh, 0, sizeof(refresh));
	strcpy(refresh.name, "Jornada728");
	strcpy(refresh.pseudo_guid, "{same-guid}");
	assert(device_registry_upsert(test_dir, &refresh) == DEVICE_REGISTRY_UPDATED);
	assert(device_registry_load(test_dir, "Jornada728", &loaded));
	assert(loaded.cached_password[0] == '\0');

	/* The literal password text must not linger anywhere in the file. */
	char path[512], cmd[600];
	snprintf(path, sizeof(path), "%s/Jornada728.profile", test_dir);
	snprintf(cmd, sizeof(cmd), "! grep -q stale-pw '%s'", path);
	assert(system(cmd) == 0);

	/* Idempotent, and a missing profile is reported as such. */
	assert(device_registry_clear_password(test_dir, "Jornada728"));
	assert(!device_registry_clear_password(test_dir, "NoSuchDevice"));

	printf("ok: clear_password wipes only the password and isn't resurrected by a refresh\n");
}

static void test_list(void)
{
	reset_test_dir();

	device_profile_t a, b;
	memset(&a, 0, sizeof(a));
	memset(&b, 0, sizeof(b));
	strcpy(a.name, "DeviceA");
	strcpy(b.name, "DeviceB");
	assert(device_registry_upsert(test_dir, &a) == DEVICE_REGISTRY_NEW);
	assert(device_registry_upsert(test_dir, &b) == DEVICE_REGISTRY_NEW);

	char names[8][128];
	int count = device_registry_list(test_dir, names, 8);
	assert(count == 2);

	bool found_a = false, found_b = false;
	for (int i = 0; i < count; i++) {
		if (strcmp(names[i], "DeviceA") == 0)
			found_a = true;
		if (strcmp(names[i], "DeviceB") == 0)
			found_b = true;
	}
	assert(found_a && found_b);

	printf("ok: listing profiles finds all stored devices\n");
}

static void test_name_with_unsafe_characters(void)
{
	reset_test_dir();

	device_profile_t profile;
	memset(&profile, 0, sizeof(profile));
	strcpy(profile.name, "My/Weird Device:Name");

	assert(device_registry_upsert(test_dir, &profile) == DEVICE_REGISTRY_NEW);

	device_profile_t loaded;
	assert(device_registry_load(test_dir, "My/Weird Device:Name", &loaded));
	assert(strcmp(loaded.name, "My/Weird Device:Name") == 0); /* real name preserved inside the file */

	printf("ok: names with filesystem-unsafe characters are sanitized for the path but preserved as data\n");
}

/* Phase 3: last-connection transport metadata round-trips, and a profile
 * written before those fields existed still loads (fields empty) and gains
 * them on the next upsert without losing its cached password. */
static void test_transport_metadata_and_old_files(void)
{
	reset_test_dir();

	device_profile_t profile;
	memset(&profile, 0, sizeof(profile));
	strcpy(profile.name, "MetaJornada");
	strcpy(profile.pseudo_guid, "{00000000-0003-0000-C201-000000000000}");
	strcpy(profile.transport_hint, "/dev/ttyUSB0");
	strcpy(profile.last_transport, "usb-serial");
	strcpy(profile.last_provider, "usb-serial");
	strcpy(profile.last_interface, "ppp0");
	strcpy(profile.last_adapter, "/devices/platform/usb/1-1/ttyUSB0");
	strcpy(profile.last_tty, "/dev/ttyUSB0");
	profile.last_seen = 1700000001;
	assert(device_registry_upsert(test_dir, &profile) == DEVICE_REGISTRY_NEW);

	device_profile_t loaded;
	assert(device_registry_load(test_dir, "MetaJornada", &loaded));
	assert(strcmp(loaded.last_transport, "usb-serial") == 0);
	assert(strcmp(loaded.last_provider, "usb-serial") == 0);
	assert(strcmp(loaded.last_interface, "ppp0") == 0);
	assert(strcmp(loaded.last_adapter, "/devices/platform/usb/1-1/ttyUSB0") == 0);
	assert(strcmp(loaded.last_tty, "/dev/ttyUSB0") == 0);
	assert(loaded.last_seen == 1700000001);

	/* A pre-Phase-3 file, byte for byte what the previous version wrote. */
	char path[512];
	snprintf(path, sizeof(path), "%s/OldJornada.profile", test_dir);
	FILE *f = fopen(path, "w");
	assert(f);
	fputs("name=OldJornada\nplatform_name=Jupiter\nmodel_name=HP Jornada 720\nos_major=3\nos_minor=0\n"
		"cpu_type=2577\ncurrent_partner_id=4660\npseudo_guid={00000000-0003-0000-110A-000000000000}\n"
		"cached_password=1234\nlast_local_ip=192.168.131.1\nlast_remote_ip=192.168.131.129\n"
		"transport_hint=/dev/ttyUSB0\nlast_seen=1700000000\n", f);
	fclose(f);

	assert(device_registry_load(test_dir, "OldJornada", &loaded));
	assert(strcmp(loaded.model_name, "HP Jornada 720") == 0 && strcmp(loaded.cached_password, "1234") == 0);
	assert(strcmp(loaded.transport_hint, "/dev/ttyUSB0") == 0 && loaded.last_seen == 1700000000);
	assert(loaded.last_transport[0] == '\0' && loaded.last_tty[0] == '\0' && loaded.last_interface[0] == '\0');

	/* Next connection: identity refresh with metadata, no password supplied. */
	loaded.cached_password[0] = '\0';
	strcpy(loaded.last_transport, "usb-serial");
	strcpy(loaded.last_interface, "ppp0");
	assert(device_registry_upsert(test_dir, &loaded) == DEVICE_REGISTRY_UPDATED);
	device_profile_t again;
	assert(device_registry_load(test_dir, "OldJornada", &again));
	assert(strcmp(again.cached_password, "1234") == 0); /* preserved */
	assert(strcmp(again.last_transport, "usb-serial") == 0 && strcmp(again.last_interface, "ppp0") == 0);

	printf("ok: transport metadata round trip; pre-Phase-3 profiles load and upgrade, password kept\n");
}

int main(void)
{
	test_new_profile_roundtrip();
	test_load_missing_profile_fails();
	test_update_same_guid();
	test_name_collision_different_guid();
	test_clear_password();
	test_list();
	test_name_with_unsafe_characters();
	test_transport_metadata_and_old_files();
	printf("All device_registry tests passed.\n");
	return 0;
}
