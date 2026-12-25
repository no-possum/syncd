# Syncd and SynCE: compatibility matrix

SynCE was the project that connected Windows CE devices to Linux from about 2002 to 2014. Syncd is a new implementation
of the same job for the oldest of those devices. This page compares what the two can do, so that a former SynCE user
knows what to expect.

**What was compared.** The left side was read from the source of these releases: libsynce 0.15, librapi2 0.15, librra 0.14,
synce-serial 0.11, synce-dccm 0.9.1, synce-hal 0.15, synce-sync-engine 0.15, synce-gnomevfs 0.13, synce-kde 0.9.1,
synce-trayicon 0.15, synce-kpm 0.15, synce-multisync-plugin 0.9.0 and syncekonnector 0.3.2, plus the `synce(7)` manual page. Three
later packages were not examined: synce-core (2013), synce-gvfs and the OpenSync RRA plug-in. Not being listed here does not prove
that SynCE never had a feature. "Original SynCE" says what its code was written to do; none of it was run for this comparison.

**What the status words mean.** They are about Syncd, and "hardware" means one HP Jornada 720 (Windows CE 3.0) on a Raspberry Pi 5. The runs
are listed in [hardware-tests/HARDWARE_MATRIX.md](hardware-tests/HARDWARE_MATRIX.md).

| Status | Meaning |
|---|---|
| Complete and hardware verified | the function is there and its main uses were seen working on the device |
| Implemented, partially verified | the function is there; some of its uses were seen working on the device |
| Implemented, source/test verified only | built from the original source and tested against simulated devices; never run on a device |
| Partial implementation | a part of what the original did is missing |
| Planned | intended, not started |
| Not implemented | absent |
| Not applicable | makes no sense in this place |

## Which devices

| Device family | Original SynCE | Syncd 1.0 |
|---|---|---|
| Handheld PC 2000 and similar, Windows CE 3.0, over serial or USB serial | yes | yes: one model tested, the Jornada 720 |
| Pocket PC 2000 to 2003 over USB serial | yes | not tried. The same protocols apply, so it may work |
| Windows Mobile 5 and later, over a USB network link (RNDIS) | yes (synce-hal, sync engine) | **no** |

## Matrix

