/* SPDX-License-Identifier: MIT */
/*
 * pim_recurrence.h — the recurrence pattern blob of an appointment (property
 * 0x4015) and its translation to an iCalendar RRULE.
 *
 * LAYOUT [from librra-0.14 lib/recurrence_pattern.c; UNVERIFIED on CE 3.0].
 * librra's field offsets coincide with the recurrence structure Outlook itself
 * uses, so the fields librra calls "unknown" are named here after that
 * structure (reader/writer version, first date-time, sliding flag, first day
 * of week). All integers little-endian; "minutes" are minutes since
 * 1601-01-01 in DEVICE LOCAL time.
 *
 *     u16 0x3004, u16 0x3004          reader / writer version
 *     u16 frequency                   0x200a daily, 0x200b weekly, 0x200c monthly, 0x200d yearly
 *     u16 pattern type, u16 calendar  0 day, 1 week, 2 month (day N), 3 month (Nth weekday)
 *     u32 first date-time, u32 period, u32 sliding flag
 *     pattern specific:               week: u32 weekday mask;  month: u32 day of month;
 *                                     month-nth: u32 weekday mask, u32 instance (5 = last)
 *     u32 end type                    low 2 bits: 1 = ends on date, 2 = after N, 3 = never
 *     u32 occurrence count, u32 first day of week
 *     u32 n, n x u32                  deleted-or-modified instance dates (midnight minutes)
 *     u32 m, m x u32                  modified instance dates
 *     u32 start date, u32 end date    midnight minutes (0x5ae980df = no end)
 *     u32 0x3005, u32 0x3005
 *     u32 start offset, u32 end offset   minutes after midnight
 *     u16 m, m x exception            see pim_recur_exception_t
 *     zero padding (librra pads the blob to at least 0x68 bytes)
 *
 * The parser checks every read against the blob length and refuses a blob
 * whose versions or frequency are not the ones above, instead of guessing.
 */
#ifndef SYNCD_PIM_RECURRENCE_H
#define SYNCD_PIM_RECURRENCE_H

#include "pim_time.h"

#define PIM_RECUR_NO_END_DATE 0x5ae980dfu

typedef struct {
	uint32_t start_minutes;     /* replacement start, local */
	uint32_t end_minutes;       /* replacement end, local */
	uint32_t original_minutes;  /* the occurrence being replaced, local */
	uint16_t flags;
	char *subject;              /* UTF-8, owned; NULL when not overridden */
	char *location;             /* UTF-8, owned; NULL when not overridden */
} pim_recur_exception_t;

typedef struct {
	uint16_t frequency;
	uint16_t pattern_type;
	uint16_t calendar_type;
	uint32_t first_datetime;
	uint32_t period;
	uint32_t sliding_flag;
	uint32_t weekday_mask;      /* bit 0 = Sunday */
	uint32_t day_of_month;
	uint32_t instance;
	uint32_t end_type;
	uint32_t occurrence_count;
	uint32_t first_day_of_week;
	uint32_t *deleted;          /* owned; includes the modified ones */
	uint32_t deleted_count;
	uint32_t *modified;         /* owned */
	uint32_t modified_count;
	uint32_t start_date, end_date;
	uint32_t start_offset, end_offset;
	pim_recur_exception_t *exceptions; /* owned; valid only when exceptions_parsed */
	uint32_t exception_count;
	bool exceptions_parsed;     /* false: the modified-instance details could not be read */
	size_t trailing_nonzero;    /* non-zero bytes after the last field */
} pim_recurrence_t;

/* `notes` receives one line per oddity ("warning: ..."). */
pim_status_t pim_recurrence_parse(const uint8_t *blob, size_t len, pim_recurrence_t *out, pim_buf_t *notes);
void pim_recurrence_free(pim_recurrence_t *r);

/* Appends the RRULE value (without "RRULE:") for the pattern.
 * `start_month` is the month of the first occurrence (needed for yearly rules).
 * `until` is the preformatted UNTIL value or NULL; it is used only when the
 * pattern ends on a date. PIM_ERR_UNSUPPORTED when the pattern type has no
 * RRULE equivalent this library knows (nothing is appended). */
pim_status_t pim_recurrence_rrule(const pim_recurrence_t *r, int start_month, const char *until, pim_buf_t *rrule,
	pim_buf_t *notes);

#endif /* SYNCD_PIM_RECURRENCE_H */
