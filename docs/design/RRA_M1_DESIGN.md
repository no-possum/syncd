# RRA milestone 1: read-only File transaction

> **Design record.** Written before the read path was built; section 8 was added after the first hardware run. Current behaviour: [../architecture/RRA.md](../architecture/RRA.md). Results on hardware:
> [../hardware-tests/HARDWARE_MATRIX.md](../hardware-tests/HARDWARE_MATRIX.md). Statements such as "not yet run" are from the date of writing.

Stage 1 (source-mapped design report) and Stage 2 (API and build plan) of the RRA brief.
Base tree: `synce-revisited-2026-12-18.zip` (cmake-rapi-tests + cedb-writes + phase2-ppp-nat).

Evidence tags used throughout:

- **[V]** verified: read directly in source, extracted binary metadata, or a test in this tree.
- **[I]** strong inference: several observations agree, not demonstrated on this device.
- **[U]** unknown: needs disassembly, a capture, or a hardware run.

Sources inspected directly for this report: `librra-0.14/lib/{rrac.c,rrac.h,rrac_packet.h,syncmgr.c,syncmgr.h}`,
`librra-0.14/src/{rra-get-ids.c,rra-get-data.c}`, `synce-sync-engine-0.15/SyncEngine/rrasyncmanager.py`,
the Jornada ROM dump (`Windows/default.fdf`, `repllog.exe`, `cefobj.dll`, `pegobj.dll`, `adosync.dll`,
`rra_stm.dll`: strings and export names only, no disassembly in this pass), and the Syncd tree.

Important caveat on every librra-derived fact: librra and sync-engine were written against later
devices (Pocket PC 2002/2003, WM5 legacy mode) and ActiveSync 3.7.1. "[V] in librra" means the
historical host did this, not that a CE 3.0 H/PC 2000 `repllog.exe` answers the same way. That gap is
exactly what the hardware checklist closes.

---

## 1. Existing integration points

| Need | Where it already exists | Status |
|---|---|---|
| Replication activation | `rapi/ops/system_ops.c`: `rapi_op_start_replication()` (opcode 0x38), `sys_request_replication()` | [V] in tree. FAILED()-style HRESULT semantics kept as is. |
| RAPI session | `rapi/session/rapi_session.{c,h}`, target `rapi_session` | [V] hardware-proven |
| Host and device PPP addresses | `connectivity/connection.h` descriptor, `syncd/main.c` session slots; a standalone tool can take them from the connected RAPI socket (`getsockname`/`getpeername` on `rapi_session_fd()`) | [V] |
| Device identity, partnership | `identity/device_registry.h` (`name`, `current_partner_id`, `pseudo_guid`); device registry `HKLM\Software\Microsoft\Windows CE Services\Partners` (`PCur`, `P%d\PId`) readable through `rapi/ops/registry_ops` | [V] key names appear in `repllog.exe` strings |
| Timed blocking I/O | `support/ioutil.{c,h}` (second granularity) | RRA carries its own millisecond-deadline I/O so one deadline can span a whole message. |
| Byte order, UTF-16 | `support/byteorder.h`, `support/wstr.h` | reused |
| Storage conventions | flat `key=value` text files, 0600, one per entity (`identity/device_registry.c`). No database dependency anywhere. | raw capture follows the same convention |

`sys_request_replication()`'s header comment still says "result 1 -> SYS_OK" in one line while the
code and the longer comment use `result >= 0`. Only the stale comment line is corrected.

## 2. Build-system changes

Brief section 6.2 is stale: `rapi_session`, `rapi_ops` and `test_system_ops` are already CMake targets
[V] (`CMakeLists.txt`). Nothing to repair. Added:

| Target | Kind | Links | Notes |
|---|---|---|---|
| `rra` | static lib | `support` only | The whole RRA protocol library. Must never link `rapi_session`/`rapi_ops`; a test checks no RAPI header is reachable. |
| `sync_rra` | static lib | `rra`, `rapi_ops` | The orchestration glue (listener, then 0x38, then accept, then transaction). The only place RRA and RAPI meet. |
| `rra-pull` | tool | `sync_rra`, `tool_creds` | Hardware entry point for this milestone. |
| `test_rra_sha256`, `test_rra_wire`, `test_rra_listener`, `test_rra_protocol`, `test_rra_read`, `test_rra_store`, `test_rra_transaction`, `test_rra_pull`, `rra_no_rapi_dependency` | ctest | | Loopback ports 19920 to 19923; the rest use socketpairs. |

