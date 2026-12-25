/* SPDX-License-Identifier: MIT */
#include "pim_record.h"
#include "pim_time.h"

#include <stdlib.h>
#include <string.h>

static uint32_t rd32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

const char *pim_vt_name(uint16_t type)
{
	switch (type) {
	case PIM_VT_I2: return "I2";
	case PIM_VT_I4: return "I4";
	case PIM_VT_UI2: return "UI2";
	case PIM_VT_UI4: return "UI4";
	case PIM_VT_LPWSTR: return "LPWSTR";
	case PIM_VT_FILETIME: return "FILETIME";
	case PIM_VT_BLOB: return "BLOB";
	}
	return "?";
}

void pim_record_free(pim_record_t *record)
{
	if (!record)
		return;
	free(record->props);
	memset(record, 0, sizeof(*record));
}

pim_status_t pim_record_parse(const uint8_t *payload, size_t len, pim_record_t *record)
{
	if (!record || (len && !payload))
		return PIM_ERR_ARG;
	memset(record, 0, sizeof(*record));
	if (len < 8) {
		snprintf(record->error, sizeof(record->error), "%zu byte(s): shorter than the 8-byte record header", len);
		return PIM_ERR_PARSE;
	}
	record->declared_count = rd32(payload);
	record->header_word = rd32(payload + 4);
	record->consumed = 8;
	uint32_t count = record->declared_count;
	/* every property takes at least its 4-byte propid */
	if (count > PIM_RECORD_MAX_PROPS || count > (len - 8) / 4) {
		snprintf(record->error, sizeof(record->error), "header declares %u properties, impossible in %zu byte(s)", count,
			len);
		return PIM_ERR_PARSE;
	}
	if (count) {
		record->props = calloc(count, sizeof(*record->props));
		if (!record->props)
			return PIM_ERR_NOMEM;
	}

	size_t pos = 8;
	for (uint32_t i = 0; i < count; i++) {
		if (len - pos < 4) {
			snprintf(record->error, sizeof(record->error), "property %u of %u: payload ends at offset %zu", i + 1, count,
				pos);
			return PIM_ERR_PARSE;
		}
		pim_prop_t *p = &record->props[i];
		p->offset = pos;
		p->propid = rd32(payload + pos);
		pos += 4;
		p->id = (uint16_t)(p->propid >> 16);
		uint16_t low = (uint16_t)(p->propid & 0xffff);
		p->empty = (low & PIM_PROP_FLAG_EMPTY) != 0;
		p->type = (uint16_t)(low & ~PIM_PROP_FLAG_EMPTY);
		size_t avail = len - pos, need = 0;
		if (!p->empty) {
			switch (p->type) {
			case PIM_VT_I2:
			case PIM_VT_UI2:
				need = 2;
				if (avail >= need) {
					p->uval = (uint32_t)payload[pos] | ((uint32_t)payload[pos + 1] << 8);
					p->ival = p->type == PIM_VT_I2 ? (int16_t)p->uval : (int32_t)p->uval;
				}
				break;
			case PIM_VT_I4:
			case PIM_VT_UI4:
				need = 4;
				if (avail >= need) {
					p->uval = rd32(payload + pos);
					p->ival = (int32_t)p->uval;
				}
				break;
			case PIM_VT_FILETIME:
				need = 8;
				if (avail >= need)
					p->filetime = (uint64_t)rd32(payload + pos) | ((uint64_t)rd32(payload + pos + 4) << 32);
				break;
			case PIM_VT_LPWSTR: {
				size_t units = 0;
				bool terminated = false;
				while (units * 2 + 1 < avail) {
					if (!payload[pos + units * 2] && !payload[pos + units * 2 + 1]) {
						terminated = true;
						break;
					}
					units++;
				}
				if (!terminated) {
					snprintf(record->error, sizeof(record->error),
						"property %u of %u (id 0x%04x LPWSTR at offset %zu): no terminating NUL before the payload ends",
						i + 1, count, p->id, p->offset);
					return PIM_ERR_PARSE;
				}
				p->data = payload + pos;
				p->length = units;
				need = units * 2 + 2;
				break;
			}
			case PIM_VT_BLOB: {
				if (avail < 4) {
					need = 4;
					break;
				}
				uint32_t blen = rd32(payload + pos);
				if (blen > avail - 4) {
					snprintf(record->error, sizeof(record->error),
						"property %u of %u (id 0x%04x BLOB at offset %zu): length %u exceeds the %zu byte(s) left", i + 1,
						count, p->id, p->offset, blen, avail - 4);
					return PIM_ERR_PARSE;
				}
				p->data = payload + pos + 4;
				p->length = blen;
				need = 4 + (size_t)blen;
				break;
			}
			default:
				snprintf(record->error, sizeof(record->error),
					"property %u of %u at offset %zu: propid 0x%08x has unknown value type 0x%04x, cannot continue", i + 1,
					count, p->offset, p->propid, p->type);
				return PIM_ERR_PARSE;
			}
			if (avail < need) {
				snprintf(record->error, sizeof(record->error),
					"property %u of %u (id 0x%04x %s at offset %zu): value needs %zu byte(s), %zu left", i + 1, count,
					p->id, pim_vt_name(p->type), p->offset, need, avail);
				return PIM_ERR_PARSE;
			}
		}
		pos += need;
		record->count = i + 1;
		record->consumed = pos;
	}
	record->trailing = len - pos;
	return PIM_OK;
}

