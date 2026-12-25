# RRA write path: design notes and ledger of unknowns

> **Design record.** Written with the write path; section 8 was added after the first hardware run. Current behaviour: [../architecture/RRA.md](../architecture/RRA.md). Results on hardware:
> [../hardware-tests/HARDWARE_MATRIX.md](../hardware-tests/HARDWARE_MATRIX.md). Statements such as "not yet run" are from the date of writing.

Status 2026-12-18: implemented and tested against a stateful fake device (5 new suites, 47/47 ctest,
RRA suites also under ASan/UBSan). **Not yet run against the Jornada.** The read path it builds on
is hardware-verified (see `RRA_M1_DESIGN.md` section 8). Hardware procedure:
`docs/hardware-tests/RRA_WRITE_HARDWARE_CHECKLIST.md`.

Tags used below: **[V-hw]** seen on the Jornada 720, **[V-librra]** exactly what librra-0.14 sends or
expects (pinned by golden tests), **[I]** inference, **[?]** unknown until hardware shows it.

## 1. What was added

| librra operation | Here | Talks to the device? | Policy switch |
|---|---|---|---|
| `rra_syncmgr_mark_object_unchanged` | `rra_write_mark_unchanged` | yes: `0x65 type,id,id,0` | `allow_ack` |
| `rra_syncmgr_put_single_object` (new / update) | `rra_write_put_object` | yes: object on the data channel, `0x65` id confirmation, `0x6F/6` | `allow_put` |
| `rra_syncmgr_delete_object` | `rra_write_delete_object` | yes: `0x66 0,type,id,1` | `allow_delete` |
| `rra_syncmgr_get_deleted_object_ids` | `rra_idset_missing` | no (host file) | none |
| `rra_syncmgr_purge_deleted_object_ids` | `rra_idset_purge_deleted` | no (host file) | none |
| `rra_syncmgr_register_added_object_ids` | `rra_idset_register_added` | no (host file) | none |

Note on the last three: in librra "purge deleted ids" and "register added ids" never send anything.
They maintain a host-side list of the ids last seen for a partnership, because the device's id lists
only contain objects that still exist; an object deleted while disconnected is found by diffing
against the remembered list. `rra/store/rra_idset.{h,c}` keeps that list
(`<root>/<device>/_ids/partner-<id>-<datastore>.ids`), keyed by datastore name rather than runtime
type id, saved atomically, and without librra's side effect of rewriting the file while computing
the difference. It is library code for the orchestrator; no tool uses it yet.

Files: `rra/replication/rra_write.{h,c}` (the operations), `rra_write_runs.{h,c}` (the two
multi-session procedures), `rra_file_object.{h,c}` (File payload builder/parser),
`rra/store/rra_idset.{h,c}`, `sync/rra_push.{h,c}` (RAPI activation + body), `rra/tools/rra-write.c`.
New CMake targets `rra_write` and `sync_rra_push`; the read-only `rra` library's source list is unchanged.

## 2. The gate and the write policy

- `rra_session_t` gained `write_policy {allow_ack, allow_put, allow_delete}`, all **false** after
  `rra_session_create`. `rra_endpoint_t.write_policy` (NULL = read-only) carries it into a transaction.
- `rra_cmd_send` is still the only command-channel writer. It now classifies each message by its
  exact bytes (`rra_cmd_classify`): the three read messages are always allowed; a write message is
  sent only if it is byte-for-byte a shape librra sends **and** the policy allows its class;
  everything else (`0x6F/0x10`, `0x70/2`, a `0x65` with other flags or two different ids, a `0x66`
  with another index, id 0 or 0xFFFFFFFF) is refused under every policy. Refusals return
  `RRA_ERR_READ_ONLY`, write nothing and bump `refused_by_gate`.
- `rra_data_send_object` is the only data-channel writer and refuses without `allow_put`.
- `rra-pull` and every existing caller are unchanged: they never set a policy, so they stay read-only.
  The older read tests still pass unmodified, including the ones asserting that hand-built write
  messages are refused.
- The read path never acknowledges. `rra_write_mark_unchanged` takes an explicit id; an orchestrator
  calls it only after it has durably kept the object. `rra_put_result_t` reports the id the device
  answered and the caller already holds the exact bytes sent.
- `rra-write` maps `--allow-ack`, `--allow-write` (ack + put) and `--allow-delete` onto the policy and
  refuses to connect at all when a command's switch is missing.

## 3. Wire facts

Host to device (all **[V-librra]**, golden bytes in `rra/tests/test_rra_write_wire.c`, produced by
compiling librra's `rrac.c` verbatim; harness in `rra/tests/golden/`):

| Message | Bytes after the 4-byte header |
|---|---|
| acknowledge | `0x65`: type, id, id, 0 |
| id confirmation | `0x65`: type, new id, new id, `0x08000000` |
| end of put | `0x6F`: 6 |
| delete | `0x66`: 0, type, id, 1 |
| object | data channel: id, type, flags (`2` new with id 0, `0x40` update), then chunks of at most 0x1000 bytes; non-final chunk marker `0x0010`, `0x0020`, ...; final `0xFFA0 | pad<<2`; zero padding to 4 bytes |

The final-chunk marker form is also **[V-hw]** from the device's own sends (`0xFFA8` for a 2-byte
pad). The non-final markers are **[?]** for this device (the read run did not print them); the
self-test's update is deliberately longer than one chunk to exercise them on the scratch object only.

Device to host (what librra expects; **none of it seen from the Jornada yet**):

