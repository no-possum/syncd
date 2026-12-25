/* SPDX-License-Identifier: MIT */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "../network/address_allocator.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static void test_legacy_profile_keeps_the_proven_jornada_pair(void)
{
	address_allocator_t *a = address_allocator_create(NULL, ADDRESS_PROFILE_LEGACY);
	assert(a);
	assert(address_allocator_capacity(a) == 126);

	address_lease_t l;
	/* /dev/ttyUSB0 -> devnum 0 -> the hardware-proven pair. */
	assert(address_allocator_acquire(a, "/dev/ttyUSB0", 0, &l) == ADDRESS_ALLOC_OK);
	assert(strcmp(l.local_ip, "192.168.131.1") == 0 && strcmp(l.remote_ip, "192.168.131.129") == 0);
	assert(l.slot == 0 && !l.is_static);

	/* Same arithmetic as the original for other ttys: n+1 / n+129, ttyS +120. */
	assert(address_allocator_acquire(a, "/dev/ttyUSB3", 3, &l) == ADDRESS_ALLOC_OK);
	assert(strcmp(l.local_ip, "192.168.131.4") == 0 && strcmp(l.remote_ip, "192.168.131.132") == 0);
	assert(address_allocator_acquire(a, "/dev/ttyS1", 121, &l) == ADDRESS_ALLOC_OK);
	assert(strcmp(l.local_ip, "192.168.131.122") == 0 && strcmp(l.remote_ip, "192.168.131.250") == 0);
	assert(address_allocator_acquire(a, "last", 125, &l) == ADDRESS_ALLOC_OK);
	assert(strcmp(l.local_ip, "192.168.131.126") == 0 && strcmp(l.remote_ip, "192.168.131.254") == 0);

	assert(address_allocator_active(a) == 4);
	address_allocator_destroy(a);
	printf("ok: legacy profile reproduces the original tty -> address scheme (ttyUSB0 = .1/.129)\n");
}

static void test_idempotent_release_and_reuse(void)
{
	address_allocator_t *a = address_allocator_create(NULL, ADDRESS_PROFILE_LEGACY);
	address_lease_t l1, l2;
	assert(address_allocator_acquire(a, "dev-A", 0, &l1) == ADDRESS_ALLOC_OK);
	/* Same owner again (session restarted without releasing): same lease, no leak. */
	assert(address_allocator_acquire(a, "dev-A", 7, &l2) == ADDRESS_ALLOC_OK);
	assert(strcmp(l1.local_ip, l2.local_ip) == 0 && address_allocator_active(a) == 1);

	assert(address_allocator_lookup(a, "dev-A", &l2));
	assert(address_allocator_release(a, "dev-A"));
	assert(!address_allocator_release(a, "dev-A")); /* double release is harmless */
	assert(!address_allocator_lookup(a, "dev-A", NULL));
	assert(address_allocator_active(a) == 0);

	/* Reconnect gets the same pair back. */
	assert(address_allocator_acquire(a, "dev-A", 0, &l2) == ADDRESS_ALLOC_OK);
	assert(strcmp(l2.local_ip, "192.168.131.1") == 0);
	address_allocator_destroy(a);
	printf("ok: leases are per owner, idempotent, released on disconnect and reusable\n");
}

