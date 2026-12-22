# Syncd housekeeping CLI

`syncd <command>` — the host-side tasks the desktop half of ActiveSync handled,
as ordinary commands. A word as the first argument means "CLI"; an option
(`--daemon`, `--tty`, `--scan`) still starts syncd itself.

Run them as the same user syncd runs as (root, via `sudo`): the control socket
and the device registry are root-only.

## Commands

| Command | What it does | Touches the device? |
|---|---|---|
| `syncd status` | The running syncd, its live sessions, the global sync switches | no |
| `syncd devices` | Every known device profile: model, last seen, connected, password cached | no |
| `syncd device info [DEVICE]` | CE version, CPU, storage, memory, power | reads |
| `syncd device forget DEVICE --yes` | Removes the host's profile, cached password and sync settings | no |
| `syncd password provide [DEVICE]` | Unlocks a daemon session waiting on a locked device | sends the password |
| `syncd password forget DEVICE` | Clears the cached password | no |
| `syncd password status` | Which devices have a cached password, which sessions are waiting | no |
| `syncd partnership list [DEVICE]` | Both slots, the current one, which is this host's | reads |
| `syncd partnership show [DEVICE] [--raw]` | The same with detail; `--raw` dumps the whole `Partners` key | reads |
| `syncd partnership create [DEVICE] [--name HOST] [--slot 1\|2] [--streams LIST]` | Fills an EMPTY slot and makes it current | **writes** |
| `syncd partnership use SLOT [DEVICE]` | Makes SLOT the current partner | **writes** |
| `syncd partnership delete SLOT [DEVICE] --yes` | Empties one slot | **writes** |
| `syncd partnership clean [DEVICE] --yes` | Empties every slot | **writes** |
| `syncd partnership prune [DEVICE]` | Forgets host records the device no longer has | reads |
| `syncd sync status [DEVICE]` | Partnership match, streams, the device's sync folder | reads if connected |
| `syncd sync streams [DEVICE]` | Per stream: global switch, device preference, effective result | no |
| `syncd sync types [DEVICE]` | Replication object types the device registers | reads |
| `syncd sync enable\|disable\|default STREAM [DEVICE]` | Per-device preference for `files`, `contacts`, `calendar`, `tasks` | no |

`DEVICE` is a device name or a session id (the tty). Leave it out when exactly
one device fits. Exit codes: 0 success, 1 failure, 2 usage error or a missing
`--yes`.

Options: `--yes`, `--force`, `--config FILE`, `--profile-dir DIR`,
`--control-socket PATH`, `--ip IP` (talk to a device with no syncd running),
and the usual credential options `--password-fd N`, `-W`,
`$SYNCE_REVISITED_PASSWORD`, `-k KEY`.

## How a command reaches the device

1. It sends `STATUS` to the running syncd on the control socket
   (`/run/synce-revisited/control.sock`) and learns the live sessions: device
   name, addresses, state, and the password XOR key.
2. For anything that needs the device it opens **its own** RAPI session on
   port 990, like `rapi-reg` and `rapi-cedb`. The password comes from the
   device registry's cache.

One-shot mode (`syncd --tty` / `--scan`) now serves the same queries on the
default socket, so the commands work there too. If a daemon already owns the
socket, the one-shot run leaves it alone.

### Control socket protocol

`ATTACH <devpath> <devname>` and `REMOVE <devpath>` from the udev shim are
unchanged (one-way, no reply). Added request/reply verbs:

```
PING                      -> OK
STATUS                    -> daemon<TAB>pid=..<TAB>profile_dir=..
                             session<TAB>id=..<TAB>state=ready|need-password<TAB>name=..<TAB>model=..
                                    <TAB>guid=..<TAB>local=..<TAB>remote=..<TAB>key=..<TAB>partner=..<TAB>since=..
                             OK
PASSWORD <sel> <pw>       -> OK accepted | ERR <reason>     (both hex-encoded; <sel> "-" = the only waiting session)
```

The last line of a reply starts with `OK` or `ERR`. The socket stays `0600`.
The device password never travels from syncd to a client.

## Locked devices in daemon mode

Previously a daemon session disconnected as soon as a device asked for a
password it had no cached copy of. Now it waits `--password-wait SECONDS`
(default 120, `0` = old behaviour) and shows up in `syncd status` as LOCKED.
`syncd password provide` prompts without echo, hands the password to that
session, and reports whether the device accepted it. An accepted password is
cached exactly as the interactive one-shot prompt does. Three wrong passwords
end the session.

## Partnerships

On the device (HKLM):

```
Software\Microsoft\Windows CE Services\Partners        PCur  (DWORD)  current slot, 1 or 2
Software\Microsoft\Windows CE Services\Partners\P1     PId   (DWORD)  partner id, 0 = empty
                                              \P2      PName (SZ)     computer name
```

- **create** picks the first empty slot (or `--slot`), writes `PId`, `PName`,
  then `PCur`. It never overwrites a slot that holds a partnership. If this
  host already has one on the device it just makes it current.
  `--streams files,calendar` sets the device's stream preferences at the same
  time (listed on, the rest off), like sync-engine's `create_partnership`.
