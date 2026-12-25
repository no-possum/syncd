/* SPDX-License-Identifier: MIT */
#define _DEFAULT_SOURCE
#include "device_registry.h"
#include "../support/log.h"
#include "../support/secure.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define PROFILE_EXTENSION ".profile"

/* Sanitizes `name` into a safe filename: alnum/./-/_ pass through, anything
 * else (including '/') becomes '_'. The stored "name=" field inside the
 * file remains the real name — this is purely to make a filesystem-safe
 * path, not the identity key itself. */
static void sanitize_filename(const char *name, char *out, size_t out_size)
{
	size_t i = 0;
	for (; name[i] != '\0' && i + 1 < out_size; i++) {
		unsigned char c = (unsigned char)name[i];
		out[i] = (isalnum(c) || c == '.' || c == '-' || c == '_') ? (char)c : '_';
	}
	out[i] = '\0';
}

static void profile_path(const char *profile_dir, const char *name, char *out, size_t out_size)
{
	char safe_name[128];
	sanitize_filename(name, safe_name, sizeof(safe_name));
	snprintf(out, out_size, "%s/%s%s", profile_dir, safe_name, PROFILE_EXTENSION);
}

/* Writes one "key=value" line, replacing any embedded newline in value with
 * a space (this is a flat line-oriented format; embedded newlines would
 * corrupt it, and no field here has a legitimate reason to contain one). */
static void write_kv_string(FILE *f, const char *key, const char *value)
{
	fprintf(f, "%s=", key);
	for (const char *p = value; *p; p++)
		fputc(*p == '\n' || *p == '\r' ? ' ' : *p, f);
	fputc('\n', f);
}

static bool write_profile_file(const char *path, const device_profile_t *profile)
{
	/* Open with restrictive permissions from the start (O_CREAT mode is
	 * subject to umask, so an explicit fchmod afterward is the reliable
	 * part — see file header's note on this being the one hardening step
	 * taken for what is otherwise a plaintext store). */
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (fd < 0) {
		sr_error("open(%s) failed: %s", path, strerror(errno));
		return false;
	}
	fchmod(fd, 0600);

	FILE *f = fdopen(fd, "w");
	if (!f) {
		sr_error("fdopen(%s) failed: %s", path, strerror(errno));
		close(fd);
		return false;
	}

	write_kv_string(f, "name", profile->name);
	write_kv_string(f, "platform_name", profile->platform_name);
	write_kv_string(f, "model_name", profile->model_name);
	fprintf(f, "os_major=%u\n", profile->os_major);
	fprintf(f, "os_minor=%u\n", profile->os_minor);
	fprintf(f, "cpu_type=%u\n", profile->cpu_type);
	fprintf(f, "current_partner_id=%u\n", profile->current_partner_id);
	write_kv_string(f, "pseudo_guid", profile->pseudo_guid);
	write_kv_string(f, "cached_password", profile->cached_password);
	write_kv_string(f, "last_local_ip", profile->last_local_ip);
	write_kv_string(f, "last_remote_ip", profile->last_remote_ip);
	write_kv_string(f, "transport_hint", profile->transport_hint);
	write_kv_string(f, "last_transport", profile->last_transport);
	write_kv_string(f, "last_provider", profile->last_provider);
	write_kv_string(f, "last_interface", profile->last_interface);
	write_kv_string(f, "last_adapter", profile->last_adapter);
	write_kv_string(f, "last_tty", profile->last_tty);
	fprintf(f, "last_seen=%ld\n", (long)profile->last_seen);

	bool ok = (fclose(f) == 0);
	if (!ok)
		sr_error("fclose(%s) failed: %s", path, strerror(errno));
	return ok;
}

/* Copies `value` into `field` (a fixed-size char array member), truncating
 * rather than overflowing if the stored value is somehow longer than the
 * struct field — a hand-edited or corrupted file shouldn't cause a crash. */
#define SET_FIELD(field, value) \
	do { \
		strncpy((field), (value), sizeof(field) - 1); \
		(field)[sizeof(field) - 1] = '\0'; \
	} while (0)

static bool read_profile_file(const char *path, device_profile_t *out_profile)
{
	FILE *f = fopen(path, "r");
	if (!f)
		return false;

	device_profile_t profile;
	memset(&profile, 0, sizeof(profile));

	char line[512];
	while (fgets(line, sizeof(line), f)) {
		size_t len = strlen(line);
		while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r'))
			line[--len] = '\0';

		char *eq = strchr(line, '=');
		if (!eq)
			continue; /* malformed line — skip rather than fail the whole load */
		*eq = '\0';
		const char *key = line;
		const char *value = eq + 1;

		if (strcmp(key, "name") == 0)
			SET_FIELD(profile.name, value);
		else if (strcmp(key, "platform_name") == 0)
			SET_FIELD(profile.platform_name, value);
		else if (strcmp(key, "model_name") == 0)
			SET_FIELD(profile.model_name, value);
		else if (strcmp(key, "os_major") == 0)
			profile.os_major = (uint8_t)atoi(value);
		else if (strcmp(key, "os_minor") == 0)
			profile.os_minor = (uint8_t)atoi(value);
		else if (strcmp(key, "cpu_type") == 0)
			profile.cpu_type = (uint16_t)atoi(value);
		else if (strcmp(key, "current_partner_id") == 0)
			profile.current_partner_id = (uint32_t)strtoul(value, NULL, 10);
		else if (strcmp(key, "pseudo_guid") == 0)
			SET_FIELD(profile.pseudo_guid, value);
		else if (strcmp(key, "cached_password") == 0)
			SET_FIELD(profile.cached_password, value);
		else if (strcmp(key, "last_local_ip") == 0)
			SET_FIELD(profile.last_local_ip, value);
		else if (strcmp(key, "last_remote_ip") == 0)
			SET_FIELD(profile.last_remote_ip, value);
		else if (strcmp(key, "transport_hint") == 0)
			SET_FIELD(profile.transport_hint, value);
		else if (strcmp(key, "last_transport") == 0)
			SET_FIELD(profile.last_transport, value);
		else if (strcmp(key, "last_provider") == 0)
			SET_FIELD(profile.last_provider, value);
		else if (strcmp(key, "last_interface") == 0)
			SET_FIELD(profile.last_interface, value);
		else if (strcmp(key, "last_adapter") == 0)
			SET_FIELD(profile.last_adapter, value);
		else if (strcmp(key, "last_tty") == 0)
			SET_FIELD(profile.last_tty, value);
		else if (strcmp(key, "last_seen") == 0)
			profile.last_seen = (time_t)strtol(value, NULL, 10);
		/* unknown keys silently ignored — forward compatibility with a
		 * later version of this module adding fields */
	}

	fclose(f);
	sr_secure_zero(line, sizeof(line)); /* may have held "cached_password=..." */
	*out_profile = profile;
	sr_secure_zero(&profile, sizeof(profile));
	return true;
}

