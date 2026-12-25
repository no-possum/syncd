/* SPDX-License-Identifier: MIT */
/*
 * device_ops.h -- the housekeeping CLI, served through the public API so that
 * `syncd <command>` works without sudo.
 *
 * The housekeeping commands (status, devices, partnerships, passwords, sync
 * preferences) need three root-only things: the control socket, the device
 * registry with its cached passwords, and the per-device preference files.
 * Instead of widening access to any of those, the daemon runs the command
 * itself and returns what it printed:
 *
 *   API method  cli.run  {"argv": ["partnership", "list"]}
 *            -> {"exit": 0, "stdout": "...", "stderr": "..."}
 *
 * The daemon executes its own binary (the CLI lives in the syncd executable)
 * as a child with a fixed, minimal environment and no inherited descriptors.
 * What a caller may pass is deliberately narrow:
 *   - the command must be in a fixed table, each with the role it needs
 *       reader  status, devices, device info, password status,
 *               partnership list|show, sync status|streams|types, help
 *       admin   device forget, password forget, partnership create|use|
 *               delete|clean|prune, sync enable|disable|default
 *   - the only options accepted are --yes/-y, --force, --raw, --name VALUE,
 *     --slot VALUE, --streams VALUE. Options that name files, sockets,
 *     descriptors, addresses or passwords are refused; the daemon supplies its
 *     own --profile-dir, --config and --control-socket.
 *   - `password provide` is not run this way (it would need a terminal): the
 *     CLI prompts locally and calls device.password.provide.
 *
 * Structured methods for the same operations (partnership.list and so on) are
 * not part of this step; cli.run is what the CLI itself uses.
 */
#ifndef SYNCD_DEVICE_OPS_H
#define SYNCD_DEVICE_OPS_H

#include <stdbool.h>
#include <stddef.h>

/* Registers cli.run with the public API. Call after syncd_api_runtime_start().
 * control_socket NULL = the default path. Returns false when the API is not running. */
bool device_ops_start(const char *profile_dir, const char *config_path);
void device_ops_set_control_socket(const char *path);

/* Test seam: the executable to run instead of /proc/self/exe. */
void device_ops_set_executable(const char *path);

/* The role a command line needs: 1 reader, 3 admin (api_role_t values), or 0
 * when it is refused, with the reason in `why`. Exposed for tests. */
int device_ops_classify(const char *const *argv, int argc, char *why, size_t why_size);

#endif /* SYNCD_DEVICE_OPS_H */
