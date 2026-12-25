/* SPDX-License-Identifier: MIT */
/* pim_internal.h — shared by the three record decoders; not a public header. */
#ifndef SYNCD_PIM_INTERNAL_H
#define SYNCD_PIM_INTERNAL_H

#include "pim.h"

typedef struct {
	pim_record_t *rec;
	const pim_decode_options_t *opt;
	pim_buf_t out;      /* the vCard / iCalendar text */
	pim_buf_t notes;
	pim_buf_t summary;
	/* Index times for the store: seconds since 1601 UTC, valid when the flag is set. */
	bool have_dt_start, have_dt_end;
	int64_t dt_start, dt_end;
} pim_ctx_t;

typedef struct {
	uint16_t id;
	const char *name;
	bool known_unmapped; /* librra names it but converts nothing from it */
} pim_id_name_t;

const char *pim_lookup_name(const pim_id_name_t *table, size_t n, uint16_t id);

/* First non-empty property with that id; marks it used. When `type` is
 * non-zero and the property has another type, it is reported and NULL returned. */
pim_prop_t *pim_take(pim_ctx_t *c, uint16_t id, uint16_t type);
/* Integer value of any of the four integer types. */
bool pim_take_int(pim_ctx_t *c, uint16_t id, int32_t *value);
/* UTF-8 copy of a non-empty string property (malloc'd), or NULL when absent or "". */
char *pim_take_string(pim_ctx_t *c, uint16_t id);
/* The notes blob (property 0x0017) as UTF-8 text, or NULL. */
char *pim_take_notes(pim_ctx_t *c);

/* "NAME:<escaped value>" when the string property exists and is not "". */
void pim_emit_string(pim_ctx_t *c, uint16_t id, const char *name);
void pim_emit_categories(pim_ctx_t *c, uint16_t id);
/* CLASS from the sensitivity property (0x0004). */
void pim_emit_class(pim_ctx_t *c);
void pim_emit_line(pim_ctx_t *c, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void pim_emit_valarm(pim_ctx_t *c, int32_t minutes_before, bool related_to_end, const char *description);

/* After the kind-specific mapping: list every property that was not used. */
void pim_report_unused(pim_ctx_t *c, const pim_id_name_t *table, size_t n);

void pim_decode_contact(pim_ctx_t *c);
void pim_decode_appointment(pim_ctx_t *c);
void pim_decode_task(pim_ctx_t *c);

#endif /* SYNCD_PIM_INTERNAL_H */
