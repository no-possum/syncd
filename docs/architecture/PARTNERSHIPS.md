# Partnerships, passwords and per-device preferences

What stands behind the `syncd partnership`, `syncd password` and `syncd sync enable|disable` commands. The commands
themselves are listed in [../COMMANDS.md](../COMMANDS.md).

## Partnerships

A Windows CE device remembers up to two computers it synchronises with, and which of them is current. It keeps them in
its registry, under `HKEY_LOCAL_MACHINE`:

```
Software\Microsoft\Windows CE Services\Partners        PCur  (DWORD)   current slot, 1 or 2
Software\Microsoft\Windows CE Services\Partners\P1     PId   (DWORD)   partner id, 0 = empty
                                               \P2     PName (string)  computer name
```

Syncd does not need a partnership of its own to synchronise. It uses the id of the device's current slot to keep its
mapping of device object ids apart per partnership (a *replica* in [STORE.md](STORE.md)).

| Command | What it does on the device |
|---|---|
| `list`, `show` | reads both slots |
| `create` | writes `PId`, `PName`, then `PCur` in the first empty slot, or the one named with `--slot`. Never overwrites an occupied slot. If this host already has a partnership there, only makes it current |
| `use SLOT` | writes `PCur` |
| `delete SLOT`, `clean` | sets `PId` to 0 and `PName` to an empty string, in one slot or in both. No key or value is removed. Needs `--yes` |
| `prune` | changes only the host: forgets records of partnerships the device no longer has |

Every write is read back and compared. A partnership counts as "this host's" when the host has a record of its id
and the name on the device is the one it wrote. The records are in `<profile dir>/<device>.sync`.

**Status.** Reading the slots is verified on a Jornada 720, whose never-used second slot answers with error 87; Syncd treats that
as an empty slot. `delete` is verified
too, on the slot in use: the slot reads back empty and the device then reports no partner. **`create`, `use` and `clean` have not
been run on a device.** The key and value names were found in the
device's own replication program, and the write sequence is librra's.

## Replication streams

A stream runs when three things agree:

```
[services] rra_enabled   AND   [services.sync] <stream>   AND   the device's preference (default = follow the global switch)
```

A device preference can turn a stream off. It cannot turn on what the configuration has off. `syncd sync streams` shows the
three columns and the reason for the result. Preferences are kept in `<profile dir>/<device>.sync`, and changed with
`syncd sync enable|disable|default` or the API method `sync.prefs.set`.

## Passwords

A device with a password asks for it on the control connection. The daemon tries the cached one. If there is
none, or it is refused, the session waits up to `--password-wait` seconds and `syncd status` shows it as `LOCKED`.
`syncd password provide` hands a password to that session and reports the device's answer; an accepted password is cached in the
device's profile (root only). Three wrong passwords end the session.

**Status.** Every recorded hardware run used a device without a password. This path is tested against a simulated device only.

## How a command reaches the device

| Run as | Path |
|---|---|
| an ordinary user | the public API: method `cli.run`. The daemon runs the command and returns its output. Commands that change something need the admin role |
| root, or with `--ip`, `--profile-dir`, `--config`, `--control-socket`, a password option or `--direct` | direct: asks the daemon for the live session on the control socket, then opens its own RAPI session |

`syncd sync now` always goes through the API. `--ip` works without a daemon.

The control socket (`/run/syncd/control.sock`, mode `0600`) takes one line per request and answers with lines, the last of
which starts with `OK` or `ERR`:

```
PING                      -> OK
STATUS                    -> daemon..., session... (tab-separated key=value fields), OK
PASSWORD <sel> <pw>       -> OK accepted | ERR <reason>       both hex-encoded; <sel> "-" = the only waiting session
ATTACH <devpath> <tty>    from the udev helper, no reply
REMOVE <devpath>          from the udev helper, no reply
```

It is private to Syncd. Programs should use the [public API](../SYNCD_API.md).
