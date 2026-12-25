# Hardware test matrix

What has been seen working on a real device, when, and how we know. Everything not listed as verified here is covered by
automated tests against simulated devices at most.

## Rules for this page

* A self-test or a unit test that passes on a PC is not a hardware result.
* A row says **verified** only if a person ran it on a device and the output, or their own report of it, exists.
* **Record** says how strong the evidence is:

| Record | Meaning |
|---|---|
| output | the tester's console output was reviewed when the feature was developed |
| report | the tester said it worked; no output was reviewed |
| tree | stated with a date in Syncd's own documentation or source comments; the output is not kept with the project |

## Equipment

| Id | Device | Host | Notes |
|---|---|---|---|
| A | HP Jornada 720, Windows CE 3.0 (build 126), US English, no password, USB cradle (`ipaq` driver, `/dev/ttyUSB0`) | Raspberry Pi 5, Debian 13 (64-bit), pppd 2.5.2, Docker installed | the only pair used so far |

The output of 2026-12-24 is kept in [logs/2026-12-24-first-1.0-run.txt](logs/2026-12-24-first-1.0-run.txt) and
[logs/2026-12-24-second-1.0-run.txt](logs/2026-12-24-second-1.0-run.txt), with the later tests of that day in
[logs/2026-12-24-release-tests.txt](logs/2026-12-24-release-tests.txt).

Early notes name a Jornada 728. Every recorded run was on a 720.

## Results

### Connection

| Capability | Result | Date | Record |
|---|---|---|---|
| USB serial, PPP, device call-back, identification | verified | many runs since 2026-10; daemon session through every state 2026-12-19 | output |
| Session start to `ready`, folder mount, network services | verified, on 1.0.0 too | 2026-12-19, 2026-12-24 | output |
| Running as a systemd service, re-docking | verified | 2026-12-20 to 2026-12-22 | tree |
| Restarting the service with the device docked: back to `ready` without touching it | verified | 2026-12-24 | output |
| Undocking and docking again several times; network settings come back | verified | 2026-12-24 | report |
| A device with a password | **not run** | | |
| Cable pull, daemon crash, two devices, the same device twice | **not run**, or not reported | | |

### Networking

| Capability | Result | Date | Record |
|---|---|---|---|
| Forwarding, NAT, DNS forwarding, on a host with Docker: web pages open on the device | verified | 2026-12-18 | output |
| Hosts without Docker (`FORWARD` chain, or no extra rule) | **not run** (simulated network only) | | |
| Reconnect, crash clean-up, self-repair of the rules | **not run**, or not reported | | |

### RAPI

| Capability | Result | Date | Record |
|---|---|---|---|
| `CeRapiInvoke`, buffered and stream | verified | 2026-10-03 | tree |
| File operations, reading and writing; the folder mounted read-write | verified | 2026-10-07 | tree |
| Databases: enumerate (23 found), open by id and by name, seek, read records | verified | 2026-10-11, 2026-10-13 | tree |
| Databases: create, write, update, delete record, delete database (`rapi-cedb selftest`, 16 of 16) | verified | 2026-12-18 | output |
| `rapi-cedb` working while the folder is mounted | verified | 2026-10-13 | tree |
| Registry: reading | verified | 2026-12-18 | output |
| Registry: set a number and read it back, delete a key, empty a partnership slot | verified | 2026-12-24 | output |
| Registry: creating a key that did not exist | verified | 2026-12-24 | output |
| Registry: writing values of types other than a number | reported done, no output | by 2026-12-18 | report |
| `CeGetVersionEx` | verified | 2026-10, 2026-12-24 | output |
| `CeStartReplication` | verified by every replication run | 2026-12-18 | output |
| Version, processor, storage, memory division and power, through `syncd device info` | verified: plausible values, not compared with the device's control panel | 2026-12-24 | output |
| Special folders; the installed program list; shortcuts; starting a program; configuration XML; setting the clock; registry backup and restore; memory division; killing programs | **no run on record** | | |

### Replication

| Capability | Result | Date | Record |
|---|---|---|---|
| Type discovery, subscription, id lists | verified | 2026-12-18 | output |
| Reading files (3 of 3, up to 460 KiB) | verified | 2026-12-18 | output |
| Reading contacts, appointments, tasks (7 records; 3 rebuilt byte for byte and confirmed by hash) | verified | 2026-12-19 | output |
| Creating, updating, deleting a scratch file (`rra-write selftest`, 11 of 11) | verified | 2026-12-18 | output |
| Acknowledging clears "changed" | verified | 2026-12-18 | output |
| `pim-selftest`, contact, appointment and task (11 of 11 each), on 1.0.0 | verified | 2026-12-24 | output |
| Interrupted self-test cleaned up from its journal | verified | 2026-12-22 | tree |
| More than 64 objects in one stream | **not run** | | |
| A recurring or all-day appointment, reading or writing | **not run** | | |

