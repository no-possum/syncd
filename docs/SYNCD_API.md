# Syncd public API: reference for what is built

API version 1.0. Read [developer/API_CONCEPTS.md](developer/API_CONCEPTS.md) first for the ideas behind it. Design and rationale: `design/SYNCD_API_AND_STORE_DESIGN.md`.

Contents: [Connecting](#connecting) · [Errors](#errors) · [Compatibility](#compatibility) · [Methods](#methods) ·
[Operations](#operations) · [Device](#device) · [Partnerships](#partnerships) · [Sessions](#sessions) ·
[Events](#events) · [C client](#c-client) · [Synchronization](#synchronization) ·
[The CLI through the API](#the-cli-through-the-api) · [Not offered](#not-offered)

## Connecting

- Unix stream socket `/run/syncd/api.sock` (`[api] socket`).
- One JSON-RPC 2.0 message per line, UTF-8, at most 1 MiB per message.
- The first call must be `syncd.hello`. Messages without an `id` coming from the daemon are events.
- Who you are is taken from the kernel, not from the message.

| Role | Who | 
|---|---|
| admin | root, the user syncd runs as, members of `[api] admin_group` |
| user | members of `[api] socket_group` (default `syncd`) |
| reader | members of `[api] read_group` |

One-time setup for access without sudo:

```
sudo groupadd syncd
sudo usermod -aG syncd $USER      # then log out and in again
```

If the group does not exist the socket stays root-only and syncd logs a warning.

`read_group` only sets the role. The socket itself is open to root and `socket_group`, so a member of `read_group` who
is not in `socket_group` cannot reach it unless you also grant access, for example with `setfacl` on the socket each
time syncd has started.

**What a reader can see.** Every role can read any file, registry key and database of a connected device. That can
include private documents and passwords that programs have stored there. Give access to the API only to people who may
read the device.

## Trying it

```
syncd-api status
syncd-api devices
syncd-api collections
syncd-api items nada contacts
syncd-api get <uid>
syncd-api watch                    # prints events until Ctrl-C
syncd-api call syncd.describe      # every method, its role, and whether you may call it
syncd-api run device.info          # work on the device: waits, then prints the result
syncd-api run device.files.list '{"path":"/My Documents"}'
syncd-api run device.files.get '{"path":"/My Documents/note.txt"}' note.txt
```

By hand: `socat - UNIX-CONNECT:/run/syncd/api.sock`, then type

```
{"jsonrpc":"2.0","id":1,"method":"syncd.hello","params":{"client":"me","api":"1"}}
{"jsonrpc":"2.0","id":2,"method":"syncd.status"}
```

## Errors

```json
{"jsonrpc":"2.0","id":2,"error":{"code":-32000,"message":"...","data":{"code":"not_found"}}}
```

Switch on `error.data.code`; `message` is for people. Codes: `parse_error`, `invalid_request`, `method_not_found`, `invalid_params`, `hello_required`, `unsupported_api`, `permission_denied`, `not_found`, `conflict` (with `current_rev`), `busy`, `timeout`, `device_error`, `store_error`, `config_error`, `internal_error`. New codes may be added; treat an
unknown one as a general failure.

Device methods and operations also use:

| Code | Meaning |
|---|---|
| `not_connected`, `password_needed` | no such device is connected, or it is waiting for `device.password.provide` |
| `disabled` | switched off in `syncd.conf`; the message names the setting |
| `unavailable` | this syncd process cannot do it (it is stopping, or not running as a daemon) |
| `device_disconnected` | the session ended before or during the operation |
| `device_unreachable`, `connection_lost` | the RAPI connection could not be opened, or broke |
| `password_rejected` | the device did not accept the stored password |
| `access_denied`, `exists`, `not_empty`, `wrong_type`, `invalid_name`, `device_full`, `out_of_range` | the device, or a check made first, refused this particular request |
| `sync_failed` | a `sync.run` operation did not complete; `sync.status` has the report |
| `verify_failed` | the device reported success but reading back showed something else |
| `host_clock_unsynchronized` | see `device.system.set_clock` |
| `cancelled`, `not_cancellable`, `invalid_state`, `output_expired`, `result_too_large` | see [Operations](#operations) |

Where the device gave a Windows error number, the message contains it.

## Compatibility

`syncd.hello` returns the API version as `major.minor`. The minor number goes up when something is added; the major
number goes up when something is removed or changes its meaning. So a client should ignore fields, topics and
capabilities it does not know, and look for a word in `capabilities` before it relies on a group of methods:

| Capability | Methods |
|---|---|
| `devices`, `events`, `sync.prefs`, `store`, `store.write` | the methods in the first table below |
| `operations` | `operation.*` |
| `sessions` | `session.*` |
| `device.inspect`, `device.files`, `device.registry`, `device.databases`, `device.system` | `device.inspect` and `device.capabilities`; the groups of the same name |
| `device.write` | the methods that change the device are switched on |
| `partnerships` | `partnership.*` |
| `sync.run`, `cli.run` | those methods |

A method whose summary in `syncd.describe` starts with "Experimental" is outside this promise. Today that is
`session.reconnect`.

## Methods

| Method | Role | Parameters | Result |
|---|---|---|---|
| `syncd.hello` | any | `client`, `api` (major, "1") | `api`, `daemon`, `role`, `capabilities` |
| `syncd.describe` | reader | | `methods[]` (name, role, summary, allowed), `topics[]` |
| `syncd.status` | reader | | daemon and API version, pid, uptime, live sessions, store totals, conflict policy |
| `device.list` | reader | | `devices[]`: name, platform, model, partner id, last seen, `connected`, `session` (state, addresses) |
| `device.get` | reader | `device` | one device |
| `device.password.provide` | admin | `password`, `device`? | `accepted` |
| `sync.prefs.get` | reader | `device`? | global switches and conflict policy; per-device settings with effective values and reasons |
| `sync.prefs.set` | admin | `device`, `streams`? {name: "on"/"off"/"default"}, `automatic`? | as `sync.prefs.get` |
| `store.collections` | reader | `device`? | `collections[]`: device, kind, datastore, `seq`, `items`, `pending` |
| `store.list` | reader | `device`, `kind`, `after`?, `limit`?, `range_start`?, `range_end`? | `items[]`, `next`, `seq` |
| `store.changes` | reader | `device`, `kind`, `since`?, `limit`? | `items[]` (tombstones included), `cursor`, `more` |
| `store.get` | reader | `uid`, `decoded`? (true), `raw`? (false) | `item`, `text` or `data` (base64), `raw_data`. A deleted item (`deleted: true`) still returns the content of its last version, so a deleted contact or file can be recovered |
| `store.blob.read` | reader | `uid`, `form` ("decoded"/"raw"), `offset`, `length` (max 256 KiB) | `data` (base64), `length`, `total`, `eof` |
| `store.put` | user | `device`, `kind`, `media_type`, `text` or `data`, `uid`?, `expected_rev`?, `summary`?, `path`?, `dt_start`?, `dt_end`? | `item` |
| `store.delete` | user | `uid`, `expected_rev`? | `item` (a tombstone) |
| `store.check` | admin | `remove_orphans`? | `ok` (everything below is sound), `blobs_referenced`, `blobs_ok`, `blobs_missing`, `blobs_corrupt` (every referenced blob is re-hashed), `orphans_found`, `orphans_removed` (unreferenced blob files), `index_ok` / `index_message` (SQLite integrity check), `orphan_rows` / `orphan_detail` (rows pointing at rows that do not exist), `length_mismatches` (a blob's size differs from the recorded length), `tmp_files`. The same check is available offline as `syncd-store check` |
| `events.subscribe` | reader | `topics[]`, `since`? | `topics[]`, `seq` |
| `events.unsubscribe` | reader | `topics[]`? (none = all) | `topics[]`, `seq` |

Kinds: `files`, `contacts`, `calendar`, `tasks`, `other`.

`expected_rev`: leave it out to write regardless, `"new"` to require that the item does not exist, or the `rev` you last read. A mismatch answers `conflict` with `current_rev`.

Never returned by any method: the device password, the password key, the pseudo-GUID.

The global sync switches are read from `syncd.conf` and are not changed through the API; `sync.prefs.set` changes one device's preferences only.

### Item

```json
{"uid":"6f1c2b7e-...","device":"nada","collection":"default","kind":"contacts","rev":41,"etag":"\"41\"",
 "deleted":false,"origin":"device","modified":"2026-12-18T21:59:24Z","summary":"Ada Lovelace",
 "device_state":{"object_id":"0x02001230","synced_rev":41,"pending":false},
 "decoded":{"media_type":"text/vcard","status":"ok","decoder_version":1,"length":120},
 "raw":{"sha256":"...","length":486,"flags":0}}
```

`pending` is true while a host-side change has not reached the device. `decoded` is null for an item no codec has handled yet; `raw` is null for an item made on the host and not yet sent.

### Following changes

Keep the `cursor` from `store.changes` and pass it as `since` next time. Call again while `more` is true. `store.changed` events only say that a collection moved; the feed is the record, so a client that was offline misses nothing.

## Operations

Work on the device takes time, and a device does one thing at a time. A method that works on the device therefore does
not answer with the result. It checks its parameters, queues the work and answers with an *operation*:

```json
{"operation":{"id":"op-6b2d640a317c-1","type":"device.files.get","device":"nada",
  "target":"\\My Documents\\note.txt","client":"my-app/1.0","state":"running","cancellable":true,
  "progress":{"phase":"read","completed":163840,"total":300000},
  "created":"2026-12-24T18:27:23Z","started":"2026-12-24T18:27:23Z","finished":null}}
```

| Method | Role | Parameters | Result |
|---|---|---|---|
| `operation.get` | reader | `id`, `wait_seconds`? (0 to 50) | `operation`, with `result` once it has succeeded. With `wait_seconds` the call blocks up to that long for the end |
| `operation.status` | reader | as above | the same without `result` |
| `operation.list` | reader | `device`?, `type`?, `active`? (false), `limit`? (100, at most 256) | `operations[]`, newest first, without results |
| `operation.read` | reader | `id`, `offset`?, `length`? (at most 256 KiB) | output bytes: `data` (base64), `offset`, `length`, `total`, `eof` |
| `operation.cancel` | user who started it, or admin | `id` | `accepted`, `operation` |

**Starting and waiting.** Every method marked *op* below also takes `wait` (false) and `timeout_seconds` (1 to 50,
default 30). With `wait: true` the answer comes when the operation has finished, `result` included, or when the time is
up; the operation then simply carries on. Waiting blocks only that connection.

**States.** `queued`, `running`, then one of `succeeded`, `failed` or `cancelled`. After a cancel request the state is
`cancel_requested` until the work has really stopped. `failed` and `cancelled` operations have `error` (`code`,
`message`), with the codes listed under [Errors](#errors).

**Progress.** `completed` and `total` are numbers (bytes or entries, depending on the method). `total` is null when it is
not known beforehand. `progress` is null before the first report.

**Order.** One operation runs per device at a time, in the order they were started. A synchronization is an operation too
(`type` `sync.run`), whether it was requested or automatic, so device work waits for it and it waits for device work.
Different devices do not wait for each other. At most 32 operations can wait for one device and 64 in all; after that
starting one answers `busy`.

**Cancelling.** A queued operation can always be cancelled. A running one only while `cancellable` is true; after that
`operation.cancel` answers `not_cancellable` and the operation finishes. Methods that change the device stop being
cancellable at the moment the change is made. Cancelling an operation that has finished does nothing
(`accepted: false`). If the work ends before it notices the request, the state says what happened.

**Disconnecting.** An operation belongs to the daemon, not to your connection. If your program exits, the work carries on
and any client can look it up by its id. If the *device* goes away, the running and queued operations fail with
`device_disconnected`; nothing is retried by itself.

**Keeping results.** The newest 256 operations are kept in memory, with at most 32 MiB of output; the oldest output goes
first (`output_expired`). Nothing survives a restart of the daemon. Ids are not reused, so an id from before a restart
answers `not_found`.

**Large results.** A list that would not fit one message stops early and has `next`; pass it as `offset` (or `after`) to
continue. File content is never in `result`: read it with `operation.read`.

## Device

`device` is optional everywhere when exactly one device is connected. Read methods need the reader role.

| Method | | Parameters | Result |
|---|---|---|---|
| `device.inspect` | | `device`? | what the host knows, without asking the device: `device`, `connected`, `session`, `active_operations`, `device_writes`, `partnership_records[]` |
| `device.capabilities` | | `device`? | `methods[]`: `method`, `role`, `changes_device`, `cancellable`, `available`, and `reason` when not (`role`, `disabled`, `not_connected`) |
| `device.info` | op | | `os` (`major`, `minor`, `build`), `processor` |
| `device.system.info` | op | | `storage` (bytes), `memory` (division between storage and programs, bytes), `power` |

A part the device does not answer is null and is listed in `unavailable`; the operation fails only if nothing could be
read.

### Files

| Method | | Parameters | Result |
|---|---|---|---|
| `device.files.list` | op, cancellable | `path`, `offset`?, `limit`? (1000, at most 5000) | `entries[]`, `next` |
| `device.files.info` | op | `path` | `entry` |
| `device.files.get` | op, cancellable | `path`, `offset`?, `length`? (at most 16 MiB) | `size`, `modified`, `offset`, `length`, `changed_while_reading`, `next`; the bytes with `operation.read` |
| `device.files.put` | op, cancellable, **write**, user | `path`, `data` (base64), `overwrite`? (false) | `size`, `replaced` |
| `device.files.delete` | op, **write**, user | `path`, `directory`? (false) | `deleted` |

Paths are absolute, at most 259 characters, with `\` or `/` between components; `.`, `..`, wildcards and control
characters are refused. An entry has `name`, `type` (`file` or `directory`), `size`, `modified`, `created`, `read_only`,
`hidden`, `system` and `attributes` (the Windows CE attribute word).

`device.companion.install` and `device.companion.remove` (op, **admin**, `device`?) put the taskbar companion on a
device or take it off. They do not need `[api] device_writes`; see [SYNCD_COMPANION.md](SYNCD_COMPANION.md).

`device.files.put` writes to `<path>.syncd-part`, checks the size on the device, and only then replaces the target, so a
lost connection never leaves half a file under the real name (a `.syncd-part` file can remain). Replacing deletes the old
file first because CE cannot rename over an existing one. If that rename fails, the error says where the new content is.
A request is at most 1 MiB, which is about 760 KiB of content; there is no append.

`device.files.delete` removes a directory only with `directory: true` and only when it is empty.

### Registry

| Method | | Parameters | Result |
|---|---|---|---|
| `device.registry.list` | op, cancellable | `path`, `offset`?, `limit`? (500, at most 2000) | `subkey_count`, `value_count`, `subkeys[]` (`modified` is `null`: CE keeps none), `values[]`, `next` |
| `device.registry.get` | op | `path`, `name` | `value` |
| `device.registry.set` | op, **write**, admin | `path`, `name`, `type`, `value` or `data`, `create`? (false) | `key_created`, `verified` |
| `device.registry.delete` | op, **write**, admin | `path`, and `name` or `key: true` | `deleted` |

`path` starts with `HKLM`, `HKCU`, `HKCR` or `HKU` (or the long name). `name` `""` is the key's default value.

A value has `name`, `type` (`sz`, `expand_sz`, `multi_sz`, `dword`, `dword_big_endian`, `binary`, `link`, `none`,
`unknown`), `type_code`, `size`, and either `value` (a string, a number, or an array of strings for `multi_sz`) or `data`
(base64) for other types and for content that does not match its type. Values over 16 KiB are `omitted` from a listing;
over 256 KiB `device.registry.get` provides the bytes through `operation.read`.

`device.registry.set` reads the value back and compares it. Deleting a key takes its values with it and is refused while
it has subkeys. A hive itself cannot be changed.

### Databases

The CE object-store databases: contacts, appointments and tasks live here, and so does other programs' data.

| Method | | Parameters | Result |
|---|---|---|---|
| `device.databases.list` | op | | `databases[]`: `oid`, `name`, `type`, `records`, `size`, `modified`, `sort_orders`, `flags` |
| `device.databases.info` | op | `database` | `database` |
| `device.databases.records` | op, cancellable | `database`, `after`?, `limit`? (100, at most 1000) | `records[]`, `next` (pass it as `after`), `malformed` (records left out because they could not be decoded) |
| `device.databases.record.get` | op | `database`, `record` | `record` |
| `device.databases.record.put` | op, **write**, admin | `database`, `record`?, `properties[]` | `record`, `created`, `verified` |
| `device.databases.record.delete` | op, **write**, admin | `database`, `record` | `deleted` |

`database` is an object id (`"0x01000321"` or a number) or a name. A record is `oid` and `properties[]`; a property has
`id`, `type` (`i2`, `i4`, `ui2`, `ui4`, `bool`, `r8`, `string`, `filetime`, `blob`, `unknown`), `type_code`, and `value`,
or `data` (base64) for a blob. A `filetime` value is the number of 100 ns ticks since 1601 as text, with `time` next to
it in ISO form. `properties` for `record.put` use the same `id`, `type`, `value` / `data`; `"delete": true` removes one.
Without `record` a new record is made; with it, properties you do not name stay as they are.

Contacts, appointments and tasks are better changed through `store.put` and a synchronization: writing their records
directly bypasses change tracking and conflict handling.

### Clock

| Method | | Parameters | Result |
|---|---|---|---|
| `device.system.clock` | op, **write**, user | | `clock`: `device_time`, `host_time`, `skew_ms` (device minus host), `accuracy_ms` |
| `device.system.set_clock` | op, **write**, admin | `force`? (false) | `before`, `after` |

RAPI has no call to read the clock. Reading it creates an empty file in My Documents, looks at its time and deletes it,
which is why it counts as a write. `set_clock` sets the device from this host, refuses when the host's own clock is not
synchronized (unless `force`), and reads the clock back.

### Changing the device

Methods marked **write** need `device_writes = true` in `[api]` of `syncd.conf` as well as the role. It is off by default;
until it is set they answer `disabled`. The setting does not affect synchronization (`[sync]`) or partnerships.

## Partnerships

| Method | | Parameters | Result |
|---|---|---|---|
| `partnership.list` | op, reader | | `current` (slot number), `partnerships[]`, always two |
| `partnership.get` | op, reader | `slot` | `partnership` |
| `partnership.create` | op, admin | `slot`?, `name`?, `streams`? | `slot`, `changed`, `recorded`, and the table as it is now |
| `partnership.use` | op, admin | `slot` | the same |
| `partnership.delete` | op, admin | `slot`, `id` | the same |

A slot has `slot`, `empty`, `current`, `id`, `name`, `owner` (`this_host`, `other`, or null when empty) and `created`
(known only for this host's own). `partnership.create` takes the first free slot unless one is named, never overwrites an
occupied one, and makes the new partnership current. If this host already has a partnership it is made current and no
second one is created. `streams` (an array of `files`, `contacts`, `calendar`, `tasks`) sets the device's stream
preferences: the listed ones on, the others off.

`partnership.delete` empties a slot. `id` must be the partnership id that slot holds; otherwise the answer is `conflict`
and nothing changes. `recorded: false` means the device was changed but this host's own record could not be saved.

These follow the role alone, like `syncd partnership ...` always has, and do not need `device_writes`.

## Sessions

A session is one connection of one device, from the moment its link appears.

| Method | Role | Parameters | Result |
|---|---|---|---|
| `session.list` | reader | `ended`? (false) | `sessions[]`; with `ended`, also the last ended session of each adapter |
| `session.get` | reader | `session` or `device`? | `session` |
| `session.status` | reader | | `active`, `ready`, `waiting_for_password`, `can_reconnect`, `network` (what the configuration asks for) |
| `session.network` | reader | `session` or `device`? | `interface`, addresses, `link_up`, `network` (what is active: `forwarding`, `masquerade`, `dns`, `dns_upstream`, `upstream_interface`, `detail`), null until the device is authenticated |
| `session.reconnect` | admin | `session` or `device`?, `force`? (false) | `restarting`. **Experimental** |

A session has `id`, `device` (null until it is identified), `state` (the lifecycle state name), `active`, `ready`,
`started`, `since`, `ended`, `ended_in` (the state it was in when it ended), `transport`, `provider`, `interface`,
`host_address`, `device_address`, `password_protected`, `waiting_for_password`, `active_operations` and `rapi`
(`status`: `available`, `unavailable` or `unknown`, from the last operation that tried).

`session.reconnect` ends the session and starts it again on the same adapter, as if the device had been unplugged and
plugged in. It refuses with `busy` while operations are active, unless `force`. Whether the device always answers again
without being touched is not known yet.

## Events

```json
{"jsonrpc":"2.0","method":"event","params":{"seq":12,"time":"2026-12-18T22:01:03Z",
  "topic":"device.connected","device":"nada","data":{"session":"/dev/ttyUSB0","state":"ready"}}}
```

| Topic | Data |
|---|---|
| `device.state` | `session`, `state` (the lifecycle state name), addresses when known |
| `device.connected`, `device.disconnected` | as above, when a session reaches ready or has closed |
| `device.password_needed` | `session` |
| `session.started`, `session.changed`, `session.stopped` | `session`, `state`, `host_address`, `device_address`; `ended_in` when stopped |
| `network.changed` | `session`, `network` as in `session.network`. Checked every two seconds |
| `operation.started`, `operation.progress`, `operation.finished` | the operation, without `result`. Progress comes at most twice a second per operation, plus once per new phase |
| `store.changed` | `kind`, `collection`, `seq` |
| `prefs.changed` | |
| `events.overflow` | you read too slowly and events were dropped; resynchronise from `store.changes` |

An event is sent after the change it reports: when you ask, you see that state or a newer one. Events are hints and can
be missed (`events.overflow`); `operation.get`, `session.get` and `store.changes` are the record.

Patterns: an exact topic, `device.*`, or `*`. At most 16 patterns per connection. `since` replays what the daemon still remembers (the last 256 events).

## C client

`client/syncd_client.h`, library `libsyncd-client.a`, libc only. See `client/tools/syncd-api.c` (the tool above) and `client/examples/list-contacts.c`. `client/examples/watch.py` shows the API with no library at all.

For work on the device, `syncd_client_operation_start` / `_get` / `_wait` / `_cancel` / `_output` handle any operation, and
`syncd_client_run` starts one and waits for it. On top of those are typed calls for device information, sessions and
network, files, registry, databases and partnerships. `client/examples/copy-file.c` goes through the whole sequence:
connect, find the device, ask what is possible, start, follow progress events, fetch the result.

## For code inside the daemon

- `store/syncd_store.h`: the canonical store. The sync orchestrator calls `syncd_store_sync_begin`, `..._collection`, `..._put` / `..._deleted`, `..._checkpoint`, `..._pending`, `..._pushed`, `..._commit`.
- `api/api_runtime.h`: `syncd_api_runtime_store()` and `syncd_api_runtime_conflict_policy()` give the daemon's open store and configured policy; call `syncd_api_notify_store_changed(syncd_api_runtime_api(), collection)` after a sync changed a collection so subscribers hear about it.

## Synchronization

Added with the sync engine (`docs/architecture/SYNC_ENGINE.md`). Present when `capabilities` contains `sync.run`.

| Method | Role | Params | Result |
|---|---|---|---|
| `sync.run` | user | `device` (optional when one device is connected), `full` (re-read every object; restarts a held live session), `wait`, `timeout_seconds` | `device`, `started`, `already_running`, `status` (as in `sync.status`), `operation`; with `wait` the call returns when the run has finished |
| `sync.status` | reader | `device` (optional) | `policy` (`acknowledge`, `push`, `push_deletes`, `push_pim`, `live`, `conflict`) and `devices`: per device `live` (`off`, `watching`, `applying`), `last_batch`, `running`, `phase`, `reason`, `started`, `finished`, `runs`, and `last`, the report of the last run |

A run is also an [operation](#operations) of type `sync.run`, so it can be followed with `operation.*` and cancelled. A
cancelled run stops at the next safe point and keeps what it had already stored; `sync.status` reports it as before.

With `[sync] live = true` the session is held after a run. `running` is false while it only watches. Each batch is its own
operation and is reported by `sync.started` and `sync.finished` with `reason` `live` (details).

Errors of `sync.run`: `not_connected`, `disabled` (every stream is off for the device), `unavailable` (no store), `invalid_params` (several devices connected and none named).

A run report:

```json
{"result":"ok","run":7,"partner_id":"0x7a04054c","streams":[
  {"stream":"files","kind":"files","on_device":true,"inventory_complete":true,
   "listed":3,"changed":1,"fetched":1,"created":0,"updated":1,"unchanged":0,"relinked":0,"removed":0,
   "conflicts":0,"decode_partial":0,"decode_failed":0,"errors":0,
   "acknowledged":1,"not_acknowledged":0,
   "pending":2,"pushed_created":1,"pushed_updated":1,"pushed_deleted":0,
   "push_off":0,"push_no_encoder":0,"push_held":0,"push_failed":0}]}
```

`result` is `ok`, `partial` (the session completed but some objects were not transferred; each stream's `note` says why) or `failed` (`error` says where it stopped). `push_off` counts host changes not sent because `[sync] push` / `push_deletes` is off; `push_no_encoder` counts contacts, appointments and tasks that were not sent: `[sync] push_pim` is off, or the edit needs something the encoder does not write yet (a changed recurrence); the stream's `note` says which.

| Topic | Data |
|---|---|
| `sync.started` | `reason` (`automatic`, `api`), `full`, `policy` |
| `sync.progress` | `phase` (`read`, `ack`, `push`, `done`), `datastore` |
| `sync.finished` | `reason`, `seconds`, `report` |

`store.changed` follows for every collection a run changed.

## The CLI through the API

| Method | Role | Params | Result |
|---|---|---|---|
| `cli.run` | reader, admin for commands that change something | `argv`: the words after `syncd`, e.g. `["partnership","list"]` | `exit`, `stdout`, `stderr` |

This is how `syncd <command>` works without sudo: the daemon runs the housekeeping command itself and returns what it printed. Only the commands and options listed in `syncd/device_ops.h` are accepted; options that name files, sockets, addresses or passwords are refused. It is meant for the
CLI; programs should use `partnership.*` and the other structured methods, which do not return text made for people.

## Not offered

- **Calling any RAPI function, starting or closing programs** on the device, for any role. The tools `rapi-invoke` and
  `rapi-sys` can do some of this for root. An API method for it would turn every hole in an admin's program into control
  of the device.
- **A list of running processes** (`device.system.processes.list`). The RAPI calls Syncd has cannot list them.
- Creating directories, renaming, copying, and changing attributes of device files.
- Creating or deleting whole databases, changing the memory division, registry backup and restore.
- Operations that survive a daemon restart, and a history of synchronizations.
- `store.blob.write` and `store.redecode`.

## What has been verified

The methods that read and write files, the registry and databases use the same RAPI calls as the `rapi-*` tools, most of
which have been run on a Jornada 720. Most API methods that only read, and the file and registry writes, have been run on one; database record writes,
setting the clock and changing partnerships have only met a simulated device. [hardware-tests/HARDWARE_MATRIX.md](hardware-tests/HARDWARE_MATRIX.md) has the details, and
hardware-tests/API_DEVICE_HARDWARE_TEST.md the checks.
