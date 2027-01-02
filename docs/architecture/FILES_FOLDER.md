# The files folder

The device's synchronised files (`\My Documents\Synchronized Files` by
default) as an ordinary folder on the host.

## Setting it up

```ini
[services.sync]
files_dir = "~/Devices"     # the folder is ~/Devices/<device name>
# files_user = "alice"      # only to override who it belongs to
[sync]
push = true                 # send new and edited files to the device
push_deletes = true         # send deletions too
```

Restart syncd. The folder belongs to the user who ran `partnership create`. For
a partnership made before this feature, run `sudo syncd partnership create`
again: it keeps the partnership and records you.

One partnership can have a folder of its own. In
`/var/lib/syncd/devices/<device>.sync` add, with the partnership's id:

    partner_dir.7a04054c=/srv/jornada

## Rules

* The store is authoritative. The folder is read into it before each run and
  written from it afterwards. With `live = true` it is checked every second.
* Without `push`, folder changes are recorded as pending and stay on the host.
  Without `push_deletes`, so do deletions.
* Changed on both sides: `[store] conflict` decides. `device` keeps your version
  beside the file as `name.syncd-conflict`; `duplicate` keeps it as
  `name (host copy).ext`, which is synchronised too; `host` sends yours.
* Nothing is deleted when the folder is missing, has lost its `.syncd-folder`
  marker (unmounted, replaced), cannot be listed completely, or has lost all of
  two or more files at once. To confirm that last one, put any file in it.
  To start over, remove `/var/lib/syncd/devices/<device>.mirror`.
* Skipped: hidden and temporary files, symbolic links, names Windows CE cannot
  hold, names differing only in case, files over 16 MiB. Nothing is renamed or
  converted. The journal says what was skipped and why.
* The folder is accessed as its user, never as root. A systemd unit that sets
  `ProtectHome` must also allow the folder.

## Limits

* Renaming only the case of a name is not sent to the device.
* A rename is sent as a new file and a deletion. With `push_deletes` off the
  device keeps both.
* Modification times do not travel; a file written by syncd has the host's time.

## To check on hardware

1. A device file appears in the folder, owned by you.
2. A file added or edited there reaches the device with `push`, not without.
3. Deletions follow `push_deletes`.
4. Renaming the folder away deletes nothing.
5. A second sync transfers nothing.
6. With `live = true`: a file dropped in reaches the device, and a file made on
   the device appears.
7. An empty directory and a nested file made on the host arrive correctly.
