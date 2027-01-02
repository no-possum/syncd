/* SPDX-License-Identifier: MIT */
/* device_api_partnership.c -- partnership.* (see device_api.h). The rules are
 * the CLI's (cli/syncd_cli.c): an occupied slot is never overwritten, clearing
 * sets the id to 0 and deletes no key, and the host keeps a record of every
 * partnership it created so it can recognise its own. */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "../sync/partnership.h"
#include "../sync/sync_prefs.h"
#include "device_api_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
	partnership_rapi_ctx_t rapi;
	partnership_backend_t be;
	sync_device_prefs_t prefs;
	partnership_table_t table;
} pship_t;

/* ---------------- parameters ---------------- */

static bool param_slot(const sjson_value_t *params, bool required, dev_args_t *a, syncd_api_error_t *err)
{
	uint64_t slot = 0;
	if (!dev_param_uint(params, "slot", 1, PARTNERSHIP_SLOTS, &slot, err))
		return false;
	a->slot = (int)slot;
	if (slot)
		snprintf(a->target, sizeof(a->target), "slot %d", a->slot);
	return slot || !required || dev_bad(err, "'slot' is required (1 or 2)");
}

static bool parse_slot(const sjson_value_t *params, dev_args_t *a, syncd_api_error_t *err)
{
	return param_slot(params, true, a, err);
}

static bool parse_delete(const sjson_value_t *params, dev_args_t *a, syncd_api_error_t *err)
{
	if (!param_slot(params, true, a, err))
		return false;
	const char *id = sjson_get_string(params, "id", NULL);
	char *end = NULL;
	unsigned long n = id ? strtoul(id, &end, 16) : 0;
	if (!id || end == id || *end || n == 0 || n > UINT32_MAX)
		return dev_bad(err, "'id' is required: the partnership id in that slot, as partnership.list shows it");
	a->partner_id = (uint32_t)n;
	return true;
}

static bool parse_create(const sjson_value_t *params, dev_args_t *a, syncd_api_error_t *err)
{
	char name[PARTNERSHIP_NAME_MAX];
	if (!param_slot(params, false, a, err))
		return false;
	const char *given = sjson_get_string(params, "name", NULL);
	if (given && (!*given || strlen(given) >= sizeof(name) || strpbrk(given, "\r\n|")))
		return dev_bad(err, "'name' must be 1 to %d bytes, without line breaks or |", PARTNERSHIP_NAME_MAX - 1);
	if (given)
		snprintf(name, sizeof(name), "%s", given);
	else
		partnership_default_host_name(name, sizeof(name));
	a->name = strdup(name);
	if (!a->name)
		return dev_fail(err, "internal_error", "out of memory");
	const sjson_value_t *streams = sjson_get(params, "streams");
	if (!streams || streams->type == SJSON_NULL)
		return true;
	if (streams->type != SJSON_ARRAY)
		return dev_bad(err, "'streams' must be an array of files, contacts, calendar, tasks");
	a->have_streams = true;
	for (const sjson_value_t *v = streams->first_child; v; v = v->next) {
		sync_stream_t s;
		if (v->type != SJSON_STRING || !sync_stream_parse(v->string, &s))
			return dev_bad(err, "'streams' must be an array of files, contacts, calendar, tasks");
		a->stream[s] = true;
	}
	return true;
}

/* ---------------- device side ---------------- */

static bool fail_pship(syncd_api_error_t *err, const pship_t *p, partnership_status_t st)
{
	const char *detail = partnership_last_error(&p->be);
	switch (st) {
	case PARTNERSHIP_ERR_SLOT_IN_USE:
	case PARTNERSHIP_ERR_NO_FREE_SLOT:
		return dev_fail(err, "exists", "%s", partnership_status_str(st));
	case PARTNERSHIP_ERR_SLOT_EMPTY:
		return dev_fail(err, "not_found", "%s", partnership_status_str(st));
	default:
		return dev_fail(err, "device_error", "%s%s%s", partnership_status_str(st), detail[0] ? ": " : "", detail);
	}
}

static bool open_pship(dev_call_t *c, pship_t *p, syncd_api_error_t *err)
{
	memset(p, 0, sizeof(*p));
	partnership_rapi_backend(c->rapi, &p->rapi, &p->be);
	if (!sync_device_prefs_load(dev_profile_dir(), c->device, &p->prefs))
		return dev_fail(err, "internal_error", "cannot read this host's partnership records");
	partnership_status_t st = partnership_read(&p->be, &p->table);
	return st == PARTNERSHIP_OK || fail_pship(err, p, st);
}

