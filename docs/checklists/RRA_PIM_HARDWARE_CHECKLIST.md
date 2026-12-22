# RRA PIM read: hardware checklist (Jornada 720)

Purpose: get the first real Contact, Appointment and Task payloads off the
device, and find out where the decoders (built from librra, unverified on
CE 3.0) are wrong. Design note: `docs/RRA_PIM_READ.md`.

Everything here is read-only for the device. The tools send the same three RRA
read commands as the File run you already did, plus one registry read.

**Privacy.** Captured PIM payloads are your address book and calendar. Steps 1
to 5 use scratch records you create for the test, so that what you upload
contains nothing personal. Step 6 says what is safe to share from real records.

## 0. Build

```
cmake -S . -B build && cmake --build build -j4
ctest --test-dir build --output-on-failure
```

- [ ] ctest passes (62 tests on the combined write + PIM + API tree;
      the three DCCM suites need `syncd` stopped).
- [ ] `build/rra-pull` and `build/rra-pim-decode` exist.

## 1. Create scratch records on the Jornada

Type these on the device, exactly, so the decoded output can be compared field
by field. Use obviously fake values.

**Contacts**
- [ ] C1 "everything": fill every field the Contacts app offers. Suggested:
      name `Dr. Zztest Q. Fieldcheck Jr.`, company `Zz Widgets`, department
      `Dept-D`, job title `Title-T`, office `Office-O`, each phone field with a
      different number (`555-0101`, `555-0102`, ...), three e-mail addresses,
      home / work / other address with a distinct street, city, state, zip and
      country each, web page, birthday `10 Dec 1975`, anniversary `30 Jun 2001`,
      spouse, assistant, children, a category, and a typed note of two lines.
- [ ] C2 "minimal": only a first and last name.
- [ ] C3 "company only": only a company name.
- [ ] C4 "non-ASCII": a name with an accented letter (e.g. `Zoë`) and a note
      containing `café €5`.
- [ ] C5 (if the device lets you): a contact whose note is a drawing / ink.

**Appointments** (note the exact date and time you enter for each)
- [ ] A1 timed, single: subject, location, 90 minutes, reminder 15 minutes,
      marked private, a typed note, a category.
- [ ] A2 all-day, one day.
- [ ] A3 all-day, three days.
- [ ] A4 weekly on one weekday, no end. Then delete one occurrence and move
      another occurrence to a different time with a different subject.
- [ ] A5 daily, every 2 days, ends after 10 occurrences.
- [ ] A6 monthly on a day of the month, ending on a date about 5 months later
      (choose dates on both sides of a daylight-saving change).
- [ ] A7 monthly on "the first Monday" (or whatever nth-weekday form it offers).
- [ ] A8 yearly.
- [ ] A9 status "free" (or tentative / out of office), no reminder.

**Tasks**
- [ ] T1 open: subject, high priority, start date, due date, reminder, note, category.
- [ ] T2 completed.
- [ ] T3 no dates, low priority.
- [ ] T4 (if the device offers it) a recurring task.

Write down which object is which; a photo of each record's edit screen works.

## 2. Pull them (read-only)

```
rra-pull <device-ip> --stream Contact --stream Appointment --stream Task \
    --store ./rra-capture --canon ./syncd-canon \
    --trace rra-trace-pim.txt --list --describe | tee pim-run-1.txt
```

Report:
- [ ] The line `device time zone (registry): ...`. Is the zone right? If it
      says "not readable" or "does not parse", note the byte count it printed.
- [ ] For each stream: `objects: N requested, N retrieved, N persisted`. Were
      objects that the inventory called "unchanged" actually delivered?
- [ ] `STOP markers`, `0 device errors, 0 missing`.
- [ ] Wire totals: `data channel: ... 0 bytes sent (must be 0)` and
      `messages refused by the read-only gate: 0 (must be 0)`.
- [ ] Each object's `UNVERIFIED decode:` line: ok / partial / failed.
- [ ] If the run fails outright for a PIM stream but still works for
      `--stream File`, that is the most important finding: send the trace.

## 3. Decode offline and look

```
rra-pim-decode --store ./rra-capture --dump --print > pim-decode.txt
```

For every scratch record, compare three things: the device screen, the
property dump, and the decoded vCard / iCalendar.

- [ ] Record header: `N properties declared, N parsed, header word 0x00000000,
      0 trailing byte(s)`. Anything else, or `PARSE STOPPED`, is a layout
      difference: report it verbatim.
- [ ] `(not in the id table)` properties: list the id, type and (for scratch
      records) the value, and which field you think it is.
- [ ] Any `warning:` line.

