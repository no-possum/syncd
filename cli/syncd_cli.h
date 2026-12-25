/* SPDX-License-Identifier: MIT */
/*
 * syncd_cli.h — entry point of the `syncd <command>` housekeeping CLI
 * (status, devices, passwords, partnerships, sync preferences). See
 * syncd_cli.c for the command list and docs/architecture/PARTNERSHIPS.md for use.
 *
 * syncd/main.c hands over to this when its first argument is a word rather
 * than an option, so `syncd --daemon` and friends are unaffected.
 */
#ifndef SYNCD_SYNCD_CLI_H
#define SYNCD_SYNCD_CLI_H

int syncd_cli_main(int argc, char **argv);

#endif /* SYNCD_SYNCD_CLI_H */
