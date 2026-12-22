# Sync engine: checks on the Pi with the Jornada

About 25 minutes. Sections 1 to 3 change nothing on the device except clearing "changed" marks (the same thing `rra-write ack` did). Sections 4 and 5 write to the device and are optional; each says exactly what it touches.

Please send back the output of every command marked **(send)**.

## 0. Build and set up

```
cmake -S . -B build && cmake --build build -j4
ctest --test-dir build --output-on-failure -R '^(sync_engine|sync_service|api|syncd_store)$'
```

- [ ] 4 tests pass. (Stop any running syncd before running the whole suite.)

Add the new section to `/etc/syncd/syncd.conf` (see `syncd.conf.example`), leaving the defaults:

```
[sync]
acknowledge = true
push = false
push_deletes = false
```

Keep `[services.sync] automatic = false` for now. Your user must be in the `syncd` group (`id` shows it).

Start syncd as usual (`sudo ./build/syncd --daemon`, or `--scan`) and connect the Jornada.

- [ ] The log has `sync: engine ready (acknowledge=on push=off push_deletes=off push_pim=off conflict=device)`.

## 1. The CLI without sudo

```
./build/syncd status
./build/syncd devices
./build/syncd partnership list
./build/syncd sync types
./build/syncd sync status          (send)
```

- [ ] All five work **without sudo** and print what the sudo versions print.
- [ ] `./build/syncd partnership delete 2 --yes` is refused with "needs the admin role" (nothing is sent to the device). To allow such commands without sudo, add `admin_group = "syncd"` under `[api]` and restart syncd.
- [ ] `sync status` ends with an `engine:` line showing acknowledge on, send off.

## 2. First synchronization (read + acknowledge)

```
./build/syncd sync now             (send)
```

Expected, with your three files and a few PIM records:

- [ ] `result: ok`.
- [ ] `files`: device lists 3, read 3, 3 new (or "unchanged" if you imported them before), acknowledged = the number that were "changed".
- [ ] `contacts`, `calendar`, `tasks`: every record read once, 0 acknowledged is normal (they were "unchanged").
- [ ] `./build/syncd-api collections` shows files, contacts, calendar, tasks for the device with the right item counts.
- [ ] `./build/syncd-api items nada tasks` lists your tasks; `./build/syncd-api get <uid>` shows a VTODO.
- [ ] Device side: nothing looks different; no dialog appeared.

Run it again:

```
./build/syncd sync now             (send)
```

- [ ] Every stream: `read 0`. Nothing is fetched twice. It should finish in a few seconds.

**UNVERIFIED, please report:** if contacts / calendar / tasks are read again on the second run, or `result` is `partial`, send the daemon log lines starting with `sync[`.

## 3. Device-side changes

On the Jornada: edit BIO.TXT in the synchronized folder, add one new contact, tick one task as done, delete one appointment you can spare (or create one first and delete that). Then:

```
./build/syncd sync now             (send)
```

- [ ] files: 1 changed, 1 updated, 1 acknowledged.
- [ ] contacts: 1 new. tasks: 1 updated. calendar: 1 removed.
- [ ] `./build/syncd-api get <uid of BIO.TXT>` shows the new text.
- [ ] A third `sync now` reads 0 again. **This is the first time a PIM object is acknowledged**; if the contact or task is read again on every run, the PIM ack does not clear "changed" and I need to know.

## 4. Automatic sync on connect

Set `[services.sync] automatic = true`, restart syncd, reconnect the Jornada.

- [ ] About 3 seconds after "connected", the log shows `sync[<device>]: run started (automatic)` and `finished ok`.
- [ ] `./build/syncd sync status` shows the last run under `engine:`.
- [ ] Unplug during a run (optional): the log shows `finished failed`, syncd keeps running, and the next connect syncs normally.

## 5. Optional: host to device (writes files on the Jornada)

Only File objects can be sent today. This creates one scratch file, changes it, and deletes it. Your own files are not touched.

Set `push = true` and `push_deletes = true` under `[sync]`, restart syncd, connect.

```
./build/syncd-api call store.put '{"device":"nada","kind":"files","media_type":"text/plain","path":"syncd-engine-test.txt","text":"hello from the Pi"}'
./build/syncd sync now             (send)
```

- [ ] files: `to the device: 1 sent (1 new ...)`. The file appears in `\My Documents\Synchronized Files` with that text.

Change it on the host (use the `uid` the first call printed):

```
./build/syncd-api call store.put '{"device":"nada","kind":"files","uid":"<uid>","media_type":"text/plain","path":"syncd-engine-test.txt","text":"second version"}'
./build/syncd sync now             (send)
```

- [ ] `1 sent (... 1 updated ...)`; the device file has the new text.

Delete it:

```
./build/syncd-api call store.delete '{"uid":"<uid>"}'
./build/syncd sync now             (send)
```

- [ ] `1 sent (... 1 deleted)`; the file is gone from the device; your three files are still there.

**UNVERIFIED, optional and only if you are curious:** a file in a new subfolder (`"path":"Test Folder/a.txt"`). I do not know whether the device creates the folder. If the run reports the device refused it, that answers the question; delete the item with `store.delete` afterwards.

Set `push` and `push_deletes` back to `false` if you prefer the engine read-only for now.

## 6. Conflict policy (optional)

With `push = true`: change BIO.TXT on the device AND put a different text for the same uid through `store.put`, then `sync now`.

- [ ] With `[store] conflict = "device"` (default): the report shows 1 conflict, the store has the device's text, nothing was sent.
- [ ] With `conflict = "host"`: 1 conflict, the device's BIO.TXT now has the host's text.