| Capability | Original SynCE | Syncd 1.0 | Status |
|---|---|---|---|
| [Device discovery](#device-discovery) | udev, hotplug or HAL rules; synce-hal announced devices on D-Bus | udev rule, or a scan, for the `ipaq` serial driver | Complete and hardware verified |
| [USB connectivity](#usb-connectivity) | USB serial (synce-serial, synce-hal) and USB network (synce-hal) | USB serial | Partial implementation |
| [RAPI authentication](#rapi-authentication) | password on the control and RAPI connections; prompts by tray program or script | the same exchange; `syncd password provide`, cached per device | Implemented, source/test verified only |
| [Device filesystem](#device-filesystem) | `pls`, `pcp` and others; GNOME and KDE file managers | FUSE folder for every program; `syncd rapi files` | Complete and hardware verified |
| [PPP networking](#ppp-networking) | pppd with `synce-serial-chat`, or started by synce-hal | pppd started by the daemon, with addresses leased per device | Complete and hardware verified |
| [Internet passthrough](#internet-passthrough) | iptables masquerading in RAKI for serial devices; a DTPT server in the sync engine for Windows Mobile 5 | forwarding, NAT and DNS with rules Syncd owns | Implemented, partially verified |
| [RRA replication](#rra-replication) | librra, all object types | native; files, contacts, appointments, tasks | Implemented, partially verified |
| [PIM synchronisation](#pim-synchronisation) | converters in librra; plug-ins for MultiSync, KDE and OpenSync | native codecs, a store on the host, two-way engine | Partial implementation |
| [Partnership management](#partnership-management) | `synce-matchmaker`, sync-engine tools, RAKI, kpm | `syncd partnership` | Implemented, partially verified |
| [Registry access](#registry-access) | `synce-registry`, library functions | `syncd rapi registry` reads; the API reads and writes | Implemented, partially verified |
| [CEDB operations](#cedb-operations) | `synce-database`, library functions | `syncd rapi cedb`: read, create, write, delete | Complete and hardware verified |
| [Device administration](#device-administration) | command-line tools and three desktop programs, including installing CAB files | `syncd device info`, `syncd rapi system`; no software installer | Partial implementation |
| [CalDAV / CardDAV](#caldav-and-carddav) | none found | built-in server | Implemented, partially verified |
| [Public programmatic API](#public-programmatic-api) | C libraries, Python bindings, D-Bus | JSON-RPC on a local socket for stored data and the device, C client library, events | Implemented, partially verified |

## Details

### Device discovery

* **Original:** synce-serial shipped udev and hotplug rules that ran its scripts. synce-hal found `ipaq` serial and RNDIS devices through HAL
  and offered them to other programs on D-Bus. libsynce kept a file or service with the connected devices.
* **Syncd:** `85-syncd.rules` and `syncd-udev-notify` tell the daemon; `syncd --scan` looks without udev. `identity/` keeps a profile per
  device.
* **Differences:** one daemon receives the event and does the rest. There is no HAL and no D-Bus. Programs hear about devices as
  [API events](SYNCD_API.md).
* **Limitations:** only devices that the kernel's `ipaq` driver claims are found.
* **Hardware:** docking and re-docking verified.
* **More:** [architecture/CONNECTIVITY.md](architecture/CONNECTIVITY.md)

### USB connectivity

* **Original:** serial over USB for older devices. For Windows Mobile 5 and later, synce-hal used the kernel's RNDIS driver and DHCP. It also
  contained experimental Bluetooth support.
* **Syncd:** the `usb-serial` provider.
* **Differences:** transports are modules behind one interface, so another can be added without touching what lies above.
* **Limitations:** no RNDIS and no Bluetooth. Infrared has reserved names in the code and nothing behind them; it is wanted after 1.0.
* **Hardware:** verified with one cradle.
* **More:** [architecture/CONNECTIVITY.md](architecture/CONNECTIVITY.md)

### RAPI authentication

* **Original:** dccm took a password on its command line (`-p`). synce-hal asked for it over D-Bus: the tray program prompted and could use the
  GNOME keyring, and `synce-unlock.py` did it from a terminal.
* **Syncd:** the same exchange on the control connection and on each RAPI connection. A waiting session shows as `LOCKED`;
  `syncd password provide` or the API method `device.password.provide` answers it.
* **Differences:** an accepted password is cached in the device's profile, readable by root only. Tools take it from a prompt, a file
  descriptor or the environment; the command line is discouraged.
* **Limitations:** no desktop prompt and no keyring.
* **Hardware:** **none.** Every recorded run used a device without a password.
* **More:** [architecture/PARTNERSHIPS.md](architecture/PARTNERSHIPS.md), [SECURITY.md](SECURITY.md)

### Device filesystem

* **Original:** `pls`, `pcp`, `pmv`, `prm`, `pmkdir`, `prmdir`. synce-gnomevfs showed the device as `synce:` in Nautilus; synce-kde had a KIO
  plug-in for Konqueror.
* **Syncd:** the daemon mounts the device under `/run/media/<user>/` with `rapi-fuse`. `syncd rapi files` lists, reads, pulls, copies and
  removes files.
* **Differences:** one mount works in every program, not in one desktop's file manager.
* **Limitations:** files that live in ROM as modules are listed but cannot be read; this is the device's doing.
* **Hardware:** reading, writing and the read-write mount verified.
* **More:** [COMMANDS.md](COMMANDS.md), [architecture/RAPI.md](architecture/RAPI.md)

### PPP networking

* **Original:** synce-serial generated a pppd peer file and ran `synce-serial-chat` to answer the device. synce-hal started pppd itself, on
  192.168.131.x by default.
* **Syncd:** the daemon starts pppd with `syncd-serial-connect`, which answers the device in the same way. The default addresses are in the same range.
* **Differences:** addresses are leased per device, and the link is torn down in a fixed order. The test for "the link is up" is the original's.
* **Limitations:** IPv4 only.
* **Hardware:** verified.
* **More:** [NETWORKING.md](NETWORKING.md)

### Internet passthrough

* **Original:** synce-serial gave the device a name server but did no address translation. For serial devices RAKI, the KDE tray program,
  could add an iptables masquerading rule. For Windows Mobile 5, the sync engine contained a DTPT server that carried the device's
  connections itself.
* **Syncd:** `[network.forwarding]`: routing, NAT and a DNS forwarder. The rules live in a table Syncd owns and disappear with the link.
* **Differences:** works without a desktop, coexists with Docker, and cleans up after a crash.
* **Limitations:** no DTPT, which matters only for devices Syncd does not support. firewalld and hand-written nftables rules are not handled.
* **Hardware:** browsing from the device verified on a host with Docker. Other hosts, and recovery after a pulled cable, are tested in
  simulation only.
* **More:** [NETWORKING.md](NETWORKING.md)

### RRA replication

* **Original:** librra spoke the protocol; its tools (`rra-get-ids`, `rra-get-data`, `rra-put-data`, `rra-delete`, `rra-subscribe`) worked with any object type.
  The sync engine used RRA for files, and AirSync for contacts, calendar and tasks on Windows Mobile 5 and later.
* **Syncd:** `rra/`: discovery, subscription, reading, acknowledging, writing and deleting. Tools: `rra-pull`, `rra-write`.
* **Differences:** every write is gated by a policy that is off by default. An object is acknowledged only after it is safely stored.
* **Limitations:** `Inbox` and Pocket Access tables are listed but not synchronised. One folder of files, as the protocol has it. No AirSync,
  which devices of this generation do not use.
* **Hardware:** reading, acknowledging, creating, updating and deleting verified with small stores. The daemon has sent one
  delete. More than 64 objects in one stream have not been tried.
* **More:** [architecture/RRA.md](architecture/RRA.md), [architecture/SYNC_ENGINE.md](architecture/SYNC_ENGINE.md)

### PIM synchronisation

* **Original:** librra converted contacts to vCard 2.1, and appointments and tasks to vCalendar 1.0, recurrence included if built with it. Other
  programs did the synchronising: the MultiSync plug-in, the KDE plug-ins (synce-kde, syncekonnector) and the sync engine's OpenSync
  plug-ins.
* **Syncd:** `pim/` converts to vCard 3.0 and iCalendar 2.0 and back. The daemon synchronises with a store on the host, which applications
  reach over CalDAV, CardDAV or the API.
* **Differences:** an edit changes only the fields that were edited; everything else in the device's record is kept byte for byte. Conflicts
  follow a policy, and the losing version is kept.
* **Limitations:** recurrence is read but **not written**, which librra could do. Ink notes are not converted in either project.
* **Hardware:** reading all three kinds, and creating an appointment and a task from CalDAV, verified; one appointment was deleted from the host. Sending an edit of an appointment verified.
  Sending contacts from the daemon, and any recurring or all-day appointment, have not been tried.
* **More:** [architecture/PIM.md](architecture/PIM.md)

### Partnership management

* **Original:** `synce-matchmaker` (`status`, `create`, `clear`) for devices before Windows Mobile 5; for later ones the sync engine's own
  tools, RAKI and kpm.
* **Syncd:** `syncd partnership list|show|create|use|delete|clean|prune`.
* **Differences:** each write is read back and compared. Creating never overwrites an occupied slot. Synchronising needs no partnership with
  this host.
* **Limitations:** the format of Windows Mobile 5 and later is not supported.
* **Hardware:** reading an occupied and a never-used slot verified. So is emptying
  the slot in use. **Creating and selecting a partnership have not been run on a device.**
* **More:** [architecture/PARTNERSHIPS.md](architecture/PARTNERSHIPS.md)

### Registry access

* **Original:** `synce-registry` reads, writes, adds and deletes keys and values. kpm had a registry browser.
* **Syncd:** `syncd rapi registry` reads (`get`, `ls`, `dump`). The API methods `device.registry.*` read, set and delete; from a shell,
  `syncd-api run device.registry.set '{...}'`.
* **Differences:** writing is off until `[api] device_writes` is on, needs the admin role, and is checked by reading back.
* **Limitations:** a key that has subkeys cannot be deleted in one step, and a hive itself cannot be changed.
* **Hardware:** reading a value, setting a number and deleting a key verified, through the API. Creating a key and the other value types were
  reported working by the tester without a kept record.
* **More:** [architecture/RAPI.md](architecture/RAPI.md)

### CEDB operations

* **Original:** `synce-database` and the library functions, including changing a database's description (`CeSetDatabaseInfo`).
* **Syncd:** `syncd rapi cedb`: list, inspect, dump, create, write, delete, and a self-test on a scratch database.
* **Differences:** sizes and offsets from the device are checked; deletes need an explicit permission.
* **Limitations:** no `CeSetDatabaseInfo`.
* **Hardware:** reading all 23 databases, and the write self-test (16 of 16), verified.
* **More:** [architecture/RAPI.md](architecture/RAPI.md)

### Device administration

* **Original:** `pstatus`, `prun`, `pkillall`, `psettime`, `pshortcut`, `rapiconfig`, `oidinfo`, `synce-list-programs`, `synce-install-cab`,
  `synce-remove-program`; desktop programs RAKI, synce-trayicon and kpm showed battery and storage, and installed and removed software.
* **Syncd:** `syncd device info` (version, storage, memory, power). `syncd rapi system` reads the same and lists programs; behind explicit switches it
  starts a program, makes shortcuts, sets the clock, backs up and restores the registry, sends configuration XML and closes all
  programs. `syncd rapi invoke` calls a function in a DLL on the device.
* **Differences:** dangerous operations need a switch of their own.
* **Limitations:** no command that installs a CAB file or removes a program, and no graphical program. A CAB file can be copied to the device
  and opened there.
* **Hardware:** reading the version and calling a DLL function verified. `syncd device info`, `syncd rapi version` and `syncd rapi files ls` verified. **No run is on record for the `syncd rapi system` commands.**
* **More:** [COMMANDS.md](COMMANDS.md)

### CalDAV and CardDAV

* **Original:** none was found in the packages above. Data reached desktop applications through sync plug-ins.
* **Syncd:** a server in the daemon with a calendar, a task list and an address book per device.
* **Differences:** new in Syncd. Applications need no plug-in.
* **Limitations:** no encryption of its own; collections are fixed.
* **Hardware:** an event and a task made the round trip with curl. No desktop or phone application has been tried, and no contact has been sent.
* **More:** [SYNCD_DAV.md](SYNCD_DAV.md)

### Public programmatic API

* **Original:** C libraries (libsynce, librapi2, librra), Python bindings for the last two, D-Bus interfaces of synce-hal and the sync engine.
  A program called the device directly.
* **Syncd:** JSON-RPC on a unix socket with roles and events, and `libsyncd-client` for C. It covers the stored data, and on the device
  itself files, registry, databases, system information and partnerships.
* **Differences:** programs ask the daemon, which queues the work on the device, reports progress and can cancel where that is safe.
  Stored data can be used while the device is away. **It is not compatible with librapi2 or librra**: programs written for those must be ported.
* **Limitations:** not every RAPI call is offered: among others, no starting of programs, no creating or renaming of directories and files, no
  creating of databases ([SYNCD_API.md](SYNCD_API.md#not-offered)). No Python package (any language can use the socket; an example is included).
* **Hardware:** the store part was used on the host with real device data. Of the device methods, information, small files,
  registry values and keys, reading the clock, the registry, database and partnership lists and cancelling are verified; writing
  database records, setting the clock and changing partnerships have not been run.
* **More:** [developer/API_CONCEPTS.md](developer/API_CONCEPTS.md), [developer/CLIENT_LIBRARY.md](developer/CLIENT_LIBRARY.md)

## In short

| | |
|---|---|
| **Preserved** | the wire protocols for devices before Windows Mobile 5: the serial handshake, control connection, RAPI 1, RRA, the PIM record format, the partnership keys |
| **Replaced** | desktop plug-ins by CalDAV and CardDAV; file-manager plug-ins by a mounted folder; HAL and D-Bus by udev and a local socket; several daemons and tray programs by one service |
| **Expanded** | a store on the host with history and conflict handling, internet sharing without a desktop, an API with events, backup and checks, protection against writing to the device by accident |
| **Left out on purpose** | everything for Windows Mobile 5 and later: RAPI 2, RNDIS, AirSync, DTPT. Compatibility with the old libraries |
| **Missing** | writing recurring appointments, a CAB installer, graphical programs, `CeSetDatabaseInfo`, `CeCheckPassword`, `CeFindAllFiles` |

## Old command, new command

| SynCE | Syncd |
|---|---|
| `pstatus` | `syncd device info` |
| `pls`, `pcp`, `prm` | the mounted folder, or `syncd rapi files` |
| `pmv`, `pmkdir`, `prmdir` | the mounted folder |
| `prun`, `pkillall`, `pshortcut`, `psettime`, `rapiconfig` | `syncd rapi system exec`, `kill-all`, `shortcut`, `sync-time`, `config` |
| `synce-list-programs` | `syncd rapi system programs` |
| `synce-registry` | `syncd rapi registry` to read; `syncd-api run device.registry.set` and `.delete` to change |
| `synce-database` | `syncd rapi cedb` |
| `synce-matchmaker` | `syncd partnership` |
| `rra-get-types`, `rra-get-ids`, `rra-get-data` | `syncd sync types`, `rra-pull` |
| `rra-put-data`, `rra-delete` | `syncd-api put` and `delete` with `[sync] push`; `rra-write delete` |
| `rra-contact-to-vcard` and its siblings | `rra-pim-decode` |
| `rra-subscribe` | `syncd-api watch` |
| `synce-install-cab`, `synce-remove-program` | none |
