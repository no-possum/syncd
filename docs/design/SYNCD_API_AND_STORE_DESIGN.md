# Syncd public API and canonical store: design

> **Design record**, approved on 2026-12-18. The store, the API, the client library, the sync engine and the DAV server
> have been built from it since. Current behaviour: [../SYNCD_API.md](../SYNCD_API.md), [../architecture/STORE.md](../architecture/STORE.md),
> [../architecture/DAV.md](../architecture/DAV.md).

Decisions taken (section 11): SQLite index plus blob files; JSON-RPC over a unix socket; a `syncd` group for access without sudo; the conflict policy is a setting, default "device wins". Syncing several device folders was considered and shelved: File sync stays the single RRA folder.

Where the implementation differs from the text below:

- **Checkpoints instead of one all-or-nothing commit (4.5).** `syncd_store_sync_checkpoint()` makes everything so far durable and keeps the transaction open, so a long sync does not hold the database write lock throughout and objects can be acknowledged to the device in batches. The rule is unchanged: acknowledge an object only after a checkpoint or commit that followed its put has returned OK.
- **Conflict setting lives in `[store] conflict`** (not `[services.sync]`), global only for now. A per-device override comes with the orchestrator.
- **Collections are keyed by (device, kind, name)**, where the name is always "default" today. This costs nothing and avoids a schema change if more collections are ever wanted.
- **File content is not stored twice (4.3).** For File objects the decoded body is recorded as a byte range of the raw payload.
- **Re-pair matching (4.6)** uses the raw payload hash, the file path, and a UID hint from the codec. Matching contacts by name and phone is left to the PIM codecs to supply as that hint.
- **The API reports version 0.1** and a `syncd.hello` with any other major version is refused.
- **Host-side writes of large content** (`store.blob.write`) are not built yet; `store.put` takes content up to the 1 MiB message limit.

---

## 1. Summary

Syncd grows two new layers and one rule.

1. **Canonical store.** One place on the host that holds every replicated object, per device and per datastore, in two forms: the raw bytes the device sent and a decoded standard form (vCard, iCalendar, or a file with a path). Every change gets a sequence number, which is what makes change tracking, the API change feed and CalDAV sync tokens work.
2. **Public API.** One versioned interface, JSON-RPC 2.0 over a unix socket, with a small C client library. It covers device status, partnerships, sync control, the store, and events.
3. **The rule: one core, several front ends.** Inside the daemon there is a single function table, the API core. The JSON-RPC socket, the `syncd` CLI and the embedded CalDAV/CardDAV server are all front ends over that same core. Nothing the CLI or the DAV server can do is unavailable to a third-party application, and nothing bypasses the core's permission checks.

```
   Jornada
      |  USB serial / PPP
+-----+--------------------------------------------------------------+
| syncd daemon (root)                                                |
|                                                                    |
|  connectivity -> device session -> DCCM -> RAPI ops / RRA engine   |
|                                    |                               |
|                          per-device worker (one queue, serializes  |
|                          every RAPI and RRA operation)             |
|                                    |                               |
|   sync orchestrator --- codecs (pim: decode / encode, pure)        |
|          |                                                         |
|   CANONICAL STORE  (index + content-addressed blobs)               |
|          |                                                         |
|   API CORE  (one C function table, caller identity, permissions,   |
|          |   event bus)                                            |
|    +-----+----------------+--------------------+                   |
|    |                      |                    |                   |
|  JSON-RPC front end    DAV front end       control.sock            |
|  api.sock (0660)       HTTP, bind addr     (udev ATTACH/REMOVE,    |
|    |                   configurable         root only, unchanged)  |
+----+----------------------+----------------------------------------+
     |                      |
  syncd CLI              calendar and contact apps
  libsyncd-client        (Thunderbird, DAVx5, Apple, Evolution ...)
  third-party apps
  optional D-Bus bridge
```

## 2. What exists today, and what it means for the design

Findings from the tree, so the design starts from facts.