### Synchronisation, store, DAV

| Capability | Result | Date | Record |
|---|---|---|---|
| Canonical store and API on the host (`put`, `items`, `delete`, access by group) | verified | 2026-12-18 | output |
| Engine: read all four streams, acknowledge each kind | verified | 2026-12-20 | tree |
| Engine: an edit made on the device is picked up, each kind | verified | 2026-12-20 to 2026-12-22 | tree |
| Engine: an appointment and a task created over CalDAV (curl) reach the device; edited there, they come back with the same UID | verified | 2026-12-22 | tree |
| `syncd-store check` on a real store (40 blobs, sound) | verified | 2026-12-24 | output |
| `syncd-store backup` on a real store, and `check` of the copy | verified | 2026-12-24 | output |
| Engine: a run with nothing to do reads nothing again, all four streams | verified | 2026-12-24 | output |
| Engine: sending a delete | one appointment; the device confirmed it. Not looked at on the device, and no later run is recorded | 2026-12-24 | output |
| On the 1.0.0 build: the replication write check, and `syncd-dav-roundtrip.sh` (one event and one task created over CalDAV, edited on the device, same UID) | reported working | 2026-12-24 | report |
| Synchronising a device that has no partnership | **no run on record** | | |
| Engine: sending an edit of an existing appointment, made in a CalDAV client | verified (the run reports 1 updated) | 2026-12-24 | output |
| Thunderbird on another machine, CalDAV: appointments and tasks | reported working | 2026-12-24 | report |
| Engine: sending a contact | **no run on record** | | |
| A full run that finished `partial` | seen once, cause not recorded, two later runs ok | 2026-12-24 | output |
| Conflict policies `host` and `duplicate` | **not run** | | |
| DAVx5, Apple, Evolution; Thunderbird over CardDAV | **no run on record** | | |

### Partnerships and housekeeping

| Capability | Result | Date | Record |
|---|---|---|---|
| `syncd status`, `syncd sync types` | verified | 2026-12-18 | output |
| Reading the partnership slots, one in use and one never used (`show`, `show --raw`) | verified. The never-used slot answers error 87, which made the command fail on 2026-12-18; corrected | 2026-12-24 | output |
| A command that needs the admin role is refused without it | verified (`partnership delete`) | 2026-12-24 | output |
| `syncd partnership delete`, on the slot in use | verified: read back as empty, and the device reports no partner when it next connects | 2026-12-24 | output |
| Creating or selecting a partnership; `clean` | **no run on record** | | |
| `syncd rapi version` (with and without `sudo`), `syncd rapi files ls` | verified | 2026-12-24 | output |
| The other `syncd rapi` commands | **no run on record** | | |

### Device methods of the API (new in 1.0)

| Capability | Result | Date | Record |
|---|---|---|---|
| Reading: `device.info`, `device.system.info`, `device.files.list` of the top folder, `device.files.get` of a small file, `device.registry.get` | verified | 2026-12-24 | output |
| Reading: `device.capabilities`, `device.registry.list`, `device.databases.list` and `records` (paged), `partnership.list`, a 460 KiB file compared with the mounted copy | verified | 2026-12-24 | output |
| Reading: a large folder | **not run** | | |
| Operations: waiting for the result | verified by every `syncd-api run` | 2026-12-24 | output |
| Operations: cancelling a file read | verified | 2026-12-24 | output |
| Operations: a second request while a file read is pending is accepted and answered | verified | 2026-12-24 | output |
| Operations: progress of a running transfer, queueing behind a synchronisation, the device leaving during one | **not run** (simulated only) | | |
| `session.list`, `session.network` | verified; the network services agree with the configuration | 2026-12-24 | output |
| Session and network events; `session.reconnect` (experimental) | **not run** | | |
| Writing refused while `device_writes` is off | verified (`device.files.put`) | 2026-12-24 | output |
| Files: write, refuse to overwrite, overwrite, read back, delete | verified with a 6-byte file | 2026-12-24 | output |
| Registry: create a key, set, read back, delete it; the deleted key answers `not_found` | verified | 2026-12-24 | output |
| Reading the clock | verified: the device was 15 s behind the host | 2026-12-24 | output |
| Setting the clock; writing database records | **not run** | | |
| Changing partnerships through the API | **not run** | | |

The checklist is [API_DEVICE_HARDWARE_TEST.md](API_DEVICE_HARDWARE_TEST.md).

## Adding a result

Run the matching checklist ([README.md](README.md)), then change the row: result, date, equipment id if it is not A, and
the record. Keep the output with the project, for example `docs/hardware-tests/logs/<date>-<topic>.txt`, after
removing personal data, and change the record to *output*. Then update [../KNOWN_LIMITATIONS.md](../KNOWN_LIMITATIONS.md)
and [../SYNCE_COMPATIBILITY.md](../SYNCE_COMPATIBILITY.md).
