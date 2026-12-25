# DAV server internals

How the embedded CalDAV / CardDAV server fits into the daemon. Setting it up, the clients, and the full list of
supported requests and limits are in [../SYNCD_DAV.md](../SYNCD_DAV.md).

## Place in the daemon

`dav/` is a front end over the [store](STORE.md). It does not know that a device exists beyond the name on a
collection. `dav_runtime.c` is the one file that touches the daemon: it reads `[services.dav]`, takes the open store from
the API runtime, and starts the listener. That is why the server needs `[api] enabled`.

| File | Job |
|---|---|
| `dav_http` | HTTP/1.1 listener, one thread per connection, at most 32 |
| `dav_auth` | user file, PBKDF2-SHA256, HTTP Basic |
| `dav_xml` | reader for request bodies; refuses document type declarations |
| `dav_ical` | reads iCalendar and vCard for validation and filters; it converts nothing |
| `dav_server` | resources, properties, methods and reports |
| `dav_config`, `dav_runtime` | configuration and start-up |

HTTP, XML and password hashing are in the tree, so the server adds no dependency.

## How DAV concepts map to the store

| DAV | Store |
|---|---|
| Home set | one per device: `/dav/devices/<device>/` |
| `calendar`, `tasks`, `contacts` collection | the device's collection of that kind; appears after its first synchronisation |
| Resource `<uid>.ics`, `<uid>.vcf` | the item with that UID |
| ETag | the item's `rev` |
| CTag, sync token | the collection's sequence number |
| `PUT`, `DELETE` | a store write with origin `dav`, pending until a run sends it |
| `sync-collection` | the store's change feed, tombstones included |

A `PUT` stores the client's text byte for byte. After a successful write the server tells the API core, which sends
`store.changed` to subscribers.

## What it does not decide

Whether a change reaches the device is decided by `[sync]` and the [sync engine](SYNC_ENGINE.md), and how text becomes a
device record by the [PIM codecs](PIM.md).

## Differences from the design document

Compared with [../design/SYNCD_API_AND_STORE_DESIGN.md](../design/SYNCD_API_AND_STORE_DESIGN.md), section 8.3:

- Devices live under `/dav/devices/<device>/` and users under
  `/dav/principals/<user>/` (the design had `/dav/<device>/`), so a device
  name can never collide with a fixed path.
- User management is a separate tool, `syncd-dav-passwd`, not `syncd dav user
  add`.
- The server calls the store directly and reports changes to the API core
  with `syncd_api_notify_store_changed`. The API core today is a JSON-RPC
  dispatcher with no in-process C call per operation; when it gains one, the
  two store calls here are the only places to switch.
- Time-range queries read each object instead of using the store's date index
 ; the reason is under "Limits to know about" in the user page.