| Area | Today | Consequence |
|---|---|---|
| Dependencies | libc, pthreads, libfuse3. Nothing else. No JSON, no database, no HTTP. | Anything we add is a real choice. JSON and HTTP can be small in-tree code. The database is decision 1. |
| Storage convention | Flat `key=value` text files, written with temp file + fsync + rename (`device_registry`, `.sync` sidecars, `rra_store`). In-tree SHA-256. | The store's blob side reuses this exactly. |
| Raw capture | `rra/store`: `<root>/<device>/<datastore>/<oid8>.meta` and `<oid8>-<sha16>.bin`. Hardware-proven today (3 File objects). | Kept as the model for blobs and as an import source. It is keyed by device object id, which cannot be the long-term identity (section 4.2). |
| Control socket | `/run/syncd/control.sock`, mode 0600, line protocol. One-way `ATTACH`/`REMOVE` from the udev shim; request/reply `PING`, `STATUS`, `PASSWORD` for the CLI. | Stays for udev. The CLI verbs move to the API (section 8.1). |
| CLI | `syncd status`, `devices`, `password`, `partnership`, `sync`. For anything that touches the device, the CLI opens **its own RAPI session**, reading the device password from the root-only registry. | This is why every command needs `sudo`, and it means two processes can talk RAPI to one device at once. Under this design the daemon performs device operations and the CLI becomes a thin, non-root client. |
| Sync settings | `sync_prefs`: global `[services.sync]` switches, per-device `.sync` sidecar, partnership records. | Becomes the backing of the `sync.*` and `partnership.*` API methods unchanged. |
| RRA engine | `rra/` links only `support`; `sync/rra_pull.c` is the single RAPI+RRA meeting point; objects reach a sink callback. | The store plugs in as the sink. `rra/` stays independent. |
| Daemon | Runs as root (pppd, firewall, FUSE). State in `/root/.synce-revisited/devices`. | The API must let non-root users work without giving them root. |

### Prior art in sync-engine 0.15 and librra 0.14

- sync-engine exposed a **D-Bus API** on the session bus (`org.synce.SyncEngine`): `GetPartnerships`, `CreatePartnership`, `DeletePartnership`, `GetItemTypes`, `Synchronize`, and a change exchange made of `GetRemoteChanges`, `AcknowledgeRemoteChanges` and `AddLocalChanges`, plus signals `Synchronized`, `PartnershipsChanged` and a `Status` interface for progress. The method set is a good checklist and this design covers all of it. The shape is what I would not copy: it assumed exactly one device, kept only pending changes rather than the data, and depended on an external sync framework (OpenSync) to hold the other side.
- Its **ItemDB** (`syncdb.py`) is a pickled Python table of pending local and remote changes with an id mapping table. The useful lesson is the id mapping: host items and device object ids are different things, joined by a table.
- Its PIM formats (`formats30/*.xsl`, `eventconv.py`, `contactconv.py`) convert AirSync XML, the Windows Mobile 5+ protocol. The Jornada does not speak AirSync. In sync-engine, RRA is used for files only (`rrasyncmanager.py`). So for CE 3.0 PIM data **the converters to follow are librra's** (`contact.c`, `appointment.c`, `task.c`, `recurrence*.c`, `timezone`), which read the same pegobj.dll record format the Jornada sends and emit vCard and vCalendar. sync-engine's `tzutils`, `dateutil.py` and recurrence tables remain useful as a second reference for time zones and recurrence rules.
- librra's write API (`rra_syncmgr_put_single_object`) returns a **new object id** from the device after a put. Object ids are therefore not stable identities even within one partnership.
- `rrasyncmanager.py` documents a File quirk worth remembering: the device reports a rename as a delete followed by a create.

## 3. Design principles

1. Raw bytes are never thrown away. The decoded form can always be rebuilt from raw when a decoder improves.
2. The store owns identity. Device object ids are a mapping, not a key.
3. One writer to the device. Every RAPI and RRA operation for a device goes through that device's worker queue in the daemon.
4. Front ends hold no state of their own. The DAV server and the CLI can be deleted and rebuilt without touching data.
5. Additive evolution. Clients ignore fields they do not know; the server never changes the meaning of a field within a major version.
6. No new dependency without a stated reason.

## 4. Canonical store

### 4.1 Vocabulary

- **Device**: one physical device, keyed by its device registry profile key (`device_key`). Not the DCCM pseudo-GUID, which Phase 3 showed is not unique.
- **Replica**: a device under one partnership id. Object ids only mean something inside a replica. A hard reset or a new partnership starts a new replica of the same device.
- **Collection**: one datastore of one device. Kinds in 1.0: `files`, `contacts`, `calendar`, `tasks`. The RRA datastore name the device announced (`File`, `Contact`, `Appointment`, `Task`) and its runtime type id are recorded on the collection, never hardcoded. Unknown datastores (Inbox, MicrosoftTable, Channel) can be captured as raw-only collections later without a schema change.
- **Item**: one object in a collection.

