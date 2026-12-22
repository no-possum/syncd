/*
 * pim_status.h — status codes of the `pim` library: native decoders for the
 * Pocket Outlook records (Contact, Appointment, Task) that a Windows CE device
 * hands out over RRA, into vCard 3.0 and iCalendar 2.0 text.
 *
 * `pim` is a pure-function library: payload bytes in, text out. It links only
 * `support`; it knows nothing about RRA sockets, RAPI or any store. See
 * docs/RRA_PIM_READ.md.
 *
 * VERIFICATION STATUS. Nothing in this library has been checked against a
 * payload from a real device yet. The record layout and the property ids come
 * from librra-0.14 (written against later Pocket PC devices) and, for the
 * recurrence blob, from its agreement with the published Outlook recurrence
 * layout. Each file says what it relies on; docs/checklists/
 * RRA_PIM_HARDWARE_CHECKLIST.md collects what the Jornada has to confirm.
 */
#ifndef SYNCE_REVISITED_PIM_STATUS_H
#define SYNCE_REVISITED_PIM_STATUS_H

typedef enum {
	PIM_OK = 0,
	PIM_ERR_ARG,
	PIM_ERR_NOMEM,
	PIM_ERR_PARSE,       /* the bytes do not parse as the expected layout */
	PIM_ERR_UNSUPPORTED, /* parsed, but it is a form this library cannot convert */
} pim_status_t;

const char *pim_status_str(pim_status_t status);

#endif /* SYNCE_REVISITED_PIM_STATUS_H */
