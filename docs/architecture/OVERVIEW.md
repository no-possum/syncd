# Architecture overview

Syncd is one daemon, `syncd`, plus command-line tools and a C client library. The daemon owns the link to the
device, the canonical store and the interfaces other programs use. This page shows the parts and the rules
between them; each part has a page of its own.

```
  calendar / contacts apps        syncd-api, syncd CLI, your program
            |                                |
     CalDAV / CardDAV                 JSON-RPC, unix socket
            |                                |
         [ dav ]                          [ api ]
            \______________    ______________/
                           \  /
                        [ store ]      SQLite index + content files
                            |
                       [ sync engine ]----[ codecs: pim, file ]
                            |
                         [ rra ]            replication, TCP 5678 (device calls the host)
                            |
        [ rapi ]------------+               remote API, TCP 990 (host calls the device)
            |               |
     FUSE folder,     [ device session ]    DCCM control connection, TCP 5679 (device calls the host)
     rapi-* tools           |
                  [ connectivity manager ]  provider, pppd, addresses, network services
                            |
                     USB serial cradle
```

## The parts

| Part | Source | Job | Page |
|---|---|---|---|
| Connectivity | `connectivity/`, `transport/ppp/` | find a transport for a candidate device, bring an IP link up, take it down | [CONNECTIVITY.md](CONNECTIVITY.md) |
| Network services | `connectivity/network/` | addresses, forwarding, NAT, DNS for the device | [NETWORK_MANAGER.md](NETWORK_MANAGER.md) |
| Device session | `syncd/device_session.c`, `identity/`, `transport/control/`, `transport/auth/` | identify and authenticate the device, keep the session alive | [DEVICE_SESSION_LIFECYCLE.md](DEVICE_SESSION_LIFECYCLE.md) |
| RAPI | `rapi/` | the device's remote API: files, registry, databases, system functions | [RAPI.md](RAPI.md) |
| RRA | `rra/` | the replication protocol: what changed, fetch, acknowledge, write, delete | [RRA.md](RRA.md) |
| Sync engine | `sync/`, `syncd/sync_service.c` | one replication run between a device and the store | [SYNC_ENGINE.md](SYNC_ENGINE.md) |
| PIM codecs | `pim/` | device records to and from vCard and iCalendar | [PIM.md](PIM.md) |
| Canonical store | `store/` | every replicated object, its history and its change cursor | [STORE.md](STORE.md) |
| Partnerships and preferences | `sync/partnership.c`, `sync/sync_prefs.c`, `cli/` | the device's two partner slots; per-device stream switches | [PARTNERSHIPS.md](PARTNERSHIPS.md) |
| Device work | `syncd/operations.c`, `syncd/device_api*.c`, `syncd/session_service.c` | API methods that use the device, queued so that one runs per device at a time | [../developer/API_CONCEPTS.md](../developer/API_CONCEPTS.md#long-operations) |
| Public API | `api/`, `client/` | the function table every other program goes through | [../SYNCD_API.md](../SYNCD_API.md) |
| DAV server | `dav/` | CalDAV and CardDAV over the store | [DAV.md](DAV.md) |

`support/` holds byte order, UTF-16LE conversion, logging and blocking I/O helpers. `canon/` is a small file-based
store used only by `rra-pull --canon` and `rra-pim-decode`; the daemon does not use it.

## Rules between the parts

These are what keep the parts replaceable. The first three are checked by the test suite.

1. `rra/` does not include or link RAPI (ctest `rra_no_rapi_dependency`). The one call that needs both,
   starting replication on the device, is made by the caller.
2. `pim/` and `canon/` are pure: no RRA, no RAPI (ctest `pim_canon_decoupled`).
3. `dav/` sees the store and nothing else: no RRA, RAPI, codec or API include (ctest `dav_decoupled`). One file,
   `dav_runtime.c`, connects it to the daemon.
4. Nothing outside `store/` includes SQLite.
5. The store never calls a codec, and codecs never touch the store. `sync/sync_codec.c` is the only place they meet.
6. An object is acknowledged to the device only after the store has made it durable.
7. Device data is untrusted input: every length, count and offset from the wire is checked before use.

## Processes and connections

The daemon runs as root in the foreground; systemd supervises it. It starts `pppd` for each link, `rapi-fuse` for
each mounted device, and itself again for a housekeeping command that arrives through the API.

| Connection | Direction | Used by |
|---|---|---|
| TCP 5679 (DCCM) | device to host | device session: identity, password, keepalive |
| TCP 990 (RAPI) | host to device | every user of RAPI opens its own connection: the start-up check, `rapi-fuse`, the sync engine, API operations, `syncd` commands, the `rapi-*` tools |
| TCP 5678 (RRA) | device to host, two connections | a replication run, listening only while it runs |
| `/run/syncd/control.sock` | local, root only | the udev helper and the direct form of the CLI |
| `/run/syncd/api.sock` | local, by group | the public API |
| TCP 8008 | network, off by default | CalDAV / CardDAV clients |

## Two walks through the system

**A contact is edited on the device.** The next run subscribes to the enabled streams over RRA. The device lists the
contact as changed. The engine fetches the record, the PIM codec turns it into a vCard, and the store keeps both
forms and raises the collection's sequence number. After the store's checkpoint the engine acknowledges the object.
The API sends `store.changed`; a CardDAV client sees a new sync token.

**An event is created in a calendar application.** The DAV server stores the text as sent and marks the item pending.
At the next run, if `[sync] push` and `push_pim` are on, the codec encodes it as a device record, the engine sends it
over RRA, records the object id the device assigned, reads the record back and keeps that as the item's device form.
With the switches off, the item stays pending and the run says so.
