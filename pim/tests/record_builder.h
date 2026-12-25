/* SPDX-License-Identifier: MIT */
/*
 * record_builder.h — test helper that assembles a property-stream record
 * (see pim_record.h for the layout). The records the tests build with it are
 * SYNTHETIC: they follow the layout and property ids librra documents and are
 * not captures from any device.
 */
#ifndef SYNCD_PIM_RECORD_BUILDER_H
#define SYNCD_PIM_RECORD_BUILDER_H

#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
	uint8_t data[8192];
	size_t len;
	uint32_t count;
} rb_t;

static inline void rb_u16(rb_t *b, uint32_t v)
{
	assert(b->len + 2 <= sizeof(b->data));
	b->data[b->len++] = (uint8_t)v;
	b->data[b->len++] = (uint8_t)(v >> 8);
}

static inline void rb_u32(rb_t *b, uint32_t v)
{
	rb_u16(b, v & 0xffff);
	rb_u16(b, v >> 16);
}

static inline void rb_init(rb_t *b)
{
	memset(b, 0, sizeof(*b));
	rb_u32(b, 0); /* count, patched by rb_finish */
	rb_u32(b, 0);
}

static inline void rb_head(rb_t *b, uint16_t id, uint16_t type)
{
	rb_u32(b, ((uint32_t)id << 16) | type);
	b->count++;
}

static inline void rb_i2(rb_t *b, uint16_t id, int v)
{
	rb_head(b, id, 0x0002);
	rb_u16(b, (uint32_t)v & 0xffff);
}

static inline void rb_i4(rb_t *b, uint16_t id, int32_t v)
{
	rb_head(b, id, 0x0003);
	rb_u32(b, (uint32_t)v);
}

/* ASCII/Latin-1 text as UTF-16LE */
static inline void rb_str(rb_t *b, uint16_t id, const char *s)
{
	rb_head(b, id, 0x001f);
	for (; *s; s++)
		rb_u16(b, (unsigned char)*s);
	rb_u16(b, 0);
}

static inline void rb_wstr(rb_t *b, uint16_t id, const uint16_t *units, size_t n)
{
	rb_head(b, id, 0x001f);
	for (size_t i = 0; i < n; i++)
		rb_u16(b, units[i]);
	rb_u16(b, 0);
}

static inline void rb_filetime(rb_t *b, uint16_t id, uint64_t ft)
{
	rb_head(b, id, 0x0040);
	rb_u32(b, (uint32_t)ft);
	rb_u32(b, (uint32_t)(ft >> 32));
}

static inline void rb_blob(rb_t *b, uint16_t id, const void *p, size_t n)
{
	rb_head(b, id, 0x0041);
	rb_u32(b, (uint32_t)n);
	assert(b->len + n <= sizeof(b->data));
	memcpy(b->data + b->len, p, n);
	b->len += n;
}

static inline void rb_empty(rb_t *b, uint16_t id, uint16_t type)
{
	rb_head(b, id, (uint16_t)(type | 0x0400));
}

static inline void rb_finish(rb_t *b)
{
	b->data[0] = (uint8_t)b->count;
	b->data[1] = (uint8_t)(b->count >> 8);
}

/* FILETIME of a UTC civil time (proleptic Gregorian), computed independently
 * of the library under test: days via the classic Julian Day Number formula. */
static inline uint64_t rb_ft(int y, int m, int d, int hh, int mm, int ss)
{
	int a = (14 - m) / 12, yy = y + 4800 - a, mo = m + 12 * a - 3;
	int64_t jdn = d + (153 * mo + 2) / 5 + 365LL * yy + yy / 4 - yy / 100 + yy / 400 - 32045;
	int64_t days = jdn - 2305814; /* JDN of 1601-01-01 */
	return (uint64_t)((days * 86400 + hh * 3600 + mm * 60 + ss) * 10000000LL);
}

#endif /* SYNCD_PIM_RECORD_BUILDER_H */
