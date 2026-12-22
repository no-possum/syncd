# SynCE Revisited

A from-scratch rewrite of the SynCE RAPI/DCCM protocol stack for modern
Linux, targeting legacy (pre-WM5, CE3/HPC2000-class) Windows CE devices —
concretely, an HP Jornada 728 — connected via a USB-serial cradle (the
Linux `ipaq` driver) or a direct serial cable. RNDIS/RAPI2 (WM5+) devices
are explicitly out of scope for now.

This is not a 1:1 port. Each module is either confirmed directly against
the original SynCE source (cited inline, "Tier 1") or reconstructed from
reverse-engineering notes where no working reference existed ("Tier 2",
flagged as such and pending hardware confirmation). Deliberate deviations
from the original are documented at the point they occur, not silently
introduced.

## Status

Proven against real hardware (HP Jornada, CE 3.0 — the code comments cite a
Jornada 720; the original project notes name a 728, so check which unit a
given result came from before relying on it): transport (hotplug scan, PPP,
DCCM control, identity), the RAPI session, the whole file-ops family
(read and write, confirmed 2026-10-07), the read-write FUSE mount, and
CeGetVersionEx. CeRapiInvoke (buffered + stream) passed its hardware
regression (2026-10-03) and is treated as proven.

CEDB read path (`rapi/ops/cedb_ops`, `rapi-cedb`): enumeration, metadata and
record reading confirmed on hardware (2026-10-11, all 23 databases on the
device, counts consistent); seek, FindFirst/Next, partial-field requests and
by-name open still untested — see `docs/CEDB_WIRE_NOTES.md` for the ledger and
the validation ladder. CEDB write family (CeCreateDatabase, CeDeleteDatabase,
CeWriteRecordProps, CeDeleteRecord; `rapi-cedb selftest`): built from the
original librapi2 source and mock-tested, NOT yet hardware-confirmed — see
`docs/CEDB_WRITE_WIRE_NOTES.md`. Not built yet: registry, device/system
management ops, the on-device helper. Credential handling (cached-password lifecycle, credential handoff to
the FUSE child, no secrets on argv) and wire-layer hardening (frame-size cap,
bounds-checked reads) were tightened in the WP1/WP2 pass — those changes have
unit tests but have **not** yet been run against a password-protected device.

## Building

A `CMakeLists.txt` is provided but has not been verified end-to-end (no
`cmake` binary was available in the container this was developed in — all
compiling and testing so far used direct `gcc` invocations per-module).
Try:

```
mkdir build && cd build
cmake .. && make && ctest --output-on-failure
```

If that doesn't work cleanly, each module's test suite is also just a
handful of `.c` files that compile directly, e.g.:

```
gcc -std=c11 -Wall -Wextra -g -o test_rapi_buffer \
  rapi/tests/test_rapi_buffer.c rapi/wire/rapi_buffer.c \
  support/wstr.c support/log.c support/ioutil.c
./test_rapi_buffer
```

You will need `pppd` installed and enough privilege to run it (either
root, or the relevant Linux capabilities) for anything involving
`transport/ppp` or `syncd`.

## Running against real hardware

```
./syncd --tty /dev/ttyUSB0
# or, to find the tty automatically via the ipaq driver:
./syncd --scan
```

`syncd/main.c` is deliberately minimal — see its own doc comment. It is a
test harness for the whole pipeline, not the eventual production daemon
(no persistent background service, no D-Bus, no multi-device support yet).

## Internet sharing (optional, off by default)

```
sudo ./syncd --tty /dev/ttyUSB0 --net-share
```

gives the connected device forwarding, NAT and DNS through the host, using
firewall state that Syncd owns and removes again. Without the flag (or the
`[network.forwarding]` settings in `/etc/syncd/syncd.conf`) a device only
syncs. See `docs/NETWORK_MANAGER.md`; hardware validation is tracked in
`docs/PHASE2_HARDWARE_TEST_CHECKLIST.md`.

## Housekeeping commands (`syncd <command>`)

The host-side chores ActiveSync used to do are subcommands of the same binary:
`syncd status`, `syncd devices`, `syncd device info`, `syncd password provide`,
`syncd partnership list|create|use|delete|clean|prune`,
`syncd sync status|streams|types|enable|disable`. Run `syncd help` for the list
and see `docs/CLI_HOUSEKEEPING.md`. They talk to the running syncd over the
control socket and open their own RAPI session to the device. Partnership
writes and the daemon-mode password wait are mock-tested only: run
`docs/CLI_HOUSEKEEPING_HARDWARE_TEST.md` on the Jornada before relying on them.

