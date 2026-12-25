/* SPDX-License-Identifier: MIT */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "address_allocator.h"
#include "../../support/log.h"

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
	bool in_use;
	address_lease_t lease;
	uint32_t local;  /* host byte order */
	uint32_t remote;
} lease_entry_t;

struct address_allocator {
	pthread_mutex_t lock;
	address_profile_t profile;
	uint32_t net;   /* host byte order */
	uint32_t mask;
	uint32_t half;  /* pool size / 2 */
	int capacity;   /* usable slots: half - 2 */
	lease_entry_t leases[ADDRESS_ALLOCATOR_MAX_LEASES];
};

static bool parse_ipv4(const char *s, uint32_t *out)
{
	struct in_addr a;
	if (!s || inet_pton(AF_INET, s, &a) != 1)
		return false;
	*out = ntohl(a.s_addr);
	return true;
}

static void format_ipv4(uint32_t ip, char out[16])
{
	snprintf(out, 16, "%u.%u.%u.%u", (ip >> 24) & 0xff, (ip >> 16) & 0xff, (ip >> 8) & 0xff, ip & 0xff);
}

address_allocator_t *address_allocator_create(const char *pool_cidr, address_profile_t profile)
{
	if (!pool_cidr)
		pool_cidr = ADDRESS_ALLOCATOR_DEFAULT_POOL;

	char buf[64];
	if (strlen(pool_cidr) >= sizeof(buf))
		return NULL;
	snprintf(buf, sizeof(buf), "%s", pool_cidr);
	char *slash = strchr(buf, '/');
	if (!slash)
		return NULL;
	*slash = '\0';

	char *end = NULL;
	long prefix = strtol(slash + 1, &end, 10);
	if (end == slash + 1 || *end != '\0' || prefix < 16 || prefix > 29)
		return NULL;

	uint32_t net;
	if (!parse_ipv4(buf, &net))
		return NULL;
	uint32_t mask = 0xffffffffu << (32 - prefix);
	if (net & ~mask) {
		sr_error("address pool %s: network part is not aligned to /%ld", pool_cidr, prefix);
		return NULL;
	}

	address_allocator_t *a = calloc(1, sizeof(*a));
	if (!a)
		return NULL;
	pthread_mutex_init(&a->lock, NULL);
	a->profile = profile;
	a->net = net;
	a->mask = mask;
	a->half = (~mask + 1u) / 2u;
	a->capacity = (int)a->half - 2;
	return a;
}

void address_allocator_destroy(address_allocator_t *a)
{
	if (!a)
		return;
	pthread_mutex_destroy(&a->lock);
	free(a);
}

int address_allocator_capacity(const address_allocator_t *a)
{
	return a ? a->capacity : 0;
}

address_profile_t address_allocator_profile(const address_allocator_t *a)
{
	return a ? a->profile : ADDRESS_PROFILE_LEGACY;
}

static uint32_t slot_local(const address_allocator_t *a, int slot)
{
	return a->net + 1u + (uint32_t)slot;
}

static uint32_t slot_remote(const address_allocator_t *a, int slot)
{
	return a->net + a->half + 1u + (uint32_t)slot;
}

/* Caller holds the lock. */
static lease_entry_t *find_owner(address_allocator_t *a, const char *owner)
{
	for (int i = 0; i < ADDRESS_ALLOCATOR_MAX_LEASES; i++)
		if (a->leases[i].in_use && strcmp(a->leases[i].lease.owner, owner) == 0)
			return &a->leases[i];
	return NULL;
}

static lease_entry_t *find_free_entry(address_allocator_t *a)
{
	for (int i = 0; i < ADDRESS_ALLOCATOR_MAX_LEASES; i++)
		if (!a->leases[i].in_use)
			return &a->leases[i];
	return NULL;
}

/* Is either address of the candidate pair already part of a live lease? */
static bool pair_in_use(address_allocator_t *a, uint32_t local, uint32_t remote)
{
	for (int i = 0; i < ADDRESS_ALLOCATOR_MAX_LEASES; i++) {
		const lease_entry_t *e = &a->leases[i];
		if (!e->in_use)
			continue;
		if (e->local == local || e->local == remote || e->remote == local || e->remote == remote)
			return true;
	}
	return false;
}

static bool slot_free(address_allocator_t *a, int slot)
{
	return !pair_in_use(a, slot_local(a, slot), slot_remote(a, slot));
}

static bool owner_valid(const char *owner)
{
	return owner && owner[0] && strlen(owner) < ADDRESS_OWNER_MAX;
}

