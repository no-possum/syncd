# Public API and canonical store: checks on the Pi

About 10 minutes. Only section 4 needs the Jornada. Nothing here writes to the device.

## 0. Build

```
sudo apt install libsqlite3-dev
cmake -S . -B build && cmake --build build -j4
ctest --test-dir build --output-on-failure -R '^(syncd_store|sjson|api)$'
```

Expected: 3 tests, all pass. (Stop any running syncd first if you run the whole suite; some older suites bind the DCCM port.)

## 1. Group and daemon

```
sudo groupadd syncd
sudo usermod -aG syncd $USER
```

Log out and in again (or `newgrp syncd`), then start syncd the way you normally do, for example `sudo ./build/syncd --daemon`.

- [ ] The log has `store: /var/lib/syncd` and `api: serving JSON-RPC on /run/synce-revisited/api.sock (mode 0660)`.
- [ ] `ls -l /run/synce-revisited/api.sock` shows `srw-rw---- root syncd`.
- [ ] `sudo ls -ld /var/lib/syncd` shows `drwx------ root`.

If the log instead warns that group 'syncd' does not exist, the group was created after syncd started: restart syncd.

## 2. API without sudo

```
./build/syncd-api status
./build/syncd-api call syncd.describe
```

- [ ] `status` prints `your role: user` (no sudo).
- [ ] `sudo ./build/syncd-api status` prints `your role: admin`.
- [ ] `./build/syncd-api call store.check` is refused with `permission_denied`; with sudo it answers `"ok":true`.

## 3. Your existing capture, through the API

This brings the three files you already pulled into the canonical store.

```
sudo ./build/syncd-store-import --capture ~/rra-capture --device nada --dry-run
sudo ./build/syncd-store-import --capture ~/rra-capture --device nada
./build/syncd-api collections
./build/syncd-api items nada files
```

- [ ] The dry run lists 3 File objects with the paths `CAPT0001.BMP`, `CAPT0000.BMP`, `BIO.TXT`.
- [ ] The import prints `created` three times; running it a second time prints `unchanged` three times.
- [ ] `collections` shows `nada  files  File  3  0`.
- [ ] `items` lists the three paths, each `device` / `synced`.

Check the content came through intact, using the uid shown for BIO.TXT:

```
./build/syncd-api call store.blob.read '{"uid":"<uid of BIO.TXT>","form":"decoded"}'
```

- [ ] `"total":14`, and `echo <data value> | base64 -d` prints the text of BIO.TXT.

Please send back the `items` output. If any File object says `(raw only)`, send the dry-run output too: it means the file layout guess did not fit that object.

## 4. Events, with the Jornada

In one terminal:

```
./build/syncd-api watch
```

Then plug the Jornada in, wait for it to connect, and unplug it.

- [ ] A run of `device.state` lines appears as it connects, ending in `device.connected`.
- [ ] `./build/syncd-api devices` (another terminal, while connected) shows `nada ... CONNECTED ready at 192.168.131.129`.
- [ ] On unplug: `device.disconnected`.

Please send back the `watch` output for one connect and disconnect: the order and names of the states are what the next step builds on.

## 5. A host-side item (store only)

```
printf 'BEGIN:VCARD\r\nVERSION:3.0\r\nFN:API Test\r\nEND:VCARD\r\n' > /tmp/t.vcf
./build/syncd-api put nada contacts text/vcard /tmp/t.vcf
./build/syncd-api items nada contacts
./build/syncd-api delete <uid>
```

- [ ] `put` answers `stored <uid> at rev 1 (waiting to be sent to the device)`.
- [ ] `items` shows it as `api` / `pending` with the summary `API Test`.
- [ ] A `watch` running in another terminal printed `store.changed` for each of the two writes.

Nothing is sent to the Jornada: the RRA write path is what will pick pending items up. Deleting it again keeps the store clean for that work.

## 6. The old commands still work

- [ ] `sudo ./build/syncd status` answers as before.
- [ ] `rra-pull` and the FUSE mount behave as before.

## If something goes wrong

- `syncd is not running (nothing is listening on ...)`: the API did not start; the syncd log says why (`api:` or `store:` lines).
- `no permission to use ...`: you are not in the `syncd` group in this login session (`id` shows your groups).
- To turn the API off entirely: `[api] enabled = false` in `/etc/syncd/syncd.conf`. Everything else in syncd is unaffected.
- To start the store over: stop syncd, `sudo rm -r /var/lib/syncd` (it holds only copies; the Jornada and `~/rra-capture` are untouched).
