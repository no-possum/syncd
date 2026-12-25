/* SPDX-License-Identifier: MIT */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "partnership.h"
#include "../rapi/ops/registry_ops.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

const char *partnership_status_str(partnership_status_t s)
{
	switch (s) {
	case PARTNERSHIP_OK: return "ok";
	case PARTNERSHIP_ERR_ARGS: return "bad arguments";
	case PARTNERSHIP_ERR_REGISTRY: return "device registry call failed";
	case PARTNERSHIP_ERR_SLOT_IN_USE: return "that slot already holds a partnership";
	case PARTNERSHIP_ERR_NO_FREE_SLOT: return "both partnership slots are in use";
	case PARTNERSHIP_ERR_SLOT_EMPTY: return "that slot is empty";
	case PARTNERSHIP_ERR_RANDOM: return "could not generate a partner id";
	}
	return "unknown";
}

const char *partnership_last_error(const partnership_backend_t *be)
{
	const char *s = (be && be->describe) ? be->describe(be->ctx) : NULL;
	return s ? s : "";
}

static void slot_key(int slot, char *out, size_t out_size)
{
	snprintf(out, out_size, "%s\\P%d", PARTNERSHIP_KEY_PARTNERS, slot);
}

partnership_status_t partnership_read(const partnership_backend_t *be, partnership_table_t *out)
{
	if (!be || !out)
		return PARTNERSHIP_ERR_ARGS;
	memset(out, 0, sizeof(*out));

	int rc = be->get_dword(be->ctx, PARTNERSHIP_KEY_PARTNERS, PARTNERSHIP_VALUE_CURRENT, &out->current);
	if (rc == PREG_ERROR)
		return PARTNERSHIP_ERR_REGISTRY;
	out->current_known = rc == PREG_OK;

	for (int i = 1; i <= PARTNERSHIP_SLOTS; i++) {
		char key[160];
		slot_key(i, key, sizeof(key));
		partnership_slot_t *s = &out->slot[i];

		rc = be->get_dword(be->ctx, key, PARTNERSHIP_VALUE_ID, &s->id);
		if (rc == PREG_ERROR)
			return PARTNERSHIP_ERR_REGISTRY;
		if (rc == PREG_OK)
			s->key_present = true;
		else
			s->id = 0;

		rc = be->get_string(be->ctx, key, PARTNERSHIP_VALUE_NAME, s->name, sizeof(s->name));
		if (rc == PREG_ERROR)
			return PARTNERSHIP_ERR_REGISTRY;
		if (rc == PREG_OK)
			s->key_present = true;
		else
			s->name[0] = '\0';
	}
	return PARTNERSHIP_OK;
}

int partnership_first_free_slot(const partnership_table_t *t)
{
	for (int i = 1; i <= PARTNERSHIP_SLOTS; i++)
		if (t->slot[i].id == 0)
			return i;
	return 0;
}

int partnership_find_id(const partnership_table_t *t, uint32_t id)
{
	if (id == 0)
		return 0;
	for (int i = 1; i <= PARTNERSHIP_SLOTS; i++)
		if (t->slot[i].id == id)
			return i;
	return 0;
}

static bool random_u32(uint32_t *out)
{
	int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return false;
	ssize_t n = read(fd, out, sizeof(*out));
	close(fd);
	return n == (ssize_t)sizeof(*out);
}

