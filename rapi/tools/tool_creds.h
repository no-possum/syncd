/*
 * tool_creds.h — shared credential handling for the standalone rapi-* tools
 * (WP2c). The tools used to take the device password on argv (`-P pw`, or a
 * positional argument), where it is visible to every local user via `ps` and
 * lands in shell history. This helper replaces that with, in priority order:
 *
 *   1. --password-fd N         read from an already-open file descriptor
 *   2. $SYNCE_REVISITED_PASSWORD   (scrubbed from this process's environment
 *                              once read)
 *   3. -W / --prompt-password  interactive no-echo prompt on the terminal
 *
 * `-k KEY` (the XOR key from the DCCM handshake) stays a plain option: it is
 * not secret. The legacy `-P PASSWORD` is still accepted for one release but
 * warns loudly, and overwrites the argv string it came from (best effort —
 * on Linux this also blanks it in /proc/<pid>/cmdline; it cannot un-leak a
 * shell history entry).
 *
 * Once syncd brokers sessions (roadmap WP3) tools won't need any of this;
 * this stays as the direct/debugging path.
 *
 * Usage in a tool's option loop:
 *     tool_creds_t creds; tool_creds_init(&creds);
 *     ... for each argv[i]:
 *         int r = tool_creds_parse_option(&creds, argc, argv, &i);
 *         if (r < 0) return 2;     // malformed, already reported
 *         if (r > 0) continue;     // consumed (i advanced past any value)
 *     if (!tool_creds_resolve(&creds)) return 1;
 *     rapi_session_open(ip, tool_creds_password(&creds), creds.key, &s);
 *     ...
 *     tool_creds_wipe(&creds);
 */
#ifndef SYNCE_REVISITED_TOOL_CREDS_H
#define SYNCE_REVISITED_TOOL_CREDS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define TOOL_CREDS_MAX_PASSWORD 128
#define TOOL_CREDS_ENV_VAR "SYNCE_REVISITED_PASSWORD"

typedef struct {
	int password_fd;     /* -1 if --password-fd wasn't given */
	bool prompt;         /* -W given */
	bool have_legacy;    /* -P (or a legacy positional) supplied one */
	uint8_t key;         /* -k; 0 if not given */
	char password[TOOL_CREDS_MAX_PASSWORD];
	bool have_password;
} tool_creds_t;

void tool_creds_init(tool_creds_t *creds);

/* One-line option summary for a tool's usage text. */
const char *tool_creds_usage(void);

/*
 * If argv[*i] is a credential option, consumes it (advancing *i past its
 * value, if any) and returns 1. Returns 0 if it isn't one (leave it to the
 * tool), or -1 on a malformed one (message already printed).
 */
int tool_creds_parse_option(tool_creds_t *creds, int argc, char **argv, int *i);

/* Accepts a password given the old way (e.g. a positional argument), with
 * the same deprecation warning and argv scrubbing as `-P`. */
void tool_creds_set_legacy(tool_creds_t *creds, char *argv_password);

/*
 * Collects the password from the highest-priority source that was asked for
 * (fd, then env, then prompt; a legacy -P only if none of those were).
 * Having NO password is not an error — most devices have none. Returns false
 * only if a requested source failed (message printed).
 */
bool tool_creds_resolve(tool_creds_t *creds);

/* NULL if no password; otherwise the NUL-terminated password. */
const char *tool_creds_password(const tool_creds_t *creds);

/* Zeroes the password. Safe to call repeatedly. */
void tool_creds_wipe(tool_creds_t *creds);

/* Reads a password with terminal echo off. false if stdin isn't a terminal
 * or reading failed. Exposed for tests/other tools. */
bool tool_creds_prompt(char *out, size_t out_size);

#endif /* SYNCE_REVISITED_TOOL_CREDS_H */
