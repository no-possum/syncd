# The sync engine

What happens when Syncd synchronises a device, what a run may change on it, and what is and is not verified.

Verified on an HP Jornada 720 (Windows CE 3.0) since 2026-12-20, from a shell and as a systemd service: reading all four streams, acknowledging File, Contact, Appointment and Task objects, picking up edits made on the device, creating an appointment and a task from CalDAV on the device, a UID that stays the same when the device later edits the item, and one appointment delete sent to the device, which confirmed it. What has not been tried is under "Unverified" below; the sources are in [../hardware-tests/HARDWARE_MATRIX.md](../hardware-tests/HARDWARE_MATRIX.md). Automated tests run against a stateful fake device (ctest `sync_engine`, `sync_service`).

## When a run starts

- **Automatically**, `settle_seconds` after a device session becomes ready, if `[services.sync] automatic = true` and the device's own preference does not turn it off.
- **On request**: `syncd sync now [DEVICE] [--full]`, or API method `sync.run`.

One run per device at a time. A request while one is running reports "already running".

## What a run does

1. Opens its own RAPI session to the device, reads the device time zone (for the PIM decoders), binds the RRA listener and calls CeStartReplication.
2. **Read.** Subscribes to the enabled streams. Requests only objects the device lists as *changed* and objects the store does not hold yet. `--full` requests everything.
3. **Ingest.** Each object goes through its codec and into the store. If a host edit was waiting for the same item, the store applies `[store] conflict`.
4. **Settle.** Deletions the device announced are recorded. If the device's id list is provably the whole datastore (it advertised N objects and listed N ids), items missing from it are recorded as deleted on the device. A short list never deletes anything.
5. **Checkpoint.** Everything read is made durable in the store.
6. **Acknowledge.** Only now, and only for objects stored before that checkpoint, the device is told they are in sync. If syncd dies before this step the device simply lists them as changed again.
7. **Push.** The store's pending host changes are sent: creates and updates if `push = true`, deletes if `push_deletes = true`. Each is recorded in the store as soon as the device accepts it.
8. **Commit.** The run is recorded with its counts; `sync.finished` and `store.changed` events go out.

Whatever was stored is kept even when a run fails part-way.

## What a run may change on the device

| Setting (`[sync]`) | Default | Effect on the device |
|---|---|---|
| `acknowledge` | **true** | Marks stored objects "unchanged". Does not alter any object. Hardware-verified to clear "changed". |
| `push` | **false** | Creates and overwrites objects. |
| `push_deletes` | **false** | Deletes objects. |
| `push_pim` | **false** | With `push`: also creates and updates contacts, appointments and tasks through the PIM encoders. Off = those items stay pending and the sync output says so ("sending to the device is off"). See [PIM.md](PIM.md). |

The RRA session's own write gate is set to the same three switches, so a bug in the engine cannot send what the configuration does not allow. With all three off a run is a pure read.

## Conflicts

A conflict is: the device changed an object while a host edit of the same item was waiting. `[store] conflict` decides.

| Policy | Store | Device |
|---|---|---|
| `device` (default) | takes the device's version; the host edit is kept in the item's history | acknowledged, nothing sent |
| `host` | keeps the host's version; the device's is kept in the history | the device's change is not acknowledged; the host version is sent (needs `push`) |
| `duplicate` | keeps both as separate items | the device's is acknowledged. For files, the host copy is **not** sent while it has the same name (it would overwrite the device's file); rename it to send it |

## Streams

| Stream | Device to store | Store to device |
|---|---|---|
| Files | yes | yes |
| Contacts, calendar, tasks | yes (raw + vCard / iCalendar through the PIM decoders) | yes, with `push` and `push_pim` (see above): vCard / iCalendar text is encoded into the device's own record format. An edit the encoder cannot express yet (a changed recurrence rule) stays pending and is reported as "no encoder"; see [PIM.md](PIM.md). |

After a PIM object is written, the engine reads it back and stores what the device now holds, because the device may normalise a record.

## Unverified

- Pushing an *edit* of an item that already exists on the device (only creates have been sent from CalDAV).
- Pushing a **contact** through the engine (CardDAV). The contact encoder passed the self-test; no contact has been created from a CardDAV client yet.
- Pushing deletes of files, contacts and tasks. One appointment has been deleted this way (2026-12-24).
- Conflict policies `host` and `duplicate` on the device.
- Creating a **directory** object from the host (attributes 0x10), and whether the device creates missing parent folders for a file in a subfolder. Parents are sent before children.
- That "advertised count == listed ids" holds for large datastores. It held for 3, 3, 2 and 2 objects.
- Multi-batch fetches (more than 64 objects in a stream).
- Two devices synchronising at once.

## Known gaps

- A file's modification time does not travel in RRA; store items carry the host's clock.
- No periodic sync while a device stays connected: runs happen on connect and on request.
- An object the device changes *during* a run is picked up by the next run.
- If the device accepts a create but syncd cannot record it (disk full at that instant), the next run sends it again and the device may end up with two copies. The run reports this.
- A datastore the device sends no id list for is treated as "unknown", not "empty". (Seen with the fake device for an empty store; not known for the Jornada.) If the last object of a datastore is deleted and the device then sends no list, the store keeps its items until a list arrives again.
- Stopping syncd or undocking during a run ends the run at the next network timeout, up to 30 s, not instantly.

## Code map

| Path | Role |
|---|---|
| `sync/sync_engine.{h,c}` | one run; knows RRA and the store, not RAPI |
| `sync/sync_codec.{h,c}` | the only place codecs are called |
| `syncd/sync_service.{h,c}` | worker threads, triggers, `[sync]` config, `sync.*` API methods and events |
| `syncd/device_ops.{h,c}` | `cli.run`: the housekeeping CLI through the API |
| `rra/replication/rra_read.{h,c}` | one read transaction; the engine steers it through the plan hooks `on_stream` and `want` |
| `store/syncd_store.{h,c}` | the canonical store ([STORE.md](STORE.md)); a run is one `syncd_store_sync_*` transaction |
| `api/api_core.{h,c}` | the function table the sync service adds its methods to |