## 3. Module boundaries

```
rra/
  wire/      rra_io          millisecond-deadline read/write on an fd
             rra_command     command channel: 4-byte header framing, encoders for the three
                             commands this milestone may send, decoders for replies/notifications,
                             and the READ-ONLY GATE (single send function with an allow-list)
             rra_data        data channel: 12-byte object header, chunk framing, STOP marker.
                             Receive only. There is no data-channel send function in the library.
  transport/ rra_listener    bind host PPP address:5678, accept command then data channel,
                             peer validation, deadlines
  session/   rra_session     owns the two sockets, limits, counters, close
  protocol/  rra_types       0x6F/0x7C1 discovery, type table, lookup by name
             rra_notify      0x69 parsing, per-type inventory (unchanged / changed / deleted)
             rra_protocol    0x70/3 subscription, event pump (handles 0x69/0x65/0x6E while waiting)
  replication/ rra_read      the transaction: discover, select streams, subscribe, collect,
                             fetch in batches, hand each object to a sink
             rra_transaction listener + caller-supplied activation hook + rra_read + cleanup
             rra_report      text rendering of a run
  store/     rra_sha256, rra_store   raw object capture (payload + metadata, atomic)
  tests/
sync/        rra_pull        orchestrator: RAPI session + addresses in, report out
rra/tools/   rra-pull.c
```

## 4. Known protocol behaviour

### 4.1 Connection

- [V librra `rrac_connect`, `rrac.c:147`] Host listens on its PPP-local address, TCP 5678, before
  `CeStartReplication`; first accepted connection is the command channel, second is the data channel.
  sync-engine agrees on the port (`constants.py: RRA_PORT = 5678`).
- [V tree, BIN note in `system_ops.h`] 0x38 is a synchronous `SendMessage(0x4C9)` to the `ReplLog`
  window; non-negative result is success; `0x80004005` means repllog is not running.
- [V librra] Read timeout 30 s (`RRAC_TIMEOUT`). librra's two `accept()` calls have no deadline; ours do.
- [U] Whether the Jornada dials the address it learned from PPP or some other host name
  (`repllog.exe` contains the string `ppp_peer`, which suggests it resolves that name [I]).
- [U] Whether repllog shows UI ("Connecting to Desktop", partnership prompts) and whether a device with
  no partnership refuses the session.

### 4.2 Command channel framing

- [V `rrac_packet.h`, `rrac_recv_any`] `u16 command, u16 size`, little-endian, then `size` payload bytes.

| Command | Direction | Payload (all u32 LE) | Evidence |
|---|---|---|---|
| 0x6F sub 0x7C1 | host to device | `subcommand` | [V `rrac_send_6f`, `syncmgr.c:115`] |
| 0x6C reply to 0x6F | device to host | `reply_to`, 7 unknown u32, `type_count`, then `type_count` records of 384 bytes | [V `rrac_recv_reply_6f_c1`] |
| 0x70 sub 3 | host to device | `size2 = size-4`, `0xF0000001`, `3`, `2`, `0`, `0`, `0`, `count`, then `count` ignored type ids | [V `rrac_send_70_3`] |
| 0x6C reply to 0x70 | device to host | `reply_to`, 3 unknown u32 (16 bytes; librra only warns on other sizes) | [V `rrac_recv_reply_70`] |
| 0x67 | host to device | `0`, `type_id`, `count`, then `count` object ids | [V `rrac_send_67`] |
| 0x69 | device to host | `subcommand`, then see 4.4 | [V] |
| 0x65 | device to host | `type_id, old_id, new_id, flags` | [V `sync_command_negotiation_get`] |
| 0x6E | device to host | `type_id, object_id, hresult, unknown` | [V `Packet_6e`] |

Type record (384 bytes) [V `RawObjectType`, `rrac.h`]: `u32 offset_00`, `WCHAR name1[100]`,
`WCHAR name2[80]`, `u32 id`, `u32 count`, `u32 total_size`, `FILETIME`. Meaning of `offset_00` and
of the 7 header words: [U]. `name1` vs `name2`: librra matches either, case-insensitively; sync-engine
matches `name1 == "File"`. Which is the registry key name and which the display name: [I] `name1` is
the type name, `name2` a plural/display name.

