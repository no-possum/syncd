/* SPDX-License-Identifier: MIT */
/* sync_codec.c -- see sync_codec.h. */
#include "sync_codec.h"

#include "../rra/replication/rra_file_object.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define SYNC_FILE_DECODER_VERSION 1

const char *sync_codec_status_str(sync_codec_status_t s)
{
	switch (s) {
	case SYNC_CODEC_OK: return "ok";
	case SYNC_CODEC_UNSUPPORTED: return "no encoder";
	case SYNC_CODEC_INVALID: return "cannot be encoded";
	case SYNC_CODEC_NOMEM: return "out of memory";
	}
	return "?";
}

store_kind_t sync_codec_kind_for_datastore(const char *datastore)
{
	if (!datastore)
		return STORE_KIND_OTHER;
	if (strcasecmp(datastore, "File") == 0)
		return STORE_KIND_FILES;
	if (strcasecmp(datastore, "Contact") == 0)
		return STORE_KIND_CONTACTS;
	if (strcasecmp(datastore, "Appointment") == 0)
		return STORE_KIND_CALENDAR;
	if (strcasecmp(datastore, "Task") == 0)
		return STORE_KIND_TASKS;
	return STORE_KIND_OTHER;
}

void sync_decoded_free(sync_decoded_t *d)
{
	if (!d)
		return;
	free(d->body);
	free(d->warnings);
	memset(d, 0, sizeof(*d));
}

static void decode_file(const uint8_t *payload, size_t length, sync_decoded_t *out)
{
	static _Thread_local rra_file_object_t tls;
	rra_file_object_t *fo = &tls;
	store_decoded_t *d = &out->decoded;
	out->have = true;
	d->decoder_version = SYNC_FILE_DECODER_VERSION;
	d->media_type = "application/octet-stream";
	if (rra_file_object_decode(payload, length, fo) != RRA_OK) {
		d->status = STORE_DECODE_FAILED;
		out->warnings = strdup("the payload does not have the File layout (u32 attributes, UTF-16 path, content)");
		d->warnings = out->warnings;
		return;
	}
	size_t n = 0;
	for (; fo->path[n] && n + 1 < sizeof(out->path); n++)
		out->path[n] = fo->path[n] == '\\' ? '/' : fo->path[n];
	out->path[n] = '\0';
	const char *base = strrchr(out->path, '/');
	snprintf(out->summary, sizeof(out->summary), "%.255s", base ? base + 1 : out->path);
	d->path = out->path;
	d->summary = out->summary;
	d->is_directory = (fo->attributes & RRA_FILE_ATTR_DIRECTORY) != 0;
	d->status = STORE_DECODE_OK;
	if (!d->is_directory) {
		d->in_raw = true;
		d->raw_offset = (size_t)(fo->content - payload);
		d->length = fo->content_length;
	}
	if (fo->attributes != RRA_FILE_ATTR_FILE && fo->attributes != RRA_FILE_ATTR_DIRECTORY) {
		char note[96];
		snprintf(note, sizeof(note), "attributes word is 0x%08x (0x20 file / 0x10 directory expected)", fo->attributes);
		out->warnings = strdup(note);
		d->warnings = out->warnings;
		d->status = STORE_DECODE_PARTIAL;
	}
}

static void decode_pim(pim_kind_t kind, const uint8_t *payload, size_t length, const sync_codec_options_t *options,
	sync_decoded_t *out)
{
	store_decoded_t *d = &out->decoded;
	pim_decode_options_t po = { .uid = options && options->uid ? options->uid : "unknown",
		.tz = options ? options->tz : NULL, .dtstamp = options ? options->dtstamp : NULL };
	pim_decoded_t pd;
	pim_decode(kind, payload, length, &po, &pd);
	out->have = true;
	d->decoder_version = PIM_DECODER_VERSION;
	d->media_type = pd.media_type ? pd.media_type : (kind == PIM_KIND_CONTACT ? "text/vcard" : "text/calendar");
	if (pd.summary)
		snprintf(out->summary, sizeof(out->summary), "%s", pd.summary);
	d->summary = out->summary;
	if (pd.notes && *pd.notes) {
		out->warnings = strdup(pd.notes);
		d->warnings = out->warnings;
	}
	if (pd.state == PIM_DECODE_FAILED || !pd.text) {
		d->status = STORE_DECODE_FAILED;
	} else {
		d->status = pd.state == PIM_DECODE_OK ? STORE_DECODE_OK : STORE_DECODE_PARTIAL;
		out->body = pd.text; /* take ownership */
		pd.text = NULL;
		d->body = (const uint8_t *)out->body;
		d->length = pd.text_len;
	}
	d->dt_start = pd.dt_start; /* index only; 0 = unknown */
	d->dt_end = pd.dt_end;
	pim_decoded_free(&pd);
}

void sync_codec_decode(store_kind_t kind, const uint8_t *payload, size_t length, const sync_codec_options_t *options,
	sync_decoded_t *out)
{
	memset(out, 0, sizeof(*out));
	switch (kind) {
	case STORE_KIND_FILES:
		decode_file(payload, length, out);
		break;
	case STORE_KIND_CONTACTS:
		decode_pim(PIM_KIND_CONTACT, payload, length, options, out);
		break;
	case STORE_KIND_CALENDAR:
		decode_pim(PIM_KIND_APPOINTMENT, payload, length, options, out);
		break;
	case STORE_KIND_TASKS:
		decode_pim(PIM_KIND_TASK, payload, length, options, out);
		break;
	default:
		break;
	}
}