Contacts (C1 mainly)
- [ ] Every field you typed appears in the vCard, under the right property.
- [ ] Which field shows up as `FN` (full name)? Is there a 0x4013 property?
- [ ] Job title arrives as `TITLE`.
- [ ] Birthday and anniversary dates are the dates you typed (not a day off).
      In the dump, is their time of day 00:00:00?
- [ ] Note: correct text, both lines. C4: `café €5` intact?
- [ ] C5: reported as ink, not as garbage text.

Appointments
- [ ] A1: DTSTART / DTEND, converted to your local time, match what you typed.
      Reminder, private, note, category present.
- [ ] A2, A3: `DTSTART;VALUE=DATE` is the right day and `DTEND` is the day
      after the last day. In the dump: the start's time of day, and the raw
      duration value (librra expects 1 for one day, 2881 for three).
- [ ] A4: `RRULE` right; the deleted occurrence is an `EXDATE` with the right
      date; the moved one is a second `VEVENT` with `RECURRENCE-ID`, the new
      time and the new subject.
- [ ] A5 to A8: the `RRULE` says what you entered (interval, weekdays, day of
      month, COUNT / UNTIL). A6: is `UNTIL` on the right day?
- [ ] A9: `TRANSP` / `X-MICROSOFT-CDO-BUSYSTATUS` right, no `VALARM`.
- [ ] If any recurrence came out as "not understood", send that record's dump:
      the first bytes of the 0x4015 blob tell us the layout.

Tasks
- [ ] T1: SUMMARY, PRIORITY:1, DTSTART, DUE on the right days, VALARM, note.
- [ ] T2: `STATUS:COMPLETED`, completion date right.
- [ ] T3: no dates, `PRIORITY:9`.
- [ ] T4: what properties does a recurring task carry?

## 4. Canonical store and repeatability

- [ ] `ls ./syncd-canon/<device>/contacts` etc.: one `.meta` per object, a
      `.vcf` / `.ics` for each decoded one.
- [ ] Run the step 2 command again. The summary line should say every item is
      `unchanged`, and the UIDs in the `.meta` files should be the same.
- [ ] Edit one scratch contact on the device, pull again: that one item is
      rewritten with the SAME uid. Does the inventory now call it "changed"?
- [ ] `rra-pim-decode --store ./rra-capture --canon ./syncd-canon2` (a fresh
      directory) rebuilds the decoded items from the raw capture alone.

## 5. Did the device change?

- [ ] The scratch records look the same on the device afterwards.
- [ ] A second inventory (`--inventory-only`) reports the same states as
      before the pull (PIM objects were "unchanged" on 2026-12-18).

## 6. What to send back

Scratch records only:
- [ ] `pim-run-1.txt`, `pim-decode.txt`
- [ ] the files under `rra-capture/<device>/Contact`, `Appointment`, `Task`
      that belong to scratch records (`<id>.meta` and `<id>-*.bin`). These
      become the first real fixtures.
- [ ] `rra-capture/<device>/_device/TimeZoneInformation.bin`
- [ ] `rra-trace-pim.txt` ONLY if all records on the device at the time were
      scratch records; the trace contains every object that was pulled.
- [ ] your notes / photos of what each scratch record contains.

Real records, if you want a wider sample without sharing content:
```
rra-pim-decode --store ./rra-capture --no-summary > pim-real-status.txt
```
This prints object ids, ok / partial / failed, and the notes (property ids,
types and numeric values such as a duration or a time of day). It prints no
names, subjects, text or numbers from the records. Skim it before sending.

## 7. Not covered here

- More than 64 objects in one stream (multi-batch requests).
- Inbox (the fourth PIM-ish datastore): no decoder, not requested.
- Anything that writes to the device.

## Follow-up after the 2026-12-19 run

The first run answered most of the layout questions (design note, section 9).
Three things are still needed, in order of value:

- [x] What the Jornada's Calendar shows for the two test appointments:
      answered 2026-12-19, around noon, so the stored 17:00 is UTC and the
      decode is right.
- [ ] Upload `./rra-capture/nada/_device/TimeZoneInformation.bin` (172 bytes,
      nothing personal). It shows which daylight-saving rule the device uses.
- [ ] Ink notes: upload the two scratch payloads whose notes were typed on the
      device, `./rra-capture/nada/Appointment/07000d1b-*.bin` and
      `./rra-capture/nada/Task/04002da6-*.bin`, and say exactly what each note
      contains (or that it is empty). Do not upload the "Me" contact.
- [ ] The records from section 1 that do not exist yet: an all-day event, a
      recurring event with a deleted and a moved occurrence, a contact with
      every field filled.