## Synchronization (the sync engine)

syncd now synchronizes a connected device itself: RRA into the canonical store, acknowledge only after
the store has committed, then the store's pending host changes back to the device.

```
syncd sync now [DEVICE] [--full]     # synchronize and show the result (no sudo: group "syncd")
syncd sync status                    # streams, write policy, last run
```

Automatic on connect when `[services.sync] automatic = true`. What a run may change on the device is the
`[sync]` section of syncd.conf (`acknowledge` on, `push` and `push_deletes` off by default). Files go both
ways; contacts, calendar and tasks are read and decoded, their write direction waits for the PIM encoders.
**Not yet run on hardware as an engine.** See `docs/SYNC_ENGINE.md` and
`docs/checklists/SYNC_ENGINE_HARDWARE_TEST.md`. API: `sync.run`, `sync.status`, events `sync.started`,
`sync.progress`, `sync.finished` (`docs/SYNCD_API.md`).

The housekeeping commands also work without sudo now: an ordinary user's `syncd <command>` goes to the
running daemon through the API (method `cli.run`); commands that change something need the API's admin
role (`[api] admin_group`).

## RRA (replication), read-only milestone

```
rra-pull 192.168.131.129 --inventory-only --list     # what does the device report?
rra-pull 192.168.131.129 --store ./rra-capture       # read the File datastore, raw
```

### PIM objects (Contact, Appointment, Task): read and decode, unverified

```
rra-pull 192.168.131.129 --stream Contact --stream Appointment --stream Task \
    --store ./rra-capture --canon ./syncd-canon --describe     # capture raw, decode, store
rra-pim-decode --store ./rra-capture --dump --print           # decode again, offline
```

`pim/` decodes the captured records natively into vCard 3.0 and iCalendar 2.0 (VEVENT with
recurrence, VTODO); `canon/` is a provisional stand-in for the canonical store. Built from librra's
converters and **not yet compared with a real device record**: see `docs/RRA_PIM_READ.md` and
`docs/checklists/RRA_PIM_HARDWARE_CHECKLIST.md`.

`rra/` is Syncd's native Remote Replication Agent implementation: the listener the device dials
back to on TCP 5678, command and data channel framing, datastore discovery, subscription,
notifications, and one complete READ-ONLY transaction that stores each object raw (payload,
metadata, SHA-256). It cannot acknowledge, write or delete: the library only sends three read
commands. Built from the historical librra source and tested against a scripted fake device; it has
**not** been run against hardware yet. See `docs/RRA_M1_DESIGN.md` (what is verified, inferred and
unknown) and `docs/RRA_M1_HARDWARE_CHECKLIST.md`.


### PIM writes (encode, unverified on hardware)

`pim_encode()` turns an edited vCard / VEVENT / VTODO back into a device record, changing only the
fields that were edited and carrying everything else over byte for byte. Recurrence is not written
yet. **No PIM record written this way has been sent to a device**; the scratch-record self-test is
how that gets checked:

```
rra-write 192.168.131.129 pim-selftest --allow-write --allow-delete --stream Task   # then Contact, Appointment
```

See `docs/PIM_WRITE.md` and `docs/checklists/PIM_WRITE_HARDWARE_CHECKLIST.md`.

## RRA write path (acknowledge, put, delete)

```
rra-write 192.168.131.129 selftest --allow-write --allow-delete   # scratch-file self-test
rra-write 192.168.131.129 ack --allow-ack                         # acknowledge changed File objects, re-check
```

The device-mutating RRA operations from librra, behind a per-session write policy that defaults to
everything off; `rra-pull` and all read code stay read-only. Coded and tested against a fake device,
**not yet run against hardware**. See `docs/RRA_WRITE_DESIGN.md` and
`docs/checklists/RRA_WRITE_HARDWARE_CHECKLIST.md`.

## Module map (build order)