partnership_status_t partnership_create(const partnership_backend_t *be, int slot, const char *name,
	partnership_id_taken_fn taken, void *taken_user, int *out_slot, uint32_t *out_id)
{
	if (!be || !name || name[0] == '\0' || slot < 0 || slot > PARTNERSHIP_SLOTS ||
			strlen(name) >= PARTNERSHIP_NAME_MAX)
		return PARTNERSHIP_ERR_ARGS;

	partnership_table_t t;
	partnership_status_t st = partnership_read(be, &t);
	if (st != PARTNERSHIP_OK)
		return st;

	if (slot == 0) {
		slot = partnership_first_free_slot(&t);
		if (slot == 0)
			return PARTNERSHIP_ERR_NO_FREE_SLOT;
	} else if (t.slot[slot].id != 0) {
		return PARTNERSHIP_ERR_SLOT_IN_USE;
	}

	/* librra used random() seeded from time(); the device only needs the id
	 * to be nonzero and distinct from the other slot's. */
	uint32_t id = 0;
	for (int tries = 0; tries < 64; tries++) {
		uint32_t candidate;
		if (!random_u32(&candidate))
			return PARTNERSHIP_ERR_RANDOM;
		/* librra's ids came from random(): 31 bits, never negative as a
		 * signed DWORD. Stay inside that proven range. */
		candidate &= 0x7fffffffu;
		if (candidate == 0 || partnership_find_id(&t, candidate) != 0)
			continue;
		if (taken && taken(candidate, taken_user))
			continue;
		id = candidate;
		break;
	}
	if (id == 0)
		return PARTNERSHIP_ERR_RANDOM;

	char key[160];
	slot_key(slot, key, sizeof(key));
	if (be->set_dword(be->ctx, key, PARTNERSHIP_VALUE_ID, id) != PREG_OK ||
			be->set_string(be->ctx, key, PARTNERSHIP_VALUE_NAME, name) != PREG_OK ||
			be->set_dword(be->ctx, PARTNERSHIP_KEY_PARTNERS, PARTNERSHIP_VALUE_CURRENT, (uint32_t)slot) != PREG_OK)
		return PARTNERSHIP_ERR_REGISTRY;

	if (out_slot)
		*out_slot = slot;
	if (out_id)
		*out_id = id;
	return PARTNERSHIP_OK;
}

partnership_status_t partnership_set_current(const partnership_backend_t *be, int slot)
{
	if (!be || slot < 1 || slot > PARTNERSHIP_SLOTS)
		return PARTNERSHIP_ERR_ARGS;
	partnership_table_t t;
	partnership_status_t st = partnership_read(be, &t);
	if (st != PARTNERSHIP_OK)
		return st;
	if (t.slot[slot].id == 0)
		return PARTNERSHIP_ERR_SLOT_EMPTY;
	if (be->set_dword(be->ctx, PARTNERSHIP_KEY_PARTNERS, PARTNERSHIP_VALUE_CURRENT, (uint32_t)slot) != PREG_OK)
		return PARTNERSHIP_ERR_REGISTRY;
	return PARTNERSHIP_OK;
}

partnership_status_t partnership_clear(const partnership_backend_t *be, int slot, bool force, uint32_t *out_old_id)
{
	if (!be || slot < 1 || slot > PARTNERSHIP_SLOTS)
		return PARTNERSHIP_ERR_ARGS;
	partnership_table_t t;
	partnership_status_t st = partnership_read(be, &t);
	if (st != PARTNERSHIP_OK)
		return st;
	if (out_old_id)
		*out_old_id = t.slot[slot].id;
	if (t.slot[slot].id == 0 && t.slot[slot].name[0] == '\0' && !force)
		return PARTNERSHIP_ERR_SLOT_EMPTY;

	char key[160];
	slot_key(slot, key, sizeof(key));
	if (be->set_dword(be->ctx, key, PARTNERSHIP_VALUE_ID, 0) != PREG_OK ||
			be->set_string(be->ctx, key, PARTNERSHIP_VALUE_NAME, "") != PREG_OK)
		return PARTNERSHIP_ERR_REGISTRY;
	return PARTNERSHIP_OK;
}

void partnership_default_host_name(char *out, size_t out_size)
{
	char host[256] = "";
	if (gethostname(host, sizeof(host) - 1) != 0 || host[0] == '\0')
		snprintf(host, sizeof(host), "syncd");
	host[sizeof(host) - 1] = '\0';
	char *dot = strchr(host, '.');
	if (dot)
		*dot = '\0';
	snprintf(out, out_size, "%s", host);
}

/* ===================== RAPI backend ===================== */

static void set_error(partnership_rapi_ctx_t *c, const char *what, const char *key, const char *value,
	reg_status_t st, const reg_detail_t *d)
{
	if (st == REG_ERR_DEVICE || st == REG_ERR_PROTOCOL)
		snprintf(c->error, sizeof(c->error), "%s HKLM\\%s%s%s: %s (status %d, last_error 0x%08x)", what, key,
			value ? " value " : "", value ? value : "", reg_status_str(st), d->status, d->last_error);
	else
		snprintf(c->error, sizeof(c->error), "%s HKLM\\%s%s%s: %s", what, key, value ? " value " : "",
			value ? value : "", reg_status_str(st));
}

static bool is_not_found(reg_status_t st, const reg_detail_t *d)
{
	return st == REG_ERR_DEVICE && d->status == RAPI_WIN32_ERROR_FILE_NOT_FOUND;
}

