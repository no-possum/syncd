/* SPDX-License-Identifier: MIT */
/*
 * device_api.h -- the device on the public API: device.inspect,
 * device.capabilities, device.info, device.files.*, device.registry.*,
 * device.databases.*, device.system.* and partnership.*.
 *
 * Everything that talks to the device is an operation (operations.h): the
 * method checks its parameters, queues the work and answers with the operation
 * object; "wait": true makes the call block until it has finished. Each
 * operation opens its own RAPI session, so nothing here shares a connection
 * with the daemon's health probe, the FUSE mount or a synchronization.
 *
 * Changing the device's files, registry, databases or clock needs [api]
 * device_writes = true on top of the caller's role. Arbitrary RAPI invocation,
 * starting programs, closing programs, the memory division and registry
 * backup/restore are deliberately not offered (docs/SYNCD_API.md).
 */
#ifndef SYNCD_DEVICE_API_H
#define SYNCD_DEVICE_API_H

#include <stdbool.h>

/* Call after operations_start(). false when the API is not running. */
bool device_api_start(const char *profile_dir);

/* Tests: another RAPI port on the device address, and how long to keep
 * retrying a refused connection. 0 = the defaults. */
void device_api_set_test_rapi(int port, int open_wait_seconds);

#endif /* SYNCD_DEVICE_API_H */
