# RRA write path: hardware checklist (Jornada 720)

Everything here is tested only against a fake device whose answers are what librra expects.
**No write has ever been sent to the Jornada by this code.** Do the steps in order; each one is
smaller in risk than the next. Stop and send the output if anything in the "stop" column happens.

What can change on the device:

| Command | Changes |
|---|---|
| `rra-write ... ack` | the device's "changed" bookkeeping for the acknowledged objects. File contents are not touched. |
| `rra-write ... selftest` | creates, rewrites and deletes one file, `syncd-selftest-<random>.txt`, in `\My Documents\Synchronized Files`. |
| `rra-write ... delete` | deletes the one object whose id you pass. |

Without the matching `--allow-*` switch each command exits before connecting.

## 0. Before you start

1. Build: `cmake -S . -B build && cmake --build build -j4`, then
   `ctest --test-dir build --output-on-failure`. Expect **47** tests, all passing. With `syncd`
   running, the three suites that bind the DCCM port fail; that is the known port clash, not this patch.
2. Jornada connected as usual; host `192.168.131.1`, device `192.168.131.129`.
3. You already have a verified copy of the three files in `~/rra-capture`. If the folder has changed
   since, refresh it: `rra-pull 192.168.131.129 --store ./rra-capture`.
4. Baseline inventory, saved:
   `rra-pull 192.168.131.129 --inventory-only --list | tee before.txt`
5. If the device has a password, add `-W` to every command below.

## 1. Guard check (sends nothing)

```
rra-write 192.168.131.129 selftest
rra-write 192.168.131.129 ack
```
Expected: each prints that it needs its `--allow-*` switch and exits with status 2 immediately.

## 2. Self-test on a scratch file

```
rra-write 192.168.131.129 selftest --allow-write --allow-delete --trace rra-write-selftest.txt --list | tee selftest.out
```
About 30 seconds, five `session N:` lines. Watch the Jornada's screen and note anything it shows.

| Line in the output | Expected | If not |
|---|---|---|
| `session 1 ... channels connected` | yes | not connected: same causes as for `rra-pull` |
| `[PASS] create scratch object` | device assigned an id | **stop.** `device error 0x...` = the Jornada refused the write; a timeout = it never answered. Send the output and trace. |
| `[info] create: device answers` | flags 2, reply 48 bytes is what librra expects | any other values are fine, just report them |
| `[PASS] scratch object listed` + `read back after create` | identical | **stop** if it fails; the test still tries to delete its file |
| `[PASS] pre-existing objects ...` (three times) | all 3 still listed | **stop** and tell me at once |
| `does the acknowledgement clear "changed"` | PASS "YES", or info "FINDING: NO", or info "INCONCLUSIVE" | all three are valid answers; this is one of the open questions |
| `[PASS] update scratch object` | same id back, 2 chunks | failure here with create passing points at multi-chunk writes |
| `[PASS] read back after update` | identical | |
| `[PASS] delete scratch object` | flags `0x80000001` is what librra expects | |
| `[PASS] scratch object removed` | no longer listed | see below |
| last line | `RESULT: PASS` | |

If it prints **ATTENTION: the scratch object may still be on the device**, it also prints the id and
the command to remove it (`rra-write 192.168.131.129 delete --allow-delete --stream File --id 0x...`).
You can equally delete `syncd-selftest-*.txt` on the Jornada by hand.

Afterwards, on the Jornada: `\My Documents\Synchronized Files` holds the same three files as
before and no `syncd-selftest-*.txt`; open BIO.TXT to see that it is intact.

## 3. Does an acknowledgement clear "changed" on the real files?

Only if step 2 passed. This changes the sync bookkeeping of your three files, not the files.
ActiveSync does the same after every sync. To make a file "changed" again later, edit it on the device.

```
rra-write 192.168.131.129 ack --allow-ack --trace rra-write-ack.txt --list | tee ack.out
```
Expected output ends with one of:
- `RESULT: CLEARED` : question answered, acknowledgements work.
- `RESULT: NOT CLEARED` : run the variant that reads each file first (this downloads the two
  460 KiB bitmaps, so it takes longer):
  `rra-write 192.168.131.129 ack --allow-ack --fetch-first --trace rra-write-ack2.txt --list | tee ack2.out`
- `nothing was acknowledged` : the device no longer reports anything as changed.

## 4. After

1. `rra-pull 192.168.131.129 --inventory-only --list | tee after.txt` and compare with `before.txt`:
   same three object ids. If step 3 said CLEARED they should now read `unchanged`.
2. Change-detection check (only if CLEARED): edit BIO.TXT on the Jornada, save, run the same
   `rra-pull` inventory again. Expected: BIO.TXT's id is `changed`, the two bitmaps `unchanged`.
   Note whether BIO.TXT kept its id.

## 5. What to send back

`selftest.out`, `ack.out` (and `ack2.out`), `before.txt`, `after.txt`, and the trace files
`rra-write-selftest.txt` / `rra-write-ack*.txt`. The traces contain protocol headers, object ids and
sizes only; file contents are never written to a trace.

| Step | Result | Notes (what the Jornada showed, anything odd) |
|---|---|---|
| 1 guard check | | |
| 2 self-test RESULT | | |
| 2 acknowledgement line | YES / NO / INCONCLUSIVE | |
| 3 ack RESULT | | |
| 3 with --fetch-first | | |
| 4 inventory matches | | |
| 4 edit shows as changed | | |
