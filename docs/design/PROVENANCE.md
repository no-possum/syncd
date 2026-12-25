# Source provenance

Where Syncd's code comes from, checked on 2026-12-24 for the 1.0.0 release.
This is an engineering inventory, not legal advice.

## Result

- No copied or adapted code from **synce-sync-engine 0.15** (GPL v2) was found.
- Material adapted from **librra 0.14** and **synce-core** is MIT licensed. Its
  notices are in `THIRD_PARTY_NOTICES.md`.
- The tree can therefore be released under MIT.

## How it was checked

The source files were compared with librra 0.14, synce-sync-engine 0.15 and
synce-core 0.17 (the later home of the librapi2, libsynce and device-manager
sources that comments here cite; those comments refer to librapi2 0.15, which
was not compared separately).

1. Runs of identical code tokens, comments removed and runs that
   mostly repeat one token ignored. Against sync-engine there is no shared run
   of 12 tokens. At 9 tokens the only matches are the list of
   weekday codes (`"MO","TU",...`) and a run of zero arguments.
2. Shared seven-word phrases in all text, comments included. Against
   sync-engine: only the standard XML declaration and `%02x` format strings.
3. By reading, because a C rewrite of Python shares no tokens: every place that
   cites sync-engine, and the recurrence code on both sides.

Limits: this finds copying and close adaptation. It cannot show what an author
had read, and sync-engine was open as a reference while Syncd was written.

## Components

| Component | Source | Class | Treatment |
|---|---|---|---|
| `support/`, `connectivity/`, `identity/`, `store/`, `api/`, `client/`, `dav/`, `canon/`, `cli/`, `syncd/` | Syncd | original (`identity/` and `support/` cite SynCE for behaviour) | MIT |
| `sync/` except `partnership.*` | Syncd | original | MIT |
| `sync/partnership.*` | librra `matchmaker.c` | reimplemented: registry keys and write order | MIT, notice kept |
| `rapi/wire`, `rapi/session`, `rapi/ops` | synce-core `lib/rapi` | reimplemented from the source: opcodes, field order, some names | MIT, notice kept |
| `transport/control`, `transport/auth`, `transport/ppp` | synce-core device manager, `password.c`, `synce-serial-chat.c` | reimplemented from the source | MIT, notice kept |
| `udev/85-syncd.rules.in` | synce-core `85-synce.rules.in` | **adapted**: match lines nearly unchanged | MIT, notice kept |
| `udev/syncd-udev-notify.c` | synce-core udev scripts | reimplemented (C instead of scripts) | MIT, notice kept |
| `rra/wire`, `rra/protocol`, `rra/replication`, `rra/transport` | librra `rrac.c`, `syncmgr.c` | reimplemented from the source: message layouts, some field names | MIT, notice kept |
| `pim/` | librra `lib/` converters, `*_ids.h`, `recurrence_pattern.c` | reimplemented: property ids, record and recurrence layout | MIT, notice kept |
| `rra/store/rra_sha256.c` | the published SHA-256 algorithm | original | MIT |

## What came from sync-engine (GPL v2)

Facts about the protocol, not code:

| Where | Fact | Why it is not adapted code |
|---|---|---|
| `rra/replication/rra_file_object.*`, `rra/tools/rra-pull.c` | a File object is a type word, a NUL-terminated UTF-16 path, then the bytes; `0x10` marks a directory, `0x20` a file | a data layout, since confirmed on a Jornada 720; the C code is structured differently and adds validation the Python lacks |
| `rra/replication/rra_write_runs.*`, `rra/tools/rra-write.c` | an object can be fetched before it is acknowledged | an ordering of protocol messages |
| `sync/partnership.h` | sync-engine reads the same registry keys as librra | a cross-reference; the implementation follows librra |
| `rra/session/rra_session.h` | port 5678 | a port number, also in librra |

The recurrence code was checked separately because both projects have some.
sync-engine expands rules by intersecting lists of time spans; `dav/dav_ical.c`
tests one range with date arithmetic and `pim/pim_recurrence.c` converts
librra's binary layout. They share no structure.

## Test data

| File | Origin |
|---|---|
| `pim/tests/librra_golden.inc`, bytes in `rra/tests/test_rra_write_wire.c` | output of librra 0.14, run unmodified (MIT) |
| `rra/tests/golden/librra_write_harness.c.txt` | Syncd's harness; includes librra's `rrac.c` by path and contains none of it |
| `GOLDEN_*` in `rapi/tests/test_cedb_write_ops.c` | output of librapi2's marshaller (MIT); the marshaller is not in the tree |
| `pim/tests/device_fixtures.inc`, `rapi/tests/test_cedb_real_fixtures.c`, two captures in `test_cedb_write_ops.c` | records read from a Jornada 720. They include a short factory-installed HP support contact (about 150 characters of HP's text), kept because the tests check exact bytes. No personal data. |
| all other fixtures | synthetic |

## Not to be published with the source

The Jornada ROM dump and anything disassembled from it (`cefobj.dll`) are
Microsoft's and HP's. The reference copies of sync-engine files are GPL v2.
None of these is in the tree.