static void test_collisions_are_prevented(void)
{
	address_allocator_t *a = address_allocator_create(NULL, ADDRESS_PROFILE_LEGACY);
	address_lease_t l;
	assert(address_allocator_acquire(a, "first", 0, &l) == ADDRESS_ALLOC_OK);
	/* A second device hinting the same slot (two adapters both enumerating as
	 * "0" on different drivers) must NOT get a duplicate address. */
	assert(address_allocator_acquire(a, "second", 0, &l) == ADDRESS_ALLOC_OK);
	assert(l.slot == 1 && strcmp(l.local_ip, "192.168.131.2") == 0 && strcmp(l.remote_ip, "192.168.131.130") == 0);
	/* Out-of-range and missing hints fall back to the lowest free slot. */
	assert(address_allocator_acquire(a, "third", 4000, &l) == ADDRESS_ALLOC_OK && l.slot == 2);
	assert(address_allocator_acquire(a, "fourth", -1, &l) == ADDRESS_ALLOC_OK && l.slot == 3);

	assert(address_allocator_acquire(a, "", 0, &l) == ADDRESS_ALLOC_BAD_ARGUMENT);
	assert(address_allocator_acquire(a, NULL, 0, &l) == ADDRESS_ALLOC_BAD_ARGUMENT);
	address_allocator_destroy(a);
	printf("ok: a taken or invalid legacy slot never yields a duplicate address\n");
}

static void test_pool_profile_and_exhaustion(void)
{
	/* /29: 8 addresses, half = 4, 2 usable slots: .1<->.5 and .2<->.6 */
	address_allocator_t *a = address_allocator_create("10.9.8.0/29", ADDRESS_PROFILE_POOL);
	assert(a && address_allocator_capacity(a) == 2);
	address_lease_t l;
	assert(address_allocator_acquire(a, "x", 1, &l) == ADDRESS_ALLOC_OK); /* hint ignored in pool profile */
	assert(l.slot == 0 && strcmp(l.local_ip, "10.9.8.1") == 0 && strcmp(l.remote_ip, "10.9.8.5") == 0);
	assert(address_allocator_acquire(a, "y", -1, &l) == ADDRESS_ALLOC_OK);
	assert(strcmp(l.local_ip, "10.9.8.2") == 0 && strcmp(l.remote_ip, "10.9.8.6") == 0);
	assert(address_allocator_acquire(a, "z", -1, &l) == ADDRESS_ALLOC_POOL_EXHAUSTED);
	assert(address_allocator_release(a, "x"));
	assert(address_allocator_acquire(a, "z", -1, &l) == ADDRESS_ALLOC_OK && l.slot == 0);
	address_allocator_destroy(a);

	/* A wider pool keeps host and device halves apart. */
	a = address_allocator_create("10.20.0.0/22", ADDRESS_PROFILE_POOL);
	assert(a && address_allocator_capacity(a) == 510);
	assert(address_allocator_acquire(a, "w", -1, &l) == ADDRESS_ALLOC_OK);
	assert(strcmp(l.local_ip, "10.20.0.1") == 0 && strcmp(l.remote_ip, "10.20.2.1") == 0);
	address_allocator_destroy(a);
	printf("ok: pool profile allocates lowest-free, reports exhaustion, reuses released slots\n");
}

static void test_static_pairs(void)
{
	address_allocator_t *a = address_allocator_create(NULL, ADDRESS_PROFILE_LEGACY);
	address_lease_t l;
	/* Outside the pool. */
	assert(address_allocator_acquire_static(a, "lab", "10.1.1.1", "10.1.1.2", &l) == ADDRESS_ALLOC_OK);
	assert(l.is_static && l.slot == -1);
	/* Overlapping either address of a live lease is refused. */
	assert(address_allocator_acquire_static(a, "dup", "10.1.1.9", "10.1.1.2", &l) == ADDRESS_ALLOC_COLLISION);
	assert(address_allocator_acquire_static(a, "dup", "10.1.1.2", "10.1.1.7", &l) == ADDRESS_ALLOC_COLLISION);
	/* Same owner, same pair: idempotent. Same owner, different pair: must release first. */
	assert(address_allocator_acquire_static(a, "lab", "10.1.1.1", "10.1.1.2", &l) == ADDRESS_ALLOC_OK);
	assert(address_allocator_acquire_static(a, "lab", "10.1.1.3", "10.1.1.4", &l) == ADDRESS_ALLOC_COLLISION);

	/* A static pair equal to pool slot 0 reserves that slot... */
	assert(address_allocator_acquire_static(a, "pinned", "192.168.131.1", "192.168.131.129", &l) == ADDRESS_ALLOC_OK);
	assert(l.slot == 0);
	/* ...so a dynamic request hinting slot 0 is moved, not duplicated. */
	assert(address_allocator_acquire(a, "dyn", 0, &l) == ADDRESS_ALLOC_OK && l.slot == 1);
	/* A static address that only half-overlaps a pool slot still blocks it. */
	assert(address_allocator_acquire_static(a, "odd", "192.168.131.3", "10.5.5.5", &l) == ADDRESS_ALLOC_OK);
	assert(address_allocator_acquire(a, "dyn2", 2, &l) == ADDRESS_ALLOC_OK && l.slot == 3);

	assert(address_allocator_acquire_static(a, "bad", "not-an-ip", "10.0.0.1", &l) == ADDRESS_ALLOC_BAD_ARGUMENT);
	assert(address_allocator_acquire_static(a, "bad", "10.0.0.1", "10.0.0.1", &l) == ADDRESS_ALLOC_BAD_ARGUMENT);
	address_allocator_destroy(a);
	printf("ok: static profiles are honoured and collision-checked against every live lease\n");
}

