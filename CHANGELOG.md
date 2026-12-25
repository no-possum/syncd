# Changelog

Versions follow [Semantic Versioning](https://semver.org/). The version is set
once, in `CMakeLists.txt`. The public API has its own version, reported by
`syncd.hello`: its minor number goes up for additions, its major number only when
something is removed or changes meaning.

## 1.0.0 - unreleased

First public release. API 1.0.

### Added

- Device connection over PPP on a USB-serial cradle: udev detection, password
  handling, session lifecycle, device profiles.
- RAPI: files, registry, databases, system information, and the device's files
  mounted as a folder (`rapi-fuse`).
- RRA synchronisation of files, contacts, appointments and tasks into a local
  store, and back to the device when enabled.
- Partnership and housekeeping commands (`syncd help`).
- Optional internet access for the device: forwarding, NAT and DNS.
- CalDAV and CardDAV server for the synchronised calendar, tasks and contacts.
- JSON-RPC API on a unix socket, with the `libsyncd-client` C library, the
  `syncd-api` tool and example programs. Besides the store and synchronisation
  it covers:
  - the connected device: `device.inspect`, `device.capabilities`, `device.info`,
    `device.system.info`, and reading its files, registry and databases
    (`device.files.*`, `device.registry.*`, `device.databases.*`);
  - changing the device: `device.files.put` and `delete`, `device.registry.set`
    and `delete`, `device.databases.record.put` and `delete`,
    `device.system.clock` and `set_clock`. These need `device_writes = true` in
    `[api]`, which is off by default;
  - partnerships: `partnership.list`, `get`, `create`, `use`, `delete`;
  - sessions: `session.list`, `get`, `status`, `network`, and the experimental
    `session.reconnect`;
  - long-running work as operations: `operation.list`, `get`, `status`, `read`,
    `cancel`. `sync.run` is one too, and can be cancelled;
  - events `operation.*`, `session.*` and `network.changed`.
- `syncd --version`, and `--version` in every command-line tool.
- MIT licence, third-party notices and a source provenance inventory.

### Changed since the development builds

- The API version is 1.0 (was 0.1). A client that asks for API major version 0 is
  refused, so rebuild programs linked with an earlier `libsyncd-client`.
- `syncd.service` and `syncd-service-check.sh` moved to `systemd/`.

### Fixed

- A RAPI file read could accept a reply longer than its buffer.
- A failed write to the store reports SQLite's error number and the system's
  reason, not only "disk I/O error".
- `syncd sync now` no longer counts items it only matched again after a
  partnership change as new; it shows them as "recognised".
- `syncd-store-import` no longer puts an old capture over synchronised data.
- `device.registry.*` answers `not_found` for a key that does not exist on a
  Jornada 720, and the partnership commands work on a device without partnership
  keys. The device answers both with error 87.
