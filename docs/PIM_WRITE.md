# PIM writes: vCard / iCalendar back into Contact, Appointment and Task records

Status: **coded and tested on a PC only. No PIM record written by this code
has been sent to the Jornada.** The RRA write operations it uses (put, update,
acknowledge, delete) are hardware-proven for File objects (2026-12-18/19); the
record layout it writes was confirmed by the PIM read run of 2026-12-19. What
is not known is whether the device accepts and correctly stores a PIM record
built this way. `rra-write <ip> pim-selftest` exists to find out, with scratch
records only: see `docs/checklists/PIM_WRITE_HARDWARE_CHECKLIST.md`.

## 1. What was added

| Piece | Where | What it does |
|---|---|---|
| Text reader | `pim/pim_text.{h,c}` | splits vCard / iCalendar text into content lines and components |
| Record writer | `pim/pim_record.{h,c}` (`pim_recw_*`) | builds the property stream the parser reads |
| Encoder | `pim/pim_encode.c`, `pim_encode()` in `pim/pim.h` | text + previous device record -> new device record |
| Index times | `pim_decoded_t.dt_start`, `.dt_end` | unix start/end for the store's time index |
| Self-test | `sync/pim_selftest.{h,c}`, `rra-write pim-selftest` | scratch record: create, read back, ack, update, read back, delete |
| Self-test hook | `rra/replication/rra_write_runs.{h,c}` | `rra_selftest_object_t`: caller-supplied scratch object (File behaviour unchanged) |

`pim/` still includes nothing from RRA or RAPI. The daemon's sync engine calls
`pim_decode` / `pim_encode` from `sync/sync_codec`. This patch fills in that
call and adds one switch, `[sync] push_pim` (default **off**): without it the
daemon never sends a contact, appointment or task to the device, whatever
`push` says. Deleting on the device stays under `push_deletes`.

## 2. How the encoder works

```
pim_encode(kind, text, previous device payload or none, {tz, start clock}) -> payload, notes, changed
```

The device record is never rebuilt from the text alone:

1. the previous payload is decoded to text with this library's own decoder;
2. each mapped field is extracted from both texts in a canonical form;
3. only fields that differ become edits;
4. the output is the previous record, property by property and byte for byte,
   with edited properties replaced (or flagged empty) and new ones appended.

Consequences:

- Text that was not edited returns the identical payload and `changed == 0`
  (nothing to send). Tested on the three real device records.
- Properties the decoder does not map survive any edit: ink notes, the 52-byte
  0x0067 id blob, the reminder sound and options, 0x0002 and friends.
