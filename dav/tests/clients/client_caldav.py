#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Drives the Syncd DAV server with the python `caldav` client library
(https://github.com/python-caldav/caldav), the way a calendar application would:
discovery from the bare server address, then events and tasks end to end.

    pip install caldav
    python3 client_caldav.py http://127.0.0.1:8008/ USER PASSWORD

Exits 0 when every step passed. It creates and deletes its own scratch items
(UIDs starting with "syncd-clienttest-") and leaves everything else alone.
"""
import sys
from datetime import datetime, date, timedelta, timezone

import caldav

url, user, password = sys.argv[1], sys.argv[2], sys.argv[3]
failures = []


def check(name, ok, detail=""):
    print(("PASS  " if ok else "FAIL  ") + name + (("   " + str(detail)) if detail and not ok else ""))
    if not ok:
        failures.append(name)


client = caldav.DAVClient(url=url, username=user, password=password)
principal = client.principal()
check("discovery: principal found", principal is not None and "/principals/" in str(principal.url), principal.url)
calendars = principal.calendars()
names = sorted(str(c.get_display_name()) for c in calendars)
check("discovery: calendars listed", len(calendars) >= 2, names)
events_cal = next((c for c in calendars if "VEVENT" in c.get_supported_components()), None)
tasks_cal = next((c for c in calendars if "VTODO" in c.get_supported_components()), None)
check("discovery: an event calendar and a task list", events_cal is not None and tasks_cal is not None, names)
if not events_cal or not tasks_cal:
    sys.exit(1)
print("      events:", events_cal.url)
print("      tasks: ", tasks_cal.url)

# start clean
for cal in (events_cal, tasks_cal):
    for obj in cal.objects(load_objects=True):
        if "syncd-clienttest-" in obj.data:
            obj.delete()

token0 = events_cal.objects_by_sync_token(load_objects=False).sync_token
check("sync-collection: initial token", bool(token0), token0)

start = datetime(2026, 12, 24, 18, 0, tzinfo=timezone.utc)
ev = events_cal.save_event(uid="syncd-clienttest-ev1", dtstart=start, dtend=start + timedelta(hours=1),
                           summary="Client test dinner")
check("event: created", ev is not None and ev.url is not None)
weekly = events_cal.save_event(uid="syncd-clienttest-ev2", dtstart=datetime(2026, 1, 5, 9, 0, tzinfo=timezone.utc),
                               dtend=datetime(2026, 1, 5, 9, 30, tzinfo=timezone.utc), summary="Client test weekly",
                               rrule={"FREQ": "WEEKLY", "COUNT": 4})
allday = events_cal.save_event(uid="syncd-clienttest-ev3", dtstart=date(2027, 3, 1), dtend=date(2027, 3, 2),
                               summary="Client test all day")

fetched = events_cal.event_by_uid("syncd-clienttest-ev1")
check("event: found by UID", "Client test dinner" in fetched.data)

found = events_cal.search(start=datetime(2026, 12, 24, tzinfo=timezone.utc), end=datetime(2026, 12, 25, tzinfo=timezone.utc),
                          event=True)
uids = sorted(str(o.icalendar_component.get("uid")) for o in found)
check("calendar-query: time range finds the dinner only", uids == ["syncd-clienttest-ev1"], uids)
found = events_cal.search(start=datetime(2026, 1, 19, tzinfo=timezone.utc), end=datetime(2026, 1, 20, tzinfo=timezone.utc),
                          event=True)
uids = sorted(str(o.icalendar_component.get("uid")) for o in found)
check("calendar-query: third weekly instance is found", uids == ["syncd-clienttest-ev2"], uids)
found = events_cal.search(start=datetime(2026, 2, 9, tzinfo=timezone.utc), end=datetime(2026, 2, 10, tzinfo=timezone.utc),
                          event=True)
check("calendar-query: nothing after COUNT ran out", len(found) == 0, [o.url for o in found])
found = events_cal.search(start=datetime(2027, 3, 1, tzinfo=timezone.utc), end=datetime(2027, 3, 2, tzinfo=timezone.utc),
                          event=True)
uids = sorted(str(o.icalendar_component.get("uid")) for o in found)
check("calendar-query: all-day event found", uids == ["syncd-clienttest-ev3"], uids)

changes = events_cal.objects_by_sync_token(sync_token=token0, load_objects=False)
changed = sorted(str(o.url).rsplit("/", 1)[-1] for o in changes)
check("sync-collection: three new items since the token", len(changed) == 3, changed)
token1 = changes.sync_token

fetched.icalendar_component["summary"] = "Client test dinner, moved"
fetched.save()
again = events_cal.event_by_uid("syncd-clienttest-ev1")
check("event: update round-trips", "moved" in again.data)
changes = events_cal.objects_by_sync_token(sync_token=token1, load_objects=False)
check("sync-collection: one change after the edit", len(list(changes)) == 1, [str(o.url) for o in changes])
token2 = changes.sync_token

again.delete()
changes = events_cal.objects_by_sync_token(sync_token=token2, load_objects=False)
check("sync-collection: the deletion is reported", len(list(changes)) == 1)
try:
    events_cal.event_by_uid("syncd-clienttest-ev1")
    check("event: gone after delete", False)
except caldav.error.NotFoundError:
    check("event: gone after delete", True)

todo = tasks_cal.save_todo(uid="syncd-clienttest-td1", summary="Client test task", due=date(2026, 12, 31))
check("task: created", todo is not None)
pending = [t for t in tasks_cal.todos() if "syncd-clienttest-" in t.data]
check("task: listed as open", len(pending) == 1, len(pending))
todo.complete()
pending = [t for t in tasks_cal.todos() if "syncd-clienttest-" in t.data]
done = [t for t in tasks_cal.todos(include_completed=True) if "syncd-clienttest-" in t.data]
check("task: completed (no longer open, still stored)", len(pending) == 0 and len(done) == 1, (len(pending), len(done)))
check("task list holds no events", len(tasks_cal.events()) == 0)
check("event calendar holds no tasks", len(events_cal.todos(include_completed=True)) == 0)

try:
    tasks_cal.save_event(uid="syncd-clienttest-wrong", dtstart=start, dtend=start + timedelta(hours=1), summary="x")
    check("an event is refused in the task list", False)
except Exception as e:  # the library raises PutError/AuthorizationError depending on version
    check("an event is refused in the task list", True)

for cal in (events_cal, tasks_cal):
    for obj in cal.objects(load_objects=True):
        if "syncd-clienttest-" in obj.data:
            obj.delete()
left = [o for cal in (events_cal, tasks_cal) for o in cal.objects(load_objects=True) if "syncd-clienttest-" in o.data]
check("cleanup: scratch items removed", len(left) == 0, len(left))

print()
print("RESULT:", "PASS" if not failures else "FAIL: " + ", ".join(failures))
sys.exit(0 if not failures else 1)