bool device_registry_load(const char *profile_dir, const char *name, device_profile_t *out_profile)
{
	char path[512];
	profile_path(profile_dir, name, path, sizeof(path));
	return read_profile_file(path, out_profile);
}

device_registry_upsert_result_t device_registry_upsert(const char *profile_dir, const device_profile_t *profile)
{
	char path[512];
	profile_path(profile_dir, profile->name, path, sizeof(path));

	device_profile_t existing;
	bool had_existing = read_profile_file(path, &existing);

	device_profile_t to_write = *profile;
	device_registry_upsert_result_t result;

	if (had_existing) {
		bool both_guids_known = existing.pseudo_guid[0] != '\0' && profile->pseudo_guid[0] != '\0';
		if (both_guids_known && strcmp(existing.pseudo_guid, profile->pseudo_guid) != 0) {
			sr_warning("device_registry: name '%s' collides with a different pseudo_guid "
				"(existing=%s, new=%s) — not overwriting",
				profile->name, existing.pseudo_guid, profile->pseudo_guid);
			result = DEVICE_REGISTRY_NAME_COLLISION;
			goto done;
		}

		/* Preserve a previously-cached password if this upsert doesn't
		 * supply a new one — see file header. */
		if (to_write.cached_password[0] == '\0' && existing.cached_password[0] != '\0')
			SET_FIELD(to_write.cached_password, existing.cached_password);
	}

	if (!write_profile_file(path, &to_write))
		result = DEVICE_REGISTRY_ERROR;
	else
		result = had_existing ? DEVICE_REGISTRY_UPDATED : DEVICE_REGISTRY_NEW;

done:
	/* Both copies may carry a password; neither should outlive this call. */
	sr_secure_zero(&existing, sizeof(existing));
	sr_secure_zero(&to_write, sizeof(to_write));
	return result;
}

bool device_registry_clear_password(const char *profile_dir, const char *name)
{
	char path[512];
	profile_path(profile_dir, name, path, sizeof(path));

	device_profile_t profile;
	if (!read_profile_file(path, &profile))
		return false;

	bool ok = true;
	if (profile.cached_password[0] != '\0') {
		sr_secure_zero(profile.cached_password, sizeof(profile.cached_password));
		ok = write_profile_file(path, &profile);
		if (ok)
			sr_info("device_registry: cleared cached password for '%s'", name);
	}

	sr_secure_zero(&profile, sizeof(profile));
	return ok;
}

int device_registry_list(const char *profile_dir, char out_names[][128], int max_names)
{
	DIR *dir = opendir(profile_dir);
	if (!dir) {
		sr_error("opendir(%s) failed: %s", profile_dir, strerror(errno));
		return -1;
	}

	int count = 0;
	struct dirent *entry;
	while (count < max_names && (entry = readdir(dir)) != NULL) {
		size_t name_len = strlen(entry->d_name);
		size_t ext_len = strlen(PROFILE_EXTENSION);
		if (name_len <= ext_len)
			continue;
		if (strcmp(entry->d_name + name_len - ext_len, PROFILE_EXTENSION) != 0)
			continue;

		char full_path[768];
		snprintf(full_path, sizeof(full_path), "%s/%s", profile_dir, entry->d_name);

		device_profile_t profile;
		if (!read_profile_file(full_path, &profile))
			continue;

		SET_FIELD(out_names[count], profile.name);
		sr_secure_zero(&profile, sizeof(profile));
		count++;
	}

	closedir(dir);
	return count;
}

/* ---- housekeeping additions (syncd CLI) ---- */

bool device_registry_remove(const char *profile_dir, const char *name)
{
	char path[512];
	profile_path(profile_dir, name, path, sizeof(path));
	if (unlink(path) == 0) {
		sr_info("device_registry: removed profile for '%s'", name);
		return true;
	}
	return errno == ENOENT;
}

void device_registry_sidecar_path(const char *profile_dir, const char *name, const char *extension, char *out,
	size_t out_size)
{
	char safe_name[128];
	sanitize_filename(name, safe_name, sizeof(safe_name));
	snprintf(out, out_size, "%s/%s%s", profile_dir, safe_name, extension);
}