- **delete / clean** set `PId` to 0 and `PName` to `""`, as librra did. No
  registry key or value is ever deleted. Without `--yes` they print what they
  would do and exit 2.
- Every write is read back and compared.
- "This host's" partnership = the host has a record of that id, and the name
  on the device is the one it wrote (librra's test). Records live in
  `<profile-dir>/<device>.sync`.

## Replication streams

Global switches in `syncd.conf` (see `syncd.conf.example`):

```toml
[services]
rra_enabled = true

[services.sync]
automatic = false
files = true
contacts = true
calendar = true
tasks = true
```

Per device: `syncd sync enable|disable|default STREAM [DEVICE]`, stored in
`<profile-dir>/<device>.sync`.

Effective = `rra_enabled` AND the global stream switch AND the device
preference (`default` follows global). **A device "on" never overrides a global
"off".** `syncd sync streams` shows all three columns and the reason.

For the replication code (`sync/sync_prefs.h`):

```c
if (sync_prefs_rra_type_enabled(profile_dir, config_path, device_name, "File")) { ... }
if (sync_prefs_stream_enabled(profile_dir, config_path, device_name, SYNC_STREAM_FILES)) { ... }
```

Unknown RRA types (Inbox, Ink, Favorite, ...) and any configuration error
answer false.

## Evidence and what is unverified

| Claim | Status |
|---|---|
| Key path `...\Partners`, `Partners\P%d`, value names `PName`, `PId`, `PCur` | **ROM**: string constants in the Jornada 720's `\Windows\repllog.exe` |
| Object type keys `Windows CE Services\Synchronization\Objects\<Type>` with `Store`, `Display Name` | **ROM**: `repllog.exe`, `adosync.dll`, `default.fdf` (types File, Contact, Appointment, Task, Inbox, Channel, MicrosoftTable) |
| Value types, two slots, `PId 0 = empty`, create and clear sequences | **Source**: librra 0.14 `matchmaker.c`; same keys in sync-engine `pshipmgr.py` |
| Registry read/write wire ops | Hardware validated earlier (registry writes, 2026-12-18) |
| Hive of `Synchronization\Objects` is HKLM | **Inference** from `default.fdf`; `sync types` reports plainly if it cannot open it |
| `FileSyncPath` value name under `...\Windows CE Services` | **Inference** from `default.fdf`; shown only if present |
| Everything the partnership commands write, and what the device's ActiveSync UI then shows | **Unverified on hardware** |
| Reading back an empty `PName` returns exactly the 2 bytes written | **Unverified**; if not, delete reports a verify mismatch although the write happened |
| How long a CE 3.0 device holds the control connection open while unanswered at the password challenge | **Unverified** |
| Computer names longer than 15 characters | **Unverified**; the CLI warns |

## Files

New: `cli/syncd_cli.c/.h`, `sync/partnership.c/.h`, `sync/sync_prefs.c/.h`,
`identity/session_directory.c/.h`, `syncd/control_server.c/.h`, tests
`sync/tests/test_partnership.c`, `sync/tests/test_sync_prefs.c`,
`syncd/tests/test_control_server.c`, `cli/tests/test_syncd_cli.c` (loopback
port 19930).

Changed: `syncd/main.c` (CLI dispatch, query verbs on the control socket,
session directory publish/remove, password wait, `--password-wait`),
`identity/device_registry.c/.h` (two functions appended),
`CMakeLists.txt`, `syncd.conf.example`, `README.md`.

## Applying together with the Phase 3 session-lifecycle patch

Phase 3 (`patches/phase3-session/`) moves `run_device_session()` out of
`main.c`, so the two diffs made against the 2026-12-18 bundle collide in
`syncd/main.c` and `CMakeLists.txt`. Use the stacked diff instead:

```
patch -p1 < phase3-session.diff
patch -p1 < cli-housekeeping-on-phase3.diff
```

In that variant nothing is edited inside `syncd/device_session.c`. `main.c`
uses Phase 3's two hooks: the state hook publishes the session to the session
directory on AUTHENTICATED/READY and removes it on CLOSING/CLOSED, and daemon
sessions get an `obtain_password` hook (`await_password_from_cli()`) that
calls `control_server_await_password()`. Everything else is identical to the
stand-alone patch. The combined tree passes 33/33 ctest in the cloud container.


## Update 2026-12-19: without sudo, and `sync now`

- Run by an ordinary user, `syncd <command>` goes to the running syncd over the public API socket (group `syncd`). The daemon runs the command itself (API method `cli.run`, `syncd/device_ops.h`) and the CLI prints the result. Read-only commands need API access only; commands that change the device or the host's records need the API's admin role (root, or members of `[api] admin_group`).
- Run as root, or with `--ip`, `--profile-dir`, `--config`, `--control-socket`, a password option or `--direct`, a command takes the original direct path described above. Nothing about that path changed.
- `syncd password provide` without sudo prompts locally and calls `device.password.provide` (admin role).
- New: `syncd sync now [DEVICE] [--full]` starts a synchronization in the daemon and shows the per-stream result. `syncd sync status` now ends with the engine's write policy and last run.