static void test_pool_validation(void)
{
	assert(!address_allocator_create("192.168.131.0", ADDRESS_PROFILE_LEGACY));     /* no prefix */
	assert(!address_allocator_create("192.168.131.7/24", ADDRESS_PROFILE_LEGACY));  /* not aligned */
	assert(!address_allocator_create("10.0.0.0/8", ADDRESS_PROFILE_LEGACY));        /* too wide */
	assert(!address_allocator_create("10.0.0.0/30", ADDRESS_PROFILE_LEGACY));       /* too narrow */
	assert(!address_allocator_create("10.0.0.0/2x", ADDRESS_PROFILE_LEGACY));
	assert(!address_allocator_create("999.0.0.0/24", ADDRESS_PROFILE_LEGACY));
	address_allocator_t *a = address_allocator_create("172.16.5.0/24", ADDRESS_PROFILE_LEGACY);
	assert(a && address_allocator_profile(a) == ADDRESS_PROFILE_LEGACY);
	address_lease_t l;
	assert(address_allocator_acquire(a, "o", 0, &l) == ADDRESS_ALLOC_OK);
	assert(strcmp(l.local_ip, "172.16.5.1") == 0 && strcmp(l.remote_ip, "172.16.5.129") == 0);
	/* TEST-NET-3 is on no interface, so no host overlap can be reported for it. */
	address_allocator_t *t = address_allocator_create("203.0.113.0/24", ADDRESS_PROFILE_POOL);
	assert(t && !address_allocator_host_overlap(t, NULL, 0));
	address_allocator_destroy(t);
	address_allocator_destroy(a);
	printf("ok: malformed pools are rejected; a custom /24 keeps the .1/.129 shape\n");
}

static void test_lease_table_bound(void)
{
	address_allocator_t *a = address_allocator_create("10.50.0.0/16", ADDRESS_PROFILE_POOL);
	address_lease_t l;
	char owner[32];
	for (int i = 0; i < ADDRESS_ALLOCATOR_MAX_LEASES; i++) {
		snprintf(owner, sizeof(owner), "dev%d", i);
		assert(address_allocator_acquire(a, owner, -1, &l) == ADDRESS_ALLOC_OK && l.slot == i);
	}
	assert(address_allocator_acquire(a, "one-too-many", -1, &l) == ADDRESS_ALLOC_POOL_EXHAUSTED);
	address_allocator_destroy(a);
	printf("ok: the lease table is bounded and reports exhaustion instead of overflowing\n");
}

int main(void)
{
	test_legacy_profile_keeps_the_proven_jornada_pair();
	test_idempotent_release_and_reuse();
	test_collisions_are_prevented();
	test_pool_profile_and_exhaustion();
	test_static_pairs();
	test_pool_validation();
	test_lease_table_bound();
	printf("All address allocator tests passed.\n");
	return 0;
}