/* We have a record for the id, and the device still shows the name we wrote. */
static bool is_ours(const pship_t *p, const partnership_slot_t *s)
{
	const sync_partner_record_t *r = s->id ? sync_device_prefs_find_partner(&p->prefs, s->id) : NULL;
	return r && strcmp(r->name, s->name) == 0;
}

static void write_slot(sjson_out_t *o, const pship_t *p, int slot)
{
	const partnership_slot_t *s = &p->table.slot[slot];
	const sync_partner_record_t *r = s->id ? sync_device_prefs_find_partner(&p->prefs, s->id) : NULL;
	sjson_object_begin(o);
	sjson_kv_int(o, "slot", slot);
	sjson_kv_bool(o, "empty", s->id == 0);
	sjson_kv_bool(o, "current", p->table.current_known && p->table.current == (uint32_t)slot);
	sjson_key(o, "id");
	if (s->id)
		sjson_hex32(o, s->id);
	else
		sjson_null(o);
	dev_text_or_null(o, "name", s->name);
	sjson_kv_string(o, "owner", !s->id ? NULL : is_ours(p, s) ? "this_host" : "other");
	uint64_t created = r ? (uint64_t)r->created * 10000000ULL + SYS_FILETIME_UNIX_EPOCH_100NS : 0;
	dev_filetime(o, "created", (uint32_t)created, (uint32_t)(created >> 32)); /* known only for our own */
	sjson_object_end(o);
}

static void write_table(sjson_out_t *o, const pship_t *p)
{
	sjson_key(o, "current");
	if (p->table.current_known)
		sjson_uint(o, p->table.current);
	else
		sjson_null(o);
	sjson_key(o, "partnerships");
	sjson_array_begin(o);
	for (int i = 1; i <= PARTNERSHIP_SLOTS; i++)
		write_slot(o, p, i);
	sjson_array_end(o);
}

static bool run_list(dev_call_t *c, sjson_out_t *out, syncd_api_error_t *err)
{
	pship_t p;
	if (!open_pship(c, &p, err))
		return false;
	sjson_object_begin(out);
	write_table(out, &p);
	sjson_object_end(out);
	return true;
}

static bool run_get(dev_call_t *c, sjson_out_t *out, syncd_api_error_t *err)
{
	pship_t p;
	if (!open_pship(c, &p, err))
		return false;
	sjson_object_begin(out);
	sjson_key(out, "partnership");
	write_slot(out, &p, c->a.slot);
	sjson_object_end(out);
	return true;
}

/* Changes the host's record. The file is read again first: the device calls in
 * between can take seconds, and sync.prefs.set writes the same file. */
static bool save_records(dev_call_t *c, pship_t *p, uint32_t add, int slot, uint32_t drop)
{
	if (!sync_device_prefs_load(dev_profile_dir(), c->device, &p->prefs))
		return false;
	if (add)
		sync_device_prefs_put_partner(&p->prefs, add, slot, c->a.name, time(NULL));
	if (drop && !sync_device_prefs_drop_partner(&p->prefs, drop) && !add && !c->a.have_streams)
		return true; /* it was not one of ours */
	if (c->a.have_streams)
		for (int s = 0; s < SYNC_STREAM_COUNT; s++)
			p->prefs.stream[s] = c->a.stream[s] ? SYNC_PREF_ON : SYNC_PREF_OFF;
	return sync_device_prefs_save(dev_profile_dir(), c->device, &p->prefs);
}

/* The device changed: answer with what it holds now. */
static bool finish(dev_call_t *c, pship_t *p, int slot, bool changed, bool recorded, sjson_out_t *out,
	syncd_api_error_t *err)
{
	(void)c;
	partnership_status_t st = partnership_read(&p->be, &p->table);
	if (st != PARTNERSHIP_OK)
		return fail_pship(err, p, st);
	sjson_object_begin(out);
	sjson_kv_int(out, "slot", slot);
	sjson_kv_bool(out, "changed", changed);
	sjson_kv_bool(out, "recorded", recorded); /* false = the host's own record could not be saved */
	write_table(out, p);
	sjson_object_end(out);
	return true;
}