### 4.3 Subscription

- [V `rra_syncmgr_start_events`] One 0x70/3 carrying the type ids to ignore (every discovered type
  that is not subscribed), then a 0x6C reply to 0x70.
- [U] What the 4 words after the subcommand (2,0,0,0) mean, and what the reply's 3 words carry.
- [U] Whether subscribing changes anything persistent on the device. It is the only way the
  historical host ever obtained ids, and `rra-get-ids` uses it as a pure query, so it is treated as
  the read path [I].

### 4.4 Notifications (0x69)

- [V `sync_command_notify_partners`] sub `0x02000000`: 3 unknown u32, `current partner index`,
  `partner_ids[2]`. Payload 28 bytes.
- [V `sync_command_notify_header`, `rra_syncmgr_on_notify_ids`] subs `0x00000000`, `0x04000000`,
  `0x06000000`: `type_id`, `changed`, `array_bytes`, then `array_bytes/4` ids.
  For `0x04000000`/`0x06000000` the first `total - changed` ids are **unchanged**, the rest **changed**.
  For `0x00000000` the first `total - changed` ids are **deleted**, the rest **changed**.
- [U] The difference between `0x04000000` and `0x06000000`.

### 4.5 Is the initial notification a complete inventory?

This is the brief's open question. What can be established without hardware:

- [V] No list-all-ids command exists in librra. Ids only ever arrive in 0x69.
- [V] After `start_events`, `rra-get-ids.c` simply drains events until 3 s of silence and prints
  them, and `rra_syncmgr_get_deleted_object_ids()` computes deletions by diffing that set against the
  previous run's saved set. That only works if unchanged + changed is the full current set.
- [V] sync-engine's `FileProcessor.Process` fetches every reported *unchanged* id it does not already
  hold, and after a start-up delay treats local objects that were never reported as deleted on the
  device. Same assumption, made independently for the File type.
- [V] The discovery reply carries a per-type object `count`.

Conclusion: **[I] the 0x04/0x06 notifications after subscription enumerate every object of each
subscribed type.** Not proven for CE 3.0, for a device without a partnership, or for large stores
(whether ids are split over several 0x69 messages is [U]; the implementation accumulates).
The implementation does not assume completeness: it reports the ids it received, the type's
advertised `count`, and whether they agree, and the report says "inventory as reported by device".
If no id notification arrives at all, the transaction ends with a distinct
`RRA_READ_NO_INVENTORY` result instead of pretending the store is empty.

### 4.6 Object retrieval

- [V `rra_syncmgr_get_multiple_objects`, `rrac_recv_data`] 0x67 on the command channel; then on the
  data channel, per object: `u32 object_id, u32 type_id, u32 flags`, then chunks
  `u16 size, u16 stuff` followed by `size` bytes padded to a 4-byte boundary; the last chunk has
  `stuff & 0x8000`; `(stuff & 0xC) >> 2` equals the pad length (librra only warns on mismatch).
  After the last object a header with `object_id = 0xFFFFFFFF` (STOP). Chunk payload max 0x1000
  when librra sends [V `rrac_send_data`]; what the device uses is [U], so any u16 size is accepted
  on receive and sizes over 0x1000 are counted in the report.
- [U] Whether the STOP header is 12 bytes with meaningful `type_id`/`flags` (librra reads 12 and
  ignores the rest; we do the same and record them).
- [U] What the device does for an id it cannot produce: an 0x6E on the command channel, a short
  data stream, or both. The reader polls both channels, reads until STOP rather than counting
  objects, and records per-object errors.
- [U] `flags` values in the data header (librra comment: "maybe the RSF_ flags in cesync.h").

### 4.7 File object payload

- [V ROM `default.fdf`] `Windows CE Services\Synchronization\Objects\File` has `Store = cefobj.dll`.
  So the File provider is `cefobj.dll`, not `adosync.dll` (that is `MicrosoftTable`), and
  Appointment/Contact/Task/Inbox are all `pegobj.dll`.
