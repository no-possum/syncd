# API concepts: data, events and operations

The ideas behind Syncd's public API. Every method, parameter and error code is in [../SYNCD_API.md](../SYNCD_API.md), and a running
daemon describes itself with `syncd-api call syncd.describe`. C programs can use the [client library](CLIENT_LIBRARY.md).

## One interface

The daemon owns the device link and the store. Other programs, Syncd's own tools included, ask it through one
JSON-RPC interface on a unix socket. Do not open `store.db` or connect to the device from an application: the
layout of the first may change, and the second competes with the daemon.

`syncd.hello` comes first. It tells you the API version, your role and the **capabilities** of this daemon. Check a capability
before you rely on an optional part:

| Capability | Meaning |
|---|---|
| `devices`, `events`, `sync.prefs` | always there |
| `store`, `store.write` | the canonical store is open |
| `operations`, `sessions` | device work can be followed and cancelled; connections can be looked at |
| `device.inspect`, `device.files`, `device.registry`, `device.databases`, `device.system`, `partnerships` | the device itself can be read |
| `device.write` | the administrator allows the API to change the device (`[api] device_writes`) |
| `sync.run` | the sync engine is running |
| `cli.run` | housekeeping commands through the API |
| `dav` | the CalDAV / CardDAV server is on |

Ignore fields, topics and capabilities you do not know. They can be added in any release.

## Data model

```
device "nada"
  collection: files | contacts | calendar | tasks | other      seq = 57
    item  uid = 6f1c2b7e-...   rev = 41   pending = false
          decoded: vCard, iCalendar or file content
          raw:     the device's own record
```

* **UID**: identifies an item for ever. Store this, not the device's object id, which can change.
* **rev**: goes up with every change to the item. Pass the one you read as `expected_rev` when you write, and a change you
  have not seen is refused (`conflict`) instead of overwritten.
* **seq**: the collection's change counter, used as the cursor of `store.changes`.
* **pending**: the host's version has not reached the device. A successful `store.put` means *stored*. Whether and when it is
  sent depends on the `[sync]` settings and on a device being docked.
* **Deleted items** stay as tombstones and can still be read.

To mirror a collection, call `store.changes` with your last cursor, again while `more` is true, and save the new cursor. Work
from the feed, not from events: it misses nothing that happened while you were away.

## Events

`events.subscribe` takes topics (`store.changed`), groups (`sync.*`) or `*`. An event is a hint to look, not the data itself.

* Events carry a sequence number. `since` replays what the daemon still remembers, the last 256 events since it started.
  Nothing is kept across a restart.
* A client that reads too slowly loses events and gets `events.overflow`. Read `store.changes` and carry on.
* A typical order for a run is `device.connected`, `sync.started`, `sync.progress` (several), `sync.finished`, then `store.changed`
  for each collection that changed.

## Roles

The kernel tells the daemon who is calling; there is no password in the API.

| Role | May |
|---|---|
| reader | read everything in the store **and on a connected device** (any file, registry key or database), subscribe |
| user | also change items in the store, start a synchronisation, cancel the work it started; with `device_writes`, write and delete files on the device and read its clock |
| admin | also give passwords, change preferences and partnerships, end a session, cancel anyone's work; with `device_writes`, change the registry, databases and clock |

Ask `device.capabilities` what you may do with a device right now; for each method it gives the reason when the answer is no.
No method returns the device password that Syncd has stored.

## The store or the device

Both can be read through the API. For contacts, appointments, tasks and the synchronised files, use the **store**: it answers while the
device is away, keeps history, and detects conflicts. Use the `device.*` methods for what is not synchronised, such as other files,
settings and other programs' databases. A record or file changed with `device.*` bypasses the store until the next synchronisation.

## Long operations

Work on the device runs in the daemon, not in the call. A method that needs the device answers at once with an *operation*:
an id and a state (`queued`, `running`, then `succeeded`, `failed` or `cancelled`).

* Wait with `wait` in the call or `wait_seconds` in `operation.get`, or follow the `operation.*` events. A time-out ends the
  waiting, not the work.
* One operation runs per device at a time; the others queue. A synchronisation is an operation too.
* `operation.progress` has a phase and `completed`, with `total` when it is known.
* `operation.cancel` works on anything still queued, and on running work while the operation says `cancellable`. A change to
  the device is not cancellable once it is being made. A cancelled synchronisation keeps what it stored.
* The work goes on when your program disconnects. If the device is undocked, it fails with `device_disconnected`.
* Operations are kept in memory and forgotten when the daemon restarts.

`sync.status` still shows the current run and the report of the last one. All details:
[../SYNCD_API.md](../SYNCD_API.md#operations).