### 4.2 Identity

Each item gets a store-assigned UUID (`uid`) when first seen. It never changes and is never reused. It is the `UID:` inside the vCard or iCalendar text, the resource name in DAV URLs and the handle in the API.

The device object id lives in a mapping table `(replica, collection, object_id) -> uid`. It is updated when the device answers a put with a new id, and rebuilt when a new replica appears.

If a decoder finds a UID already inside the device payload it may offer it as a hint; the store decides whether to adopt it.

### 4.3 The two forms of an item

| | Raw form | Decoded form |
|---|---|---|
| What | Exact payload bytes from the device (or the bytes we last sent to it), RRA flags, type id, SHA-256 | A standard representation produced by a codec |
| Contacts | pegobj Contact record | vCard 3.0, UTF-8 |
| Calendar | pegobj Appointment record | iCalendar 2.0, one `VEVENT` (plus `VTIMEZONE` when needed) |
| Tasks | pegobj Task record | iCalendar 2.0, one `VTODO` |
| Files | cefobj File object | relative path, directory flag, content bytes |
| Extra | | decoder version, status `ok` / `partial` / `failed`, warnings text, a short summary for listings |

Rules:

- An item may have raw without decoded (no codec yet, or decode failed). It is still stored, listed and synced.
- An item created on the host has decoded without raw until the first push. The raw form then becomes the bytes the device accepted.
- **Encoding merges.** To push a host edit, the codec receives the new decoded text and the previous raw payload, and produces a new payload that changes only what the edit touched. Device properties the standard format cannot express survive a round trip this way. This is the reason raw is kept per item and not only in a capture archive.
- Re-decoding with a newer codec is an offline operation on the store. It changes the item's revision only if the decoded text actually changes.

### 4.4 Change tracking

- Each collection has a sequence counter `seq`. Every create, update and delete, from any side, increments it and stamps the item's `rev` with the new value.
- Deleted items stay as tombstones (uid, rev, deleted flag) so every consumer can learn about the delete. Tombstones are pruned after a configurable age (default 180 days).
- Each change records its **origin**: `device`, `api` (with the client name) or `dav` (with the DAV user).
- `ETag` for DAV and the API is `"<rev>"`. The collection's CalDAV `CTag` and sync token are `seq`.
- "Give me everything after sequence N" is one indexed query. That single primitive serves API clients, DAV `sync-collection` and the device push list.

### 4.5 Sync state with the device

Per item the store keeps `device_synced_rev`: the revision the device is known to hold. After a read from the device, `device_synced_rev == rev`. A host-side edit raises `rev`, so the item is **pending for the device** whenever `rev > device_synced_rev` and the last change did not come from the device.

One replication transaction, as the orchestrator runs it:

1. `sync_begin(device, partner id)`.
2. Device to host: each changed object is decoded and put; reported deletes and the full id inventory are applied.
3. Conflict check: an item that changed on the device while it was also pending for the device is a conflict (section 4.7).
4. Host to device (when the RRA write path exists): walk the pending list; create, update, delete; record each accepted write with the device's new object id.
5. `sync_commit`: all of it becomes durable in one step, or none of it.
6. Only after the commit does the RRA write path acknowledge the read objects to the device as unchanged. This is what will stop the Jornada reporting all three files as "changed" on every run, without ever acknowledging something that was not safely stored.

A crash between 5 and 6 costs nothing: the device re-reports the objects and the store sees identical hashes.

### 4.6 Re-pairing and hard resets

When a device shows up with a partnership id the store has not seen, its old object ids mean nothing. The store keeps the items and starts a new, empty id mapping. As the device's objects arrive they are matched to existing items first by raw payload hash, then by a codec-supplied match key (contacts: name plus first phone or email; events: summary plus start; tasks: subject plus due date; files: path). Matches are re-linked, the rest become new items, and existing items with no match are queued as creates for the device. This is ActiveSync's "combine" behaviour. A "replace device with host" or "replace host with device" choice can be offered through `sync.start` options later.

### 4.7 Conflicts

Policy is a setting, global with a per-device override: `device` (device version wins), `host` (host version wins) or `duplicate` (keep both as separate items). Proposed default: `device`. Whichever side loses, its version is kept as a recoverable prior revision and a `sync.conflict` event is emitted, so no policy ever silently destroys data.

### 4.8 History