- [V ROM `cefobj.dll` strings] It reads `Software\Microsoft\Windows CE Services\FileSyncPath`,
  references `\Synchronized Files`, and lists `.MDB .CDB .TMP .LNK` (likely exclusions [I]).
  ROM registry default: `FileSyncPath = \My Documents\Synchronized Files` [V].
- [V sync-engine `_unpack_file`] On later devices a File object is `u32 type` (bit 0x10 = directory),
  a NUL-terminated UTF-16LE path relative to the sync folder, then the file bytes.
- [I] The Jornada's File objects have the same shape. Not relied on: the transaction stores the
  payload opaque. `rra-pull --describe` prints a *tentative* decode clearly labelled as such.

Practical consequence for hardware testing: [I] if `\My Documents\Synchronized Files` does not exist
or is empty, the File type will report zero objects. The checklist has you put two small files there.

## 5. Risks to read-only operation

| Risk | Assessment | Mitigation |
|---|---|---|
| Sending an acknowledging/mutating command (0x65, 0x66, 0x6F/6, 0x70/2, data-channel writes) | These are how librra marks objects unchanged, deletes and writes [V]. | The library cannot emit them: one send function with an allow-list of exactly {0x6F/0x7C1, 0x70/3, 0x67}, no data-channel write function. Tested. |
| Device sends 0x65 and "expects a reply" (`rra_syncmgr_on_negotiation`: "We are supposed to reply!") | [U] when this happens outside writes. | Never answered. Logged and counted in the report. |
| Not acknowledging leaves objects flagged "changed" | Intended. That is device state left untouched, [I]. A later real sync sees the same changes. | none needed |
| `CeStartReplication` itself | It starts the device's sync session and may show UI [I]; unavoidable, it is the documented entry point. Launching `repllog.exe /remote` creates a process. | Launch is opt-in (`--launch-repllog`), default off. |
| Subscription or session start writes device-side sync state (e.g. last-sync time, `SyncData`) | [U]. repllog strings include `SyncData` and `$UPTODATE$`. | Checklist compares the `Windows CE Services` registry subtree before and after with `rapi-reg dump`. |
| Device has no partnership and offers to create one | [U] | Checklist step; tool never writes the registry. |
| Host-side overwrite of earlier captures | Captures are keyed by device/datastore/object id and replaced atomically; a failed write never replaces a good capture. | Tested. |

## 6. Assumptions needing hardware validation

1. The Jornada connects back to `<host ppp ip>:5678` twice after 0x38 returns success.
2. 0x6F/0x7C1 is answered by this repllog (the subcommand is "sent by ActiveSync 3.7.1" per librra).
3. Type records are 384 bytes and include a type named `File`.
4. 0x70/3 is accepted with no partnership-specific fields.
5. Id notifications arrive within a few seconds and cover the whole File store (4.5).
6. 0x67 delivers objects and a STOP header as in 4.6, with no acknowledgement needed between batches.
7. Closing both sockets without any "end session" command is a clean end from the device's view.

---

## 7. API plan (Stage 2)

All public headers are C11, no RAPI types. Every function returns `rra_status_t`.

```c
/* rra/rra_status.h */
typedef enum { RRA_OK, RRA_ERR_ARG, RRA_ERR_NOMEM, RRA_ERR_IO, RRA_ERR_TIMEOUT, RRA_ERR_CLOSED,
               RRA_ERR_PROTOCOL, RRA_ERR_LIMIT, RRA_ERR_PEER, RRA_ERR_BIND,
               RRA_ERR_READ_ONLY, RRA_ERR_NOT_FOUND, RRA_ERR_STORE, RRA_ERR_DEVICE } rra_status_t;

/* rra/transport/rra_listener.h */
rra_status_t rra_listener_open(const char *local_ip, uint16_t port, rra_listener_t **out);
rra_status_t rra_listener_accept_pair(rra_listener_t *l, const char *expected_peer_ip,
                                      int timeout_ms, int *out_cmd_fd, int *out_data_fd,
                                      rra_accept_info_t *info);
void         rra_listener_close(rra_listener_t *l);

/* rra/session/rra_session.h */
rra_status_t rra_session_create(int cmd_fd, int data_fd, const rra_limits_t *limits, rra_session_t **out);
void         rra_session_close(rra_session_t *s);

/* rra/protocol */
rra_status_t rra_discover_types(rra_session_t *s, rra_type_table_t *out);
const rra_type_t *rra_type_by_name(const rra_type_table_t *t, const char *name);
rra_status_t rra_subscribe_only(rra_session_t *s, const rra_type_table_t *t,
                                const uint32_t *wanted_type_ids, size_t n);
rra_status_t rra_pump_events(rra_session_t *s, rra_inventory_t *inv, int idle_ms, int max_ms);

/* rra/replication/rra_read.h : the transaction */
typedef struct {
    const char *datastore;      /* runtime type name, e.g. "File" */
    bool        fetch_objects;  /* false = inventory only */
    uint32_t    max_objects;    /* 0 = no cap */
} rra_stream_request_t;

typedef struct {
    const rra_stream_request_t *streams; size_t stream_count;
    int notify_idle_ms, notify_max_ms, io_timeout_ms;
    uint32_t batch_size;
    rra_object_sink_fn sink; void *sink_ctx;       /* called once per complete object */
    rra_trace_fn trace; void *trace_ctx;           /* optional raw packet observer */
} rra_read_plan_t;

rra_status_t rra_read_run(rra_session_t *s, const rra_read_plan_t *plan, rra_read_report_t *report);
```

