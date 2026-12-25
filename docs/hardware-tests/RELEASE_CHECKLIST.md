# Release verification checklist

Run on the machine and device you release for, from the release archive and not from a working copy. Tick what passed, write
down what did not. A step marked **release** should pass before publishing. The others fill gaps in
[HARDWARE_MATRIX.md](HARDWARE_MATRIX.md): if they are skipped, [../KNOWN_LIMITATIONS.md](../KNOWN_LIMITATIONS.md) must keep saying so.

Version: ________  Device: ________________  Host: ________________  Date: ________

## Results so far for 1.0.0

Jornada 720 and Raspberry Pi 5, 2026-12-24, from the output of the [first](logs/2026-12-24-first-1.0-run.txt) and [second](logs/2026-12-24-second-1.0-run.txt) run and the [later tests](logs/2026-12-24-release-tests.txt). The boxes below stay empty for the final run from the
release archive.

| Step | Result |
|---|---|
| 1, versions | `syncd --version` says 1.0.0. `syncd-api --version` not shown |
| 1, a clean log | the last 40 lines are clean, from docking to a finished sync. **Open**: the lines from the start of the service |
| 2, docking | `ready`, folder mounted, a file read through it matches, several redocks, `syncd rapi version`. **Open**: `syncd rapi files ls` with `sudo` |
| 2, API sections 1 to 3 | passed, including a 460 KiB file and a cancel. **Open**: progress, `device.info` during a synchronisation, pulling the device mid-read (simulated only) |
| 2, API sections 4 and 5 | section 5 passed, including `not_found` for a deleted key. Section 4 open |
| 2, `syncd device info` | works. The values still have to be compared with the control panel |
| 3, a second run reads nothing new | passed |
| 3, edits made on the device are picked up | **Open** on 1.0.0 |
| 3, `syncd-store check` and `backup` | passed |
| 4, a delete sent to the device | one appointment, confirmed by the device. Look on the device, and see that the next run lists one fewer |
| 4, self-tests and items from a CalDAV client | all three self-tests passed; an edit from Thunderbird was sent |
| 7, partnerships | `show --raw` passed; `delete` passed on the slot in use. `create` and `use` open, and so is a synchronisation without a partnership |
| 1, build, tests and service from the release archive | **Open** |
| everything else | open |

## 1. Build and install (no device)

- [ ] **release** `cmake -S . -B build && cmake --build build` finishes, with the build type unset.
- [ ] **release** `ctest --test-dir build --output-on-failure`, with no `syncd` running and without `sudo`: all pass.
- [ ] `sudo cmake --install build` on a machine that never had Syncd, following [../INSTALL.md](../INSTALL.md) word for word.
- [ ] **release** `syncd --version` and `syncd-api --version` print the release version.
- [ ] **release** `sudo systemctl start syncd`, then `sudo bash systemd/syncd-service-check.sh`: no failure.
- [ ] **release** `journalctl -u syncd -b` has no `configuration error` and no `not started`.
- [ ] A reboot starts the service.
- [ ] Install over the previous version: `/etc/syncd/syncd.conf` is unchanged, and `systemctl cat syncd` shows the new unit.

## 2. Connection

- [ ] **release** Dock: the session reaches `ready`, and `syncd status` shows it.
- [ ] **release** The device's files are visible in the mounted folder; one file copies out intact.
- [ ] **release** Undock and dock again, three times: `ready` each time, no `pppd` left over after undocking.
- [ ] **release** `syncd rapi version` and `syncd rapi files ls '\*.*'` answer, with and without `sudo`.
- [ ] **release** Sections 1 to 3 of [API_DEVICE_HARDWARE_TEST.md](API_DEVICE_HARDWARE_TEST.md): the API reads the device, and an operation can be
  cancelled. *(never run before 1.0)*
- [ ] Sections 4 and 5 of the same page: reconnecting, and writing scratch items. *(never run before 1.0)*
- [ ] `syncd device info` shows version, storage, memory and power that match the device's own control panel.
- [ ] Set a password on the device, dock: `syncd status` says `LOCKED`; `syncd password provide` unlocks it; the next docking needs no
  prompt; `syncd password forget` makes it ask again.
- [ ] Pull the cable during a session: the session closes and the next docking works.
- [ ] `sudo kill -9` the daemon with a device docked: after the restart the device reconnects, and one `table ip syncd` exists at most.

## 3. Synchronisation (push off)

- [ ] **release** `syncd sync now`: every stream reports as many read as listed, no errors.
- [ ] **release** A second run reads nothing new.
- [ ] **release** Edit one contact, appointment, task and file on the device: the next run reports each as updated, and
  `syncd-api get` shows the edit.
- [ ] Delete one item on the device: it shows as `DELETED` in `syncd-api items`.
- [ ] A recurring and an all-day appointment made on the device: compare what `syncd-api get` shows with the device's calendar.
- [ ] **release** `sudo syncd-store check`: the store is sound. `syncd-store backup` to a new folder, then `check --store` on it.

## 4. Writing to the device

Use scratch items. The self-test needs the diagnostic tools (`sudo cmake --install build --component diagnostics`). Turn on `push` and `push_pim`, restart.

- [ ] **release** `rra-write <ip> pim-selftest` for `Contact`, `Appointment` and `Task`: PASS.
- [ ] **release** Create an event and a task from a CalDAV client: after `syncd sync now` they are on the device with the right time.
- [ ] Change that event's title and time in the client: the device follows. *(never run before 1.0)*
- [ ] Create a contact from a CardDAV client: it appears on the device. *(never run before 1.0)*
- [ ] With `push_deletes` on, delete one scratch item in the client: it is gone from the device, and nothing else is.
- [ ] Change the same item on both sides: the `[store] conflict` policy is followed.

## 5. Real applications

- [ ] Thunderbird: calendar, tasks and address book appear; one edit travels each way.
- [ ] DAVx5 on Android: the same.

## 6. Networking

- [ ] With sharing on, the device opens a web page by name.
- [ ] After undocking, `sudo nft list table ip syncd` says there is no such table, and `sudo iptables -S | grep syncd:` prints nothing.
- [ ] The same on a host without Docker.

## 7. Partnerships (changes the device's registry)

- [ ] **release** `syncd partnership show --raw`: slot 1 and slot 2 match what the raw part shows.
- [ ] `create`, `show`, `use`, `delete --yes` in the free slot; the other slot is unchanged.

## 8. Record

- [ ] Update [HARDWARE_MATRIX.md](HARDWARE_MATRIX.md), [../KNOWN_LIMITATIONS.md](../KNOWN_LIMITATIONS.md) and
  [../SYNCE_COMPATIBILITY.md](../SYNCE_COMPATIBILITY.md).
- [ ] Go through [../developer/DOCUMENTATION_CHECKLIST.md](../developer/DOCUMENTATION_CHECKLIST.md).