Blobs are content-addressed, so keeping an old revision costs only its bytes. Proposed: keep the previous revision of every item plus every conflict loser, prune older ones. Configurable.

### 4.9 Storage technology

Requirements the store must meet: atomic multi-object commits (step 5 above, and id remapping after writes), an ordered change feed, lookups by uid and by device object id, time-range queries for calendar reports, safe concurrent readers while a sync is writing, and crash safety on a Pi with an SD card.

| Option | For | Against |
|---|---|---|
| A. Flat files only (extend `rra_store`) | No new dependency. Matches current conventions. Human-readable. | No multi-file atomicity: a sync that touches 40 objects and their id map can be half-applied after a crash, and we would have to write our own journal and recovery. Change feed and queries become directory scans or a hand-built index. This is writing a small database, badly. |
| B. SQLite index + content-addressed blob files (recommended) | Real transactions, WAL mode gives readers-during-write, indexed change feed, well understood on SD cards. One dependency, `libsqlite3-dev`, public domain, packaged in Trixie, present on practically every Linux system. Payload files keep the proven temp+fsync+rename path and the in-tree SHA-256. | One new build and runtime dependency. Index is not hand-editable, though `sqlite3` on the command line reads it. |
| C. SQLite for everything, payloads as BLOB columns | Simplest code. | 460 KB file objects, and later much larger ones, bloat the database and make backup and inspection worse. |

Recommendation: **B**. The brief's instruction was not to pick elaborate database technology before looking at what Syncd already has. Having looked, Syncd has no storage engine at all, only an atomic-file convention, and SQLite is the smallest thing that provides the transactions this layer needs. It stays hidden behind `syncd_store.h`, so nothing outside `store/` ever includes `sqlite3.h` and the choice is reversible.

If you prefer zero new dependencies, option A is workable for 1.0 at the data sizes involved (tens to low thousands of objects) with a per-collection append-only journal. It costs roughly a week more work and has weaker crash guarantees.

### 4.10 On-disk layout and schema sketch

```
/var/lib/syncd/                      [store] path, root-owned, 0700
    store.db                         SQLite index (WAL)
    blobs/ab/cd/<sha256>             payloads, raw and decoded, immutable, 0600
    tmp/                             temp files for atomic blob writes
```

```sql
device      (id, device_key UNIQUE, name, model, first_seen, last_seen)
replica     (id, device_id, partner_id, first_seen, last_seen, UNIQUE(device_id, partner_id))
collection  (id, device_id, kind, rra_datastore, rra_type_id, seq, UNIQUE(device_id, kind))
item        (id, collection_id, uid UNIQUE, rev, deleted, origin, origin_detail, modified,
             device_synced_rev,
             raw_sha256, raw_length, raw_flags,
             decoded_sha256, decoded_length, media_type,
             decode_status, decoder_version, decode_warnings,
             summary, path, is_directory,
             dt_start, dt_end, recurs)            -- index columns filled by the codec
item_map    (replica_id, collection_id, object_id, item_id, PRIMARY KEY(replica_id, collection_id, object_id))
item_prev   (item_id, rev, raw_sha256, decoded_sha256, reason)   -- history and conflict losers
sync_run    (id, device_id, replica_id, started, finished, result, counts...)
meta        (key, value)                          -- schema version, store uuid
INDEX item(collection_id, rev);  INDEX item(collection_id, dt_start, dt_end);
```

Blobs are written first (temp, fsync, rename), the transaction that references them second. An interrupted run can leave an unreferenced blob, never a row pointing at missing data. `syncd-store check` re-hashes blobs, checks the index and collects orphans.

The existing `rra-capture` directories import with a one-off tool: each `.meta`/`.bin` pair becomes a raw-only item. The PIM thread's provisional `canon` flat store is replaced by the same call sequence against the real store; its `pim` decoder library is used as is.

### 4.11 Files

For File objects the decoded form is a path and content. The store holds them like any other item, and the API serves them. Presenting them as a real folder on the host that you can edit, which is what ActiveSync's "Synchronized Files" folder was, is a separate front end over the store (a mirror directory with change detection). It depends on the RRA write path and is proposed for after the PIM milestone. See decision 7.

## 5. API core

`api/api_core.h`: one C function per operation, each taking a caller identity `{uid, gid, role, client name, front end}` and returning a status plus a result structure. Permission checks and event emission happen here and only here. The JSON-RPC front end is a mechanical mapping from method name to core function. The DAV front end calls the same functions in-process.