Stream selection for the CLI thread: a plan is a list of datastore names with per-stream options.
Selection is by runtime name, resolved against the discovered table; an unknown name is reported per
stream, not fatal for the others. This milestone ships `File` as the default and only validated
stream. Other names go through the same opaque path (read-only), so `--stream Contact` works as an
inventory/raw-capture probe without new code; nothing decodes them here.

```c
/* rra/replication/rra_transaction.h : listener + activation hook + read, RAPI-free */
typedef rra_status_t (*rra_activate_fn)(void *ctx);   /* "listener is up: make the device connect" */
typedef struct {
    const char *local_ip, *device_ip;   /* explicit; the caller owns address discovery */
    uint16_t    port;                   /* 0 = 5678 */
    int         accept_timeout_ms, io_timeout_ms;
    const rra_limits_t *limits;
    rra_trace_fn trace; void *trace_ctx;
} rra_endpoint_t;

rra_status_t rra_transaction_run(const rra_endpoint_t *ep, rra_activate_fn activate, void *ctx,
                                 const rra_read_plan_t *plan, rra_transaction_report_t *report);

/* sync/rra_pull.h : the only RAPI-aware piece. Supplies the hook from sys_request_replication(). */
typedef struct {
    rra_endpoint_t endpoint;
    bool launch_repllog; int launch_wait_seconds;
    const rra_read_plan_t *plan;
} rra_pull_options_t;

rra_status_t rra_pull_run(rapi_session_t *rapi, const rra_pull_options_t *opt,
                          rra_pull_report_t *report);
```

Sequence inside `rra_transaction_run`: listener open, `activate()` (in Syncd:
`sys_request_replication()`), accept pair (peer must equal `device_ip`), `rra_session_create`,
`rra_read_run`, close everything on every path. Because activation is a callback, the RRA library
never sees a `rapi_session_t`; a ctest (`rra_no_rapi_dependency`) fails if a RAPI include appears
under `rra/`.

`rra/replication/rra_report.h` renders a report as text (`rra_report_print`), so `rra-pull` and a
later CLI describe a run identically.

### Raw capture store

`<root>/<device>/<datastore>/<object id as 8 hex>.bin` plus `.meta` (`key=value`, 0600):
`device`, `partner_id`, `datastore`, `type_id`, `object_id`, `flags`, `length`, `sha256`,
`captured_at`. Write order: payload to a temp file, fsync, rename; then meta to a temp file, fsync,
rename. The `.meta` is the commit record: an object counts as captured only if its meta exists and
the payload re-hashes to the recorded digest (`rra_store_verify`). No database.

### Limits (defaults, all configurable)

Command payload: bounded by the u16 size field; per-object payload 64 MiB; ids per 0x67 batch 64;
types 64; ids per type 1,000,000.

---

## 8. Hardware results, 2026-12-18 (Jornada 720, CE 3.0, Pi 5 host)

Source: console output of three `rra-pull` runs pasted by the tester (inventory-only File; full File
read with `--store`; inventory-only Contact + Appointment + Task). The trace files exist on the Pi
but have not been inspected, so everything below is at the level of the tool's report, not raw bytes.
**[HV]** = observed on this hardware in those runs.