sync_codec_status_t sync_codec_encode(store_kind_t kind, const store_item_info_t *item, const uint8_t *body,
	size_t body_length, const uint8_t *previous, size_t previous_length, const sync_codec_options_t *options,
	uint8_t **payload, size_t *length, char *why, size_t why_size)
{
	if (why && why_size)
		why[0] = '\0';
	if (!item || !payload || !length)
		return SYNC_CODEC_INVALID;
	*payload = NULL;
	*length = 0;
	switch (kind) {
	case STORE_KIND_FILES: {
		if (!item->path[0] || !rra_file_object_path_ok(item->path)) {
			if (why)
				snprintf(why, why_size, "'%s' is not a path the device's synchronized folder can hold", item->path);
			return SYNC_CODEC_INVALID;
		}
		rra_status_t st = rra_file_object_encode(item->is_directory ? RRA_FILE_ATTR_DIRECTORY : RRA_FILE_ATTR_FILE,
			item->path, item->is_directory ? NULL : body, item->is_directory ? 0 : body_length, payload, length);
		if (st == RRA_ERR_NOMEM)
			return SYNC_CODEC_NOMEM;
		if (st != RRA_OK) {
			if (why)
				snprintf(why, why_size, "building the File object for '%s': %s", item->path, rra_status_str(st));
			return SYNC_CODEC_INVALID;
		}
		return SYNC_CODEC_OK;
	}
	case STORE_KIND_CONTACTS:
	case STORE_KIND_CALENDAR:
	case STORE_KIND_TASKS: {
		/* vCard / VEVENT / VTODO -> property stream, as an edit of `previous`
		 * (pim_encode changes only the fields the text changes). UNVERIFIED on
		 * hardware: docs/architecture/PIM.md. */
		if (!options || !options->allow_pim_encode) {
			if (why)
				snprintf(why, why_size, "sending %s to the device is off ([sync] push_pim)", store_kind_str(kind));
			return SYNC_CODEC_UNSUPPORTED;
		}
		pim_kind_t pk = kind == STORE_KIND_CONTACTS ? PIM_KIND_CONTACT : kind == STORE_KIND_CALENDAR ?
			PIM_KIND_APPOINTMENT : PIM_KIND_TASK;
		pim_encode_options_t eo = { .tz = options ? options->tz : NULL };
		pim_encoded_t enc;
		pim_status_t ps = pim_encode(pk, (const char *)body, body_length, previous, previous_length, &eo, &enc);
		if (why && why_size && ps != PIM_OK) {
			/* first line of the encoder's notes says why */
			const char *note = enc.notes && *enc.notes ? enc.notes : "the text could not be encoded";
			if (strncmp(note, "warning: ", 9) == 0)
				note += 9;
			snprintf(why, why_size, "%.*s", (int)strcspn(note, "\n"), note);
		}
		if (ps == PIM_OK) {
			*payload = enc.payload;
			*length = enc.len;
			enc.payload = NULL;
		}
		pim_encoded_free(&enc);
		switch (ps) {
		case PIM_OK: return SYNC_CODEC_OK;
		case PIM_ERR_NOMEM: return SYNC_CODEC_NOMEM;
		case PIM_ERR_UNSUPPORTED: return SYNC_CODEC_UNSUPPORTED; /* e.g. a changed recurrence: the item stays pending */
		default: return SYNC_CODEC_INVALID;
		}
	}
	default:
		if (why)
			snprintf(why, why_size, "datastores without a codec are never written");
		return SYNC_CODEC_UNSUPPORTED;
	}
}

/* ---- the UID inside stored iCalendar / vCard text ---- */

bool sync_codec_text_uid(const uint8_t *body, size_t length, char *out, size_t size)
{
	if (!body || !out || size == 0)
		return false;
	out[0] = '\0';
	int depth = 0;
	bool wanted = false; /* inside the object the UID of which counts: a VEVENT, VTODO or the VCARD itself */
	size_t pos = 0;
	char line[1024];
	while (pos < length) {
		/* one logical line: physical lines joined where the next starts with a space or tab */
		size_t n = 0;
		for (;;) {
			size_t eol = pos;
			while (eol < length && body[eol] != '\n')
				eol++;
			size_t end = eol;
			if (end > pos && body[end - 1] == '\r')
				end--;
			size_t from = pos;
			if (n > 0 && from < end && (body[from] == ' ' || body[from] == '\t'))
				from++; /* the fold marker itself is not content */
			for (size_t i = from; i < end && n + 1 < sizeof(line); i++)
				line[n++] = (char)body[i];
			pos = eol < length ? eol + 1 : length;
			if (pos >= length || (body[pos] != ' ' && body[pos] != '\t'))
				break;
		}
		line[n] = '\0';
		if (!strncasecmp(line, "BEGIN:", 6)) {
			const char *name = line + 6;
			depth++;
			if ((depth == 1 && !strncasecmp(name, "VCARD", 5)) ||
				(depth == 2 && (!strncasecmp(name, "VEVENT", 6) || !strncasecmp(name, "VTODO", 5))))
				wanted = true;
			continue;
		}
		if (!strncasecmp(line, "END:", 4)) {
			if (wanted && ((depth == 1 && !strncasecmp(line + 4, "VCARD", 5)) || depth == 2))
				wanted = false;
			if (depth > 0)
				depth--;
			continue;
		}
		if (!wanted || strncasecmp(line, "UID", 3) != 0 || (line[3] != ':' && line[3] != ';'))
			continue;
		const char *colon = strchr(line + 3, ':');
		if (!colon)
			continue;
		size_t o = 0;
		for (const char *p = colon + 1; *p && o + 1 < size; p++) {
			if (*p == '\\' && (p[1] == '\\' || p[1] == ',' || p[1] == ';'))
				p++;
			out[o++] = *p;
		}
		while (o > 0 && (out[o - 1] == ' ' || out[o - 1] == '\t'))
			o--;
		out[o] = '\0';
		return o > 0;
	}
	return false;
}
