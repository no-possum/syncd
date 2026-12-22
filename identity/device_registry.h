/*
 * device_registry.h — the "device profile store" from architecture doc §2.7:
 * remembers devices across connections, one small flat file per device.
 *
 * Deliberately NOT what the original called a "connection file"
 * (synce_get_connection_filename(3): a single ~/.synce/active_connection
 * pointer to whatever's connected *right now*, useful for a one-connection-
 * at-a-time daemon like vdccm). This is the richer, explicitly-planned
 * replacement the architecture doc calls for: a keyed store of everything
 * known about each device that's ever connected, so "have we seen this one
 * before" is answerable without an active connection.
 *
 * Records all three identity tiers the architecture doc keeps distinct
 * (transport / CE device / partnership) rather than collapsing them, since
 * which one ends up authoritative for "same device" is explicitly still
 * open pending real-hardware testing. For now, NAME is the lookup key
 * (matching what a user actually recognizes their device by, and how the
 * original's tooling thought about devices) — but current_partner_id and
 * pseudo_guid are recorded alongside it specifically so a future pass can
 * revisit that choice without having thrown the data away. If a name
 * collides with a different pseudo_guid on upsert, that's flagged (see
 * device_registry_upsert()'s return value) rather than silently treated as
 * the same device or silently overwritten.
 *
 * Storage: one flat `key=value` text file per device, directory supplied by
 * the caller (this module doesn't resolve ~/.synce-revisited or similar
 * itself — keeping it a pure, testable store; whatever wires up syncd picks
 * the real path). Deliberately plaintext, matching the original's apparent
 * lack of password encryption at rest — files are written with 0600
 * permissions as the one hardening step taken here; further hardening
 * (actual encryption at rest) is a documented gap, not an oversight.
 */
#ifndef SYNCE_REVISITED_DEVICE_REGISTRY_H
#define SYNCE_REVISITED_DEVICE_REGISTRY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

typedef struct {
	char name[128];              /* CE device identity tier — lookup key, see file comment */
	char platform_name[128];
	char model_name[128];
	uint8_t os_major;
	uint8_t os_minor;
	uint16_t cpu_type;
	uint32_t current_partner_id; /* partnership identity tier — meaning not yet fully confirmed */
	char pseudo_guid[39];        /* see dccm_control.h — not a real GUID, but stable per matching header bytes */
	char cached_password[128];   /* empty string if none cached */
	char last_local_ip[32];      /* transport identity tier, best-effort: what ppp/control last used */
	char last_remote_ip[32];
	char transport_hint[128];    /* e.g. the tty path last seen on — informational, not a key */
	time_t last_seen;

	/* Transport metadata of the LAST connection (networking guide Phase 3).
	 * Informational, never a key: a device is not identified by the tty,
	 * adapter or interface it happened to arrive on. Every field may be empty
	 * (a profile written before Phase 3, or a transport without that notion —
	 * an IrDA or native-netdev link has no tty, for instance). Appended at the
	 * end of the struct so existing positional users are unaffected. */
	char last_transport[32];     /* synce_transport_name(): "usb-serial", "irda-ircomm", ... */
	char last_provider[64];      /* connectivity provider that carried the link */
	char last_interface[32];     /* netdev that carried it, e.g. "ppp0" */
	char last_adapter[128];      /* physical adapter id (udev DEVPATH, or the tty when unknown) */
	char last_tty[128];          /* tty path, "" when the transport has none */
} device_profile_t;

typedef enum {
	DEVICE_REGISTRY_NEW,          /* no existing profile with this name; one was created */
	DEVICE_REGISTRY_UPDATED,      /* existing profile with this name and a matching pseudo_guid was updated */
	DEVICE_REGISTRY_NAME_COLLISION, /* existing profile with this name but a DIFFERENT pseudo_guid — see file comment */
	DEVICE_REGISTRY_ERROR,
} device_registry_upsert_result_t;

/* Loads a profile by name from `profile_dir`. Returns false (with *out_profile
 * untouched) if no such profile exists or it can't be read/parsed. */
bool device_registry_load(const char *profile_dir, const char *name, device_profile_t *out_profile);

/*
 * Creates or updates the profile named `profile->name` in `profile_dir`.
 *
 * - If no profile with this name exists yet: writes it, returns
 *   DEVICE_REGISTRY_NEW.
 * - If one exists with a matching pseudo_guid (or the existing one has an
 *   empty pseudo_guid, e.g. from an older/partial record): overwrites it,
 *   returns DEVICE_REGISTRY_UPDATED.
 * - If one exists with a DIFFERENT non-empty pseudo_guid: does NOT
 *   overwrite it — returns DEVICE_REGISTRY_NAME_COLLISION so the caller can
 *   decide (e.g. surface this to the user rather than silently merging two
 *   different physical devices that happen to share a CE device name).
 *
 * cached_password is preserved from the existing record if `profile`'s own
 * cached_password is empty (so a routine identity refresh doesn't require
 * re-supplying a password that was already accepted before).
 */
device_registry_upsert_result_t device_registry_upsert(const char *profile_dir, const device_profile_t *profile);

/*
 * Clears the cached password in the named profile (rewriting the file with
 * every other field untouched). Used when a cached password is rejected by
 * the device: device_registry_upsert() deliberately PRESERVES an existing
 * password when the new record carries none, so without an explicit clear a
 * stale password would be re-sent on every reconnect — and a device may count
 * or throttle failed attempts. Returns true if the profile exists and is now
 * password-free (including when it already was); false if there is no such
 * profile or it couldn't be rewritten.
 */
bool device_registry_clear_password(const char *profile_dir, const char *name);

/* Lists the names of all profiles currently stored in `profile_dir`. Returns
 * the count written into out_names (each up to 128 bytes, matching
 * device_profile_t.name), up to max_names, or -1 on error. */
int device_registry_list(const char *profile_dir, char out_names[][128], int max_names);

/* ---- housekeeping additions (syncd CLI) — appended, nothing above changed ---- */

/* Deletes the named profile file (and with it the cached password). Returns
 * true if the profile is gone afterwards, including when it never existed. */
bool device_registry_remove(const char *profile_dir, const char *name);

/* Path of a per-device companion file kept next to the profile:
 * "<profile_dir>/<sanitized name><extension>", using the same filename
 * sanitizer as the profile itself (e.g. extension ".sync" for
 * sync/sync_prefs.h). `extension` must start with '.'. */
void device_registry_sidecar_path(const char *profile_dir, const char *name, const char *extension, char *out,
	size_t out_size);

#endif /* SYNCE_REVISITED_DEVICE_REGISTRY_H */