static bool id_taken(uint32_t id, void *user)
{
	return sync_device_prefs_find_partner(&((pship_t *)user)->prefs, id) != NULL;
}

static bool run_create(dev_call_t *c, sjson_out_t *out, syncd_api_error_t *err)
{
	pship_t p;
	if (!open_pship(c, &p, err))
		return false;
	int slot = 0;
	for (int i = 1; i <= PARTNERSHIP_SLOTS && !slot; i++)
		if (is_ours(&p, &p.table.slot[i]))
			slot = i;
	if (slot && c->a.slot && c->a.slot != slot)
		return dev_fail(err, "exists", "this host already has a partnership with the device, in slot %d", slot);
	if (!dev_commit(c, err))
		return false;
	bool changed = false;
	uint32_t id = 0;
	partnership_status_t st = PARTNERSHIP_OK;
	if (!slot) {
		st = partnership_create(&p.be, c->a.slot, c->a.name, id_taken, &p, &slot, &id);
		changed = st == PARTNERSHIP_OK;
	} else if (!p.table.current_known || p.table.current != (uint32_t)slot) {
		st = partnership_set_current(&p.be, slot);
		changed = st == PARTNERSHIP_OK;
	}
	if (st != PARTNERSHIP_OK)
		return fail_pship(err, &p, st);
	bool recorded = (!id && !c->a.have_streams) || save_records(c, &p, id, slot, 0);
	char who[64];
	if (recorded && sync_user_name(operation_uid(c->op), who, sizeof(who)) &&
		sync_device_prefs_load(dev_profile_dir(), c->device, &p.prefs)) {
		uint32_t mine = id ? id : p.table.slot[slot].id;
		if (sync_device_prefs_claim_user(&p.prefs, mine, who))
			recorded = sync_device_prefs_save(dev_profile_dir(), c->device, &p.prefs);
	}
	return finish(c, &p, slot, changed, recorded, out, err);
}

static bool run_use(dev_call_t *c, sjson_out_t *out, syncd_api_error_t *err)
{
	pship_t p;
	if (!open_pship(c, &p, err) || !dev_commit(c, err))
		return false;
	bool changed = !p.table.current_known || p.table.current != (uint32_t)c->a.slot;
	partnership_status_t st = partnership_set_current(&p.be, c->a.slot);
	return st == PARTNERSHIP_OK ? finish(c, &p, c->a.slot, changed, true, out, err) : fail_pship(err, &p, st);
}

static bool run_delete(dev_call_t *c, sjson_out_t *out, syncd_api_error_t *err)
{
	pship_t p;
	if (!open_pship(c, &p, err))
		return false;
	uint32_t id = p.table.slot[c->a.slot].id;
	if (id == 0)
		return dev_fail(err, "not_found", "slot %d is empty", c->a.slot);
	if (id != c->a.partner_id)
		return dev_fail(err, "conflict", "slot %d holds partnership 0x%08x, not 0x%08x; nothing was changed", c->a.slot, id,
			c->a.partner_id);
	if (!dev_commit(c, err))
		return false;
	partnership_status_t st = partnership_clear(&p.be, c->a.slot, false, NULL);
	if (st != PARTNERSHIP_OK)
		return fail_pship(err, &p, st);
	bool recorded = save_records(c, &p, 0, 0, id);
	return finish(c, &p, c->a.slot, true, recorded, out, err);
}

/* Creating and deleting follow the role alone, like `syncd partnership ...` through cli.run always has. */
const dev_method_t dev_partnership_methods[] = {
	{"partnership.list", API_ROLE_READER, false, false, NULL, run_list, "The device's two partnership slots"},
	{"partnership.get", API_ROLE_READER, false, false, parse_slot, run_get, "One partnership slot"},
	{"partnership.create", API_ROLE_ADMIN, false, false, parse_create, run_create,
		"Create this host's partnership in a free slot and make it current"},
	{"partnership.use", API_ROLE_ADMIN, false, false, parse_slot, run_use, "Make a slot the current partnership"},
	{"partnership.delete", API_ROLE_ADMIN, false, false, parse_delete, run_delete,
		"Empty a slot; its partnership id must be given to confirm"},
	{NULL, API_ROLE_ADMIN, false, false, NULL, NULL, NULL},
};
