# The sync engine

One page on what happens when syncd synchronizes a device, what it may change, and what is and is not verified.

Status, 2026-12-19: coded and tested against the stateful fake device (ctest `sync_engine`, `sync_service`; whole suite 63/63, new suites clean under ASan/UBSan). **Not yet run against the Jornada as an engine.** The building blocks it uses were each hardware-verified on 2026-12-18: RRA read, the store, acknowledgement clearing "changed", and create / update / delete of File objects.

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
| `push_pim` | **false** | With `push`: also creates and updates contacts, appointments and tasks through the PIM encoders. Unverified on hardware; leave off until `rra-write pim-selftest` has passed (`docs/PIM_WRITE.md`). Off = those items stay pending. |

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
| Contacts, calendar, tasks | yes (raw + vCard / iCalendar through the PIM decoders) | **not yet**: the PIM encoders are separate work. Pending items stay pending and are reported as "no encoder". They plug into `sync/sync_codec.c`. |

After a PIM object is written, the engine reads it back and stores what the device now holds, because the device may normalise a record.

## Unverified

- The engine as a whole on the Jornada (checklist: `docs/checklists/SYNC_ENGINE_HARDWARE_TEST.md`).
- Acknowledging PIM objects. Verified for File only. PIM objects were all "unchanged" in the hardware runs, so no PIM ack has ever been sent.
- Creating a **directory** object from the host (attributes 0x10), and whether the device creates missing parent folders for a file in a subfolder. Parents are sent before children.
- That "advertised count == listed ids" holds for large datastores. It held for 3, 3, 2 and 2 objects.
- Multi-batch fetches (more than 64 objects in a stream).
- Deleting a real (non-scratch) object from the host.
- Two devices synchronizing at once.

## Known gaps

- A file's modification time does not travel in RRA; store items carry the host's clock.
- No periodic sync while a device stays connected: runs happen on connect and on request.
- An object the device changes *during* a run is picked up by the next run.
- If the device accepts a create but syncd cannot record it (disk full at that instant), the next run sends it again and the device may end up with two copies. The run reports this.
- `dt_start` / `dt_end` are not filled for calendar and task items yet (the decoder does not report them).

## Code map

| Path | Role |
|---|---|
| `sync/sync_engine.{h,c}` | one run; knows RRA and the store, not RAPI |
| `sync/sync_codec.{h,c}` | the only place codecs are called |
| `syncd/sync_service.{h,c}` | worker threads, triggers, `[sync]` config, `sync.*` API methods and events |
| `syncd/device_ops.{h,c}` | `cli.run`: the housekeeping CLI through the API |
| `rra/replication/rra_read.{h,c}` | two new optional plan hooks: `on_stream`, `want` |
| `store/syncd_store.{h,c}` | one new function: `syncd_store_sync_lookup` |
| `api/api_core.{h,c}` | `syncd_api_register_method`, `syncd_api_add_capability` |

Two more gaps worth knowing:

- A datastore the device sends no id list for (seen in the fake device for an empty store; not known for the Jornada) is treated as "unknown", not "empty". If the last object of a datastore is deleted on the device and the device then sends no list, the store keeps its items until a list arrives again.
- Stopping syncd or unplugging during a run: the run ends at the next network timeout (up to 30 s), not instantly.
