/* SPDX-License-Identifier: MIT */
/*
 * pim.h — entry point of the PIM decoders: one RRA object payload in, one
 * vCard 3.0 (Contact) or iCalendar 2.0 (Appointment -> VEVENT, Task -> VTODO)
 * text out. Pure functions: no I/O, no clock, no host time zone, so decoding
 * the same payload with the same options always gives the same bytes.
 *
 * The caller (an orchestrator) owns identity and storage: it supplies the UID
 * to write and decides where the text goes. The device's RRA object id is NOT
 * an identity (it is per partnership), so it never appears in the output.
 *
 * Nothing is dropped silently. Every property of the record is either mapped
 * to output, listed in `notes` as known-but-not-mapped ("note: ..."), or
 * listed as not understood ("unmapped: ..."), and every assumption that did
 * not hold is a "warning: ..." line.
 *
 * WRITE PATH NOTE. The inverse (text -> payload) will need the previous raw
 * payload as a second input so properties this library does not understand
 * survive a round trip; pim_record_parse() keeps every property's exact bytes
 * and order for that purpose.
 */
#ifndef SYNCD_PIM_H
#define SYNCD_PIM_H

#include "pim_record.h"
#include "pim_time.h"

#define PIM_DECODER_VERSION 1 /* bump when output for the same payload changes */
#define PIM_PRODID "-//Syncd//pim decoder 1//EN"

typedef enum {
	PIM_KIND_CONTACT = 0,
	PIM_KIND_APPOINTMENT,
	PIM_KIND_TASK,
} pim_kind_t;

/* Maps an RRA datastore name ("Contact", "Appointment", "Task"; case-insensitive) to a kind. */
bool pim_kind_from_datastore(const char *datastore, pim_kind_t *kind);
const char *pim_kind_name(pim_kind_t kind);
/* Label for a property id of that kind, or NULL (for pim_record_dump). */
const char *pim_property_name(pim_kind_t kind, uint16_t id);
const char *pim_contact_property_name(uint16_t id);
const char *pim_appointment_property_name(uint16_t id);
const char *pim_task_property_name(uint16_t id);

/* Which clock a TIMED appointment's start FILETIME (0x420d) is in.
 * On the Jornada 720 (CE 3.0) it is UTC: VERIFIED 2026-12-19, the tester read
 * the device's Calendar (a stored 17:00 shows as noon US Central daylight
 * time). That is also librra's reading and the default. DEVICE_LOCAL is kept
 * only in case another device differs; nothing in the tools selects it. It
 * needs options->tz; without one the value is written as UTC with a warning. */
typedef enum {
	PIM_START_CLOCK_UTC = 0,
	PIM_START_CLOCK_DEVICE_LOCAL = 1,
} pim_start_clock_t;

typedef struct {
	const char *uid;        /* written as UID; required */
	const pim_tz_t *tz;     /* the device's time zone, or NULL when unknown */
	const char *dtstamp;    /* "YYYYMMDDTHHMMSSZ" for DTSTAMP (iCalendar requires one);
	                           NULL = 16010101T000000Z. Pass the capture time. */
	pim_start_clock_t timed_start_clock; /* how a timed appointment's start FILETIME is read;
	                           0 = PIM_START_CLOCK_UTC (default). See pim_start_clock_t. */
} pim_decode_options_t;

typedef enum {
	PIM_DECODE_OK = 0,   /* text produced, nothing unexpected */
	PIM_DECODE_PARTIAL,  /* text produced, but there were warnings or properties not understood */
	PIM_DECODE_FAILED,   /* no text: the payload does not parse */
} pim_decode_state_t;
const char *pim_decode_state_str(pim_decode_state_t state);

typedef struct {
	pim_decode_state_t state;
	char *text;             /* owned; NULL when failed */
	size_t text_len;
	const char *media_type; /* "text/vcard" or "text/calendar" */
	const char *extension;  /* "vcf" or "ics" */
	char *summary;          /* owned; one line for listings (FN / SUMMARY), may be "" */
	char *notes;            /* owned; "warning:", "unmapped:" and "note:" lines, may be "" */
	unsigned warnings;
	unsigned unmapped;
	/* For a store's time index only (the text is authoritative). Unix seconds,
	 * 0 = unknown. Appointment: first start, and its end (0 when recurring or
	 * when the record has no duration). Task: start date and due date at 00:00
	 * of the stored date. All-day and task dates are converted with the device
	 * zone when one was given, otherwise taken as UTC. Contact: both 0. */
	int64_t dt_start, dt_end;
} pim_decoded_t;

/* Always fills `out` (free with pim_decoded_free). Returns PIM_OK when text
 * was produced (state ok or partial), PIM_ERR_PARSE when the payload is not a
 * property stream (state failed, notes say where it stopped). */
pim_status_t pim_decode(pim_kind_t kind, const uint8_t *payload, size_t len, const pim_decode_options_t *options,
	pim_decoded_t *out);
void pim_decoded_free(pim_decoded_t *out);

/* ---------------- text -> device record ----------------
 * The inverse of pim_decode, for writing an edited item back to the device.
 * What a Jornada 720 has confirmed is listed in docs/architecture/PIM.md. */
typedef struct {
	const pim_tz_t *tz;                  /* the device's time zone, or NULL when unknown */
	pim_start_clock_t timed_start_clock; /* must be what the decoder is using; 0 = UTC */
} pim_encode_options_t;

typedef struct {
	pim_decode_state_t state; /* ok; partial = written, but part of the text has no device form
	                             (see notes); failed = no payload */
	uint8_t *payload;         /* owned; the device record, NULL when failed */
	size_t len;
	char *notes;              /* owned; "warning:" and "note:" lines, may be "" */
	unsigned warnings;
	unsigned changed;         /* properties that differ from `prev`; 0 = payload is identical to it
	                             (nothing to send) */
} pim_encoded_t;

/*
 * `prev`/`prev_len`: the object's current device payload, or NULL/0 for a new
 * object. With a previous payload only the fields the text CHANGES are
 * touched; everything else is copied byte for byte.
 * Always fills `out` (free with pim_encoded_free).
 *   PIM_OK               payload produced (state ok or partial)
 *   PIM_ERR_PARSE        the text is not a vCard / VEVENT / VTODO of that kind,
 *                        a date is unreadable, or `prev` is not a record
 *   PIM_ERR_UNSUPPORTED  the edit needs something this encoder will not write
 *                        yet (recurrence, an unreadable time zone): leave the
 *                        item pending; notes say why
 */
pim_status_t pim_encode(pim_kind_t kind, const char *text, size_t text_len, const uint8_t *prev, size_t prev_len,
	const pim_encode_options_t *options, pim_encoded_t *out);
void pim_encoded_free(pim_encoded_t *out);

#endif /* SYNCD_PIM_H */
