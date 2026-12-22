# Syncd CalDAV / CardDAV server

Syncd can serve what it synchronises from a device to any standard calendar or
contacts application: Thunderbird, DAVx5 on Android, Apple Calendar and
Contacts, Evolution, vdirsyncer and others. It is a front end over the
canonical store (design document section 8.3), built into the `syncd` daemon.
It is **off by default**.

For each device the store knows, it offers three collections:

| Collection | Content | Address |
|---|---|---|
| Calendar | appointments, one VEVENT object each | `/dav/devices/<device>/calendar/` |
| Tasks | tasks, one VTODO object each | `/dav/devices/<device>/tasks/` |
| Contacts | vCard 3.0 | `/dav/devices/<device>/contacts/` |

A collection appears once the store has it, which is after the first sync of
that datastore. Before any sync a client can log in and simply finds nothing.

## Status

Built and tested on a PC only. **Not yet run on the Pi, and not yet tried with
Thunderbird, DAVx5, Apple or Evolution.** See "What is verified" at the end.

## Turning it on

1. Create a user (the file holds salted password hashes only, mode 0600):

       sudo mkdir -p /etc/syncd
       sudo syncd-dav-passwd add nana

2. In `/etc/syncd/syncd.conf`:

       [services.dav]
       enabled = true

3. Restart `syncd`. It logs `dav: CalDAV/CardDAV on http://127.0.0.1:8008/dav/`.

4. Check from the Pi itself:

       curl -u nana -X PROPFIND -H 'Depth: 1' http://127.0.0.1:8008/dav/devices/

All settings (`syncd.conf.example` has the same list):

| Key | Default | Meaning |
|---|---|---|
| `enabled` | `false` | serve DAV |
| `bind` | `"127.0.0.1"` | address to listen on; `"0.0.0.0"` or a LAN address serves other machines |
| `port` | `8008` | |
| `base_path` | `"/dav"` | where the service lives; `"/"` puts it at the top |
| `auth` | `"basic"` | `"basic"` = user list; `"none"` = no login, accepted only with a loopback bind |
| `users_file` | `"/etc/syncd/dav-users"` | |
| `realm` | `"Syncd"` | name in the client's password prompt |
| `read_only` | `false` | `true` = nobody can change anything over DAV |

An unknown key in `[services.dav]` is an error and DAV does not start, so a
typo cannot leave the server more open than intended. DAV needs `[api]
enabled = true`, because the API runtime is what opens the store.

## Users

    sudo syncd-dav-passwd add NAME [--read-only]   create or replace; asks for the password twice
    sudo syncd-dav-passwd passwd NAME              new password, same access level
    sudo syncd-dav-passwd remove NAME
    sudo syncd-dav-passwd list

`--file PATH` works on another file, `--password-stdin` reads the password from
standard input for scripts. A running `syncd` picks up changes by itself.
These users are separate from system accounts: a calendar password is never a
login password. Every user sees every device; a read-only user cannot change
anything. A failed login is logged with the client's address and answered
after a half-second pause.

## Setting up a client

Give the client the server address and the user name and password. Discovery
(`/.well-known/caldav`, `/.well-known/carddav`, the principal and the home
sets) does the rest.

| Client | What to enter |
|---|---|
| DAVx5 | "Login with URL and user name", base URL `http://<pi>:8008/` |
| Thunderbird | New Calendar > On the Network, location `http://<pi>:8008/`; New Address Book > CardDAV, same |
| Apple Calendar / Contacts | Other > CalDAV / CardDAV account, Advanced, server `<pi>`, port `8008`, no SSL, path `/dav/principals/<user>/` |
| Evolution | New Calendar / Task List / Address Book, type CalDAV / CardDAV, URL `http://<pi>:8008/` then "Find" |
| vdirsyncer | `type = "caldav"` / `"carddav"`, `url = "http://<pi>:8008/"` |

If a client wants the collection address itself, use the table at the top with
the device name percent-encoded (for example `Jornada%20720`).

## How changes travel

- **Device to client.** A sync writes the device's objects into the store. The
  collection's sequence number moves, so its CTag and sync token change and
  the client fetches what is new at its next refresh.
- **Client to device.** A PUT or DELETE is written to the store at once, with
  origin `dav` and the user's name, and is "pending for the device". The sync
  engine sends it to the device at the next sync. Until then the device does
  not have it. API clients get a `store.changed` event for it.
- **Both changed.** The `[store] conflict` policy decides, as for API writes.

The server stores what a client sends byte for byte and never rewrites it.
When the device later changes the same item, the PIM decoder regenerates the
text from the device record, so properties the device cannot hold are lost at
that point. That is the codec's job, not this server's.

## Serving the network

`bind = "0.0.0.0"` (or one LAN address) lets other machines connect. Syncd
then logs a warning, because **the connection is not encrypted**: with HTTP
Basic the password crosses the network in clear text with every request. That
is acceptable on a home LAN you trust and nowhere else.

For encryption, keep Syncd on loopback and put a TLS reverse proxy in front.
With Caddy, for example:

    pi.home.example {
        reverse_proxy 127.0.0.1:8008
    }

`auth = "none"` with a non-loopback bind is refused at start.

## What it supports

- `OPTIONS`, `PROPFIND` (Depth 0 and 1; `allprop`, `propname`, named
  properties), `GET`, `HEAD`, `PUT`, `DELETE`, `REPORT`, and `PROPPATCH`
  (answered, every property refused).
- ETags from store revisions: `If-Match`, `If-None-Match: *`, `If-None-Match`
  on GET. A lost update is a 412, never a silent overwrite.
