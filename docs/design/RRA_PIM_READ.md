# RRA PIM read: Contact, Appointment and Task into vCard / iCalendar

> **Design record.** Written before the first PIM read; section 9 was added after it and supersedes the "Verified" column of section 3. Current behaviour: [../architecture/PIM.md](../architecture/PIM.md). Results on hardware:
> [../hardware-tests/HARDWARE_MATRIX.md](../hardware-tests/HARDWARE_MATRIX.md). Statements such as "not yet run" are from the date of writing.

Status, 2026-12-18: **coded and tested without hardware. Nothing in the decoders
has been compared with a record from the Jornada yet.** The checklist that
closes that gap is `docs/hardware-tests/RRA_PIM_HARDWARE_CHECKLIST.md`.

Still read-only: no new RRA command, no change to the read-only gate, no write
to the device. The only new device access is one registry **read**
(`HKLM\Time\TimeZoneInformation`).

## 1. What was added

| Piece | Where | Depends on |
|---|---|---|
| `pim` library: record parser, time zone, recurrence, vCard / VEVENT / VTODO writers | `pim/` | `support` only |
| `canon` library: PROVISIONAL canonical store stand-in | `canon/` | `support` only |
| `sync_pim`: raw capture -> decode -> store | `sync/pim_ingest.{h,c}` | `rra` (store only), `pim`, `canon` |
| `rra-pim-decode`: offline decode of a capture | `pim/tools/` | `sync_pim` |
| `rra-pull --canon DIR`, PIM `--describe`, time zone capture | `rra/tools/rra-pull.c` | |

No file under `rra/` other than `rra/tools/rra-pull.c` changed. The wire code
did not need to: `rra-pull --stream Contact` could already request PIM objects,
because the read path treats objects as opaque. What is new is everything that
happens to the payload afterwards.

Two ctest guards keep the layering honest: `rra_no_rapi_dependency` (existing)
and `pim_canon_decoupled` (new: `pim/` and `canon/` include nothing from RRA or
RAPI, `canon/` nothing from `pim/`).

## 2. Data flow

```
device --RRA 0x67--> rra/store (raw payload + sha256, unchanged)      source of truth
                         |
                         v   sync/pim_ingest.c
                     pim_decode()  (pure function)  ->  text + status + notes
                         |
                         v
                     canon_store_put()                                 provisional
```

Decoding always works from the stored raw payload, never from the socket. So it
can be repeated at any time without the device (`rra-pim-decode`), and a decoder
fix never needs a new capture.

## 3. Where each fact comes from

| Fact | Source | Verified on the Jornada? |
|---|---|---|
| PIM objects can be requested with 0x67 like File objects | librra does exactly this | **No.** The 2026-12-18 run only took PIM inventories. |
| The device answers 0x67 for objects it lists as "unchanged" | librra / sync-engine fetch regardless of state | **No.** All PIM objects were "unchanged" in that run. |
| Record layout: u32 count, u32, then (propid, value) by type | librra `dbstream.c`, `generator.c` | No |
| Property ids and value meanings | librra `contact_ids.h`, `appointment_ids.h`, `task_ids.h` and the converters | No |
| Recurrence blob layout | librra `recurrence_pattern.c`; its offsets coincide with Outlook's own recurrence structure, which gave names to librra's "unknown" fields | No |
| Notes are code-page text; "{\pwi" marks ink | librra `common_handlers.c` | No |
| Device zone = 172-byte TIME_ZONE_INFORMATION in `HKLM\Time` | librra `timezone.c`, Win32 documentation | No |
| Windows-1252 as the device code page | assumption (US English ROM) | No |

librra was written against Pocket PC 2002 and later. The Jornada 720 is
Handheld PC 2000 (CE 3.0) with an older Pocket Outlook. The ids are MAPI
property tags, which is a reason to expect them to be the same, not proof.

## 4. Decoder behaviour worth knowing

**Nothing is dropped silently.** Each property is mapped, or listed in the
notes as `note:` (librra names it, there is no vCard/iCalendar equivalent) or
`unmapped:` (not understood). Each assumption that fails is a `warning:`.
Status: `ok` = no warning and nothing unmapped; `partial` = text produced with
warnings or unmapped properties; `failed` = the payload is not a property stream.
"ok" means "matched what librra documents", not "matches the device screen".

