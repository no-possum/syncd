/* SPDX-License-Identifier: MIT */
/*
 * byteorder.h — little-endian conversion shim.
 *
 * Reference: synce's bswap.c / rapi_buffer.c use of htole16/32 and letoh16/32.
 * ARM CE3 (the 728) is little-endian, same as x86_64, so in practice these are
 * no-ops on the target build host — but keep them explicit, matching the
 * architecture doc's note (§2.6) to document the logic rather than assume.
 */
#ifndef SYNCD_BYTEORDER_H
#define SYNCD_BYTEORDER_H

/* glibc's <endian.h> only exposes htole16/le16toh/etc. under a sufficiently
 * permissive feature-test profile. Request it here rather than relying on
 * every translation unit (or the build system) to get -D flags right. */
#if defined(__linux__) && !defined(_DEFAULT_SOURCE)
#define _DEFAULT_SOURCE
#endif

#if defined(__linux__)
#  include <endian.h>
#elif defined(__APPLE__)
#  include <libkern/OSByteOrder.h>
#  define htole16(x) OSSwapHostToLittleInt16(x)
#  define htole32(x) OSSwapHostToLittleInt32(x)
#  define le16toh(x) OSSwapLittleToHostInt16(x)
#  define le32toh(x) OSSwapLittleToHostInt32(x)
#else
#  include <sys/endian.h>
#endif

/* Aliases matching the original SynCE naming (letoh* rather than *toh) so the
 * reference source and this rewrite read side by side more easily. */
#define letoh16(x) le16toh(x)
#define letoh32(x) le32toh(x)

#endif /* SYNCD_BYTEORDER_H */