| Module | Role | Confidence |
|---|---|---|
| `support/` | byte order, UTF-16LE conversion, logging, blocking I/O helpers | — |
| `rapi/wire/` | RAPI1 wire framing + marshaling (`rapi_buffer.c`) | Tier 1 (`rapi_buffer.c`, `connection.c`) |
| `transport/control/` | port-5679 DCCM control connection state machine | Tier 2 (RE notes) + Tier 1 corrections (see below) |
| `transport/auth/` | shared password XOR codec (control conn + RAPI session) | Tier 1 (`password.c`) |
| `rapi/session/` | port-990 RAPI session open + begin/call pattern | Tier 1 (`connection.c`, `rapi_context.c`) |
| `transport/ppp/` | brings up `pppd` over the tty; the `CLIENT`/`CLIENTSERVER` connect handshake | Tier 1 (`synceconnector.py.in`, `synce-serial-chat.c`) |
| `identity/` | device profile store, generic (non-hardcoded) hotplug candidate scanning, and the orchestrator tying ppp+control+registry together | mixed — registry/scan are new design, orchestrator is Tier 1 for sequencing |
| `connectivity/` | transport-neutral link layer: connection descriptor, providers, generic PPP session (Phase 1) | hardware-proven path preserved |
| `connectivity/network/` | address allocator, owned firewall state, DNS forwarder, network manager (Phase 2) | new; unit-tested + netns-simulated, hardware run pending |
| `connectivity/manager/` | provider registry + connectivity manager: provider selection, address lease, link up/down, network registration, duplicate-device claims (Phase 3) | new; unit-tested + simulated end to end, hardware run pending |
| `rra/` | native RRA: listener, wire framing + read-only gate, discovery, notifications, read transaction, raw capture store | Tier 1 for the host's own bytes (`rrac.c`, `syncmgr.c`); device behaviour on CE 3.0 unconfirmed |
| `sync/` | orchestration glue; `rra_pull` is the only place RAPI and RRA meet; `pim_ingest` is where raw capture, PIM decoders and canonical store meet | new |
| `pim/` | native decoders: Contact -> vCard 3.0, Appointment -> VEVENT, Task -> VTODO, recurrence, device time zone | Tier 2: layout and ids from librra's converters; nothing confirmed on CE 3.0 |
| `canon/` | provisional canonical-store stand-in (flat files), to be replaced by the designed store | new |
| `syncd/` | `main.c`: supervisor (configuration, control socket, session slots, shutdown). `device_session.c`: the unified per-device lifecycle (Phase 3), the former `run_device_session()` | lifecycle logic hardware-proven before the move; the moved form is simulated only, hardware run pending |

## Device-session lifecycle (Phase 3)

Every device, whatever it is connected through, now goes through one sequence:
candidate -> provider selection -> link -> DCCM -> identity -> authentication ->
session (network services, RAPI probe, FUSE mount, keepalive). `syncd/main.c` no
longer calls pppd or the address allocator itself; it hands a candidate to
`device_session_run()`, which drives the link through the connectivity manager.
A device that is already connected is not given a second session, and the
registry records which transport, provider, interface, adapter and tty each
device was last seen on. See `docs/DEVICE_SESSION_LIFECYCLE.md`; the hardware
checklist is `docs/PHASE3_HARDWARE_TEST_CHECKLIST.md`.

## Two corrections worth knowing about

Both came from checking `synce-device-manager.c` directly against earlier
assumptions, rather than trusting reverse-engineering notes where working
source was actually available:

1. **"Is the PPP link up" is a bind-probe, not a timer.** The original's
   real signal (`synce_device_manager_check_interface_cb()`) is: try to
   `bind()` a socket to the ppp-assigned local IP, port 990, every 100ms,
   until it succeeds. A failed bind means the kernel hasn't installed that
   address on any interface yet (IPCP hasn't finished); success means it
   has. Implemented as `ppp_link_wait_for_address()` in
   `transport/ppp/ppp_link.c`.

2. **No UDP trigger byte for legacy/serial devices.** The original only
   sends its wake-up trigger for RNDIS devices
   (`if (deventry->rndis) { synce_trigger_connection(...) }`, explicitly
   skipped otherwise). For the legacy path this project targets, completing
   the PPP dial-up is itself the trigger — the CE side connects back on its
   own. `identity/session_orchestrator.c`'s `send_trigger` parameter
   defaults to `false` accordingly.

## Known gaps

- Never run against real hardware (see Status above).
- `pppd`/`cmake` availability wherever this runs next hasn't been confirmed.
- Multi-device `--scan` just warns and picks the first candidate found.
- No persistent daemon/D-Bus/IPC layer yet — `syncd` is a one-shot test
  harness, not a background service multiple clients can share.
- The info-packet layout and the "no-trigger-for-legacy" behavior are
  confirmed from source; the exact CE3-generation `current_partner_id`
  *semantics* (what actually makes it stable/meaningful across
  reconnects) is still an open question pending real hardware traces.
