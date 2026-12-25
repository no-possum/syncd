# PIM encoding and decoding

How contacts, appointments and tasks travel between the device's own record format and vCard / iCalendar text.
The code is `pim/`: pure functions, bytes in and text out, with no knowledge of sockets or the store. The
[sync engine](SYNC_ENGINE.md) calls it through `sync/sync_codec.c`.

| Device datastore | Text |
|---|---|
| Contact | vCard 3.0 |
| Appointment | iCalendar 2.0, one `VEVENT` with its overrides |
| Task | iCalendar 2.0, one `VTODO` |

## The device record

A record is a count, a zero word, then that many properties. Each property starts with a 32-bit tag: the id in the
upper half, the type in the lower. Strings are NUL-terminated UTF-16; blobs carry a length. An id can appear twice with
two types. This is the "dbstream" format of librra, and a Jornada 720 uses it unchanged.

Notes are either single-byte text (Windows-1252, CR line ends) or Pocket Word *ink*, which starts with `{\pwi`. A note
typed on a Jornada 720 is stored as ink. Syncd has no ink converter: the note is kept in the raw form and
reported as a warning, and the text has no `NOTE` or `DESCRIPTION`.

## Reading

`pim_decode()` turns a record into text plus a status and a list of remarks:

| Status | Meaning |
|---|---|
| `ok` | every property was understood |
| `partial` | the text is usable; the remarks say what it leaves out |
| `failed` | the record could not be read; the raw form is kept |

Decoding always starts from the stored raw record, so it can be repeated without the device (`rra-pim-decode`).
Recurrence rules and exceptions are decoded from the device's recurrence blob, following librra; no recurring record from a
real device has been seen.

## Writing

```
pim_encode(kind, text, previous record or none, {time zone, start clock}) -> record, remarks, changed
```

The record is never rebuilt from the text alone:

1. the previous record is decoded to text;
2. each mapped field is taken from both texts in one canonical form;
3. only fields that differ become edits;
4. the result is the previous record, byte for byte, with the edited properties replaced, flagged empty or added.

So text that was not edited gives back the identical record and `changed == 0`. Properties Syncd does not map (ink
notes, reminder sounds, ids) survive any edit. A new object also gets the default values librra sets.

`partial` here means that part of the text has no place on the device: a fourth e-mail address, a photo, an alarm at an
absolute time. It stays in the store and is listed in the remarks.

The daemon writes these records only with `[sync] push` and `push_pim` on. After a write it reads the object
back and stores what the device now holds.

## What is not written

* **Recurrence.** A new recurring event, or a change to a repeat rule, its exceptions or overrides, is refused
  (`PIM_ERR_UNSUPPORTED`) and the item stays pending. Other edits of a recurring event work, because the
  recurrence blob is carried over untouched. No real recurring record from the device has been available to check
  against, and a malformed one could upset the device's calendar.
* **Ink notes.** Never produced. Text typed into the note replaces the ink; leaving the note out keeps it.

## Field mapping

**Contact.** FN 0x4013; N: last 0x3a11, first 0x3a06, middle 0x4024, prefix 0x4023, suffix 0x3a05; ORG: company 0x3a16,
department 0x3a18; TITLE 0x3a17; TEL by TYPE: WORK 0x3a08 then 0x4007, HOME 0x3a09 then 0x3a2f, CELL 0x3a1c, WORK+FAX
0x3a24, HOME+FAX 0x3a25, PAGER 0x4009, CAR 0x3a1e, X-RADIO 0x3a1d, X-ASSISTANT 0x4004 (no type means work); EMAIL 0x4083,
0x4093, 0x40a3; ADR: HOME 0x4040 to 0x4044, WORK 0x4045 to 0x4049, other 0x404a to 0x404e (street, city, region, postal code,
country); URL 0x4008; CATEGORIES 0x4005; BDAY 0x4001; X-ANNIVERSARY 0x4003; X-SPOUSE 0x400a; X-ASSISTANT 0x4002;
X-SYNCD-CHILDREN 0x4006; X-SYNCD-OFFICE 0x3a19; NOTE 0x0017.

Where a group has several slots, the n-th value in the text belongs to the n-th *occupied* slot of the previous record.
Editing the only e-mail address of a record that keeps it in slot 2 changes slot 2.

**Appointment.** SUMMARY 0x0037; LOCATION 0x4208; DESCRIPTION 0x0017; CATEGORIES 0x4005; CLASS 0x0004; TRANSP and
X-MICROSOFT-CDO-BUSYSTATUS 0x000f; DTSTART 0x420d; DTEND or DURATION 0x4213; timed or all-day 0x4215; the first VALARM with a
lead time before the start 0x4503 and 0x4501.

**Task.** SUMMARY 0x0037; DESCRIPTION 0x0017; CATEGORIES 0x4005; CLASS 0x0004; PRIORITY 0x0026 (1 to 4 high, 0 and 5 normal, 6 to 9
low); DTSTART 0x4104 and DUE 0x4105 as dates; completion 0x410f, once as a flag and once as a date; VALARM related to the due date
0x4503 and 0x4501.

**Times.** `...Z` is UTC. `TZID=` is resolved with the device's zone or with a `VTIMEZONE` in the same text. A floating
time is the device's wall clock. A `TZID` that cannot be resolved is refused, not guessed.

## What is confirmed

"Verified" means seen on a Jornada 720; [../hardware-tests/HARDWARE_MATRIX.md](../hardware-tests/HARDWARE_MATRIX.md) has the runs.

| Fact | Basis |
|---|---|
| Record layout, type codes, string and blob forms | verified 2026-12-19 |
| Ids for names, phones, e-mail, company, categories, notes, subject, location, start, duration, busy, sensitivity, reminder, task dates, importance, completion | verified 2026-12-19 |
| A timed appointment starts in UTC | verified 2026-12-19 against the device's own calendar |
| The device accepts a host-written record and returns it | verified: task and appointment 2026-12-19, contact 2026-12-20 |
| An empty flag (0x0400) clears a field; the device then drops the property | verified 2026-12-19 for a task note and an appointment location |
| "No date" on a task is the value 0x0cb34557a3dd4000 | verified 2026-12-19 for a cleared start date |
| New-object defaults from librra | accepted and returned unchanged 2026-12-19 (task, appointment) |
| Ids for fields not listed above (addresses, birthday, mobile, fax and others) | librra; not confirmed on CE 3.0 |
| All-day appointments: local midnight, duration (days - 1) x 1440 + 1 minutes | duration from librra, start a guess; no real record seen |
| Recurrence layout | librra; no real record seen |
| Windows-1252 as the device's code page | assumption for a US English device |

## Checking a new device model

`rra-write <ip> pim-selftest --allow-write --allow-delete --stream Contact` (then `Appointment` and `Task`) creates one
scratch record, reads it back, updates it, compares, and deletes it. It touches only that record. Do this before turning
on `push_pim` for a model that is not in the matrix. The procedure is
[../hardware-tests/PIM_WRITE_HARDWARE_CHECKLIST.md](../hardware-tests/PIM_WRITE_HARDWARE_CHECKLIST.md).

The first analysis of the record format, with its evidence, is [../design/RRA_PIM_READ.md](../design/RRA_PIM_READ.md).