pim_prop_t *pim_record_find(pim_record_t *record, uint16_t id)
{
	for (size_t i = 0; i < record->count; i++)
		if (record->props[i].id == id)
			return &record->props[i];
	return NULL;
}

pim_prop_t *pim_record_find_typed(pim_record_t *record, uint16_t id, uint16_t type)
{
	for (size_t i = 0; i < record->count; i++)
		if (record->props[i].id == id && record->props[i].type == type && !record->props[i].empty)
			return &record->props[i];
	return NULL;
}

char *pim_prop_utf8(const pim_prop_t *prop)
{
	if (!prop || prop->empty || prop->type != PIM_VT_LPWSTR)
		return NULL;
	pim_buf_t b;
	pim_buf_init(&b);
	pim_buf_add_utf16le(&b, prop->data, prop->length);
	return pim_buf_steal(&b, NULL);
}

void pim_record_dump(FILE *out, const pim_record_t *record, const char *(*name_of)(uint16_t id))
{
	fprintf(out, "    record: %u propert%s declared, %zu parsed, header word 0x%08x, %zu trailing byte(s)\n",
		record->declared_count, record->declared_count == 1 ? "y" : "ies", record->count, record->header_word,
		record->trailing);
	for (size_t i = 0; i < record->count; i++) {
		const pim_prop_t *p = &record->props[i];
		const char *name = name_of ? name_of(p->id) : NULL;
		fprintf(out, "    [%2zu] @%-5zu id 0x%04x %-8s %-22s ", i, p->offset, p->id, pim_vt_name(p->type),
			name ? name : "(not in the id table)");
		if (p->empty) {
			fprintf(out, "(empty flag)\n");
			continue;
		}
		switch (p->type) {
		case PIM_VT_I2:
		case PIM_VT_I4:
			fprintf(out, "%d (0x%x)\n", p->ival, p->uval);
			break;
		case PIM_VT_UI2:
		case PIM_VT_UI4:
			fprintf(out, "%u (0x%x)\n", p->uval, p->uval);
			break;
		case PIM_VT_FILETIME: {
			pim_civil_t c;
			pim_seconds_to_civil(pim_filetime_to_seconds(p->filetime), &c);
			fprintf(out, "0x%016llx = %04d-%02d-%02d %02d:%02d:%02d%s\n", (unsigned long long)p->filetime, c.year,
				c.month, c.day, c.hour, c.minute, c.second, p->filetime == PIM_FILETIME_NONE ? " (the \"no date\" value)" : "");
			break;
		}
		case PIM_VT_LPWSTR: {
			char *s = pim_prop_utf8(p);
			fprintf(out, "%zu unit(s) \"", p->length);
			for (const char *q = s ? s : ""; *q; q++) {
				if (*q == '\n')
					fputs("\\n", out);
				else if (*q == '\r')
					fputs("\\r", out);
				else if ((unsigned char)*q < 0x20)
					fprintf(out, "\\x%02x", (unsigned char)*q);
				else
					fputc(*q, out);
			}
			fputs("\"\n", out);
			free(s);
			break;
		}
		case PIM_VT_BLOB: {
			fprintf(out, "%zu byte(s):", p->length);
			size_t show = p->length < 256 ? p->length : 256;
			for (size_t k = 0; k < show; k++) {
				if (k % 32 == 0)
					fprintf(out, "\n         ");
				fprintf(out, "%02x", p->data[k]);
			}
			if (show < p->length)
				fprintf(out, "\n         ... (%zu more)", p->length - show);
			fputc('\n', out);
			break;
		}
		default:
			fputc('\n', out);
		}
	}
	if (record->error[0])
		fprintf(out, "    PARSE STOPPED: %s\n", record->error);
}

