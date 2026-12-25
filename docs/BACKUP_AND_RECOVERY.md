# Backup and recovery

## What holds your data

| What | Where | Why it matters |
|---|---|---|
| The store | `/var/lib/syncd` (`[store] path`) | Everything synchronised from your devices: files, contacts, appointments, tasks, their history and deleted items. |
| Device profiles | `/var/lib/syncd/devices` | One file per device with its name, identity and **cached password**. Losing it makes every device look new. |
| Configuration | `/etc/syncd/syncd.conf` | |
| DAV users | `/etc/syncd/dav-users` | Names and salted password hashes of the CalDAV / CardDAV users. |

The device itself is not backed up by any of this. Syncd copies what the device holds into the store; it does not
make an image of the device.

## Check the store

```
sudo syncd-store check
```

Prints one line each for the index (SQLite's integrity check), references between records, every stored file
(re-hashed), recorded sizes and unreferenced files, and ends with `RESULT: the store is sound` (exit status 0) or
`PROBLEMS FOUND` (exit status 1). It is safe while the daemon runs. Run it from time to time and before a backup
you care about. `--remove-orphans` deletes stored files that nothing refers to (superseded versions of
items, or debris of an interrupted write; they are harmless). Stop the daemon first. It
never deletes anything the index uses.

## Back up

```
sudo syncd-store backup /root/syncd-backup-2026-12-23
sudo syncd-store check --store /root/syncd-backup-2026-12-23
```

The destination must not exist or must be empty. The copy is a complete store of its own: a consistent snapshot
of the index plus every file it refers to, each verified against its checksum while it is copied. It is safe to
run while the daemon is running and does not block a synchronisation. If a file in the live store is missing or
damaged, the backup stops with an error, the destination's index is renamed `store.db.INCOMPLETE` so it cannot be
mistaken for a good copy, and the exit status is 1. Run `syncd-store check` on the live store to see what is wrong.

`syncd-store backup` copies the store only. The device profiles live in a folder *inside* the store's directory
(`/var/lib/syncd/devices`) but are not part of it, so copy them, the configuration and the DAV users separately:

```
sudo cp -a /var/lib/syncd/devices /root/syncd-backup-2026-12-23.devices
sudo cp -a /etc/syncd /root/syncd-backup-2026-12-23.etc
```

Take a backup before you turn on `push`, `push_pim` or `push_deletes` for the first time, and before an upgrade.

## Restore

```
sudo systemctl stop syncd
sudo mv /var/lib/syncd /var/lib/syncd.broken          # keep it until you are sure
sudo cp -a /root/syncd-backup-2026-12-23 /var/lib/syncd
sudo cp -a /root/syncd-backup-2026-12-23.devices /var/lib/syncd/devices   # the profiles, from your own copy
sudo syncd-store check                                # must say: the store is sound
sudo systemctl start syncd
sudo syncd sync now --full                            # re-read everything from the device
```

`cp -a` keeps the owner and the restrictive permissions (directory `0700`, files `0600`); the store must stay
root-only. Restore `/etc/syncd` from its copy the same way if it was lost. (If the profiles folder in
`/var/lib/syncd.broken/devices` is intact you can copy that instead.)

Why `--full`: a normal run asks the device only for objects it lists as changed, plus any the store does not hold.
After a restore the store can be older than the device's idea of "in sync", so a full read brings the store
level with the device. Changes made on the host side after the backup (a calendar edit that had not yet been
sent) are not in the backup and are lost.

## Recovering a deleted item

Deleted items stay in the store with their last content. List them with `syncd-api items DEVICE KIND` (they are
marked `DELETED`) and read one with `syncd-api get UID`. A deleted file or contact can be saved from that output
and put back with `syncd-api put`.

## Moving to another host

Stop the daemon on the old host, make a backup as above (store, profiles, `/etc/syncd`), install Syncd on the new
host, restore the three into place, and run `syncd-store check` before starting. The device
remembers which computer it syncs with ([architecture/PARTNERSHIPS.md](architecture/PARTNERSHIPS.md), "Partnerships"): a new host
can synchronise without changing that.
Making the new host the device's named partner needs `syncd partnership create`, which has not been run on a device yet.
