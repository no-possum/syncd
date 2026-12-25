/* SPDX-License-Identifier: MIT */
/*
 * version_flag.h -- the `--version` option every command-line tool shares, so
 * they all print the same thing: "<tool> <product version>".
 *
 * Only recognised as the first argument: later ones may be data.
 */
#ifndef SYNCD_VERSION_FLAG_H
#define SYNCD_VERSION_FLAG_H

#include "syncd_version.h" /* generated, see cmake/syncd_version.h.in */

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

/* True when it printed the version: main() should then return 0. */
static inline bool version_flag(int argc, char **argv, const char *tool)
{
	if (argc < 2 || strcmp(argv[1], "--version") != 0)
		return false;
	printf("%s %s\n", tool, SYNCD_VERSION);
	return true;
}

#endif /* SYNCD_VERSION_FLAG_H */
