/* SPDX-License-Identifier: MIT */
/*
 * pim_record.h — the property-stream form of a Pocket Outlook record, as RRA
 * delivers Contact, Appointment and Task objects.
 *
 * LAYOUT [from librra-0.14 lib/dbstream.c + generator.c; UNVERIFIED on CE 3.0]
 *     u32 count
 *     u32 (librra writes 0 and ignores it on read)
 *     count x property:
 *         u32 propid       high 16 bits = property id, low 16 bits = type | flags
 *         value            none when flag 0x0400 ("empty") is set, otherwise by type:
 *             0x0002 I2        2 bytes      0x0012 UI2      2 bytes
 *             0x0003 I4        4 bytes      0x0013 UI4      4 bytes
 *             0x001f LPWSTR    NUL-terminated UTF-16LE
 *             0x0040 FILETIME  8 bytes
 *             0x0041 BLOB      u32 length, then that many bytes
 * All integers little-endian. An unknown type cannot be skipped (its size is
 * unknown), so parsing stops there and reports the offset.
 *
 * The parser never reads outside the payload and never trusts `count`.
 * Property values point INTO the payload: keep it alive while using the record.
 */
#ifndef SYNCD_PIM_RECORD_H
#define SYNCD_PIM_RECORD_H

#include "pim_buf.h"

#include <stdio.h>

#define PIM_VT_I2 0x0002
#define PIM_VT_I4 0x0003
#define PIM_VT_UI2 0x0012
#define PIM_VT_UI4 0x0013
#define PIM_VT_LPWSTR 0x001f
#define PIM_VT_FILETIME 0x0040
#define PIM_VT_BLOB 0x0041
#define PIM_PROP_FLAG_EMPTY 0x0400

#define PIM_RECORD_MAX_PROPS 1024

typedef struct {
	uint16_t id;
	uint16_t type;        /* low word of propid without the empty flag */
	bool empty;           /* flag 0x0400: the property is present but carries no value */
	uint32_t propid;      /* as received */
	size_t offset;        /* of the propid within the payload */
	int32_t ival;         /* I2 (sign-extended), I4 */
	uint32_t uval;        /* UI2, UI4; also the raw bits of I2/I4 */
	uint64_t filetime;    /* FILETIME */
	const uint8_t *data;  /* LPWSTR: first code unit; BLOB: first byte */
	size_t length;        /* LPWSTR: code units without the NUL; BLOB: bytes */
	bool used;            /* set by a decoder that mapped this property to output */
} pim_prop_t;

typedef struct {
	uint32_t declared_count;
	uint32_t header_word;      /* second header word (expected 0) */
	pim_prop_t *props;         /* owned */
	size_t count;              /* properties successfully parsed */
	size_t consumed;           /* bytes consumed */
	size_t trailing;           /* bytes after the last declared property */
	char error[160];           /* why parsing stopped, when it failed */
} pim_record_t;

/* PIM_OK: all declared properties parsed (record->trailing may be non-zero).
 * PIM_ERR_PARSE: record->count properties are valid, then record->error. */
pim_status_t pim_record_parse(const uint8_t *payload, size_t len, pim_record_t *record);
void pim_record_free(pim_record_t *record);

/* First property with that id (any type), or NULL. */
pim_prop_t *pim_record_find(pim_record_t *record, uint16_t id);
/* First NON-EMPTY property with that id and type, or NULL. */
pim_prop_t *pim_record_find_typed(pim_record_t *record, uint16_t id, uint16_t type);

const char *pim_vt_name(uint16_t type);

/* A property's string value as UTF-8 (malloc'd; NULL on allocation failure or
 * when the property is NULL, empty or not an LPWSTR). */
char *pim_prop_utf8(const pim_prop_t *prop);

/* Human-readable listing of every property with its value, for comparing a
 * device record against what the decoders assume. `name_of` (may be NULL)
 * returns a label for a property id or NULL. PRINTS RECORD CONTENT. */
void pim_record_dump(FILE *out, const pim_record_t *record, const char *(*name_of)(uint16_t id));

/* ---- writing a record (used by the encoders) ----
 * Builds the same property stream the parser reads. Values are appended in
 * call order; pim_recw_finish writes the count into the header. */
typedef struct {
	pim_buf_t buf;
	uint32_t count;
} pim_recw_t;

void pim_recw_init(pim_recw_t *w);
void pim_recw_free(pim_recw_t *w);
/* One complete property copied byte for byte (propid + value), e.g. from a parsed record. */
void pim_recw_raw(pim_recw_t *w, const uint8_t *bytes, size_t len);
void pim_recw_string(pim_recw_t *w, uint16_t id, const char *utf8);
void pim_recw_int(pim_recw_t *w, uint16_t id, uint16_t type, int32_t value); /* I2, UI2, I4, UI4 */
void pim_recw_filetime(pim_recw_t *w, uint16_t id, uint64_t filetime);
void pim_recw_blob(pim_recw_t *w, uint16_t id, const uint8_t *bytes, size_t len);
/* A property with the "empty" flag (0x0400) and no value: librra's way of
 * clearing a field on the device. */
void pim_recw_empty(pim_recw_t *w, uint16_t id, uint16_t type);
/* The finished record (malloc'd), or NULL when an allocation failed. Resets `w`. */
uint8_t *pim_recw_finish(pim_recw_t *w, size_t *len);
/* Bytes of property `index` of a parsed record within `payload` (propid + value). */
size_t pim_record_prop_extent(const pim_record_t *record, size_t index);

#endif /* SYNCD_PIM_RECORD_H */
