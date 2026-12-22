# PIM write: hardware checklist (Jornada 720)

Purpose: find out whether the device accepts Contact, Appointment and Task
records written by the new encoders, and what it does with them. Design note:
`docs/PIM_WRITE.md`.

**This changes the device**, in the same limited way the File self-test did:
each run creates ONE scratch record called "Syncd selftest <random>", edits
it and deletes it again. It never writes to a record it did not create. The
scratch records contain no personal data, so all output is safe to share.

Stop `syncd` first if it holds the RAPI link in a way that blocks the tools
(same as for `rra-write selftest`).

## 0. Build

```
cmake -S . -B build && cmake --build build -j4
ctest --test-dir build --output-on-failure
```

- [ ] ctest passes (67 tests; the three DCCM suites need `syncd` stopped).

## 1. Before: note what is on the device

- [ ] Note how many contacts, appointments and tasks the device shows.
- [ ] `rra-pull <ip> --stream Contact --stream Appointment --stream Task --inventory-only --list | tee pim-before.txt`

## 2. Task first (the simplest record)

```
sudo rra-write <ip> pim-selftest --allow-write --allow-delete --stream Task \
    --trace pim-selftest-task.txt --list | tee pim-selftest-task.out
```

- [ ] Result line: `RESULT: PASS` or `FAIL`. Either way, send `pim-selftest-task.out`.
- [ ] If it says `ATTENTION: the scratch record may still be on the device`,
      run the `rra-write ... delete ...` command it prints, or delete the task
      "Syncd selftest ..." on the device by hand.
- [ ] Look at the Tasks app on the device afterwards: nothing called
      "Syncd selftest" is left, and your own tasks look the same.

If the Task run fails at "create", stop here and send the output and trace:
the next two will fail the same way.

## 3. Contact

```
sudo rra-write <ip> pim-selftest --allow-write --allow-delete --stream Contact \
    --trace pim-selftest-contact.txt --list | tee pim-selftest-contact.out
```

- [ ] Result line, and send `pim-selftest-contact.out`.
- [ ] Contacts app afterwards: no "Syncd Selftest" entry, your contacts unchanged.

## 4. Appointment

```
sudo rra-write <ip> pim-selftest --allow-write --allow-delete --stream Appointment \
    --trace pim-selftest-appointment.txt --list | tee pim-selftest-appointment.out
```

- [ ] Result line, and send `pim-selftest-appointment.out`.
- [ ] Calendar afterwards: nothing on 5 or 6 January 2027, your appointments unchanged.
- [ ] Does the Calendar application still open and behave normally?

## 5. After

- [ ] `rra-pull <ip> --stream Contact --stream Appointment --stream Task --inventory-only --list | tee pim-after.txt`
      The object ids should be the same as in `pim-before.txt`.

## What the output tells us

Each `.out` file lists, for the new record and for the update, the properties
that were sent and the properties the device returned. From that:

- whether the device stores the record as sent or re-shapes it;
- whether a field that was removed (the contact's e-mail, the appointment's
  location and alarm, the task's start date) is really gone after the update;
- whether the device adds properties of its own to a new record;
- for the appointment: the stored start and length as the device returns them
  (written for 15:00 UTC on 5 January 2027, one hour).

## Only after all three pass: let the daemon push PIM edits

`[sync] push_pim` in syncd.conf is off by default, so the daemon does not
write contacts, appointments or tasks to the device even with `push = true`.
Leave it off until the three runs above pass and the output has been looked
at. Turning it on is a separate step with its own test (an edit made through
the API to a scratch record, then a sync).

## Not covered by this run

- Recurring appointments: the encoder refuses to write a recurrence.
- All-day appointments, addresses, birthdays and the other fields that the
  scratch records do not use.
- Writing to real records. That starts only when the sync engine pushes a
  pending edit, which is a separate, explicit step.