- What the decoder cannot represent exactly (a trailing space in a subject,
  the note's line-end bytes) is not rewritten on the device by an unrelated edit.
- Without a previous payload every field is an edit and the defaults librra
  writes for a new object are added (for example 0x0002 = 0 on an appointment,
  which librra says a CE handheld's calendar hangs without).

`state` is `partial` when part of the text has no device form; `notes` lists
each such line (a fourth e-mail address, a PHOTO, an absolute-time alarm).
Those parts stay in the store's text and are simply not on the device.

## 3. Field mapping (text -> property)

Contact: FN 0x4013; N -> 0x3a11 last, 0x3a06 first, 0x4024 middle, 0x4023
prefix, 0x3a05 suffix; ORG -> 0x3a16 company, 0x3a18 department; TITLE 0x3a17;
TEL by TYPE (WORK 0x3a08 then 0x4007, HOME 0x3a09 then 0x3a2f, CELL 0x3a1c,
WORK+FAX 0x3a24, HOME+FAX 0x3a25, PAGER 0x4009, CAR 0x3a1e, X-RADIO 0x3a1d,
X-ASSISTANT 0x4004; no type = work); EMAIL -> 0x4083, 0x4093, 0x40a3;
ADR HOME 0x4040-44, WORK 0x4045-49, other 0x404a-4e (street, city, region,
postal code, country); URL 0x4008; CATEGORIES 0x4005; BDAY 0x4001;
X-ANNIVERSARY 0x4003; X-SPOUSE 0x400a; X-ASSISTANT 0x4002; X-SYNCD-CHILDREN
0x4006; X-SYNCD-OFFICE 0x3a19; NOTE 0x0017.
Where a group has several slots (two work numbers, three e-mails), the n-th
value in the text belongs to the n-th occupied slot of the previous record, so
editing the only e-mail of a record that keeps it in slot 2 changes slot 2.

Appointment (VEVENT): SUMMARY 0x0037; LOCATION 0x4208; DESCRIPTION 0x0017;
CATEGORIES 0x4005; CLASS 0x0004; TRANSP / X-MICROSOFT-CDO-BUSYSTATUS 0x000f;
DTSTART 0x420d, DTEND or DURATION 0x4213, timed or all-day 0x4215; first
VALARM with a lead time before the start -> 0x4503, 0x4501.

Task (VTODO): SUMMARY 0x0037; DESCRIPTION 0x0017; CATEGORIES 0x4005; CLASS
0x0004; PRIORITY 0x0026 (1-4 high, 0/5 normal, 6-9 low); DTSTART 0x4104 and
DUE 0x4105 as dates; STATUS:COMPLETED / PERCENT-COMPLETE:100 -> 0x410f flag,
COMPLETED -> 0x410f date; VALARM related to the due date -> 0x4503, 0x4501.

Times: `...Z` is UTC; `TZID=` is resolved with the device zone or with a
VTIMEZONE in the same text (one STANDARD and one DAYLIGHT observance with a
yearly n-th-weekday rule, which covers today's zones); a floating time is the
device's wall clock. A TZID that cannot be resolved is refused, not guessed.

## 4. What is deliberately not written yet

- **Recurrence.** A text whose RRULE / EXDATE / overrides differ from the
  previous record's, or a new recurring event, returns `PIM_ERR_UNSUPPORTED`.
  Other edits of a recurring event (subject, location, alarm ...) work, because
  the recurrence blob is carried over untouched. Reason: no real recurring
  record from this device has been seen, and a wrong recurrence blob is the
  kind of thing that can upset the device's calendar.
- **Ink notes.** Never produced. A typed DESCRIPTION / NOTE replaces an ink
  note with plain text; leaving the text without one keeps the ink.

## 5. Verified, from librra, guessed

| Fact | Basis |
|---|---|
| Record layout (count, 0, properties; type codes; string and blob forms) | VERIFIED by the 2026-12-19 read |
| Property ids used above for the fields that appeared on the device | VERIFIED by read (names, phones, e-mail, company, categories, notes, subject, location, start, duration, type, busy, sensitivity, reminder, task dates, importance, completed) |
| Property ids for fields not yet seen (addresses, birthday, mobile, fax ...) | librra, unverified on CE 3.0 |
| The device accepts a put of such a record and stores it | UNVERIFIED |
| Clearing a field = property with flag 0x0400 and no value | librra (contacts); unverified |
| Notes written as Windows-1252, CR line ends, padded to even length with 0x03 | CR and single-byte text: seen on the device's factory contacts. Padding: librra |
| A missing task date = FILETIME 0x0cb34557a3dd4000 | librra |
| New-object defaults (0x0002, 0x0003, 0x0005, 0x4126, 0x4223, options 13, "Alarm1.wav") | librra; the same properties were seen on the device |
| Timed start is UTC | VERIFIED 2026-12-19 (tester compared a decoded appointment with the device's Calendar) |
| All-day start = device-local midnight, duration (days-1)*1440+1 | duration: librra. Start: guess, no all-day record seen |
| An update replaces only the properties sent (so carried-over ones are harmless) | unknown; the encoder sends the whole record either way |
| The device stores the record exactly as sent | unknown; the self-test reports any difference |

## 6. The self-test

`rra-write <ip> pim-selftest --allow-write --allow-delete --stream Contact|Appointment|Task`

Five short sessions, like the File self-test that passed on hardware:

1. create a scratch record called "Syncd selftest <random>";
2. confirm it is listed, read it back, compare, acknowledge;
3. update it with an edit built on what the device returned (changes several
   fields, removes one, adds one);
4. read it back, compare, delete it;
5. confirm it is gone and every record that existed before is still listed.

"Compare" means: byte-identical, or both payloads decode to the same text. In
the second case the run still passes and says the device re-shaped the record;
the full property listing of what was sent and what came back is printed, so
the difference can be read off. It touches only the object the device assigned
to its own write; if anything fails after creation it still tries to delete
the scratch record and prints the exact command to remove a leftover.

## 7. Tests

67 ctest entries on the sync-engine tree (64 before): `pim_text`, `pim_encode`,
`pim_selftest`; `pim_device` and `rra_write_tool` extended. No new ports. The
encoder tests use the three real device records as previous payloads, check
that untouched properties stay byte-identical, and run 3,696 truncated or
damaged texts. The self-test runs against the stateful fake device of the RRA
write tests, including a device that adds a property of its own and one that
damages the record. New suites pass under ASan/UBSan. Not run on the Pi.

## 8. For the sync engine

- Call `pim_encode` with the item's current raw payload as `prev`; skip the put
  when `changed == 0`.
- After a put, read the object back and store THAT as the raw payload: the
  device may not keep the bytes it was sent.
- `PIM_ERR_UNSUPPORTED`: leave the item pending and show the note.
- `state == partial`: the put is fine, but the device now holds less than the
  store's text. Do not let the next read of that object overwrite the store's
  text with the poorer decode unless the device record really changed.
- Pass the same `tz` to decode and encode.
- In the daemon the PIM encoders run only when `[sync] push_pim = true` (and
  `push = true`). It is off by default and should stay off until
  `rra-write pim-selftest` has passed on the device for all three kinds.