**Per-device worker.** Each connected device has one worker thread with a job queue. Every RAPI call and every RRA transaction runs there. API methods that touch the device enqueue a job and wait (with a timeout) or return a job id for long operations. This removes today's situation where the CLI opens a second RAPI session beside the daemon.

## 6. Public API

### 6.1 Transport options

| Option | For | Against |
|---|---|---|
| A. Unix socket, JSON-RPC 2.0, one JSON object per line (recommended) | No new dependency (a small in-tree JSON reader and writer). Works on a headless Trixie Lite with nothing else running. Caller identity from the kernel (`SO_PEERCRED`), so no passwords or tokens. Usable from any language, and by hand with `socat`. Requests, replies and server-pushed events share one connection. | No built-in discovery or introspection (we add `syncd.describe`). Local machine only. |
| B. D-Bus system bus | sync-engine precedent. Desktop tooling, introspection, bus policy files. | New dependency (libdbus or libsystemd), a bus policy file to install, awkward for payloads of hundreds of kilobytes, and a root daemon on the system bus is more setup on a Pi with no desktop. Its permission model would live outside our config. |
| C. HTTP + JSON on localhost | We embed an HTTP server anyway for DAV. Familiar. | Over TCP we lose kernel-verified caller identity and need tokens. Server-pushed events need long-polling or SSE. Mixing the admin API into the listener that may be exposed to the LAN for CalDAV is a risk I would rather not create. |
| D. Varlink | Same idea as A with a formal interface language. | Little tooling outside systemd; we would still write our own implementation. |

Recommendation: **A**. D-Bus is not ruled out: a desktop environment that wants it can get a small separate bridge process that is simply another client of the socket API. That keeps D-Bus out of the daemon and out of the dependency list. Remote applications use CalDAV/CardDAV, or forward the socket over SSH.

### 6.2 Socket and framing

- Path `/run/syncd/api.sock`, mode 0660, group `syncd` (configurable).
- UTF-8, one JSON-RPC 2.0 message per line. Requests carry `id`; events arrive as notifications without `id`.
- Small binary values (PIM raw payloads) are base64 strings. Large content (file bodies) is read and written in chunks with `store.blob.read` / `store.blob.write`, at most 256 KiB per call, so no message is unbounded. Passing a file descriptor over the socket is a possible later optimisation.
- Limits: 1 MiB per message, 32 clients, idle clients kept; a client whose event queue overflows gets one `events.overflow` notification and must resync from the change feed.

### 6.3 Versioning

- The API has its own version, `major.minor`, independent of the daemon version.
- First call on every connection:

```json
-> {"jsonrpc":"2.0","id":1,"method":"syncd.hello","params":{"client":"my-app/0.3","api":"1"}}
<- {"jsonrpc":"2.0","id":1,"result":{"api":"1.0","daemon":"1.0.0","role":"user",
     "capabilities":["devices","store","sync.read","events","partnership"]}}
```

- Minor versions only add: methods, optional parameters, result fields, event topics, capability strings. Clients must ignore unknown fields and topics.
- A breaking change raises the major version. The daemon may serve two majors at once for a transition. A client asking for an unsupported major gets `unsupported_api` with the list it could use.
- `capabilities` says what this build and configuration can actually do (`sync.write` appears when the RRA write path ships, `dav` when the DAV server is enabled, `net` for internet sharing), so clients test for features, not version numbers.
- Until Syncd 1.0 ships the API reports `0.x` and carries no compatibility promise.

### 6.4 Auth and permissions

Identity is the connecting process's uid and gid, read from the kernel. Three roles:

| Role | Who (default) | Can |
|---|---|---|
| `admin` | root, and members of `[api] admin_group` if set | Everything, including providing device passwords, creating and deleting partnerships, changing settings, internet sharing, raw RAPI calls |
| `user` | members of group `syncd` | Read status and devices, read and modify store items, start and cancel sync, subscribe to events |
| `reader` | members of `[api] read_group` if set | Read-only subset of `user` |

Anyone else cannot open the socket at all (file mode). Rules that hold for every role: the device password is accepted but never returned; the password XOR key and registry secrets are not exposed; raw RAPI (`rapi.*`: registry, CEDB, files, process invoke) is admin-only because it can alter or wipe the device.

```toml
[api]
enabled = true
socket = "/run/syncd/api.sock"
socket_group = "syncd"
socket_mode = "0660"
# admin_group = "sudo"
# read_group = ""
```

