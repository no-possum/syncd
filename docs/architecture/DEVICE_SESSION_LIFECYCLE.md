# Device-session lifecycle

One sequence for every device, whatever transport it uses. `syncd/device_session.c` runs it; `syncd/main.c` keeps argument
parsing, configuration, the control socket, session slots and shutdown. How the link itself comes up is
[CONNECTIVITY.md](CONNECTIVITY.md).

**Status.** Docking, identification, the start-up check, the folder mount and the way back have run on a Jornada 720
since 2026-12-19, by hand and as a service. The cable-pull, crash and duplicate cases further down are tested against simulated
devices only.

## Lifecycle states

`candidate -> connecting -> link-ready -> dccm-wait -> identified ->
authenticated -> ready -> closing -> closed`

| State | Entered when |
|---|---|
| `candidate` | udev or a scan reported a port |
| `connecting` | the provider is starting the link |
| `link-ready` | the PPP address can be used |
| `dccm-wait` | waiting for the device to call back on TCP 5679 |
| `identified` | the device sent its name, model and version |
| `authenticated` | no password needed, or the password was accepted; network services start here |
| `ready` | the remote API answers and the files are mounted; synchronisation may start |
| `closing`, `closed` | teardown: consumers, network services, link, address lease |

Each change is logged as `[<tty>] session state: <name>` and reported to the
optional `on_state` hook (daemon mode mirrors it into the session slot). A
session that fails skips forward to `closing`/`closed`.

## Registry transport metadata

Each device profile records how the device was last connected:

    last_transport=usb-serial
    last_provider=usb-serial
    last_interface=ppp0
    last_adapter=/devices/platform/.../ttyUSB0     (udev DEVPATH; the tty for --tty/--scan)
    last_tty=/dev/ttyUSB0

These fields are informational. None of them is used as identity: the device's
name is the key.

## Duplicate protection

1. **Same adapter**: a second link on a device path that already has a live
   link is refused (`CONNECTIVITY_CONNECT_BUSY`). The daemon's own check, one
   session per udev device path, comes first.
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

One listener is shared, and one session at a time may wait on it. The lock is held from just
before the link is opened until the device is identified, so one device cannot take another's
callback. A session waiting for the lock honours its stop flag.

Consequence to know about: while one device is in bring-up (worst case the
60 s callback wait), a second device's pppd is not started. A dispatcher that hands each callback to its session would remove this wait; it is not built.

## Hooks for other components

`device_session_config_t` has two hooks so that other code does not need to
edit `device_session.c`:

- `on_state(ctx, info)`: every state change, with the connection descriptor,
  a password-free copy of the profile, and the live control connection
  between `identified` and `closing`. In daemon mode this is
  `slot_state_hook()` in main.c.
- `obtain_password(ctx, info, accepted, size)`: called when the device needs
  a password that the registry cannot supply. One-shot mode prompts on the terminal. The daemon
  waits for `syncd password provide` ([PARTNERSHIPS.md](PARTNERSHIPS.md)).

## Known limitations

- The DCCM callback wait (up to 60 s) does not look at the stop flag. A
  REMOVE or a daemon shutdown during that wait is only acted on when the
  wait ends; a daemon that exits in that window leaves that session's pppd
  running. Seen in simulation.
- No automatic handover between transports, by design for 1.0.
- A `--tty /dev/ttyS*` (real serial port) link is recorded as `usb-serial`,
  because that is the provider that carries it.

## Tests

`connectivity_manager` and `device_session` run the whole lifecycle against a fake provider and fake devices on
loopback: state order, profile fields, the password hook, duplicate refusal, takeover from a dead link, two devices
attaching at once, and the failure paths. Together with `session_orchestrator` and `dccm_listener_accept_from` they bind TCP
5679, so they cannot run while `syncd` is running.
