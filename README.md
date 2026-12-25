# Syncd

Syncd connects Windows CE handhelds of the HP Jornada 720 generation to a modern Linux machine. Put the device in its cradle and
its files, contacts, calendar and tasks are copied into a store on the host. From there you can use them in calendar and contacts
applications over CalDAV and CardDAV, from the command line, or from your own programs.

It is one background service written in C, with no desktop to install. It is a new implementation of the protocols that the
[SynCE](https://sourceforge.net/projects/synce/) project worked out.

## What it does

* **Connects** a docked device by itself, over USB serial and PPP.
* **Synchronises** files, contacts, appointments and tasks, and can send changes back to the device.
* **Keeps** earlier and deleted versions in the store, follows your rule when both sides changed, and can be backed up while running.
* **Serves** calendar, tasks and contacts over CalDAV and CardDAV.
* **Mounts** the device's files as an ordinary folder.
* **Shares** the host's internet connection with the device, if you want that.
* **Offers an API** on a local socket, with events and a C client library.

## Before you start

* **Tested with one device:** an HP Jornada 720 (Windows CE 3.0) on a Raspberry Pi 5 running Debian. Other devices of that age may
  work; none has been tried. Windows Mobile 5 and later are not supported.
* **Writing to the device is off by default.** Take a backup before you turn it on.
* **CalDAV and CardDAV are not encrypted.** The server is off by default and then listens on this machine only.

[docs/KNOWN_LIMITATIONS.md](docs/KNOWN_LIMITATIONS.md) says plainly what has and has not been tried on a real device.

## Quick start

```
sudo apt install build-essential cmake pkg-config libsqlite3-dev libfuse3-dev ppp fuse3 nftables
cmake -S . -B build && cmake --build build -j4
sudo cmake --install build
sudo groupadd syncd && sudo usermod -aG syncd "$USER"          # then log out and in
sudo systemctl daemon-reload && sudo systemctl enable --now syncd
```

Dock the device, then:

```
syncd status            # the session, once it is ready
syncd sync now          # synchronise
syncd-api collections   # what is in the store
```

[docs/INSTALL.md](docs/INSTALL.md) explains each step, and [docs/GETTING_STARTED.md](docs/GETTING_STARTED.md) what to do next.

## Documentation

| For | Start with |
|---|---|
| using it | [docs/README.md](docs/README.md) |
| former SynCE users | [docs/SYNCE_COMPATIBILITY.md](docs/SYNCE_COMPATIBILITY.md) |
| writing programs | [docs/developer/API_CONCEPTS.md](docs/developer/API_CONCEPTS.md) |
| understanding or changing Syncd | [docs/architecture/OVERVIEW.md](docs/architecture/OVERVIEW.md), [docs/developer/BUILDING.md](docs/developer/BUILDING.md) |
| testing with a device | [docs/hardware-tests/README.md](docs/hardware-tests/README.md) |

Results from other device models are very welcome, good or bad.

## Licence

MIT, see [LICENSE](LICENSE). Syncd builds on the work of the SynCE project; its notices are in
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
