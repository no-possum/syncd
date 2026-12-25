# RAPI: the device's remote API

RAPI is how a host calls Windows CE functions on the device. Syncd implements the first version of the protocol
(RAPI1), the one Windows CE 3.0 speaks, from the published source of SynCE's librapi2. The version used by Windows
Mobile 5 and later (RAPI2) is not implemented.

## Layers

| Layer | Source | Job |
|---|---|---|
| Wire | `rapi/wire/` | framing (`u32` length, then the body) and little-endian marshalling, with a size limit on frames |
| Session | `rapi/session/` | connect to TCP 990, password check, one request and one reply at a time |
| Operations | `rapi/ops/` | one C function per device function, grouped by family |
| Public API | `syncd/device_api*.c` | the `device.*` and `partnership.*` methods, over the operations above |
| Tools | `rapi/tools/` | the `rapi-*` programs and `rapi-fuse` |

Every user opens its own session. The device accepts several at once: the folder mount, a tool and a sync run have
worked side by side on a Jornada 720. One session must not be used by two threads.

A device with a password expects it on this connection too, encoded with the key learned on the control connection.

## Operations

| Family | Header | Functions | On hardware |
|---|---|---|---|
| Files | `file_ops.h` | find, attributes, create, read, write, seek, size, truncate, delete, copy, move, directories, file times | reading and writing verified 2026-10-07, directly and through the folder mount |
| Databases (CEDB) | `cedb_ops.h` | enumerate, information by id, open, seek, read, create and delete databases, write and delete records | reading verified 2026-10-11 to 2026-10-13; writing verified 2026-12-18 (16 of 16 checks) |
| Registry | `registry_ops.h` | open, query, enumerate, create, set, delete | reading, setting a number, and deleting a key verified (2026-12-24); creating a new key reported working, no output kept |
| Invoke | `invoke_ops.h` | call a function in a device DLL, buffered or as a stream | both modes verified 2026-10-03 |
| Version | `version_ops.h` | `CeGetVersionEx` | verified |
| System | `system_ops.h` | store, system, power and memory information, special folders, start a process, shortcuts, clock, registry backup and restore, configuration XML, kill all programs, start replication | `CeStartReplication` verified, and storage, processor, power and memory information (2026-12-24); the rest is source-derived and tested against a fake device |

Sources for the last column are in [../hardware-tests/HARDWARE_MATRIX.md](../hardware-tests/HARDWARE_MATRIX.md).

### Writes are gated

A destructive registry or database call takes a policy argument (`reg_policy_t`, `cedb_policy_t`) and sends nothing
unless the policy allows it. Tools set the policy from `--allow-write`, `--allow-delete` and `--allow-danger`; the API from `[api] device_writes` and the
caller's role. The
`_verified` variants read the value back and compare.

## CEDB: what is confirmed and what is assumed

| Item | Status |
|---|---|
| Enumeration both ways, information by object id, open by id and by name, sorted open, seeks | seen on the device |
| Property types string, blob, `UI4`, `I2`, `I4`, `FILETIME` | seen on the device |
| Property types `BOOL`, `UI2`, `R8` read back after a write | covered by the write self-test, which passed |
| Exact framing of "end of data" | assumed from the original source |
| Information by id for records and files, not databases | assumed from the original source |
| Seeking by property value | not carried by the protocol; not offered |

The wire format of the write calls, and where Syncd differs from the original on purpose, is in
[../design/CEDB_WRITE_WIRE_NOTES.md](../design/CEDB_WRITE_WIRE_NOTES.md).

## CeRapiInvoke: running your own code on the device

`invoke_ops.h` is the reference; these are the points that surprise people. They were observed on a Jornada 720.

* The payload is opaque. Syncd does not swap or frame it. Pack integers explicitly with `rapi_pack_u32()` and its
  siblings instead of copying C structures.
* **Buffered mode**: one request, one reply. `executed == false` means the device sent no results at all, which is what
  a missing function looks like. If it did run, check the function's own `HRESULT` in `return_value`.
  Choose the timeout for the function: it runs between the request and the reply.
* **Stream mode**: the device acknowledges that the call started (0) or did not (for example `0x78` for a missing
  function). After that the connection is a raw pipe that belongs to your function. The host gets no signal when the
  function returns, so your own protocol must say so. Then `rapi_invoke_stream_detach()` gives the RAPI session back.
* DLL paths accept `\` or `/`.

`rapi-invoke` does the same from the command line.

## Functions the original had and Syncd does not

`CeFindAllFiles` (0x09), `CeSetDatabaseInfo` (0x14) and `CeCheckPassword` (0x34). Syncd lists directories with
find-first and find-next. See [../SYNCE_COMPATIBILITY.md](../SYNCE_COMPATIBILITY.md).
