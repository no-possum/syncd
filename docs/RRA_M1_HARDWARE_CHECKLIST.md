# RRA milestone 1: hardware validation checklist (Jornada 720)

Stage 4 of the RRA brief. Everything in `rra/` is built from the historical librra source and
tested against a scripted fake device. **None of it has talked to a real device yet.** This run is
what turns "the historical host did this" into "the Jornada does this".

`rra-pull` is read-only: it sends three RRA commands (type discovery, subscription, object request)
and nothing else, never writes to the data channel, and makes one RAPI call that changes anything
at all on the device: `CeStartReplication`, which starts the device's own sync session.

Record results in the table at the end. For every item note **observed** (you saw it in the
report or trace) separately from anything you are inferring.

## 0. Before you start

1. Build on the Pi: `cmake -S . -B build && cmake --build build -j4`, then
   `ctest --test-dir build --output-on-failure`. Expect 36 tests, all passing
   (run without `-j`: two older suites share the DCCM port).
2. Connect the Jornada as usual (`syncd --tty ...`) so PPP, DCCM and RAPI are up.
   Host should be `192.168.131.1`, device `192.168.131.129`.
3. Make sure nothing else on the Pi is listening on TCP 5678: `ss -ltn | grep 5678` prints nothing.
4. If PPP-NAT sharing is on, check the host firewall lets the **device reach the host** on
   TCP 5678 (input from `ppp0`). RAPI works in the other direction, so it does not prove this.
5. On the Jornada, create two or three small files in `\My Documents\Synchronized Files`
   (create the folder if it is missing). The ROM's File provider (`cefobj.dll`) syncs that
   folder; with it empty or absent the File store is expected to report nothing. Note the
   exact names and sizes: you will compare them with what is captured.
6. Take the "before" registry snapshot (read-only):
   `rapi-reg 192.168.131.129 dump HKLM 'Software\Microsoft\Windows CE Services' --depth 6 > ce-services-before.txt`

## 1. Inventory only (safest first contact)

```
rra-pull 192.168.131.129 --inventory-only --trace rra-trace-1.txt --list
```

Watch the Jornada's screen while it runs and write down anything it shows (ActiveSync window,
"Connecting to Desktop", partnership prompts, errors).

| What to look for | Where | Tells us |
|---|---|---|
| `CeStartReplication called, result 0x00000000` | report | activation works; `0x80004005` means repllog.exe is not running (retry once with `--launch-repllog`, and say so in the notes) |
| command and data channel both accepted, from `192.168.131.129` | Connection | the device dials host:5678 twice (assumption 1) |
| "time to both connections" | Connection | how long repllog takes to connect back |
| any `REJECTED ... connection(s)` line | Connection | something other than the device hit the port |
| the type table: names, ids, counts | Datastore types | 0x6F/0x7C1 is answered and records are 384 bytes (assumptions 2, 3). Copy the whole table. Is there a `File` row? |
| "unexplained byte(s) after the last type record" | Datastore types | record layout differs from librra's |
| subscription reply size and words | Subscription | assumption 4 |
| `partners:` line | Notifications | whether a partnership notification arrives and what it says |
| per-type id messages (`0x04000000` / `0x06000000` counts) | Notifications | assumption 5 |
| `reported ids MATCH / DO NOT MATCH the advertised object count` | Stream "File" | the open question from the brief: is the initial inventory complete? |
| "negotiation request(s) (0x65), NOT answered" | Notifications | the device asked for a reply we refuse to send |
| exit status | shell | 0 = clean; 3 = completed with something incomplete; 1 = failed (the report says at which stage) |

If the stream result is `device sent no id list for this datastore`, **stop here** and send the
trace: that is the documented limitation case, not an empty folder. Try once more with
`--idle 10` first, in case the device is just slow.

Does the number of ids equal the number of files (plus folders?) you put in Synchronized Files?
Write down both numbers.

## 2. Full read of the File store

