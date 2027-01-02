# Syncd device companion

`companion/` is the Windows CE program; `syncd/companion_server.c` serves it.
Proven device: Jornada 720-class ARM handheld (probe stage).

- Listens only on a connected device's PPP address, only for that device, and
  only when `[services.companion] enabled = true`. Needs `[api] enabled`.
- Each partnership has a token in a `.companion` file beside its profile,
  created on the first connection, mode 0600. Delete it to issue a new one.
  On the device it is plain text in `synccomp.cfg`.
- The device can start a sync and change its own "sync on dock" and stream
  switches. Nothing else reaches the API. A setting shows what is in effect.
- A refused program (wrong token) waits a minute between tries.
- Not yet: offering the install from the host by itself, prompts.

## Installing on a device

Set `enabled = true` under `[services.companion]`, restart syncd, connect the
device, then:

```sh
sudo syncd companion install
```

It writes `\Program Files\Syncd\synccomp.exe` and `synccomp.cfg`, adds
`Syncd.lnk` to the device's StartUp folder and starts the program. Run it again
to update, or after deleting the token. `sudo syncd companion remove` undoes it.
These two need the admin role, but not `[api] device_writes`: they touch only
the files named here. If the host has a firewall, allow TCP 8765 in on the PPP
interface.

Only an ARM build ships. Devices with other CPUs sync as usual and the install
command says there is no program for them.

## Adding to it

- The installer reads the device's CPU and takes `prebuilt/<arch>/`, so another
  architecture is another build there.
- `syncd/device_app.h` describes an app by its file names. Another device app
  reuses the install and remove steps.
- After `welcome`, the program sends `version N` (`COMPANION_VERSION`). The host
  only logs it today; offering updates would start there. Unknown lines are
  ignored by both ends, so new messages do not break older copies.

## Building

Packages carry the built program, so users need no toolchain. To rebuild it,
`companion/build.sh` uses `CEGCC=/path/to/cegcc` if set, otherwise
Docker or Podman. Stock GCC cannot build for Windows CE. A release refuses to
go ahead if the built program is older than its sources. Device messages:
`quit` (host to device) asks the program to exit before an update.

## Protocol 1 (lines ending in a newline)

Device: `hello 1 <token>`, `ping`, `sync.request`, `settings.get`,
`set <name> <0|1>`.
Host: `welcome 1`, `refused <why>`, `pong`, `state idle|sync|alert`,
`text <status line>`, `setting <name> <0|1> <label>`.

## Art

`companion/res/`, one image per `.ico`: `app.ico` 32x32; `tray_offline`,
`tray_idle`, `tray_alert`, `tray_conn1-4`, `tray_sync1-4` 16x16.