- Reports: `calendar-query` (component, time range, property filters),
  `calendar-multiget`, `addressbook-query` (property filters, `anyof`/`allof`,
  limit), `addressbook-multiget`, `sync-collection` (RFC 6578, from the
  store's change cursor, with deletions and an optional limit).
- Discovery: `/.well-known/caldav` and `/.well-known/carddav`,
  `current-user-principal`, `calendar-home-set`, `addressbook-home-set`, CTag,
  sync-token, `supported-report-set`, `supported-calendar-component-set`,
  `current-user-privilege-set`.

## Limits to know about

- **No TLS** in Syncd itself (design decision 5: reverse proxy).
- **Collections are fixed**: one calendar, one task list and one address book
  per device. `MKCALENDAR`, `MKCOL`, `MOVE`, `COPY` and collection `DELETE`
  are refused. Names and colours cannot be changed on the server (clients keep
  their own).
- **One home per device.** With several devices the home-set properties list
  several homes. DAVx5 and Thunderbird handle that; Apple clients are known to
  use only the first. Unverified here.
- **Events and tasks are separate collections.** An event PUT into the task
  list (or the reverse) is refused, as is an object mixing both.
- **Item names.** An item's address is `<store id>.ics` or `.vcf`. A client's
  own file name is kept when it is a valid store id (letters, digits, `. _ @
  -`, up to 128). Any other name is mapped to `x-<hash>`; the item then lists
  under the mapped name, which a client sees as "renamed by the server".
- **A store id is unique across the whole store**, not per collection: the
  same name in two collections is refused with 409.
- **Time-range queries are approximate, always towards "matches".** Times that
  are not in UTC (TZID, floating, all-day) are compared with 14 hours of slack
  because VTIMEZONE is not interpreted. Recurrence rules with FREQ, INTERVAL,
  COUNT, UNTIL and a plain weekly BYDAY are expanded; richer rules match from
  their start to their UNTIL; EXDATE is ignored. A client may get a few
  objects it did not need; it never misses one.
- **Negated text filters match an absent property** (a task with no STATUS
  line counts as "not CANCELLED"). Text matching ignores ASCII case only.
- `calendar-data` and `address-data` always return the whole object; `expand`
  and partial retrieval are ignored. No free-busy report, no scheduling.
- **UID uniqueness inside a collection is not checked** beyond the item name.
- **Sync tokens after pruning.** If the store's tombstones are pruned, a
  client holding an older token would not hear about those deletions. Nothing
  prunes today. A token from a wiped and recreated store is refused when its
  number is ahead of the new store; otherwise the client may need one manual
  full refresh.
- At most 32 connections at a time, 8 MiB per request, 1 MiB per item, 60 s
  idle timeout.

## Differences from the design document (section 8.3)

- Devices live under `/dav/devices/<device>/` and users under
  `/dav/principals/<user>/` (the design had `/dav/<device>/`), so a device
  name can never collide with a fixed path.
- User management is a separate tool, `syncd-dav-passwd`, not `syncd dav user
  add`, so the CLI's move onto the API is not disturbed. It can be folded in
  later.
- The server calls the store directly and reports changes to the API core
  with `syncd_api_notify_store_changed`. The API core today is a JSON-RPC
  dispatcher with no in-process C call per operation; when it gains one, the
  two store calls here are the only places to switch.
- Time-range queries read each object instead of using the store's date index
  (see the limits above for why).

## Source layout

    dav/dav_xml.{h,c}      XML reader for request bodies, text buffer
    dav/dav_http.{h,c}     HTTP/1.1 listener, thread per connection
    dav/dav_auth.{h,c}     PBKDF2-SHA256 passwords, user file, Basic auth
    dav/dav_ical.{h,c}     iCalendar/vCard reader for validation and filters (not a codec)
    dav/dav_config.{h,c}   [services.dav]
    dav/dav_server.{h,c}   resources, properties, methods, reports
    dav/dav_runtime.{h,c}  what syncd/main.c calls
    dav/tools/             syncd-dav-passwd, syncd-dav-serve (test tool)
    dav/tests/             five ctest suites; clients/ has the real-client scripts

No new dependency: HTTP, XML and PBKDF2 are in-tree, on the SHA-256 the tree
already has. A ctest guard (`dav_decoupled`) keeps `dav/` free of RRA, RAPI,
codec and API includes.

## Trying it without a device

    syncd-dav-serve --store /tmp/davtest --port 8008 --no-auth --seed "Test PDA"

runs the same server on a scratch store with empty collections for a device
called "Test PDA". Use a scratch directory, never `/var/lib/syncd` while
`syncd` runs.

## What is verified

| | Status |
|---|---|
| Unit and integration suites (`dav_xml`, `dav_auth`, `dav_ical`, `dav_http`, `dav_server`), also under ASan/UBSan | pass on x86-64 |
| python `caldav` client library: discovery, events, tasks, time-range search, sync tokens, read-only user | pass (`dav/tests/clients/client_caldav.py`) |
| vdirsyncer: discovery and two-way sync of calendar, tasks and contacts | pass (`dav/tests/clients/run_vdirsyncer.sh`) |
| curl | pass |
| Requests shaped like DAVx5, Thunderbird, Apple and Evolution (25 cases) | answered as expected, but the requests were written from those clients' known behaviour, **not captured from them** |
| The real DAVx5, Thunderbird, Apple Calendar/Contacts, Evolution | **not tried** |
| Build and run on the Pi 5 (arm64, Trixie) | **not tried** |
| Inside the daemon with a real device's data | **not tried** |