**Identity.** The UID in the text is given by the caller (a random UUID from
the store, kept for the life of the item). The RRA object id never appears in
the output: it belongs to one partnership and can change on a write.

**Deterministic.** No clock, no host time zone, no locale. DTSTAMP is the
capture time of the raw object. Same payload + same options = same bytes.

**Time.**
- Timed single event: UTC (`...Z`).
- Timed recurring event: device local time with `TZID` + a `VTIMEZONE` built
  from the device's zone, so "Mondays 09:00" survives daylight-saving changes.
  Without a device zone: UTC plus a warning.
- All-day event: `VALUE=DATE`. Expected storage is device-local midnight; UTC
  midnight is also accepted (with a note); anything else gets a warning.
  Duration follows librra, (days-1)*1440+1; whole-day multiples are read too
  and flagged.
- Task dates and birthdays: the FILETIME's own calendar date (as librra does).

**Recurrence.** Daily, weekly, monthly by date, monthly by weekday, and the
yearly forms of the last two become RRULEs. Deleted occurrences become EXDATE.
Modified occurrences become extra VEVENTs with RECURRENCE-ID carrying new
times, subject and location (other overrides are noted, not carried). A blob
that does not start with librra's version words is refused and the event is
written as a single occurrence with a warning.

**Deliberate differences from librra's output** (librra targets vCard 2.1 /
vCalendar 1.0 and Evolution): vCard 3.0 and iCalendar 2.0; job title as TITLE
(librra: ROLE); office as X-SYNCD-OFFICE (librra: third ORG part); street kept
whole; X-SPOUSE / X-ASSISTANT / X-ANNIVERSARY instead of X-EVOLUTION-*; task
PRIORITY 1/5/9 (librra 3/5/7); COMPLETED as a UTC date-time; no dependence on
the host's zone. librra's 0xd0xx contact ids are fields librra itself wrote to
devices and are not mapped.

**Robustness.** Every read is bounds-checked against the payload; counts and
lengths from the device are never trusted; a value type the parser does not
know stops the parse with its offset (its size is unknown, so it cannot be
skipped). The test suite feeds 25,900 truncated, mutated and random inputs
through all three decoders under ASan/UBSan.

## 5. The canonical store stand-in

`canon/` is provisional by design (the real store is specified in the API and
store design). It keeps: UID, kind, device, partnership id, source datastore /
type id / object id, sha256 of the raw payload, media type, body, a one-line
summary, decoder version, decode status and the decoder's notes. Flat files,
temp + fsync + rename, metadata written last.

Layout: `<root>/<device>/<contacts|calendar|tasks>/p<partner8>-<oid8>.{meta,vcf|ics,notes}`.

It follows the three rules the store design has fixed, so replacing it is a
change in `sync/pim_ingest.c` only: the store never calls a codec; the store
assigns the UID; the raw capture stays the source of truth.