### 8.1 Assumptions from section 6

| # | Assumption | Result |
|---|---|---|
| 1 | Device dials host:5678 twice after 0x38 succeeds | **[HV]** all three runs. 0x38 returned 0. Consecutive source ports; both connections within 4, 5 and 281 ms. No `--launch-repllog` needed, no rejected peers. |
| 2 | 0x6F/0x7C1 is answered | **[HV]** |
| 3 | 384-byte type records, a type named `File` | **[HV]** six records parse with no leftover bytes. See 8.2. |
| 4 | 0x70/3 accepted with an ignore list | **[HV]** 16-byte reply, as librra expects, and only the selected types were then notified (File alone; Contact + Appointment + Task together). |
| 5 | Id notifications arrive promptly and cover the store | **[HV] for this device state**: reported ids equal the advertised count for File (3/3), Contact (3/3), Appointment (2/2), Task (2/2). Small stores only; see 8.5. |
| 6 | 0x67 delivers objects and STOP, no acknowledgement in between | **[HV]** 3 requested, 3 received, one STOP, nothing sent on the data channel. Single batch only (3 objects, batch size 64); multi-batch is still untested. |
| 7 | Closing both sockets is a clean end | **Partly.** Three sessions in a row each started cleanly about a minute apart, so a close does not wedge repllog. What the device displays, and whether anything on it changed, was not reported. |

### 8.2 Datastore types on this device [HV]

| id | name | objects | bytes |
|---|---|---|---|
| 0x2710 | MicrosoftTable | 0 | 0 |
| 0x2712 | File | 3 | 921722 |
| 0x2713 | Inbox | 1 | 923 |
| 0x2714 | Task | 2 | 932 |
| 0x2715 | Contact | 3 | 1460 |
| 0x2716 | Appointment | 2 | 1000 |

- `name1` and `name2` are identical for every type. Record word 0 is 0 for every type.
- 0x2711 is absent. The ROM registry also lists `Channel` (aafobj.dll); it is the likely owner of
  the gap [I]. Ids are not contiguous, which supports selecting by name.
- For File, the advertised byte total is exactly the sum of the file contents (460854 + 460854 + 14
  = 921722), not of the object payloads (921802) [HV, arithmetic]. For other types its meaning is [U].
- Reply header words: `0, 0x914, X, 0xF0000001, 1, 1, 1`. 0x914 = 2324 = the number of bytes that
  follow the third word (payload 2340 minus the first 16 bytes), so it is a length field in the same
  position as `size2` in the 0x70 request [I]. X was 0 twice and 0xF8FCF8F8 once with otherwise
  identical output, so it is probably uninitialised memory and must never be validated [I].
  0xF0000001 matches the constant the host sends in 0x70 [HV]. The three 1s are [U].

### 8.3 Subscription reply and partners [HV]

- Reply words per run: `0, 0x00042710, 0x00032FD0` / `0, 0x00042820, 0x000140A8` /
  `0, 0x00042930, 0x00015940`. The second rises by 0x110 each session; both look like per-session
  handles or counters. Meaning [U]; treat as opaque and do not compare across sessions.
- Partners notification (0x69 / 0x02000000): current = 1, ids `7A04054C, 0`, three more words
  `FFFFFFFF, 3, 0xC`. The id equals `Partners\P1\PId` read from the registry, and current = 1
  matches `PCur` [HV]. The three trailing words are [U].
- No 0x65 negotiation request and no 0x6E error arrived in any run [HV].

### 8.4 Object transfer and the File payload [HV]

- 227 chunks for 921802 payload bytes, none over 0x1000: two objects of 460884 bytes take 113 chunks
  each (112 full 4096-byte chunks and a remainder) plus one chunk for the 34-byte object. So the
  device sends 4096-byte chunks [HV, arithmetic].
- Byte accounting closes exactly: 921802 payload + 227 x 4 chunk headers + 4 x 12 object/STOP headers
  + 2 pad bytes = 922760, the data-channel total. So every data unit is understood at the framing
  level: there is nothing extra on the data channel.