address_alloc_result_t address_allocator_acquire(address_allocator_t *a, const char *owner, int slot_hint,
	address_lease_t *out)
{
	if (!a || !out || !owner_valid(owner))
		return ADDRESS_ALLOC_BAD_ARGUMENT;

	pthread_mutex_lock(&a->lock);

	lease_entry_t *e = find_owner(a, owner);
	if (e) {
		*out = e->lease;
		pthread_mutex_unlock(&a->lock);
		return ADDRESS_ALLOC_OK;
	}

	e = find_free_entry(a);
	if (!e) {
		pthread_mutex_unlock(&a->lock);
		return ADDRESS_ALLOC_POOL_EXHAUSTED;
	}

	int slot = -1;
	if (a->profile == ADDRESS_PROFILE_LEGACY && slot_hint >= 0) {
		if (slot_hint < a->capacity && slot_free(a, slot_hint))
			slot = slot_hint;
		else if (slot_hint >= a->capacity)
			sr_warning("address allocator: slot hint %d for '%s' is outside the pool (%d slots); "
				"using the lowest free slot instead", slot_hint, owner, a->capacity);
		else
			sr_warning("address allocator: legacy slot %d wanted by '%s' is already leased; "
				"using the lowest free slot instead", slot_hint, owner);
	}
	for (int s = 0; slot < 0 && s < a->capacity; s++)
		if (slot_free(a, s))
			slot = s;
	if (slot < 0) {
		pthread_mutex_unlock(&a->lock);
		return ADDRESS_ALLOC_POOL_EXHAUSTED;
	}

	memset(e, 0, sizeof(*e));
	e->in_use = true;
	e->local = slot_local(a, slot);
	e->remote = slot_remote(a, slot);
	snprintf(e->lease.owner, sizeof(e->lease.owner), "%s", owner);
	format_ipv4(e->local, e->lease.local_ip);
	format_ipv4(e->remote, e->lease.remote_ip);
	e->lease.slot = slot;
	e->lease.is_static = false;
	*out = e->lease;

	pthread_mutex_unlock(&a->lock);
	return ADDRESS_ALLOC_OK;
}

address_alloc_result_t address_allocator_acquire_static(address_allocator_t *a, const char *owner,
	const char *local_ip, const char *remote_ip, address_lease_t *out)
{
	uint32_t local, remote;
	if (!a || !out || !owner_valid(owner) || !parse_ipv4(local_ip, &local) || !parse_ipv4(remote_ip, &remote) ||
	    local == remote)
		return ADDRESS_ALLOC_BAD_ARGUMENT;

	pthread_mutex_lock(&a->lock);

	lease_entry_t *e = find_owner(a, owner);
	if (e) {
		/* Same owner asking again: fine if it is the same pair, a collision
		 * with itself otherwise (release first to change addresses). */
		address_alloc_result_t r = (e->local == local && e->remote == remote)
			? ADDRESS_ALLOC_OK : ADDRESS_ALLOC_COLLISION;
		if (r == ADDRESS_ALLOC_OK)
			*out = e->lease;
		pthread_mutex_unlock(&a->lock);
		return r;
	}

	if (pair_in_use(a, local, remote)) {
		pthread_mutex_unlock(&a->lock);
		return ADDRESS_ALLOC_COLLISION;
	}
	e = find_free_entry(a);
	if (!e) {
		pthread_mutex_unlock(&a->lock);
		return ADDRESS_ALLOC_POOL_EXHAUSTED;
	}

	memset(e, 0, sizeof(*e));
	e->in_use = true;
	e->local = local;
	e->remote = remote;
	snprintf(e->lease.owner, sizeof(e->lease.owner), "%s", owner);
	format_ipv4(local, e->lease.local_ip);
	format_ipv4(remote, e->lease.remote_ip);
	e->lease.is_static = true;
	e->lease.slot = -1;
	/* Report the slot when the static pair happens to be exactly a pool pair. */
	if ((local & a->mask) == a->net && local > a->net) {
		int s = (int)(local - a->net - 1u);
		if (s < a->capacity && slot_remote(a, s) == remote)
			e->lease.slot = s;
	}
	*out = e->lease;

	pthread_mutex_unlock(&a->lock);
	return ADDRESS_ALLOC_OK;
}

bool address_allocator_release(address_allocator_t *a, const char *owner)
{
	if (!a || !owner)
		return false;
	pthread_mutex_lock(&a->lock);
	lease_entry_t *e = find_owner(a, owner);
	if (e)
		memset(e, 0, sizeof(*e));
	pthread_mutex_unlock(&a->lock);
	return e != NULL;
}

bool address_allocator_lookup(address_allocator_t *a, const char *owner, address_lease_t *out)
{
	if (!a || !owner)
		return false;
	pthread_mutex_lock(&a->lock);
	lease_entry_t *e = find_owner(a, owner);
	if (e && out)
		*out = e->lease;
	pthread_mutex_unlock(&a->lock);
	return e != NULL;
}

size_t address_allocator_active(address_allocator_t *a)
{
	if (!a)
		return 0;
	size_t n = 0;
	pthread_mutex_lock(&a->lock);
	for (int i = 0; i < ADDRESS_ALLOCATOR_MAX_LEASES; i++)
		if (a->leases[i].in_use)
			n++;
	pthread_mutex_unlock(&a->lock);
	return n;
}

bool address_allocator_host_overlap(const address_allocator_t *a, char *ifname_out, size_t ifname_size)
{
	if (!a)
		return false;
	struct ifaddrs *list = NULL;
	if (getifaddrs(&list) != 0)
		return false;

	bool found = false;
	for (struct ifaddrs *i = list; i && !found; i = i->ifa_next) {
		if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET)
			continue;
		if (i->ifa_flags & (IFF_POINTOPOINT | IFF_LOOPBACK))
			continue; /* our own ppp links live in the pool by design */
		uint32_t ip = ntohl(((struct sockaddr_in *)i->ifa_addr)->sin_addr.s_addr);
		if ((ip & a->mask) == a->net) {
			if (ifname_out && ifname_size)
				snprintf(ifname_out, ifname_size, "%s", i->ifa_name);
			found = true;
		}
	}
	freeifaddrs(list);
	return found;
}