Not provided here (the real store's job): change sequence numbers, deletions,
transactions across objects, host-side edits, anything CalDAV needs.

## 6. Tests

12 new ctest entries (the 12th, `pim_device`, uses real device records; 62 in total on the combined write + API tree), no sockets:
`pim_buf pim_time pim_record pim_recurrence pim_contact pim_appointment
pim_task pim_robustness canon_store pim_ingest pim_canon_decoupled`.

**No test input pretends to be a device capture.** There are two kinds:
- records assembled in the test from librra's documented layout
  (`pim/tests/record_builder.h`), with made-up people;
- bytes written by librra-0.14's own `dbstream_from_propvals` and
  `rra_recurrence_pattern_to_buffer`, compiled unmodified against stub headers
  (`pim/tests/librra_golden.inc`).
They show the decoders agree with librra. Whether librra agrees with the
Jornada is exactly what the hardware checklist is for.

## 7. For the write path later

An encoder needs `encode(text, previous raw payload)`: properties this library
does not understand must be copied through from the previous payload, in
order. `pim_record_parse` keeps each property's offset, type and exact bytes
for that purpose. No encoder exists yet.

## 8. Open questions (all need hardware)

1. Does 0x67 return PIM objects at all, and objects reported "unchanged"?
2. Is the record layout the librra one on CE 3.0? (count, header word, types)
3. Which property ids appear that the tables do not know?
4. Notes: code-page text, UTF-16, ink, or something else on this device?
5. All-day start: local midnight or UTC midnight? Duration encoding?
6. Recurrence blob: same layout? Exceptions readable?
7. `HKLM\Time\TimeZoneInformation`: present, 172 bytes?
8. Task and birthday dates: stored at 00:00 of the date, with no zone shift?

## 9. Hardware run, 2026-12-19 (Jornada 720, device "nada")

One `rra-pull --stream Contact --stream Appointment --stream Task --canon ...
--describe` run, console output pasted by the tester. Capture files, trace and
time-zone blob were not uploaded. Seven objects: 3 contacts, 2 appointments,
2 tasks. None was recurring or all-day.

### Verified by this run

- 0x67 returns PIM objects, including objects the device reports "unchanged"
  (question 1). Nothing was sent on the data channel, the gate refused nothing.
- The record layout is librra's (question 2): u32 count, u32 0, then
  properties. All 7 records parsed with 0 trailing bytes. Types seen: I2, I4,
  LPWSTR (NUL-terminated, no length), FILETIME, BLOB (u32 length; an empty
  value is a zero-length string or blob, the 0x0400 "empty" flag was not seen).
  The same id can appear twice with two types (task 0x410f: FILETIME and I2).
- No property was outside the tables (question 3): 0 unmapped on all 7.
- Three records were rebuilt byte for byte from the printed dump and match the
  SHA-256 the capture store reported: `pim/tests/device_fixtures.inc`,
  checked by the `pim_device` test. These are the first real fixtures.
- Contact fields that produced sensible text: 0x3a06 first name, 0x3a11 last
  name, 0x4013 full name ("file as"), 0x3a16 company, 0x3a08 work phone,
  0x3a09 home phone, 0x4083 e-mail, 0x4005 categories (", " separated),
  0x0017 notes.
- Notes (question 4) come in two forms. Plain text: single-byte, CR line
  ends, tabs, sometimes a trailing NUL (the two HP factory contacts). Pocket
  Word ink, starting `{\pwi` (every note typed on the device in this run: 424,
  424 and 484 bytes). An empty note is a zero-length blob.
- `HKLM\Time\TimeZoneInformation` exists and parses (question 7): "Central
  Standard Time", bias 360, daylight saving on.
- Task dates are exact midnights with no zone shift (question 8): 0x4104,
  0x4105 and the 0x410f date. A task that is not done still carries a 0x410f
  date; only the I2 0x410f flag says "completed".
- Appointment: duration in minutes (120, 60), type 2 = normal, busy status 2
  and 0, reminder 5 minutes with 0x4503 = 1, sensitivity 0. Task importance:
  1 on a task the decoder calls high, 2 on an untouched task (so 2 = normal).
- The provisional store wrote 7 items; the type record's "bytes" figure is not
  the sum of payload sizes (Contact 1460 vs 1518, Appointment 1000 vs 962,
  Task 932 vs 948).

- **A timed appointment's start is stored as UTC.** Both appointments hold
  17:00:00, and the tester confirmed afterwards that the device's Calendar
  shows "another test appointment" at around noon (US Central daylight time,
  UTC-5). This is librra's reading too. The temporary `--appointment-times`
  switch of update 1 is gone. All-day and task dates are separate (see below).

### Still open after this run

- The device's daylight-saving table may be the pre-2007 US rule (a 2000-era
  ROM). The blob was not uploaded, so this is unchecked. If so, the device's
  idea of local time differs from today's Central time by an hour between the
  old and new changeover dates (for 2026: 8 March to 5 April and 25 October to
  1 November; the second appointment, 28 October, falls in that window).
- Pocket Word ink notes are not converted. librra does not convert them
  either, so there is no reference. A converter needs complete `{\pwi` blobs
  from scratch records together with what was typed; the dump prints only the
  first 256 bytes. The decode stays "partial" and the raw capture keeps them.
- Whether typed notes are always stored as ink on this device, or only when
  the note was opened in a certain way.
- Reminders: 0x4503 = 1 on both tasks (one of them untouched) with 0 minutes.
  The VALARM written for tasks may be reporting a default, not a real alarm.
- 0x0002 (I4) is 0 on six records and 0x0e000d22 on one appointment; 0x0067 is
  a 52-byte id blob on appointments; 0x450a reminder options 29 / 13. Unmapped.
- Recurrence, exceptions, all-day events (questions 5 and 6): no such record yet.
- A subject can end in a space ("test appointment "); it is passed through.