- Chunk flag word of the single-chunk 34-byte object: 0xFFA8 = last-chunk bit, pad field 2
  (34 bytes needs 2), and the same 0xFFA0 base that librra itself writes. Flag words of non-final
  chunks were not printed; they are in the trace [U until read].
- Object header flags were 0 for all three objects. STOP header: object id 0xFFFFFFFF, type = the
  File type id, flags 0.
- Payload layout fits the sync-engine model on all three objects: u32, NUL-terminated UTF-16 name,
  content. Header sizes are 4 + 2 x (name length + 1): 30 bytes for `CAPT0001.BMP`, 20 for
  `BIO.TXT`. The content size of each BMP, 460854, is exactly a 640 x 240, 24-bit bitmap with a
  54-byte header (the Jornada's screen), which is strong evidence the content is the complete file
  [I until a `.bin` is opened and compared with the file on the device].
- The leading u32 was 0x20 for all three files. 0x20 is `FILE_ATTRIBUTE_ARCHIVE` and sync-engine's
  directory value 0x10 is `FILE_ATTRIBUTE_DIRECTORY`, so the field is very likely the Win32 file
  attributes, not a type enum [I].
- The payload has no room for a timestamp: header and content account for every byte. The file's
  modification time is therefore not carried in the object [HV, arithmetic]. Where a host is meant
  to get it (the type record's FILETIME is store-wide) is [U] and matters for any later two-way sync.
- Object ids (0x01001D3C, 0x0F001F45, 0x0F001D76) have the shape of CE object-store OIDs [I]. They
  were identical in runs 1 and 2 [HV].

### 8.5 Change state: what was seen and what it does not tell us

- File: every object was reported "changed" in both runs, in a single 0x06000000 message; no
  0x04000000 message was sent for File at all.
- Contact, Appointment, Task: every object "unchanged"; each type sent one 0x04000000 and one
  0x06000000 message (the second presumably empty; counts per message are in the trace).
- Reading and fetching the File objects in run 2 did not change anything visible in run 3's type
  table (same counts, sizes, FILETIME), and run 1 to run 2 gave the same ids and states. That is
  what a client that never acknowledges should see, and is consistent with the read being
  non-mutating [I]. It is not proof: the registry before/after diff (checklist section 3) was not
  reported.
- Why File is "changed" while PIM is "unchanged" is [U]. Candidates, none tested: (a) the PIM items
  were acknowledged by an earlier partner (the device has partnership P1) and these files never
  were; (b) the File provider keeps no per-object synced state on the device and always reports
  everything, leaving the comparison to the host; (c) the files really are new since the last sync.
  Telling these apart needs either an acknowledgement (a write-milestone operation) or a File run
  after a real ActiveSync session, and it decides how a later incremental File sync must work.
- Inventory completeness is confirmed only for stores of 2 to 3 objects. Whether large stores are
  split over several notifications, and whether the idle timeout (3 s) is always enough, is [U].

### 8.6 Still unverified after this run

1. Device-side effect of a session (registry diff, device UI, partnership prompts): not reported.
2. Folders and subfolders in the File store, the `.MDB .CDB .TMP .LNK` exclusions, empty files.
3. Multi-batch 0x67 requests. Large objects work (460 KiB), but a store with more than 64 objects,
   which needs a second request, has not been tried.
4. Change detection: modify, add and delete a file between runs, and which notification reports it.
5. PIM, Inbox and MicrosoftTable payloads: only inventories were read. Their formats are out of
   scope here and unknown for CE 3.0.
6. Everything in the trace files that the report does not print (non-final chunk flags, exact
   notification layouts).

### 8.7 Fixtures wanted from the traces

To replace librra-derived test data with real device bytes:

- From `rra-trace-1.txt` (no file contents in it): the 0x6C type reply (2344 bytes), the 0x6C
  subscription reply, the partners notification, and the File 0x06000000 id notification.
- From a traced re-run of the PIM inventory (run 3 had no `--trace`): a 0x04000000 notification
  with ids and the paired 0x06000000, to pin the unchanged/changed split.
- From `rra-trace-2.txt`: the complete `BIO.TXT` object (header, one chunk, padding), the first and
  last chunk headers of one BMP, the object header that follows an object's last chunk, and the
  STOP header. The middle of the BMPs is not needed. This trace contains the files' contents
  (two screen captures and a text file), so it should only be shared if those are not private.