| After | librra expects | How it is handled here |
|---|---|---|
| acknowledge | nothing | returns at once; a later `0x6E` is counted and reported |
| object | `0x65`: type, id sent, id assigned, flags 2 or 0x40 | type and "id sent" must match (else protocol error); other flags are reported, not fatal (librra warns) |
| `0x6F/6` | `0x6C` reply to `0x6F` (librra's disabled struct suggests 11 more words) | any size accepted, words printed |
| delete | `0x65`: type, id, id, `0x80000001` | two different ids = protocol error (as librra); other flags reported |

librra's `0x65` receiver fails on any other packet. Here unrelated notifications arriving meanwhile
are folded into the inventory, because a subscribed Jornada may announce the object being written. **[I]**

Not sent, on purpose: a STOP header after a put (`#if 0` in librra), zero-length objects (librra
skips them), `0x6F/0x10` and `0x70/2` (librra has no sender for the former and no caller for the latter).

## 4. File object payload

`u32 attributes, NUL-terminated UTF-16LE relative path, content`. **[V-hw]** for reads (3 objects,
attributes `0x20`). For writes it is **[I]** from sync-engine, which writes files with `0x20` and
directories with `0x10`. The builder rejects absolute paths, `..`, empty components, drive colons
and wildcard/control characters.

## 5. The two procedures (`rra-write`)

**`ack`**: session 1 collects the inventory and acknowledges the selected ids (default: everything
reported changed; `--fetch-first` reads each object before acknowledging it, as sync-engine does);
session 2 collects the inventory again and reports CLEARED / NOT CLEARED / PARTLY CLEARED. This is
the direct answer to "do File objects that show changed on every run clear after an acknowledgement".
It changes the device's per-object sync state only.

**`selftest`**: five sessions on one scratch file `syncd-selftest-<random>.txt`:
1. inventory (baseline), create (new object, one chunk)
2. listed? read back and compare, baseline intact?, acknowledge
3. did the acknowledgement clear "changed"?, update (two chunks)
4. read back and compare, delete
5. gone? baseline intact?

Safety rules, each covered by a test: it only ever updates, acknowledges or deletes an id the
device handed back for its own "new object" write; if that id already existed in the baseline it
stops; after any failure it still tries to delete its object; if removal cannot be confirmed it
exits 3 and prints the id and the exact `rra-write ... delete` command.
"Acknowledgement did not clear" is reported as a finding, not a failure.

Each session opens a fresh RAPI connection and a fresh listener (the condition the three hardware
`rra-pull` runs proved), with a 2 s pause between sessions. **[?]** whether the device accepts
back-to-back sessions faster than the 45 s gaps of the manual runs; raise `--pause` if a session
fails to connect.

## 6. Open questions the hardware run should settle

1. Does `0x65` acknowledge clear "changed" for File objects? If not even with `--fetch-first`: the
   File provider may keep no per-object state, or needs something librra never sent.
2. Does the Jornada accept a host-written File object, and with which answer flags?
3. Is a host-written object reported "changed" in the next session?
4. Does an update keep the object id?
5. Size and contents of the reply to `0x6F/6`; does the device send anything after an acknowledgement?
6. Are multi-chunk writes accepted with librra's non-final markers?
7. After a delete: is the id absent from the next inventory, or reported in a `0x00000000` update?
8. Does the device show any UI during writes?
9. Still open from the read milestone: where a file's modification time travels.

## 7. Not in this patch

- No daemon integration: nothing in `syncd` calls the write path. It is reachable only through `rra-write`.
- No PIM writes: Contact / Appointment / Task payloads are not built here (the PIM thread owns their decode).
- No batching of several objects per put (librra's multi-object form), no directories in the self-test,
  no conflict handling, no use of the id lists by a tool.

## 8. Hardware results, 2026-12-18 (Jornada 720, `rra-write selftest`)

Source: the tester's console output of one self-test run. RESULT: PASS, 11 passed, 0 failed,
5 sessions. The trace file was not inspected.

Verified on hardware **[V-hw]**:
- The Jornada accepts a host-written File object in the layout of section 4 (attributes `0x20`,
  UTF-16 name, content): it read back byte-identical, both the 114-byte and the 5061-byte version.
- New object (id 0, flags 2): the device answered `0x65` with flags `0x00000002` and assigned
  id `0x010017d3`. The id confirmation (`0x08000000`) and `0x6F/6` were accepted.
- The reply to `0x6F/6` is **68 bytes**, not the 48 librra's disabled struct suggests. Words after
  `reply_to`: `00000000 00000034 00640064 f0000001 00000001 00000002 00000002 00000001 00002712
  00000004 000e10b0` (meaning unknown; `0x34` looks like a length of the rest, `0x2712` is the File type id).
- Update (flags `0x40`) keeps the object id and is answered with flags `0x00000040`.
- A two-chunk write with librra's non-final marker (`0x0010`) is accepted.
- Delete (`0x66`) is answered with `0x65` flags `0x80000001`, and the id is simply absent from the
  next session's id list.
- A host-written or host-updated object is reported **unchanged** in the next session. So objects
  the host writes need no acknowledgement.
- Five sessions back to back with a 2 s pause each connected.
- The three pre-existing objects kept their ids and stayed listed in every session.
- The acknowledgement for the scratch object was sent and no device error was reported.

Still open:
- Whether an acknowledgement clears "changed" (question 1 of section 6). The self-test could not
  show it because its object was never "changed"; the three real files were still "changed" in all
  five sessions. `rra-write <ip> ack --allow-ack` (checklist step 3) answers it.
- Whether the device sends anything after an acknowledgement (needs the trace).
- Questions 8 and 9 of section 6 (device UI during writes, modification time).

**Later the same day:** `rra-write <ip> ack --allow-ack` was run. The acknowledged File objects were no longer listed as changed, which
answers question 1 of section 6: an acknowledgement clears "changed". The sync engine has relied on it since.
