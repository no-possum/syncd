# RRA: the replication protocol

The Remote Replication Agent is what ActiveSync used to keep a device's contacts, calendar, tasks and files in step
with a PC. The device tracks which objects changed since they were last acknowledged. RAPI cannot tell you that; RRA can.

## A session

1. The host listens on TCP 5678 and calls `CeStartReplication` over RAPI.
2. The device connects twice: a command channel, then a data channel. Only the device's own address is accepted.
3. The host asks for the datastore types. A Jornada 720 reports `MicrosoftTable`, `File`, `Inbox`, `Task`, `Contact` and
   `Appointment`. Syncd selects by name, because the numeric ids are assigned by the device.
4. The host subscribes to the types it wants by listing the ones to ignore.
5. The device sends lists of object ids, split into *changed* and *unchanged*, and its two partner ids.
6. The host requests objects in batches of up to 64. Each arrives as a stream of chunks of up to 4096 bytes.
7. Optionally the host acknowledges, writes or deletes.
8. Closing both sockets ends the session.

## Layers

| Layer | Source | Job |
|---|---|---|
| Wire | `rra/wire/` | command and data framing, and the write gate |
| Transport | `rra/transport/` | the listener and the pairing of the two connections |
| Protocol | `rra/protocol/` | type discovery, subscription, notifications |
| Replication | `rra/replication/` | read transactions, acknowledge, put, delete, the File object format |
| Capture store | `rra/store/` | raw objects on disk for `rra-pull`, SHA-256 |

`rra/` treats every object as opaque bytes, except for the File format. Contacts, appointments and tasks are decoded by
[PIM.md](PIM.md).

## The write gate

One function writes to the command channel, and it refuses anything that is not byte for byte one of the known
messages. Three read messages always pass. Acknowledge, put and delete pass only if the session's write policy allows
that class; every class is off when a session is created. The sync engine sets the policy from the `[sync]` section,
so a bug above this layer cannot send what the configuration does not allow.

## What the device does

Observed on the Jornada 720 and relied on by the engine:

| Behaviour | Consequence |
|---|---|
| Acknowledging an object clears its "changed" state | the engine acknowledges only what the store has made durable |
| An object the host writes or updates is listed *unchanged* afterwards | host writes need no acknowledgement and do not echo |
| A new object gets an id from the device; an update keeps its id | the store maps device ids to its own UIDs |
| A deleted object is missing from the next list | a complete list is needed before anything is treated as deleted |
| The File object holds attributes, name and content, no time | a file's modification time cannot be replicated |
| The File type is a single folder, set by the registry value `FileSyncPath` | Syncd cannot sync several folders through RRA |

The File provider skips `.LNK`, `.TMP`, `.CDB` and `.MDB` files and hidden or temporary files (from the device's ROM,
not tested).

## Not used

`Inbox`, `MicrosoftTable` and other types are listed by `syncd sync types` but not read into the store: there is no
codec for them.

## Further reading

Source mapping and first results: [../design/RRA_M1_DESIGN.md](../design/RRA_M1_DESIGN.md). Write messages and their
evidence: [../design/RRA_WRITE_DESIGN.md](../design/RRA_WRITE_DESIGN.md). Observations by date:
[../hardware-tests/PROTOCOL_FINDINGS.md](../hardware-tests/PROTOCOL_FINDINGS.md).
