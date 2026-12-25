/* SPDX-License-Identifier: MIT */
/* syncd_client_internal.h -- between the library's own source files; not installed. */
#ifndef SYNCD_CLIENT_INTERNAL_H
#define SYNCD_CLIENT_INTERNAL_H

#include "syncd_client.h"

void syncd_client_internal_error(syncd_client_t *c, const char *code, const char *message);

#endif
