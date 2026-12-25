/* SPDX-License-Identifier: MIT */
/*
 * dav_runtime.h -- what syncd/main.c calls to bring the embedded CalDAV /
 * CardDAV server up and down. It reads [services.dav] from syncd.conf and
 * serves the canonical store that api_runtime opened, so it must be started
 * after syncd_api_runtime_start() and stopped before syncd_api_runtime_stop().
 *
 * Like the API, a failure here never stops the daemon: the reason is logged
 * and DAV is simply absent. It is off unless [services.dav] enabled = true.
 */
#ifndef SYNCD_DAV_RUNTIME_H
#define SYNCD_DAV_RUNTIME_H

#include <stdbool.h>

/* config_path NULL = /etc/syncd/syncd.conf. Returns true if DAV is serving. */
bool syncd_dav_runtime_start(const char *config_path);
void syncd_dav_runtime_stop(void);
/* The port being served, 0 when DAV is not running. */
int syncd_dav_runtime_port(void);

#endif /* SYNCD_DAV_RUNTIME_H */
