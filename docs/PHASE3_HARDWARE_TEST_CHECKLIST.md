# Phase 3 hardware test checklist — unified device-session lifecycle

Goal (the guide's acceptance line): **the existing USB connection enters the unified
device-session lifecycle without changing RAPI behaviour.** Everything that worked after
Phase 2 (USB PPP, password, RAPI, the mount, PPP-NAT) must still work; the visible
differences are extra `session state:` log lines, one extra `transport:` line, and five
new lines in each device profile file.

Nothing in this patch has run on the Pi or against the Jornada. It was built, unit-tested
and run end to end in a cloud container against a fake pppd and a fake device.

Work top to bottom. Stop at the first failure and send back the full syncd output.
Fixture assumed: Pi `m013` (Trixie arm64), Jornada 720 on `/dev/ttyUSB0`.

---

## 0. Build and tests

    cd synce-revisited && mkdir -p build && cd build
    cmake .. && make -j4
    ctest --output-on-failure          # with no syncd running: three suites bind port 5679

- [ ] Build finishes; no warnings from `syncd/device_session.c`,
      `connectivity/manager/connectivity_manager.c` or `syncd/main.c` other than the
      long-standing `_DEFAULT_SOURCE redefined` noise.
- [ ] `ctest`: 29 of 29 pass. New suites: `connectivity_manager` (instant) and
      `device_session` (about 13 s). `ppp_link` taking ~30 s is old behaviour.

First run of these on aarch64: a failure here is a build/port problem, not a Jornada one.

## 1. One-shot USB regression (the acceptance test)

    sudo ./syncd --tty /dev/ttyUSB0

Expect, in this order:

- [ ] `[/dev/ttyUSB0] session state: candidate`
- [ ] pppd line unchanged: `spawning pppd: ... /dev/ttyUSB0 115200 192.168.131.1:192.168.131.129 ms-dns 192.168.131.1 linkname synce-revisited call synce-revisited`
- [ ] `pppd running (pid N), local=192.168.131.1 remote=192.168.131.129 — waiting for IPCP to actually complete...`
- [ ] `IPCP confirmed up.` then `session state: link-ready`
- [ ] `waiting for the device to connect back (up to 60s)...` then `session state: dccm-wait`
- [ ] `Device identified:` block as before, plus the new last line
      `transport:        usb-serial via usb-serial, interface ppp0, tty /dev/ttyUSB0`
- [ ] `connected.`, `session state: authenticated`
- [ ] `network (ppp0): forwarding=off masquerade=off dns=off bridge=none`
- [ ] `RAPI available: CE 3.0 build ...` (same as before)
- [ ] `mounted read-write at /run/media/<you>/synce-{...}` and the files are browsable
- [ ] `session state: ready`
- [ ] While connected, from a second terminal: `rapi-get-version 192.168.131.129` and one
      `rapi-cedb 192.168.131.129 ls` behave as before (RAPI behaviour unchanged).
- [ ] Ctrl-C: `shutting down...`, `session state: closing`, `closed`; `pgrep pppd` prints
      nothing; the mount is gone.

Also once with `--scan` instead of `--tty /dev/ttyUSB0`:

- [ ] Same result.

## 2. Registry transport metadata

    sudo cat ~/.synce-revisited/devices/*.profile      # or the --profile-dir you use

- [ ] The file now has `last_transport=usb-serial`, `last_provider=usb-serial`,
      `last_interface=ppp0`, `last_adapter=/dev/ttyUSB0`, `last_tty=/dev/ttyUSB0`.
- [ ] `transport_hint=/dev/ttyUSB0` is unchanged, and `cached_password=` still holds what
      it held before this patch (the upgrade of an existing profile must not lose it).

## 3. Password (only if the Jornada has a power-on password set)

- [ ] Cached password present: connects with no prompt, as before.
- [ ] Remove the `cached_password` value from the profile file, reconnect in one-shot
      mode: prompt appears; a wrong password gives `incorrect password, try again (2
      attempt(s) left).`; the right one connects and is written back to the profile.
- [ ] Same device in `--daemon` mode with no cached password: warning `requires a password
      — no interactive prompt in daemon mode yet, disconnecting` (unchanged behaviour).

The terminal prompt was moved (main.c `prompt_for_password()`), and could not be run in
the cloud container (no terminal). This part is the only test it gets.

## 4. Daemon mode through udev

    sudo ./syncd --daemon

- [ ] Plug in: `control socket: ATTACH /dev/ttyUSB0 (...) -> session slot 0`, then the same
      sequence as part 1.
- [ ] Profile now shows `last_adapter=` with the udev DEVPATH (`/devices/...`).
- [ ] Unplug: session ends, `session state: closed`, pppd gone, mount gone.
- [ ] Replug within a few seconds: either a fresh ATTACH, or `ATTACH ... while its previous
      session is still stopping — queued for restart` followed by a normal reconnect.
- [ ] Three plug/unplug cycles in a row all reconnect, and `ip -4 addr` always shows
      192.168.131.1 on the new ppp interface (the address lease is released and re-taken).
- [ ] `sudo kill -TERM <syncd pid>` while connected: clean shutdown, nothing left behind.

## 5. Adapter-level duplicate refusal

With the daemon running and the Jornada connected, send a second ATTACH for the same tty
under a made-up device path:

    sudo python3 -c "import socket; s=socket.socket(socket.AF_UNIX); s.connect('/run/synce-revisited/control.sock'); s.sendall(b'ATTACH /devices/fake/second /dev/ttyUSB0\n')"

- [ ] syncd logs `connectivity: /dev/ttyUSB0 already has a live link; not opening a second one`
      and `could not start a connection: adapter already has a live link`.
- [ ] The real session is unaffected: the mount still works and no second pppd started.

The device-level rule (the same Jornada arriving over a second transport is refused and
the first session kept) cannot be reproduced with one cable and no IrDA. It is covered
only by the simulated tests. If you have a second USB sync cable/cradle, plugging the same
Jornada into it while the first session is alive should log `already has an active
session on usb-serial:/dev/ttyUSB0 — keeping that one`.

## 6. PPP-NAT still works

    sudo ./syncd --tty /dev/ttyUSB0 --net-share

- [ ] `network (ppp0): forwarding=on(<upstream>) masquerade=on dns=on(:5353 via ...) bridge=...`
      identical to what Phase 2 printed on this Pi.
- [ ] `sudo nft list table ip syncd` shows the rules, still tagged `syncd:ttyUSB0`.
- [ ] Browsing and DNS from the Jornada work.
- [ ] Ctrl-C: the table is gone, `sudo iptables -S | grep -c syncd:` prints `0`, and
      `ip_forward` is back to what it was.

In simulation the nftables/iptables state of the old and new binaries was byte-identical
during and after a session; this confirms it on the real host.

## 7. Known behaviour to be aware of (not a failure)

- If you unplug or stop the daemon during the "waiting for the device to connect back"
  phase, nothing happens until that wait ends (up to 60 s). This was already so before
  this patch.
- With two devices attached at the same moment, the second one's pppd now starts only
  after the first one has been identified.

## What to send back

- Pass/fail per part, and for any failure the complete syncd output from start to exit.
- One profile file after part 4 (blank out `cached_password`).
