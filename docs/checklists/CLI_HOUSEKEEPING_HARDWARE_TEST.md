# Housekeeping CLI — hardware checklist (Jornada 720)

Everything here passed against a fake device (`ctest`, 31/31). None of it has
been run on the Jornada. Please paste the output of anything that differs.

Run as root (`sudo`). Steps marked WRITE change the device's registry
(the `Partners` key only). No step deletes a key or value.

## 0. Build

```
cmake -S . -B build && cmake --build build -j4
ctest --test-dir build --output-on-failure      # expect 31 tests, all pass
```

## 1. Status and devices (read-only)

Start syncd as usual (`--daemon` with the udev rule, or `--scan`), dock the
Jornada, wait for "connected.".

- [ ] `syncd status` shows the session as `ready`, with the right addresses.
- [ ] `syncd devices` lists the Jornada as connected.
- [ ] `syncd device info` prints CE 3.0, StrongARM CPU, storage, memory, power.
- [ ] Udev attach and detach still work as before (unplug, replug, `syncd status` follows).
- [ ] In one-shot mode (`syncd --scan`), `syncd status` in a second terminal works too.

## 2. Partnerships as ActiveSync left them (read-only)

- [ ] `syncd partnership show --raw` — **please paste this output.** It shows
      what a real ActiveSync partnership looks like on your device, including
      any values or subkeys beyond `PId`/`PName`/`PCur` that this patch does
      not know about.
- [ ] `syncd sync types` lists File, Contact, Appointment, Task (and others).
      If it says it cannot open the key, paste that: the hive was an inference.
- [ ] `syncd sync status` shows the device's file sync folder if one is set.

## 3. Create a partnership (WRITE)

If both slots are taken by Windows PCs, stop here and decide which one to give
up; `create` will refuse rather than overwrite.

- [ ] `syncd partnership create` reports a slot and an id, exit code 0.
- [ ] `syncd partnership list` shows that slot as `(this host)` and current.
- [ ] On the Jornada, open ActiveSync: does it show the Pi's host name as a
      partner? Note exactly what it shows.
- [ ] Reconnect the device. `syncd status` should now report a non-zero
      current partner id, equal to the id from `partnership list`.
- [ ] `syncd partnership create` again says it already has one (no change).

## 4. Switch and delete (WRITE)

- [ ] `syncd partnership delete 1` (no `--yes`) only describes, exit code 2.
- [ ] If the other slot holds a partnership: `syncd partnership use N` and back.
- [ ] `syncd partnership delete N --yes` on the slot created in step 3:
      reports "emptied". If it reports a *verify mismatch* instead, paste it —
      that is the "empty string read-back" unknown, and the write itself
      probably went through (`partnership list` will tell).
- [ ] What does ActiveSync on the Jornada show now?
- [ ] `syncd partnership create` once more, to leave a working partnership.

Do NOT run `syncd partnership clean --yes` unless you want to drop the Windows
PC's partnership as well.

## 5. Stream toggles (host only)

- [ ] `syncd sync streams` shows four streams, all ON by default.
- [ ] `syncd sync disable tasks`, then `syncd sync streams` shows tasks off for the device.
- [ ] Put `[services.sync]` `contacts = false` in `/etc/syncd/syncd.conf`,
      `syncd sync enable contacts`: it must say the global setting wins.
- [ ] Phase 2 networking still starts with that config file (the two loaders
      ignore each other's sections).

## 6. Locked device in daemon mode

Set a power-on password on the Jornada, then `syncd password forget <name>`.

- [ ] Dock it with the daemon running. The log says it is waiting;
      `syncd status` shows LOCKED.
- [ ] `syncd password provide` with a wrong password: "rejected", still LOCKED.
- [ ] `syncd password provide` with the right one: accepted, session goes
      `ready`, the mount appears.
- [ ] Note how long the Jornada tolerates the wait: does the session survive a
      full minute before you provide the password? (Unknown today.)
- [ ] Undock and redock: it connects without asking (password cached).
- [ ] `syncd partnership list` works on the locked-then-unlocked device
      (this exercises the cached password and XOR key on the CLI's own RAPI session).

## 7. Housekeeping

- [ ] `syncd device forget <name>` while docked refuses; undocked without
      `--yes` only describes; with `--yes` removes the profile. Redocking
      re-creates it.
