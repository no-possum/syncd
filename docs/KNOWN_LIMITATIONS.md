# What is tested, and known limitations

Syncd 1.0 was developed against one device and one host: an HP Jornada 720 (Windows CE 3.0, build 126) in its USB cradle and
a Raspberry Pi 5 running Debian with systemd and pppd 2.5.2. "Verified" on this page means seen working on that pair.
Everything else in the code is covered by automated tests against simulated devices, which is not the same thing. The run
behind each line, with its date, is in [hardware-tests/HARDWARE_MATRIX.md](hardware-tests/HARDWARE_MATRIX.md).

## Verified on the device

* Docking and re-docking, restarting the service while docked, identification, the remote API, the device's files as a folder; also as a systemd service.
* Reading files, contacts, appointments and tasks into the store, and telling the device they are in sync.
* Picking up an edit made on the device, for each of the four kinds.
* An appointment and a task created over CalDAV reaching the device, and keeping their UID when edited there.
* Creating, updating and deleting a scratch file, contact, appointment and task on the device (the self-tests).
* Internet access for the device through a host with Docker.
* Sending an edit of an appointment, made in a CalDAV client, to the device.
* Thunderbird on another machine over CalDAV, with appointments and tasks (the tester's report).
* `syncd-store check` and `backup` on a real store, and reading deleted items back.
* `syncd rapi version` and `syncd rapi files ls`.
* `syncd device info`, reading the two partnership slots, and emptying the one in use.
* Through the API: device information, listing a folder, writing, replacing, reading and deleting a small file, setting and reading a
  registry number, creating and deleting a registry key, reading the clock, listing the registry, databases, database records and
  partnerships, reading a 460 KiB file, cancelling a file read, and the refusal to write while `device_writes` is off.
* Sending the delete of one appointment through the sync engine. The device confirmed it; nobody has recorded looking at the device
  afterwards, and other kinds of item have not been deleted this way.

## Not yet tried on the device

* **A device with a password.** Every recorded run used a device without one.
* Writing a **contact** through the sync engine from a CardDAV client (the contact encoder passed its self-test).
* Recurring and all-day appointments in either direction. No real record of either kind has been seen.
* The conflict policies `host` and `duplicate`.
* More than 64 objects in one stream, and two devices at once.
* Any device other than the Jornada 720. For a new model, run `rra-write <ip> pim-selftest` for each of Contact,
  Appointment and Task before turning on `push_pim`.
* DAVx5, Apple Calendar / Contacts and Evolution, and contacts over CardDAV from any application, including Thunderbird.
  For CardDAV the python `caldav` library and vdirsyncer against a test store on a PC.
* Making or selecting a partnership (`create`, `use`), and `clean`.
* Synchronising a device that has no partnership at all.
* `syncd rapi` beyond `version` and `files ls`; no run of the `system` commands is on record.
* In the API: listing a large folder, setting the clock, writing database records, changing partnerships, watching the progress
  of a transfer, the device leaving during an operation (simulated only), and `session.reconnect`, which is experimental.
* Internet sharing on a host without Docker, and its behaviour when the cable is pulled or the daemon crashes.
* Installing on a machine that never had Syncd.

## Limitations

**What reaches the device**

* Sending changes to the device is off by default ([GETTING_STARTED.md](GETTING_STARTED.md), section 5).
* A change to a recurring event's repeat rule, or a new recurring event, is not written to the device; it stays
  pending ([architecture/PIM.md](architecture/PIM.md), "What is not written"). Other edits of a recurring event work.
* A note typed or drawn on the device is stored there in Pocket Word's ink format, which Syncd cannot convert. The note is
  kept, but calendar and contacts applications do not show it. Writing text into the note replaces the ink.
* When the device later changes an item that came from a calendar application, the text is regenerated from the
  device's record, so properties the device cannot hold (for example attendees, categories and `X-`
  properties) are lost at that point. The item's UID is kept.
* One folder of files is synchronised, with its subfolders: the one the device is set to
  (`\My Documents\Synchronized Files` by default). The device leaves out shortcuts, databases and temporary files.
* E-mail (`Inbox`) and Pocket Access tables are not synchronised.
* A file's modification time does not travel in the replication protocol; stored files carry the host's clock.
* Synchronisation runs when a device is docked (if `automatic` is on) and on request. There is no periodic
  synchronisation while a device stays docked, and a change made on the device during a run is picked up by the
  next run.
* **Synchronise just before you change the device's partnership, and again right after.** After the change (`create`,
  `use`, `delete`, `clean`, or another computer taking a slot) the next run recognises unchanged items. A contact, appointment
  or task that was edited on the device in between counts as new: with `push` and `push_pim` on, its old version is sent back as a
  second item. An item deleted on the device in between is sent back too.
* One run per device at a time. Stopping the daemon or undocking during a run ends it at the next network
  time-out, up to 30 seconds.

* One full run on the test pair finished `partial` without the reason being kept. The journal now names the stream and the
  reason if it happens again (`journalctl -u syncd`).

**The API**

* Device operations and their results are kept in memory, finished ones only for a while. A restart of the daemon forgets them.
* One operation runs per device at a time; a long copy delays a synchronisation, and the reverse.
* One request writes at most about 760 KiB to a file on the device. Larger files go through the mounted folder.
* The Jornada 720 gives its backup battery as 0%, and as "high" at the same time. Go by the state, not the number.
* No method creates directories, renames or copies files on the device, lists running programs, or starts one.

**CalDAV / CardDAV**

* No encryption of its own: [SECURITY.md](SECURITY.md).
* One calendar, one task list and one address book per device; collections cannot be created, renamed or deleted
  by clients.
* The server does not check that two differently named resources have different UIDs.
* With several devices, clients see several "homes"; Apple's clients are known to use only the first.
* An event sent to the task list, or the reverse, is refused.

**The service**

* The device's files are mounted for the person active on the local seat, or the only member of the `syncd` group.
  With neither (a shared headless machine) they appear under `/run/media/root/`; start the daemon with
  `--mount-user NAME`. This is a command-line option only, not a configuration key.
* The user is chosen when the device attaches. After switching desktop users, re-cradle the device.
* The daemon runs as root and so do the programs it starts.
* The DCCM call-back port (TCP 5679) listens on all addresses; it accepts only the device and closes anything else.

**Documentation and tooling**

* `syncd rapi` and the `rapi-*` and `rra-*` tools are for diagnosis. Their write and "danger" commands are gated behind explicit
  switches but have not all been exercised.
* `docs/design/` and `docs/hardware-tests/` are development records, not user documentation; some of them describe
  an earlier state of the project.

**Not supported at all**

* Devices that connect as a USB network adapter (Windows Mobile 5 and later), infrared, and Bluetooth.
* IPv6 for the device.

What the original SynCE could do that Syncd does not is listed in [SYNCE_COMPATIBILITY.md](SYNCE_COMPATIBILITY.md).