With this in place `syncd status`, `syncd sync ...` and `syncd partnership show` work without `sudo` for a user in the `syncd` group, because the daemon, which already holds the device session and password, does the device work.

### 6.5 Errors

JSON-RPC error object with standard codes for protocol faults and `-32000` for application faults, plus a stable machine string in `data.code`: `permission_denied`, `not_found`, `device_not_connected`, `device_locked`, `device_error` (with the RAPI status and last error, as the CLI prints today), `busy`, `conflict` (with the current rev), `invalid_params`, `unsupported`, `unsupported_api`, `timeout`, `store_error`. Clients switch on `data.code`; `message` is for humans.

### 6.6 Methods, version 1

| Method | Role | Purpose |
|---|---|---|
| `syncd.hello`, `syncd.describe`, `syncd.status` | any | Handshake, method and topic list, daemon status |
| `device.list`, `device.get` | reader | Known devices (registry) and live sessions with state, addresses, partner id |
| `device.password.provide` | admin | Hand a password to a session waiting at a challenge |
| `device.forget` | admin | Remove a device from the registry (store data kept unless `purge`) |
| `partnership.list`, `partnership.create`, `partnership.delete`, `partnership.select` | reader / admin | The device's partnership table |
| `sync.types` | reader | Datastores the device announces and which Syncd handles |
| `sync.prefs.get`, `sync.prefs.set` | reader / admin | Global and per-device stream switches, automatic sync, conflict policy |
| `sync.start`, `sync.cancel`, `sync.status`, `sync.history` | user | Run a replication transaction (options: streams, read-only), follow it, list past runs |
| `store.collections` | reader | Collections with kind, item count, current `seq` |
| `store.list` | reader | Items of a collection: uid, rev, summary, flags. Paged. Optional time range for calendar |
| `store.changes` | reader | Items with `rev > since`, tombstones included, plus the new cursor |
| `store.get` | reader | One item: info, decoded text, optionally raw as base64 |
| `store.put`, `store.delete` | user | Create, replace or delete from the host side, with `expected_rev` for safe concurrent edits |
| `store.blob.read`, `store.blob.write` | reader / user | Chunked large content |
| `store.redecode`, `store.check` | admin | Maintenance |
| `events.subscribe`, `events.unsubscribe` | reader | Section 6.7 |
| `net.status`, `net.share.set` | reader / admin | Internet sharing state and switch |
| `rapi.registry.*`, `rapi.cedb.*`, `rapi.file.*`, `rapi.invoke` | admin | Direct device access for tools, through the device worker |

An item as returned by `store.get`:

```json
{"uid":"6f1c2b7e-...","device":"nada","kind":"contacts","rev":41,"etag":"\"41\"",
 "deleted":false,"origin":"device","modified":"2026-12-18T21:59:24Z",
 "summary":"Ada Lovelace",
 "device_state":{"object_id":"0x02001230","synced_rev":41,"pending":false},
 "decoded":{"media_type":"text/vcard","status":"ok","decoder_version":1,"text":"BEGIN:VCARD\r\n..."},
 "raw":{"sha256":"...","length":486,"flags":0,"type_id":"0x00002715"}}
```

### 6.7 Events

`events.subscribe {"topics":["device.*","sync.*","store.changed"]}`. Events then arrive as notifications:

```json
{"jsonrpc":"2.0","method":"event","params":{"seq":1207,"time":"2026-12-18T22:01:03Z",
  "topic":"sync.finished","device":"nada",
  "data":{"run":17,"result":"ok","streams":{"contacts":{"read":3,"written":0,"deleted":0}}}}}
```

