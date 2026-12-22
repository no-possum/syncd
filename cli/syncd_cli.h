/*
 * syncd_cli.h — entry point of the `syncd <command>` housekeeping CLI
 * (status, devices, passwords, partnerships, sync preferences). See
 * syncd_cli.c for the command list and docs/CLI_HOUSEKEEPING.md for use.
 *
 * syncd/main.c hands over to this when its first argument is a word rather
 * than an option, so `syncd --daemon` and friends are unaffected.
 */
#ifndef SYNCE_REVISITED_SYNCD_CLI_H
#define SYNCE_REVISITED_SYNCD_CLI_H

int syncd_cli_main(int argc, char **argv);

#endif /* SYNCE_REVISITED_SYNCD_CLI_H */
