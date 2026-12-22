# CEDB writes — install and hardware test checklist

Patch: `cedb-writes.zip` (changed files) / `cedb-writes.diff` (same change as a unified diff).

Adds CeCreateDatabase, CeDeleteDatabase, CeWriteRecordProps and CeDeleteRecord
to `rapi/ops/cedb_ops`, a unit test, and write commands plus a self-test in
`rapi-cedb`.

**Everything here is built from the original librapi2 source and tested
against a mock. None of it has touched a real device. Treat step 3 as the
first real evidence.**

## 1. Install

The zip holds full replacement files under `synce-revisited/`. From the
directory that contains your `synce-revisited/` tree:

    unzip -o cedb-writes.zip

Files: `rapi/ops/cedb_ops.c`, `rapi/ops/cedb_ops.h`, `rapi/tools/rapi-cedb.c`,
`rapi/tests/test_cedb_write_ops.c` (new), `docs/CEDB_WRITE_WIRE_NOTES.md` (new),
`README.md`, `CMakeLists.txt`.

`CMakeLists.txt` already includes the earlier `cmake-rapi-tests` patch, so
unzipping this one after (or instead of) that one is fine. If you use the
`.diff` instead, apply `cmake-rapi-tests.diff` first, then
`patch -p1 < cedb-writes.diff`.

## 2. Build and run the unit test on the Pi (no device needed)

With CMake:

    cmake -S synce-revisited -B build && cmake --build build -j4
    cd build && ctest -R cedb

Expect `cedb_ops`, `cedb_real_fixtures` and `cedb_write_ops` to pass.

Or by hand, from inside `synce-revisited/`:

    COMMON="support/log.c support/ioutil.c support/wstr.c rapi/wire/rapi_buffer.c \
            rapi/session/rapi_session.c rapi/ops/cedb_ops.c rapi/ops/file_ops.c \
            transport/auth/password_codec.c"
    gcc -std=c11 -O2 -Wall -o test_cedb_write_ops rapi/tests/test_cedb_write_ops.c $COMMON -lpthread
    ./test_cedb_write_ops
    gcc -std=c11 -O2 -Wall -o rapi-cedb rapi/tools/rapi-cedb.c rapi/tools/tool_creds.c $COMMON

- [ ] `All cedb write-family tests passed.` (the `[ERROR]` log lines above it are the tests provoking failures on purpose)

## 3. Hardware test

Device connected, PPP up, nothing else holding a RAPI session. Examples use
`192.168.131.129`; add your usual credential option (`-W` etc.).

**3a. Back up first (read-only).** These are the first database writes this
code has ever sent to the Jornada.

    ./rapi-cedb 192.168.131.129 dump-all --out ~/cedb-backup-before-writes --format json
    ./rapi-cedb 192.168.131.129 ls > ~/cedb-ls-before.txt

- [ ] backup written, database count noted (was 23)

**3b. Run the self-test.** It creates one scratch database, `SyncdSelfTest`
(type 31337), works only inside it, and deletes it at the end. It never opens
Contacts, Calendar, Tasks or any other existing database.

    ./rapi-cedb 192.168.131.129 selftest --allow-write --allow-delete 2>&1 | tee selftest.log

- [ ] ends with `selftest: 16 passed, 0 failed`

What each check proves:

| # | Check | Confirms |
|---|---|---|
| 1 | CeCreateDatabase returns an OID | opcode 0x0d, request field order |
| 2 | OidGetInfo shows name, type, 0 records, 1 sort order | name and sort spec arrived intact |
| 3 | open by OID | — |
| 4 | CeWriteRecordProps creates a record | opcode 0x11, header, buffer accepted |
| 5 | every value reads back | per-type encoding; also BOOL / UI2 / R8 on the read side |
| 6 | database reports 1 record | — |
| 7 | update 2 properties, same OID | update path, string growing in place |
| 8 | still 9 properties | update does not drop untouched properties |
| 9 | CEDB_PROPDELETE removes a property | delete flag honoured over RAPI |
| 10 | 8 properties left | — |
| 11 | second record gets a new OID | — |
| 12 | CeDeleteRecord | opcode 0x12 |
| 13 | seek to deleted record fails | record really gone |
| 14 | record count dropped | — |
| 15 | CeDeleteDatabase | opcode 0x0f |
| 16 | OID no longer a database | database really gone |

**3c. Confirm nothing else changed.**

    ./rapi-cedb 192.168.131.129 ls > ~/cedb-ls-after.txt
    diff ~/cedb-ls-before.txt ~/cedb-ls-after.txt

- [ ] no `SyncdSelfTest` in the list
- [ ] no differences other than ones you expect from normal device use (sizes or modified times of system databases can move on their own)

**3d. Persistence across a reset (optional but useful).**

    ./rapi-cedb 192.168.131.129 create-db SyncdKeepTest --type 31337 --allow-write
    # note the OID it prints, then:
    ./rapi-cedb 192.168.131.129 write @SyncdKeepTest --prop 1:str:"survives reset" --prop 2:ui4:42 --allow-write

Soft-reset the Jornada, reconnect, then:

    ./rapi-cedb 192.168.131.129 records <OID>
    ./rapi-cedb 192.168.131.129 delete-db <OID> --confirm-name SyncdKeepTest --allow-delete

- [ ] record still there after the reset with both values
- [ ] database deleted afterwards
- [ ] note whether `write @SyncdKeepTest` (open by name) worked — by-name open was still marked experimental; if it fails, use the OID instead and tell me

**3e. Duplicate name (optional).** Run the `create-db SyncdKeepTest` line twice
before deleting it.

- [ ] second create fails; note the code in brackets (expected `0x000000b7`)

## 4. If something fails

Send me `selftest.log` as is. A failed check prints the device's `last_error`
and, for read-back mismatches, the record exactly as the device returned it,
which is what I need to correct the encoding.

If the self-test stops early and leaves `SyncdSelfTest` behind, just run it
again: it removes a leftover with that exact name and type before starting.
Or remove it by hand with the `delete-db ... --confirm-name SyncdSelfTest`
line it prints.

## 5. Still unverified after a clean pass

- CeDeleteDatabase while a handle to that database is open (the tool never does this).
- Records near CE's size limits (64 KB per value, 128 KB per record).
- Writing into the real PIM databases. Not attempted on purpose; that belongs to the RRA/PIM work.
- CeSetDatabaseInfo is not implemented.