```
rra-pull 192.168.131.129 --store ./rra-capture --trace rra-trace-2.txt --list --describe
```

| What to look for | Where | Tells us |
|---|---|---|
| requested = retrieved = persisted, 0 missing, 0 device errors | Stream "File" | assumption 6 |
| `STOP markers: 1` and the STOP header's type/flags | Stream "File" | STOP handling; whether those two fields carry anything |
| chunk line: total, over 0x1000, pad-bit mismatches, chunk flags | Stream "File" | the device's real chunk framing (unknown today) |
| `data channel: ... 0 bytes sent`, `refused by the read-only gate: 0` | Wire totals | read-only held |
| each object `verified` with length and sha256 | Capture store | persistence |
| the `TENTATIVE decode` lines | Capture store | whether the inferred File layout (4-byte type, UTF-16 path, content) fits |

Then check the payloads by hand. For each file you created:

```
ls -l rra-capture/*/File/
xxd rra-capture/*/File/<id>-*.bin | head
```

- Does the object start with 4 bytes, then the file name in UTF-16, then a zero word, then the
  file's own bytes? Is the content size = object size - header?
- Is there an object for the folder itself, or for subfolders? What do its first 4 bytes look like?
- Do the `.MDB .CDB .TMP .LNK` exclusions hold (optional: add a `.tmp` file and re-run step 1)?

## 3. Did the device change?

1. `rapi-reg 192.168.131.129 dump HKLM 'Software\Microsoft\Windows CE Services' --depth 6 > ce-services-after.txt`
   then `diff ce-services-before.txt ce-services-after.txt`. Paste any difference.
2. On the Jornada: are the files in Synchronized Files unchanged (names, sizes, dates)?
3. Run step 1 again. Are the same ids reported, with the same unchanged/changed split? If objects
   that were "changed" now show as "unchanged", something acknowledged them (it should not be us).
4. Does the Jornada show a new or altered partnership (ActiveSync > Tools > Options or the
   Communication control panel)?
5. After `rra-pull` exits, is the ActiveSync status on the device left in an error state, and do
   RAPI tools (`rapi-sys <ip> info`) and the FUSE mount still work without reconnecting?
   (Assumption 7: closing both sockets is a clean end.)

## 4. Optional probes (all read-only)

- `rra-pull <ip> --inventory-only --stream Contact --stream Appointment --stream Task --list`
  to see whether PIM types list ids the same way. Do not treat their payloads as understood.
- `rra-pull <ip> --max-objects 1 --batch 1` to confirm single-object requests behave the same.
- A larger file (over 4 KB, then over 64 KB) in Synchronized Files, to see multi-chunk framing
  and chunk sizes.
- Modify one file on the device and re-run step 1: does it move from unchanged to changed, and
  through which notification code?

## 5. What to send back

- `rra-trace-1.txt`, `rra-trace-2.txt` (hex of every protocol unit; these become the first real
  fixtures for the tests)
- the saved reports under `rra-capture/<device>/_reports/`
- the capture directory itself if the files are not private (or just the `.meta` files and the
  first 64 bytes of each `.bin`)
- the registry diff, and notes on what the device displayed

## Results

| # | Item | Result (observed) | Notes / inferred |
|---|---|---|---|
| 1 | CeStartReplication result | | |
| 2 | Both channels accepted from the device address | | |
| 3 | Type table (paste) | | |
| 4 | `File` present, runtime id | | |
| 5 | Subscription reply size / words | | |
| 6 | Partners notification | | |
| 7 | Id notification codes seen for File | | |
| 8 | Ids reported vs advertised count vs files on device | | |
| 9 | Objects retrieved / persisted | | |
| 10 | STOP marker and chunk framing line | | |
| 11 | File payload layout fits the tentative decode? | | |
| 12 | Registry diff before/after | | |
| 13 | Second run: same ids, same states? | | |
| 14 | Device UI during and after | | |
| 15 | Any deviation from the librra reference | | |
