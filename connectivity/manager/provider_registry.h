/* SPDX-License-Identifier: MIT */
/*
 * provider_registry.h — name/transport lookup for connectivity providers.
 * Register at startup (single-threaded); lookups afterwards are read-only.
 * IrDA providers will simply register themselves here when enabled.
 */
#ifndef SYNCD_PROVIDER_REGISTRY_H
#define SYNCD_PROVIDER_REGISTRY_H

#include "../providers/provider.h"

#include <stddef.h>

#define CONNECTIVITY_MAX_PROVIDERS 16

/* false on NULL ops/name, duplicate name, or a full registry. */
bool connectivity_registry_register(const connectivity_provider_ops_t *ops, void *context);
const connectivity_provider_t *connectivity_registry_find(const char *name);
const connectivity_provider_t *connectivity_registry_find_by_transport(syncd_transport_type_t transport);
size_t connectivity_registry_count(void);
const connectivity_provider_t *connectivity_registry_at(size_t index);
void connectivity_registry_reset(void); /* tests, and orderly shutdown */

#endif
