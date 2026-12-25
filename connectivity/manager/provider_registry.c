/* SPDX-License-Identifier: MIT */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "provider_registry.h"
#include "../../support/log.h"

#include <string.h>

static connectivity_provider_t g_providers[CONNECTIVITY_MAX_PROVIDERS];
static size_t g_count;

bool connectivity_registry_register(const connectivity_provider_ops_t *ops, void *context)
{
	if (!ops || !ops->name || !ops->open || !ops->close) {
		sr_error("connectivity: refusing to register an incomplete provider");
		return false;
	}
	if (connectivity_registry_find(ops->name)) {
		sr_error("connectivity: provider '%s' is already registered", ops->name);
		return false;
	}
	if (g_count >= CONNECTIVITY_MAX_PROVIDERS) {
		sr_error("connectivity: provider table full");
		return false;
	}
	g_providers[g_count].ops = ops;
	g_providers[g_count].context = context;
	g_count++;
	return true;
}

const connectivity_provider_t *connectivity_registry_find(const char *name)
{
	if (!name)
		return NULL;
	for (size_t i = 0; i < g_count; i++)
		if (strcmp(g_providers[i].ops->name, name) == 0)
			return &g_providers[i];
	return NULL;
}

const connectivity_provider_t *connectivity_registry_find_by_transport(syncd_transport_type_t transport)
{
	for (size_t i = 0; i < g_count; i++)
		if (g_providers[i].ops->transport == transport)
			return &g_providers[i];
	return NULL;
}

size_t connectivity_registry_count(void)
{
	return g_count;
}

const connectivity_provider_t *connectivity_registry_at(size_t index)
{
	return index < g_count ? &g_providers[index] : NULL;
}

void connectivity_registry_reset(void)
{
	memset(g_providers, 0, sizeof(g_providers));
	g_count = 0;
}