/*
 * A value that does not exist. [HW, Jornada 720, 2026-12-18] CE 3.0 answers
 * CeRegQueryValueEx for a value that is not there with ERROR_INVALID_PARAMETER
 * (87), not ERROR_FILE_NOT_FOUND (2): querying PId in a P2 key that exists but
 * has never held a partnership returned 87 while P1 read normally. Both mean
 * "no such value" here. For opening a key, see key_is_missing().
 */
#define WIN32_ERROR_INVALID_PARAMETER 87
static bool is_value_missing(reg_status_t st, const reg_detail_t *d)
{
	return st == REG_ERR_DEVICE &&
		(d->status == RAPI_WIN32_ERROR_FILE_NOT_FOUND || d->status == WIN32_ERROR_INVALID_PARAMETER);
}

/*
 * [HW, Jornada 720, 2026-12-24] Opening a key that does not exist also answers
 * 87. A slot that is wrongly taken for empty could be overwritten, so 87 alone
 * is not enough: the key counts as missing only if the nearest parent that can
 * be opened lists its subkeys to the end without it. Any doubt is "no".
 */
#define SUBKEYS_MAX 4096
static bool key_is_missing(rapi_session_t *session, const char *key)
{
	char parent[160];
	int n = snprintf(parent, sizeof(parent), "%s", key);
	if (n < 0 || (size_t)n >= sizeof(parent))
		return false;
	char *cut = strrchr(parent, '\\');
	const char *leaf = cut ? cut + 1 : key;
	reg_detail_t d = {0};
	rapi_hkey_t h = RAPI_HKEY_LOCAL_MACHINE;
	if (cut) {
		*cut = '\0';
		reg_status_t st = rapi_op_reg_open_key(session, RAPI_HKEY_LOCAL_MACHINE, parent, &h, &d);
		if (is_not_found(st, &d))
			return true;
		if (st == REG_ERR_DEVICE && d.status == WIN32_ERROR_INVALID_PARAMETER)
			return key_is_missing(session, parent);
		if (st != REG_OK)
			return false;
	}
	bool missing = false;
	for (uint32_t i = 0; i < SUBKEYS_MAX; i++) {
		char *name = NULL;
		reg_status_t st = rapi_op_reg_enum_key(session, h, i, &name, NULL, NULL, &d);
		if (st != REG_OK) {
			missing = st == REG_END;
			break;
		}
		bool found = name && strcasecmp(name, leaf) == 0;
		free(name);
		if (found)
			break;
	}
	if (cut)
		rapi_op_reg_close_key(session, h, NULL);
	return missing;
}

/* Opens for reading. PREG_OK / PREG_NOT_FOUND / PREG_ERROR. */
static int rapi_query(partnership_rapi_ctx_t *c, const char *key, const char *value, reg_value_t *out)
{
	reg_detail_t d = {0};
	rapi_hkey_t h = 0;
	reg_status_t st = rapi_op_reg_open_key(c->session, RAPI_HKEY_LOCAL_MACHINE, key, &h, &d);
	if (st != REG_OK) {
		if (is_not_found(st, &d))
			return PREG_NOT_FOUND;
		if (st == REG_ERR_DEVICE && d.status == WIN32_ERROR_INVALID_PARAMETER &&
			key_is_missing(c->session, key)) {
			c->missing_reported_as_87++;
			return PREG_NOT_FOUND;
		}
		set_error(c, "open", key, NULL, st, &d);
		return PREG_ERROR;
	}
	memset(out, 0, sizeof(*out));
	st = rapi_op_reg_query_value(c->session, h, value, out, &d);
	int rc = PREG_OK;
	if (st != REG_OK) {
		rc = is_value_missing(st, &d) ? PREG_NOT_FOUND : PREG_ERROR;
		if (rc == PREG_ERROR)
			set_error(c, "query", key, value, st, &d);
		else if (d.status == WIN32_ERROR_INVALID_PARAMETER)
			c->missing_reported_as_87++;
	}
	rapi_op_reg_close_key(c->session, h, NULL);
	return rc;
}

static int rapi_get_dword(void *ctx, const char *key, const char *value, uint32_t *out)
{
	partnership_rapi_ctx_t *c = ctx;
	reg_value_t v;
	int rc = rapi_query(c, key, value, &v);
	if (rc != PREG_OK)
		return rc;
	if (v.type != RAPI_REG_DWORD || v.byte_len != 4) {
		snprintf(c->error, sizeof(c->error), "HKLM\\%s value %s is not a REG_DWORD (type %u, %u bytes)", key,
			value, v.type, v.byte_len);
		rc = PREG_ERROR;
	} else {
		*out = v.dword;
	}
	reg_value_free(&v);
	return rc;
}

