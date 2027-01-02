/* SPDX-License-Identifier: MIT */
/*
 * sync_prefs.h — which replication streams may run for which device, and the
 * host's record of the partnerships it created.
 *
 * Two layers, and the rule between them (networking guide §8: "Global
 * configuration must remain authoritative ... A device profile may select
 * preferences but must not override a globally disabled service"):
 *
 *   GLOBAL   /etc/syncd/syncd.conf (or --config FILE)
 *
 *       [services]
 *       rra_enabled = true        # master switch for all replication
 *
 *       [services.sync]
 *       automatic = false         # start replication when a device connects
 *       files = true              # each stream: may it run at all?
 *       contacts = true
 *       calendar = true
 *       tasks = true
 *       files_dir = "~/Jornada"  # optional: keep the device's files in <files_dir>/<device>
 *       files_user = "alice"     # optional: whose folder; default: who created the partnership
 *
 *   DEVICE   <profile-dir>/<device>.sync  (a sidecar next to the device's
 *            .profile; device_profile_t itself is not touched)
 *
 *       stream.files=on|off|default
 *       stream.contacts=...   stream.calendar=...   stream.tasks=...
 *       automatic=on|off|default
 *       partner.<8 hex id>=<slot>|<created unix time>|<computer name>
 *       partner_user.<8 hex id>=<Linux user who created it>
 *       partner_dir.<8 hex id>=<absolute folder for this partnership, instead of files_dir/<device>>
 *
 * Effective value of a stream = rra_enabled AND global stream switch AND
 * (device preference, where "default" follows the global switch). A device
 * "on" never turns on something the global configuration turned off.
 *
 * This is the API the RRA replication code asks before starting a stream:
 *     sync_prefs_stream_enabled(profile_dir, config_path, device_name, SYNC_STREAM_FILES)
 * or, by the type name the device announces over RRA ("File", "Contact",
 * "Appointment", "Task"):
 *     sync_prefs_rra_type_enabled(profile_dir, config_path, device_name, "File")
 * RRA types this table does not know (Inbox, Ink, Favorite, ...) are OFF.
 */
#ifndef SYNCD_SYNC_PREFS_H
#define SYNCD_SYNC_PREFS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include <time.h>

#define SYNC_PREFS_DEFAULT_CONFIG_PATH "/etc/syncd/syncd.conf"
#define SYNC_PREFS_SIDECAR_EXTENSION ".sync"
#define SYNC_PREFS_MAX_PARTNERS 8

typedef enum {
	SYNC_STREAM_FILES = 0,
	SYNC_STREAM_CONTACTS,
	SYNC_STREAM_CALENDAR,
	SYNC_STREAM_TASKS,
	SYNC_STREAM_COUNT
} sync_stream_t;

/* "files" / "contacts" / "calendar" / "tasks" (config keys and CLI names). */
const char *sync_stream_name(sync_stream_t s);
/* The RRA object type name (librra syncmgr.h): "File", "Contact", "Appointment", "Task". */
const char *sync_stream_rra_type(sync_stream_t s);
/* Accepts the CLI name, the RRA type name, and singular/plural forms, case-insensitively. */
bool sync_stream_parse(const char *text, sync_stream_t *out);

typedef struct {
	bool rra_enabled;
	bool automatic;
	bool stream[SYNC_STREAM_COUNT];
	char files_dir[400];  /* "" = no host folder */
	char files_user[64];  /* "" = the user recorded with the partnership */
} sync_global_config_t;

void sync_global_defaults(sync_global_config_t *cfg);

/* Reads [services] and [services.sync] from a syncd.conf; every other
 * section is ignored (the network manager owns [network...]). Returns 0 on
 * success, 1 if the file does not exist (cfg untouched), -1 on a syntax error
 * or an unknown key in those two sections (message in err). */
int sync_global_load_file(sync_global_config_t *cfg, const char *path, char *err, size_t err_size);

typedef enum { SYNC_PREF_DEFAULT = 0, SYNC_PREF_ON, SYNC_PREF_OFF } sync_pref_t;
const char *sync_pref_str(sync_pref_t p);

typedef struct {
	uint32_t id;
	int slot;        /* slot it was created in (1 or 2) */
	time_t created;
	char name[64];   /* computer name written to the device's PName */
	char user[64];   /* Linux user the files folder belongs to, "" = none recorded */
	char files_dir[400]; /* this partnership's own folder, "" = none */
} sync_partner_record_t;

typedef struct {
	sync_pref_t stream[SYNC_STREAM_COUNT];
	sync_pref_t automatic;
	sync_partner_record_t partners[SYNC_PREFS_MAX_PARTNERS];
	int partner_count;
} sync_device_prefs_t;

/* A device with no sidecar has all-default preferences and no partner
 * records: that is success. false only on a read error. */
bool sync_device_prefs_load(const char *profile_dir, const char *device_name, sync_device_prefs_t *out);
/* Atomic (write to a temp file, rename), 0600. */
bool sync_device_prefs_save(const char *profile_dir, const char *device_name, const sync_device_prefs_t *prefs);
/* Removes the sidecar. true if it is gone (including if it never existed). */
bool sync_device_prefs_remove(const char *profile_dir, const char *device_name);

/* Partner-record helpers (in-memory; call save afterwards). */
const sync_partner_record_t *sync_device_prefs_find_partner(const sync_device_prefs_t *prefs, uint32_t id);
/* Adds or replaces the record for `id`. false if the table is full. */
bool sync_device_prefs_put_partner(sync_device_prefs_t *prefs, uint32_t id, int slot, const char *name, time_t created);
bool sync_device_prefs_drop_partner(sync_device_prefs_t *prefs, uint32_t id);
/* Records `user` for the partnership unless one is recorded already. true = changed. */
bool sync_device_prefs_claim_user(sync_device_prefs_t *prefs, uint32_t id, const char *user);
/* The login name of `uid` into out. false for root (nothing to record) and unknown ids. */
bool sync_user_name(uid_t uid, char *out, size_t out_size);

typedef struct {
	bool enabled;
	const char *reason; /* static text: why it is on or off */
} sync_effective_t;

sync_effective_t sync_prefs_effective_stream(const sync_global_config_t *global, const sync_device_prefs_t *device,
	sync_stream_t s);
/* Automatic replication on connect: rra_enabled AND global automatic AND not device "off". */
sync_effective_t sync_prefs_effective_automatic(const sync_global_config_t *global, const sync_device_prefs_t *device);

/* One-call forms for the replication code. config_path NULL = the default
 * path; a missing config file means built-in defaults. Any error (unreadable
 * sidecar, config syntax error) answers false: when in doubt, do not sync. */
bool sync_prefs_stream_enabled(const char *profile_dir, const char *config_path, const char *device_name,
	sync_stream_t s);
bool sync_prefs_rra_type_enabled(const char *profile_dir, const char *config_path, const char *device_name,
	const char *rra_type_name);

#endif /* SYNCD_SYNC_PREFS_H */
