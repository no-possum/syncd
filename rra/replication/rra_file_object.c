/* SPDX-License-Identifier: MIT */
#include "rra_file_object.h"
#include "../wire/rra_command.h"

#include "wstr.h"

#include <stdlib.h>
#include <string.h>

rra_status_t rra_file_object_decode(const uint8_t *p, size_t len, rra_file_object_t *out)
{
	if (!p || !out)
		return RRA_ERR_ARG;
	memset(out, 0, sizeof(*out));
	if (len < 4 + 2 + 2)
		return RRA_ERR_PROTOCOL;
	out->attributes = rra_get_u32(p);
	wchar16_t units[RRA_FILE_PATH_MAX_UNITS];
	size_t n = 0, pos = 4;
	bool terminated = false;
	while (pos + 1 < len) {
		uint16_t u = rra_get_u16(p + pos);
		pos += 2;
		if (!u) {
			terminated = true;
			break;
		}
		if (n == RRA_FILE_PATH_MAX_UNITS)
			return RRA_ERR_PROTOCOL;
		units[n++] = u;
	}
	if (!terminated || n == 0)
		return RRA_ERR_PROTOCOL;
	char *utf8 = wstr_to_utf8(units, n);
	if (!utf8)
		return RRA_ERR_NOMEM;
	if (strlen(utf8) >= sizeof(out->path)) {
		free(utf8);
		return RRA_ERR_PROTOCOL;
	}
	strcpy(out->path, utf8);
	free(utf8);
	out->content = p + pos;
	out->content_length = len - pos;
	return RRA_OK;
}

bool rra_file_object_path_ok(const char *path)
{
	if (!path || !*path)
		return false;
	size_t component = 0;
	bool dots_only = true;
	for (const unsigned char *c = (const unsigned char *)path;; c++) {
		if (*c == '/' || *c == '\\' || *c == '\0') {
			if (component == 0 || (dots_only && component <= 2))
				return false; /* empty, "." or ".." */
			if (*c == '\0')
				break;
			component = 0;
			dots_only = true;
			continue;
		}
		if (*c < 0x20 || strchr(":*?\"<>|", *c))
			return false;
		if (*c != '.')
			dots_only = false;
		component++;
	}
	wchar16_t *w = wstr_from_utf8(path);
	if (!w)
		return false;
	size_t units = wstr_strlen(w);
	wstr_free(w);
	return units <= RRA_FILE_PATH_MAX_UNITS;
}

rra_status_t rra_file_object_encode(uint32_t attributes, const char *path, const uint8_t *content, size_t content_length,
	uint8_t **out, size_t *out_length)
{
	if (!out || !out_length || !rra_file_object_path_ok(path))
		return RRA_ERR_ARG;
	if (attributes != RRA_FILE_ATTR_FILE && attributes != RRA_FILE_ATTR_DIRECTORY)
		return RRA_ERR_ARG;
	if ((attributes == RRA_FILE_ATTR_DIRECTORY && content_length) || (content_length && !content))
		return RRA_ERR_ARG;
	wchar16_t *w = wstr_from_utf8(path);
	if (!w)
		return RRA_ERR_NOMEM;
	size_t units = wstr_strlen(w);
	size_t total = 4 + 2 * (units + 1) + content_length;
	uint8_t *buf = malloc(total);
	if (!buf) {
		wstr_free(w);
		return RRA_ERR_NOMEM;
	}
	rra_put_u32(buf, attributes);
	for (size_t i = 0; i < units; i++)
		rra_put_u16(buf + 4 + 2 * i, w[i] == '/' ? '\\' : w[i]);
	rra_put_u16(buf + 4 + 2 * units, 0);
	if (content_length)
		memcpy(buf + 4 + 2 * (units + 1), content, content_length);
	wstr_free(w);
	*out = buf;
	*out_length = total;
	return RRA_OK;
}
