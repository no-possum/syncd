# Device-session lifecycle (networking guide Phase 3)

Status: built, unit-tested and simulated end to end in the cloud container.
**Not yet run on the Pi or with the Jornada.** See
`PHASE3_HARDWARE_TEST_CHECKLIST.md`.

## What moved where

| Before (syncd/main.c) | Now |
|---|---|
| `run_device_session()` | `syncd/device_session.c`: `device_session_run()` |
| lease from allocator, `ppp_link_open_with_addresses()`, `ppp_link_wait_for_address()` | `connectivity_manager_open()` + `connectivity_manager_wait_ready()` (which call the usb-serial provider) |
| `session_network_up()` | `connectivity_manager_network_up()` |
| `session_link_teardown()` | `connectivity_manager_close()` (same order: network services, pppd, lease) |
| `session_orchestrator_resolve(tty, local, remote, ...)` | `session_orchestrator_resolve_connection(descriptor, ...)`; the old call remains as a wrapper |
| `g_bringup_lock` | `syncd/device_session.c` |
| interactive password loop | `prompt_for_password()` in main.c, installed as the session's `obtain_password` hook in one-shot mode |
| start_fuse_mount, RAPI probe, keepalive loop | moved unchanged into `device_session.c` |

main.c keeps: argument parsing, configuration, the control socket, session
slots and re-attach handling, shutdown. It includes neither `ppp_link.h` nor
`session_orchestrator.h` any more. `transport/ppp/ppp_link.c` is still built
(its own test uses it) but syncd no longer links it.

## Lifecycle states

`candidate -> connecting -> link-ready -> dccm-wait -> identified ->
authenticated -> ready -> closing -> closed`

Each change is logged as `[<tty>] session state: <name>` and reported to the
optional `on_state` hook (daemon mode mirrors it into the session slot). A
session that fails skips forward to `closing`/`closed`.

## Connectivity manager

`connectivity/manager/connectivity_manager.h`. One per process.

- **Provider selection**: by explicit provider name, else by transport type,
  else (only a tty is known) the first registered provider that drives a tty.
  Registration order is the preference order; usb-serial is registered first.
  udev ATTACH and `--scan` candidates are typed usb-serial; a bare `--tty`
  leaves the type open and lands on usb-serial too.
- **Addresses**: leased from the Phase 2 allocator under the same owner key
  as before (the tty path), with the provider's slot hint, so `/dev/ttyUSB0`
  keeps `192.168.131.1 <-> 192.168.131.129`. Without a network manager, or if
  the allocator cannot supply a pair, the provider's legacy tty-derived
  scheme is used, as before.
- **Network services**: same link id as Phase 2 (firewall rules are still
  tagged `syncd:ttyUSB0`), registered only after authentication.
- **Provider interface**: two optional operations were added to
  `connectivity_provider_ops_t` (`address_slot_hint`, `process_id`).

## Registry transport metadata

`device_profile_t` gained five informational fields, written as five new
lines in each `.profile` file:

    last_transport=usb-serial
    last_provider=usb-serial
    last_interface=ppp0
    last_adapter=/devices/platform/.../ttyUSB0     (udev DEVPATH; the tty for --tty/--scan)
    last_tty=/dev/ttyUSB0

`transport_hint` is unchanged (the tty path) whenever the link has a tty; a
tty-less link stores `<transport>:<interface>` there. Profiles written before
this change load normally and gain the new lines at the next connection. None
of these fields is used as identity.

## Duplicate protection

1. **Same adapter**: a second link on a device path that already has a live
   link is refused (`CONNECTIVITY_CONNECT_BUSY`). The daemon's per-DEVPATH slot
   check in main.c is unchanged and still comes first.
2. **Same device**: after identity resolution the session claims the device
   identity (`pseudo_guid|name`). If a healthy session already holds it, the
   new connection is closed and the existing one kept: no automatic transport
   switch. The refused transport is remembered on the holder as its
   alternative. If the holder's link is already dead or closing (cable moved
   to another port), the new session waits up to 15 s for that teardown and
   then continues.

Limits, stated plainly:
- The pseudo GUID is the first 16 bytes of the device's info packet (OS
  version, CPU, partner id), not a unique id. Two different devices of the
  same model with the same name AND partner id would be taken for one device.
  The registry already treats the name as the key, so this is the same
  assumption the registry makes.
- The registry is updated by identity resolution before the duplicate check,
  so a refused duplicate still overwrites the `last_*` fields with the
  refused transport.
- With USB as the only provider this path is reachable only by plugging the
  same device into a second port/cable while the first session is alive.

## DCCM listener serialization

One shared listener, one consumer at a time. The lock is now held from just
before the link is opened until identity resolution returns. Before Phase 3
it was held only around the accept call, although the comments (and the
guide) describe the wider scope; with the narrow scope a second device's
callback could be accepted and closed by the first device's wait. For a
single device there is no difference. A session queued on the lock honours
its stop flag.

Consequence to know about: while one device is in bring-up (worst case the
60 s callback wait), a second device's pppd is not started. The single
listener-dispatcher (guide 6.3) is still the eventual fix and is not built.

## Hooks for other components

`device_session_config_t` has two hooks so that other code does not need to
edit `device_session.c`:

- `on_state(ctx, info)`: every state change, with the connection descriptor,
  a password-free copy of the profile, and the live control connection
  between `identified` and `closing`. In daemon mode this is
  `slot_state_hook()` in main.c.
- `obtain_password(ctx, info, accepted, size)`: called when the device needs
  a password that the registry cannot supply. One-shot mode installs the
  terminal prompt. Daemon mode installs none, which keeps the existing
  behaviour (warn and disconnect); a control-socket "provide password"
  command plugs in here.

## Known limitations (not introduced here, not fixed here)

- The DCCM callback wait (up to 60 s) does not look at the stop flag. A
  REMOVE or a daemon shutdown during that wait is only acted on when the
  wait ends; a daemon that exits in that window leaves that session's pppd
  running. Seen in simulation; the previous code has the same blocking call.
- No automatic handover between transports, by design for 1.0.
- A `--tty /dev/ttyS*` (real serial port) link is recorded as `usb-serial`,
  because that is the provider that carries it.

## Tests

- `connectivity_manager` (new): selection, leases, busy adapter, ordered
  teardown, claims.
- `device_session` (new): whole lifecycle against a fake provider and fake
  DCCM devices on loopback: state order, registry metadata, password hook,
  duplicate refusal, dead-holder takeover, serialization of two simultaneous
  attaches, failure paths. RAPI probe and FUSE mount are switched off in it.
- `session_orchestrator`, `device_registry`: extended for the descriptor and
  the new fields, including loading a pre-Phase-3 profile file.
- `device_session`, `session_orchestrator` and `dccm_listener_accept_from`
  all bind DCCM port 5679 and carry a CTest resource lock so `ctest -j` does
  not run them at the same time. They cannot run while syncd itself is running.
