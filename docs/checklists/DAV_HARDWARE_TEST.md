# DAV server: checklist for the Pi

Nothing here writes to the Jornada. Part A needs no device at all. Please send
back the outputs marked **send**.

## A. Build and self-tests (no device)

    cmake -S . -B build && cmake --build build -j4
    ctest --test-dir build -R '^dav_' --output-on-failure

Expected: 6 tests pass (`dav_xml`, `dav_auth`, `dav_ical`, `dav_http`,
`dav_server`, `dav_decoupled`). **send** the ctest summary. `dav_auth` hashes
passwords on purpose slowly; if it takes more than a few seconds on the Pi,
say how long.

## B. Standalone server on a scratch store (no device)

    ./build/syncd-dav-serve --store /tmp/davtest --port 8008 --no-auth --seed "Test PDA"

In a second shell:

    curl -s -i http://127.0.0.1:8008/.well-known/caldav | head -3
    curl -s -X PROPFIND -H 'Depth: 1' http://127.0.0.1:8008/dav/devices/Test%20PDA/

Expected: `301` with `Location: /dav/`, then a listing with `calendar/`,
`tasks/` and `contacts/`. Stop it with Ctrl-C.

Optional, if Python is at hand (these are the two real-client runs done in
the cloud):

    python3 -m venv /tmp/davvenv && /tmp/davvenv/bin/pip install caldav vdirsyncer
    ./build/syncd-dav-serve --store /tmp/davtest2 --port 8008 --no-auth --seed "Test PDA" &
    /tmp/davvenv/bin/python dav/tests/clients/client_caldav.py http://127.0.0.1:8008/ x x
    VDIRSYNCER=/tmp/davvenv/bin/vdirsyncer sh dav/tests/clients/run_vdirsyncer.sh http://127.0.0.1:8008/ x x

Both end with `RESULT: PASS`. **send** the last line of each.

## C. Inside the daemon

1. Create a user and enable DAV:

       sudo mkdir -p /etc/syncd
       sudo ./build/syncd-dav-passwd add eli
       sudo ./build/syncd-dav-passwd list

   and in `/etc/syncd/syncd.conf`:

       [services.dav]
       enabled = true

2. Start `syncd` as usual. **send** the `dav:` log lines. Expected:
   `dav: CalDAV/CardDAV on http://127.0.0.1:8008/dav/ (login required)`.

3. Logins:

       curl -s -o /dev/null -w '%{http_code}\n' -X PROPFIND http://127.0.0.1:8008/dav/            # 401
       curl -s -o /dev/null -w '%{http_code}\n' -u eli:wrong -X PROPFIND http://127.0.0.1:8008/dav/  # 401, after a short pause
       curl -s -u eli -X PROPFIND -H 'Depth: 1' http://127.0.0.1:8008/dav/devices/                # 207

   **send** the third output. It lists one home per device the store knows.
   If the store has no PIM data yet, the home is there but has no
   `calendar/`, `tasks/` or `contacts/`: that is expected until a sync has
   put contacts, appointments or tasks into the store.

4. With PIM data in the store (after a sync with the sync engine):

       curl -s -u eli -X PROPFIND -H 'Depth: 1' "http://127.0.0.1:8008/dav/devices/<device>/contacts/" | head -c 2000
       curl -s -u eli "http://127.0.0.1:8008/dav/devices/<device>/contacts/<one id>.vcf"

   **send** both (a scratch contact, not a real one). The vCard should be the
   same text `syncd-api get <id>` shows for that item.

## D. A real client (the part that cannot be tested in the cloud)

Any one of these is a useful result; more is better.

1. To let another machine or phone connect, set `bind = "0.0.0.0"` in
   `[services.dav]` and restart. `syncd` logs a clear-text warning: this is
   for the home LAN only.
2. Add the account in the client (docs/SYNCD_DAV.md, "Setting up a client").
3. Please report for each client:
   - Did it find the calendar, the task list and the address book by itself
     from the bare server address?
   - Do the device's contacts, appointments and tasks show, with sensible
     names and times?
   - Create one scratch contact, one scratch event and one scratch task in
     the client. Then:

         syncd-api items <device> contacts    (and calendar, tasks)

     Do they appear, and does `syncd-api collections` show them as pending?
   - Edit and delete them again in the client. Do the store entries follow?
   - Anything the client complained about (error text or a screenshot).

   If a client fails, run `syncd` with `SYNCE_REVISITED_LOG_LEVEL=3`: every
   DAV request is then logged as `dav: METHOD /path from ADDRESS`. **send**
   those lines around the failure.

## E. Round trip to the Jornada (needs the sync engine and PIM writes)

Not testable until the PIM encoders land. When they have: create an event in
the client, sync, and check it on the Jornada; change it on the Jornada, sync,
and check the client picks up the change at its next refresh.