static int rapi_get_string(void *ctx, const char *key, const char *value, char *out, size_t out_size)
{
	partnership_rapi_ctx_t *c = ctx;
	reg_value_t v;
	int rc = rapi_query(c, key, value, &v);
	if (rc != PREG_OK)
		return rc;
	if (v.type != RAPI_REG_SZ && v.type != RAPI_REG_EXPAND_SZ) {
		snprintf(c->error, sizeof(c->error), "HKLM\\%s value %s is not a string (type %u)", key, value, v.type);
		rc = PREG_ERROR;
	} else {
		snprintf(out, out_size, "%s", v.str ? v.str : "");
	}
	reg_value_free(&v);
	return rc;
}

static int rapi_set(partnership_rapi_ctx_t *c, const char *key, const char *value, uint32_t type,
	const uint8_t *data, uint32_t len)
{
	reg_detail_t d = {0};
	rapi_hkey_t h = 0;
	/* CeRegCreateKeyEx opens the key if it exists and creates it (and, as on
	 * desktop Windows, missing parents) otherwise. */
	reg_status_t st;
	if (strcmp(key, PARTNERSHIP_KEY_PARTNERS) != 0) {
		/* Do not rely on the device creating missing parents: make sure the
		 * Partners key itself exists before creating P<n> under it. */
		st = rapi_op_reg_create_key(c->session, RAPI_HKEY_LOCAL_MACHINE, PARTNERSHIP_KEY_PARTNERS, NULL, &h,
			NULL, &d);
		if (st != REG_OK) {
			set_error(c, "create/open", PARTNERSHIP_KEY_PARTNERS, NULL, st, &d);
			return PREG_ERROR;
		}
		rapi_op_reg_close_key(c->session, h, NULL);
		h = 0;
	}
	st = rapi_op_reg_create_key(c->session, RAPI_HKEY_LOCAL_MACHINE, key, NULL, &h, NULL, &d);
	if (st != REG_OK) {
		set_error(c, "create/open", key, NULL, st, &d);
		return PREG_ERROR;
	}
	reg_verify_result_t verify = REG_VERIFY_NOT_RUN;
	st = rapi_op_reg_set_value_verified(c->session, h, value, type, data, len, &verify, &d);
	int rc = PREG_OK;
	if (st != REG_OK) {
		if (st == REG_ERR_VERIFY)
			snprintf(c->error, sizeof(c->error), "set HKLM\\%s value %s: written but read-back differs (%s)",
				key, value, reg_verify_str(verify));
		else
			set_error(c, "set", key, value, st, &d);
		rc = PREG_ERROR;
	}
	rapi_op_reg_close_key(c->session, h, NULL);
	return rc;
}

static int rapi_set_dword(void *ctx, const char *key, const char *value, uint32_t v)
{
	uint8_t le[4] = { (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24) };
	return rapi_set(ctx, key, value, RAPI_REG_DWORD, le, 4);
}

static int rapi_set_string(void *ctx, const char *key, const char *value, const char *v)
{
	partnership_rapi_ctx_t *c = ctx;
	uint8_t *bytes = NULL;
	uint32_t len = 0;
	reg_status_t st = reg_encode_sz(v, &bytes, &len);
	if (st != REG_OK) {
		snprintf(c->error, sizeof(c->error), "cannot encode string for %s: %s", value, reg_status_str(st));
		return PREG_ERROR;
	}
	int rc = rapi_set(c, key, value, RAPI_REG_SZ, bytes, len);
	free(bytes);
	return rc;
}

static const char *rapi_describe(void *ctx)
{
	return ((partnership_rapi_ctx_t *)ctx)->error;
}

void partnership_rapi_backend(rapi_session_t *session, partnership_rapi_ctx_t *storage, partnership_backend_t *out)
{
	memset(storage, 0, sizeof(*storage));
	storage->session = session;
	out->ctx = storage;
	out->get_dword = rapi_get_dword;
	out->get_string = rapi_get_string;
	out->set_dword = rapi_set_dword;
	out->set_string = rapi_set_string;
	out->describe = rapi_describe;
}
