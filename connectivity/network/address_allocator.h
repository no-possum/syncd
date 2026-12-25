/* SPDX-License-Identifier: MIT */
/*
 * address_allocator.h — hands out host/device IPv4 address pairs for
 * point-to-point device links, and remembers who holds which pair.
 *
 * This replaces "the tty's trailing digits ARE the address" as the source of
 * truth. The tty digits survive only as a *hint* in the legacy profile.
 *
 * Pairing scheme ("paired halves"), for a pool <net>/<prefix> with H = half the
 * pool size:
 *
 *     slot n  ->  host   = net + 1 + n
 *                 device = net + H + 1 + n          0 <= n <= H - 3
 *
 * For the default pool 192.168.131.0/24 (H = 128) that is exactly the original
 * SynCE scheme: slot 0 -> 192.168.131.1 <-> 192.168.131.129, which is the
 * hardware-proven Jornada pair. Nothing about the known-working addresses
 * changes when the default pool and the legacy profile are used.
 *
 * Profiles:
 *   ADDRESS_PROFILE_LEGACY  the caller's slot hint (the tty device number, with
 *                           the ttyS +120 offset already applied) is honoured
 *                           when that slot is free, so /dev/ttyUSB0 keeps
 *                           getting .1/.129. If the hinted slot is held by a
 *                           different owner, or the hint is out of range, the
 *                           lowest free slot is used instead (and logged) —
 *                           the original would have produced a duplicate
 *                           address in that case.
 *   ADDRESS_PROFILE_POOL    the hint is ignored; lowest free slot wins.
 *
 * Static pairs (address_allocator_acquire_static) may lie inside or outside the
 * pool; they are collision-checked against every live lease, and a static pair
 * that lands on a pool slot reserves that slot.
 *
 * Leases are keyed by an owner string (the device session's key). Acquiring
 * again with the same owner returns the same lease (idempotent), so a session
 * that restarts without releasing does not leak or move addresses.
 *
 * Thread-safe: every call takes the allocator's own mutex.
 *
 * What it deliberately does NOT do: it never refuses or moves an address
 * because of what the host's interfaces currently look like. A stale ppp0 from
 * a dying pppd must not silently push the Jornada onto a different pair.
 * address_allocator_host_overlap() is offered separately so the caller can
 * WARN when a real LAN overlaps the pool.
 */
#ifndef SYNCD_ADDRESS_ALLOCATOR_H
#define SYNCD_ADDRESS_ALLOCATOR_H

#include <stdbool.h>
#include <stddef.h>

#define ADDRESS_ALLOCATOR_DEFAULT_POOL "192.168.131.0/24"
#define ADDRESS_ALLOCATOR_MAX_LEASES 64
#define ADDRESS_OWNER_MAX 128

typedef enum {
	ADDRESS_PROFILE_LEGACY = 0,
	ADDRESS_PROFILE_POOL,
} address_profile_t;

typedef enum {
	ADDRESS_ALLOC_OK = 0,
	ADDRESS_ALLOC_BAD_ARGUMENT,
	ADDRESS_ALLOC_POOL_EXHAUSTED, /* no free slot, or the lease table is full */
	ADDRESS_ALLOC_COLLISION,      /* a static pair overlaps a live lease */
} address_alloc_result_t;

typedef struct {
	char owner[ADDRESS_OWNER_MAX];
	char local_ip[16];  /* host side */
	char remote_ip[16]; /* device side */
	int slot;           /* pool slot, or -1 for a static pair outside the pool */
	bool is_static;
} address_lease_t;

typedef struct address_allocator address_allocator_t;

/* pool_cidr: "a.b.c.d/len", len 16..29; NULL -> ADDRESS_ALLOCATOR_DEFAULT_POOL.
 * The network part must be aligned to the prefix. NULL on a bad pool. */
address_allocator_t *address_allocator_create(const char *pool_cidr, address_profile_t profile);
void address_allocator_destroy(address_allocator_t *a);

/* Number of usable slots in the pool (126 for a /24). */
int address_allocator_capacity(const address_allocator_t *a);
address_profile_t address_allocator_profile(const address_allocator_t *a);

/* slot_hint: preferred slot (legacy profile only), or -1 for "no preference". */
address_alloc_result_t address_allocator_acquire(address_allocator_t *a, const char *owner, int slot_hint,
	address_lease_t *out);

address_alloc_result_t address_allocator_acquire_static(address_allocator_t *a, const char *owner,
	const char *local_ip, const char *remote_ip, address_lease_t *out);

/* true if `owner` held a lease (now released). Safe to call for unknown owners. */
bool address_allocator_release(address_allocator_t *a, const char *owner);

bool address_allocator_lookup(address_allocator_t *a, const char *owner, address_lease_t *out);
size_t address_allocator_active(address_allocator_t *a);

/* Diagnostic only: true if a host interface that is NOT point-to-point already
 * carries an address inside the pool (i.e. a LAN overlaps it). On true,
 * `ifname_out` (if given) names the first such interface. */
bool address_allocator_host_overlap(const address_allocator_t *a, char *ifname_out, size_t ifname_size);

#endif