| Topic | When |
|---|---|
| `device.connected`, `device.disconnected` | A session reaches ready, or ends |
| `device.state` | Any lifecycle state change (hooks onto Phase 3's `on_state`) |
| `device.password_needed` | A locked device is waiting for `device.password.provide` |
| `sync.started`, `sync.progress`, `sync.stream_done`, `sync.finished`, `sync.failed`, `sync.conflict` | Replication lifecycle. These cover sync-engine's `Status*` and `Synchronized` signals |
| `store.changed` | A collection's `seq` moved. Carries collection and new `seq` only, coalesced |
| `partnership.changed`, `prefs.changed`, `net.changed` | Settings and state changes |

Events are hints, not the record. The record is the store's change feed, so a client that was disconnected calls `store.changes` with its saved cursor and misses nothing. A small in-memory ring (last 256 events) allows `events.subscribe {"since": seq}` to replay a short gap for device and sync topics.

## 7. C client library

`libsyncd-client` (static and shared), header `syncd_client.h`. It links nothing but libc, hides the JSON, and exposes one file descriptor so it drops into any poll or main loop. Blocking calls for simplicity; no threads inside.

```c
typedef struct syncd_client syncd_client_t;

int  syncd_client_connect(syncd_client_t **out, const char *socket_path /* NULL = default */,
                          const char *client_name, int want_api_major);
void syncd_client_close(syncd_client_t *c);
const syncd_hello_t *syncd_client_hello(const syncd_client_t *c);   /* api version, role, capabilities */
bool syncd_client_has(const syncd_client_t *c, const char *capability);

/* typed wrappers */
int syncd_device_list(syncd_client_t *c, syncd_device_t **out, size_t *count);
int syncd_sync_start(syncd_client_t *c, const char *device, const syncd_sync_options_t *opt, uint32_t *run);
int syncd_store_changes(syncd_client_t *c, const char *device, const char *kind, uint64_t since,
                        syncd_item_t **out, size_t *count, uint64_t *cursor);
int syncd_store_get(syncd_client_t *c, const char *uid, unsigned want /* DECODED | RAW */, syncd_item_t *out);
int syncd_store_put(syncd_client_t *c, const char *device, const char *kind, const char *uid,
                    const char *media_type, const void *body, size_t length,
                    uint64_t expected_rev, syncd_item_t *out);
int syncd_store_delete(syncd_client_t *c, const char *uid, uint64_t expected_rev);

/* events */
int syncd_events_subscribe(syncd_client_t *c, const char *const *topics, size_t count);
int syncd_client_fd(const syncd_client_t *c);                       /* for poll() */
int syncd_client_next_event(syncd_client_t *c, int timeout_ms, syncd_event_t *out);

/* escape hatch: any method, JSON text in and out */
int syncd_client_call(syncd_client_t *c, const char *method, const char *params_json, char **result_json);

const syncd_error_t *syncd_client_last_error(const syncd_client_t *c);  /* code string, message, device status */
```

The `syncd` CLI is rebuilt on this library, which makes it the library's first user and its test. A short `examples/list-contacts.c` and a ten-line Python example (plain socket and `json`) ship with it to show that no library is required.

## 8. How the existing pieces sit on it

### 8.1 Control socket and udev

`control.sock` keeps its path, its 0600 mode and the `ATTACH`/`REMOVE` messages, so the udev rule and shim do not change. `PING`, `STATUS` and `PASSWORD` remain for one release as thin aliases that call the API core, then go.

### 8.2 Housekeeping CLI

Every subcommand becomes one or two API calls. The CLI no longer reads the registry, no longer needs the device password and no longer opens RAPI sessions. `--ip IP` with no daemon running stays as a direct mode for bring-up and debugging, clearly marked as such. One-shot `syncd --tty` mode serves the API socket the same way it serves the query verbs today.

A note on the partnership error you hit (`Partners\P2 value PId: status 87`): this redesign removes the second RAPI session and the need for `sudo`, but I have not established that either is the cause, and status 87 on a single value query may simply be how this device reports an absent value in an empty slot. The CLI thread is investigating; nothing here depends on the answer.

### 8.3 Embedded CalDAV/CardDAV server

A front end inside the daemon, calling the API core with the identity of the authenticated DAV user.

| DAV | Store |
|---|---|
| `/dav/<device>/calendar/`, `/tasks/`, `/contacts/` | Collections |
| `<uid>.ics`, `<uid>.vcf` | Item decoded text |
| `ETag` | `"<rev>"` |
| `getctag`, `sync-token` | Collection `seq` |
| `sync-collection` REPORT (RFC 6578) | `store.changes` |
| `calendar-query` with time range | `store.list` over the indexed start and end columns; recurring items are expanded by the DAV layer |
| `PUT` with `If-Match` / `If-None-Match` | `store.put` with `expected_rev`; mismatch gives 412 |
| `DELETE` | `store.delete` |

A PUT lands in the store immediately and reaches the Jornada at the next sync, when the codec encodes it over the item's previous raw payload. An edit on the Jornada reaches DAV clients at the next sync as a new ETag.

```toml
[services.dav]
enabled = false
bind = "127.0.0.1"          # "0.0.0.0" or a LAN address to serve the network
port = 8008
base_path = "/dav"
users_file = "/etc/syncd/dav-users"   # name:pbkdf2-sha256 hash; managed with `syncd dav user add`
# tls: see decision 5
```

It is off by default and bound to loopback by default, so nothing is exposed until you turn it on. Calendar and tasks are separate collections because several clients mishandle mixed ones. The HTTP and XML handling is small in-tree code written for exactly the request set DAV clients send. One collection set per device; a merged multi-device view is a later question.

### 8.4 Third-party applications

They use `libsyncd-client` or speak JSON over the socket directly, as a user in the `syncd` group. Typical patterns: a tray applet subscribes to `device.*` and `sync.*`; an importer reads `store.changes` with a saved cursor; a backup tool walks `store.list` with raw payloads; a desktop sync plugin does two-way edits with `store.put` and `expected_rev`.

### 8.5 Existing tools

`rra-pull` remains a standalone diagnostic that writes to its own capture directory. `rapi-*` tools remain direct tools. The FUSE mount is unchanged and is a live view of the device, separate from the store's replicated copy.

## 9. Security notes

- The daemon stays root; the API is how unprivileged users reach it, so every method validates its parameters as hostile input. The JSON reader is bounded in depth and size and gets fuzz and sanitizer tests like the RAPI buffer code has.
- Paths from File objects are never used as host paths. Content is addressed by hash; any future mirror directory sanitises names and refuses `..`, absolute paths and symlink escapes.
- DAV is the only network listener this design adds. It has its own user list, separate from system accounts, and never exposes admin operations.
- Store files are root-only. Users read data through the API, which is what makes the role table meaningful.

## 10. Implementation plan

| Step | Content | Depends on |
|---|---|---|
| S0 | `store/` library behind `syncd_store.h`, tests including crash injection, `rra-capture` import tool | Decision 1 |
| S1 | In-tree JSON, API core skeleton, `api.sock`, `syncd.hello`/`describe`/`status`, `device.*`, events for device topics | Phase 3 hooks |
| S2 | `libsyncd-client`; CLI ported to it for `status`, `devices`, `password` | S1 |
| S3 | Per-device worker; `partnership.*`, `sync.prefs.*`, `sync.types` served by the daemon; CLI needs no `sudo` | S2, CLI thread's fixes |
| S4 | Sync orchestrator in the daemon writing to the store; `sync.*`, `store.*` read methods, `store.changed` | S0, PIM read codecs |
| S5 | `store.put`/`delete`, pending list, conflict handling, acknowledge-after-commit | RRA write path |
| S6 | DAV front end | S4 for read-only, S5 for two-way |
| S7 | File mirror folder, D-Bus bridge if wanted | S5 |

S0 and S1 can start in parallel as soon as this document is approved. Each step ships as a patch with tests and, where the device is involved, a hardware checklist.

## 11. Decisions for you

1. **Storage: SQLite index plus blob files** (adds `libsqlite3-dev`), or flat files only with no new dependency. Recommended: SQLite.
2. **Transport: JSON-RPC over a unix socket**, with D-Bus only as an optional bridge later. Recommended as stated.
3. **Access: a `syncd` unix group** gets user-level access without `sudo`; admin operations stay with root. Recommended as stated.
4. **Default conflict policy:** device wins, host wins, or keep both. Recommended: device wins, with the losing version always kept recoverable.
5. **DAV over the network:** plain HTTP with password login is fine on loopback. For LAN exposure the choices are plain HTTP on a trusted LAN, a reverse proxy for TLS, or TLS built into Syncd (adds a TLS library dependency). Recommended: plain HTTP plus documented reverse-proxy setup for 1.0.
6. **Canonical PIM formats:** vCard 3.0 and iCalendar 2.0. Recommended as stated; it matches what the PIM read work is already producing.
7. **Files on the host:** store and API only for 1.0, or also a mirrored, editable "Synchronized Files" folder. Recommended: the mirror folder, scheduled after two-way PIM sync.
8. **Store location:** `/var/lib/syncd/`. The device registry stays where it is for now.

## 12. Open questions that need hardware, not opinions

- Whether the device changes an object's id on update as well as on create (the store handles both; the answer affects only logging and tests).
- Whether the initial id notifications are always a complete inventory. The inventory-based delete detection in 4.5 relies on it; until verified, deletes are taken only from explicit delete reports.
- The pegobj record details the encoders need, which the PIM read work will establish from real captures.
