# The canonical store

Everything Syncd reads from a device, or accepts from an application for a device, is kept in one store on the host.
The API and the DAV server read and write the store only; they never talk to the device. Programs use it through the
[API](../SYNCD_API.md), never by opening the files.

## On disk

`[store] path`, by default `/var/lib/syncd`, readable by root only:

| Path | Content |
|---|---|
| `store.db` | the index: SQLite in WAL mode |
| `blobs/ab/<sha256>` | content, immutable, named by its SHA-256 |
| `tmp/` | files being written |
| `devices/` | device profiles. They live here but are not part of the store; `syncd-store backup` does not copy them |

## Model

| Table | One row per |
|---|---|
| `device` | device |
| `replica` | device under one partnership id |
| `collection` | device and kind: files, contacts, calendar, tasks, other |
| `item` | object, including deleted ones |
| `item_map` | device object id to item, for one replica |
| `item_prev` | earlier version of an item that is still kept |
| `sync_run` | synchronisation run, with its counts |

An item has two forms. **Raw** is exactly what the device sent or last accepted. **Decoded** is standard text (vCard,
iCalendar) or a file's content. Decoding can be repeated from the raw form at any time.

## Rules

1. An item's identity is its UID, given by the store or by the application that created it, and it never changes. The
   device's object id is only a mapping, and is allowed to change.
2. Every create, update and delete raises the collection's sequence number and stamps the item's `rev` with it. The same
   number is the API's change cursor, the DAV sync token and the ETag.
3. A write may name the revision it is based on. If the item has moved on, the write is refused as a conflict.
4. A device object counts as safely kept only after a checkpoint. The sync engine acknowledges nothing before that.
5. A deleted item stays as a tombstone with its last content.

## Conflicts

If the device changed an item while a host edit was waiting, `[store] conflict` decides: `device`, `host` or
`duplicate`. The losing version is kept as an earlier version. What each choice means for the device is in
[SYNC_ENGINE.md](SYNC_ENGINE.md).

## Concurrency

One store handle serves any number of threads. Each sync run has its own database transaction, so readers never see
half a run. One run per device at a time.

## Checking and copying

`syncd-store check` and `syncd-store backup`: [../BACKUP_AND_RECOVERY.md](../BACKUP_AND_RECOVERY.md). The reasons behind the design
are in [../design/SYNCD_API_AND_STORE_DESIGN.md](../design/SYNCD_API_AND_STORE_DESIGN.md), section 4.
