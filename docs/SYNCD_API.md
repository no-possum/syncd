# Syncd public API: reference for what is built

API version 0.1 (unstable until Syncd 1.0). Design and rationale: `SYNCD_API_AND_STORE_DESIGN.md`.

## Connecting

- Unix stream socket `/run/synce-revisited/api.sock` (`[api] socket`).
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

## Trying it

```
syncd-api status
syncd-api devices
syncd-api collections
syncd-api items nada contacts
syncd-api get <uid>
syncd-api watch                    # prints events until Ctrl-C
syncd-api call syncd.describe      # every method, its role, and whether you may call it
```

By hand: `socat - UNIX-CONNECT:/run/synce-revisited/api.sock`, then type

```
{"jsonrpc":"2.0","id":1,"method":"syncd.hello","params":{"client":"me","api":"0"}}
{"jsonrpc":"2.0","id":2,"method":"syncd.status"}
```

## Errors

```json
{"jsonrpc":"2.0","id":2,"error":{"code":-32000,"message":"...","data":{"code":"not_found"}}}
```

Switch on `error.data.code`; `message` is for people. Codes: `parse_error`, `invalid_request`, `method_not_found`, `invalid_params`, `hello_required`, `unsupported_api`, `permission_denied`, `not_found`, `conflict` (with `current_rev`), `busy`, `timeout`, `device_error`, `store_error`, `config_error`, `internal_error`.

## Methods

| Method | Role | Parameters | Result |
|---|---|---|---|
| `syncd.hello` | any | `client`, `api` (major, "0") | `api`, `daemon`, `role`, `capabilities` |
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
| `store.get` | reader | `uid`, `decoded`? (true), `raw`? (false) | `item`, `text` or `data` (base64), `raw_data` |
| `store.blob.read` | reader | `uid`, `form` ("decoded"/"raw"), `offset`, `length` (max 256 KiB) | `data` (base64), `length`, `total`, `eof` |
| `store.put` | user | `device`, `kind`, `media_type`, `text` or `data`, `uid`?, `expected_rev`?, `summary`?, `path`?, `dt_start`?, `dt_end`? | `item` |
| `store.delete` | user | `uid`, `expected_rev`? | `item` (a tombstone) |
| `store.check` | admin | `remove_orphans`? | digest check of all stored content |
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
| `store.changed` | `kind`, `collection`, `seq` |
| `prefs.changed` | |
| `events.overflow` | you read too slowly and events were dropped; resynchronise from `store.changes` |

Patterns: an exact topic, `device.*`, or `*`. At most 16 patterns per connection. `since` replays what the daemon still remembers (the last 256 events).

## C client

`client/syncd_client.h`, library `libsyncd-client.a`, libc only. See `client/tools/syncd-api.c` (the tool above) and `client/examples/list-contacts.c`. `client/examples/watch.py` shows the API with no library at all.

## For code inside the daemon

- `store/syncd_store.h`: the canonical store. The sync orchestrator calls `syncd_store_sync_begin`, `..._collection`, `..._put` / `..._deleted`, `..._checkpoint`, `..._pending`, `..._pushed`, `..._commit`.
- `api/api_runtime.h`: `syncd_api_runtime_store()` and `syncd_api_runtime_conflict_policy()` give the daemon's open store and configured policy; call `syncd_api_notify_store_changed(syncd_api_runtime_api(), collection)` after a sync changed a collection so subscribers hear about it.

## Synchronization

Added with the sync engine (`docs/SYNC_ENGINE.md`). Present when `capabilities` contains `sync.run`.

| Method | Role | Params | Result |
|---|---|---|---|
| `sync.run` | user | `device` (optional when one device is connected), `full` (re-read every object), `wait`, `timeout_seconds` | `device`, `started`, `already_running`, `status` (as in `sync.status`); with `wait` the call returns when the run has finished |
| `sync.status` | reader | `device` (optional) | `policy` (`acknowledge`, `push`, `push_deletes`, `push_pim`, `conflict`) and `devices`: per device `running`, `phase`, `reason`, `started`, `finished`, `runs`, and `last`, the report of the last run |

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

This is how `syncd <command>` works without sudo: the daemon runs the housekeeping command itself and returns what it printed. Only the commands and options listed in `syncd/device_ops.h` are accepted; options that name files, sockets, addresses or passwords are refused. It is meant for the CLI. Structured methods for partnerships (`partnership.*`) are still to come.

## Not built yet

`partnership.*` as structured methods, `sync.history`, `rapi.*`, `net.*`, `store.blob.write`, `store.redecode`, and the DAV front end.