/* ---------------- writer ---------------- */

static void recw_u32(pim_recw_t *w, uint32_t v)
{
	char b[4] = { (char)(v & 0xff), (char)((v >> 8) & 0xff), (char)((v >> 16) & 0xff), (char)(v >> 24) };
	pim_buf_addn(&w->buf, b, 4);
}

void pim_recw_init(pim_recw_t *w)
{
	pim_buf_init(&w->buf);
	w->count = 0;
	recw_u32(w, 0); /* count, patched by pim_recw_finish */
	recw_u32(w, 0);
}

void pim_recw_free(pim_recw_t *w)
{
	pim_buf_free(&w->buf);
	w->count = 0;
}

void pim_recw_raw(pim_recw_t *w, const uint8_t *bytes, size_t len)
{
	pim_buf_addn(&w->buf, (const char *)bytes, len);
	w->count++;
}

void pim_recw_string(pim_recw_t *w, uint16_t id, const char *utf8)
{
	recw_u32(w, ((uint32_t)id << 16) | PIM_VT_LPWSTR);
	pim_buf_add_utf8_as_utf16le(&w->buf, utf8 ? utf8 : "");
	pim_buf_addn(&w->buf, "\0\0", 2);
	w->count++;
}

void pim_recw_int(pim_recw_t *w, uint16_t id, uint16_t type, int32_t value)
{
	recw_u32(w, ((uint32_t)id << 16) | type);
	if (type == PIM_VT_I2 || type == PIM_VT_UI2) {
		char b[2] = { (char)(value & 0xff), (char)((value >> 8) & 0xff) };
		pim_buf_addn(&w->buf, b, 2);
	} else {
		recw_u32(w, (uint32_t)value);
	}
	w->count++;
}

void pim_recw_filetime(pim_recw_t *w, uint16_t id, uint64_t filetime)
{
	recw_u32(w, ((uint32_t)id << 16) | PIM_VT_FILETIME);
	recw_u32(w, (uint32_t)(filetime & 0xffffffffu));
	recw_u32(w, (uint32_t)(filetime >> 32));
	w->count++;
}

void pim_recw_blob(pim_recw_t *w, uint16_t id, const uint8_t *bytes, size_t len)
{
	recw_u32(w, ((uint32_t)id << 16) | PIM_VT_BLOB);
	recw_u32(w, (uint32_t)len);
	pim_buf_addn(&w->buf, (const char *)bytes, len);
	w->count++;
}

void pim_recw_empty(pim_recw_t *w, uint16_t id, uint16_t type)
{
	recw_u32(w, ((uint32_t)id << 16) | type | PIM_PROP_FLAG_EMPTY);
	w->count++;
}

uint8_t *pim_recw_finish(pim_recw_t *w, size_t *len)
{
	if (w->buf.oom || !w->buf.data) {
		pim_recw_free(w);
		return NULL;
	}
	uint32_t n = w->count;
	w->buf.data[0] = (char)(n & 0xff);
	w->buf.data[1] = (char)((n >> 8) & 0xff);
	w->buf.data[2] = (char)((n >> 16) & 0xff);
	w->buf.data[3] = (char)(n >> 24);
	w->count = 0;
	return (uint8_t *)pim_buf_steal(&w->buf, len);
}

size_t pim_record_prop_extent(const pim_record_t *record, size_t index)
{
	if (index >= record->count)
		return 0;
	size_t end = index + 1 < record->count ? record->props[index + 1].offset : record->consumed;
	return end - record->props[index].offset;
}
