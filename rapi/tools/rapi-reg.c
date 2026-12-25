/* SPDX-License-Identifier: MIT */
/*
 * rapi-reg — read-only registry browser over RAPI (roadmap WP4a). No write
 * subcommands exist: set/mkkey/rm* are WP4b and will sit behind
 * --allow-write. Every wire shape it exercises is NOT YET CONFIRMED on
 * hardware; record what you see in docs/hardware-tests/PROTOCOL_FINDINGS.md.
 *
 * Usage:
 *   rapi-reg <device_ip> get  <HIVE> <path> [<value>]
 *   rapi-reg <device_ip> ls   <HIVE> [<path>]
 *   rapi-reg <device_ip> dump <HIVE> [<path>] [--depth N]
 *
 *   HIVE   HKLM | HKCU | HKCR | HKU
 *   path   backslash- or slash-separated, e.g. 'Explorer\Database'
 *   value  omit (or pass "") for the key's default value (device
 *          behaviour for that is itself an open question)
 *   --depth  dump recursion limit (default 3, max 8)
 *
 * First thing to run on hardware — it's how the PIM apps find their
 * databases, and it exercises Open + QueryValueEx at once:
 *   rapi-reg <ip> get HKLM 'Explorer\Database' TasksDatabase
 *
 * Credentials: --password-fd N / -W / $SYNCD_PASSWORD, -k KEY
 * (see tool_creds.h). Never on argv.
 */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "../ops/registry_ops.h"
#include "tool_creds.h"
#include "../../support/version_flag.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_ENUM_ITEMS 100000u
#define MAX_PATH_LEN 1024
#define MAX_DEPTH 8

static void report(const char *what, reg_status_t st, const reg_detail_t *d)
{
	fprintf(stderr, "%s failed: %s", what, reg_status_str(st));
	if (st == REG_ERR_DEVICE || st == REG_ERR_PROTOCOL)
		fprintf(stderr, " (status %d = 0x%08x, last_error 0x%08x)", d->status, (uint32_t)d->status, d->last_error);
	fputc('\n', stderr);
}

static bool parse_hive(const char *s, rapi_hkey_t *out)
{
	if (!strcasecmp(s, "HKLM")) *out = RAPI_HKEY_LOCAL_MACHINE;
	else if (!strcasecmp(s, "HKCU")) *out = RAPI_HKEY_CURRENT_USER;
	else if (!strcasecmp(s, "HKCR")) *out = RAPI_HKEY_CLASSES_ROOT;
	else if (!strcasecmp(s, "HKU")) *out = RAPI_HKEY_USERS;
	else return false;
	return true;
}

/* Copies `in` to `out`, turning '/' into '\' and trimming slashes at both ends. */
static void normalize_path(const char *in, char *out, size_t out_size)
{
	size_t n = 0;
	for (; *in && n + 1 < out_size; in++)
		out[n++] = *in == '/' ? '\\' : *in;
	out[n] = '\0';
	while (n > 0 && out[n - 1] == '\\')
		out[--n] = '\0';
	size_t lead = 0;
	while (out[lead] == '\\')
		lead++;
	if (lead)
		memmove(out, out + lead, strlen(out + lead) + 1);
}

static void print_hex(const uint8_t *p, size_t n, size_t max)
{
	size_t shown = n < max ? n : max;
	for (size_t i = 0; i < shown; i++)
		printf("%02x", p[i]);
	if (shown < n)
		printf("...(+%zu)", n - shown);
}

static void print_escaped(const char *s)
{
	putchar('"');
	for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
		if (*p == '"' || *p == '\\')
			printf("\\%c", *p);
		else if (*p < 0x20)
			printf("\\x%02x", *p);
		else
			putchar(*p);
	}
	putchar('"');
}

static const char *type_name(uint32_t t)
{
	switch (t) {
	case RAPI_REG_NONE: return "REG_NONE";
	case RAPI_REG_SZ: return "REG_SZ";
	case RAPI_REG_EXPAND_SZ: return "REG_EXPAND_SZ";
	case RAPI_REG_BINARY: return "REG_BINARY";
	case RAPI_REG_DWORD: return "REG_DWORD";
	case RAPI_REG_DWORD_BIG_ENDIAN: return "REG_DWORD_BE";
	case RAPI_REG_LINK: return "REG_LINK";
	case RAPI_REG_MULTI_SZ: return "REG_MULTI_SZ";
	}
	return "REG_?";
}

static void print_value(const reg_value_t *v)
{
	printf("%s  ", type_name(v->type));
	switch (v->type) {
	case RAPI_REG_SZ:
	case RAPI_REG_EXPAND_SZ:
		print_escaped(v->str ? v->str : "");
		break;
	case RAPI_REG_DWORD:
	case RAPI_REG_DWORD_BIG_ENDIAN:
		if (v->byte_len >= 4)
			printf("0x%08x (%u)", v->dword, v->dword);
		else /* malformed length: show the bytes rather than invent a number */
			printf("%u bytes: ", v->byte_len), print_hex(v->bytes, v->byte_len, 64);
		break;
	default:
		printf("%u bytes: ", v->byte_len);
		print_hex(v->bytes, v->byte_len, 64);
		break;
	}
}

/* Lists the values and subkeys of an open key. Returns the number of
 * failures that stopped a listing early. */
static int list_key(rapi_session_t *s, rapi_hkey_t key, const char *indent, bool *out_any_subkeys,
	char ***out_subkeys, size_t *out_subkey_count)
{
	int failures = 0;
	reg_detail_t d;

	for (uint32_t i = 0; i < MAX_ENUM_ITEMS; i++) {
		char *name = NULL;
		reg_value_t v;
		reg_status_t st = rapi_op_reg_enum_value(s, key, i, &name, &v, &d);
		if (st == REG_END)
			break;
		if (st != REG_OK) {
			report("enum value", st, &d);
			failures++;
			break;
		}
		printf("%s%s = ", indent, name[0] ? name : "(default)");
		print_value(&v);
		putchar('\n');
		free(name);
		reg_value_free(&v);
	}

	char **subs = NULL;
	size_t nsubs = 0, cap = 0;
	for (uint32_t i = 0; i < MAX_ENUM_ITEMS; i++) {
		char *name = NULL;
		reg_status_t st = rapi_op_reg_enum_key(s, key, i, &name, NULL, NULL, &d);
		if (st == REG_END)
			break;
		if (st != REG_OK) {
			report("enum key", st, &d);
			failures++;
			break;
		}
		if (nsubs == cap) {
			cap = cap ? cap * 2 : 16;
			char **n = realloc(subs, cap * sizeof(*n));
			if (!n) {
				free(name);
				failures++;
				break;
			}
			subs = n;
		}
		subs[nsubs++] = name;
	}

	if (out_any_subkeys)
		*out_any_subkeys = nsubs > 0;
	if (out_subkeys) {
		*out_subkeys = subs;
		*out_subkey_count = nsubs;
	} else {
		for (size_t i = 0; i < nsubs; i++)
			free(subs[i]);
		free(subs);
	}
	return failures;
}

/* Opens `path` under `hive` (or uses the hive itself for ""). */
static bool open_target(rapi_session_t *s, rapi_hkey_t hive, const char *path, rapi_hkey_t *out, bool *opened)
{
	reg_detail_t d;
	if (path[0] == '\0') {
		*out = hive;
		*opened = false;
		return true;
	}
	reg_status_t st = rapi_op_reg_open_key(s, hive, path, out, &d);
	if (st != REG_OK) {
		report("open key", st, &d);
		return false;
	}
	*opened = true;
	return true;
}

static int cmd_get(rapi_session_t *s, rapi_hkey_t hive, const char *path, const char *value)
{
	rapi_hkey_t key;
	bool opened;
	if (!open_target(s, hive, path, &key, &opened))
		return 1;

	reg_value_t v;
	reg_detail_t d;
	reg_status_t st = rapi_op_reg_query_value(s, key, (value && value[0]) ? value : NULL, &v, &d);
	int rc = 0;
	if (st != REG_OK) {
		report("query value", st, &d);
		rc = 1;
	} else {
		print_value(&v);
		putchar('\n');
		reg_value_free(&v);
	}
	if (opened)
		rapi_op_reg_close_key(s, key, NULL);
	return rc;
}

static int cmd_ls(rapi_session_t *s, rapi_hkey_t hive, const char *path)
{
	rapi_hkey_t key;
	bool opened;
	if (!open_target(s, hive, path, &key, &opened))
		return 1;

	reg_keyinfo_t info;
	reg_detail_t d;
	if (rapi_op_reg_query_info(s, key, &info, &d) == REG_OK)
		printf("(%u subkeys, %u values)\n", info.subkey_count, info.value_count);

	char **subs = NULL;
	size_t nsubs = 0;
	int failures = list_key(s, key, "  ", NULL, &subs, &nsubs);
	for (size_t i = 0; i < nsubs; i++) {
		printf("  [%s]\n", subs[i]);
		free(subs[i]);
	}
	free(subs);

	if (opened)
		rapi_op_reg_close_key(s, key, NULL);
	return failures ? 1 : 0;
}

static int dump_tree(rapi_session_t *s, rapi_hkey_t hive, const char *path, int depth, int max_depth)
{
	rapi_hkey_t key;
	bool opened;
	printf("%*s[%s]\n", depth * 2, "", path[0] ? path : "\\");
	if (!open_target(s, hive, path, &key, &opened))
		return 1;

	char indent[64];
	snprintf(indent, sizeof(indent), "%*s", depth * 2 + 2, "");
	char **subs = NULL;
	size_t nsubs = 0;
	int failures = list_key(s, key, indent, NULL, &subs, &nsubs);
	if (opened)
		rapi_op_reg_close_key(s, key, NULL);

	for (size_t i = 0; i < nsubs; i++) {
		if (depth < max_depth) {
			char child[MAX_PATH_LEN];
			if (path[0])
				snprintf(child, sizeof(child), "%s\\%s", path, subs[i]);
			else
				snprintf(child, sizeof(child), "%s", subs[i]);
			failures += dump_tree(s, hive, child, depth + 1, max_depth);
		} else {
			printf("%*s[%s] ... (depth limit)\n", depth * 2 + 2, "", subs[i]);
		}
		free(subs[i]);
	}
	free(subs);
	return failures;
}

static void usage(const char *argv0)
{
	fprintf(stderr,
		"usage: %s <device_ip> <command> [args] [options]\n"
		"  get  <HIVE> <path> [<value>]\n"
		"  ls   <HIVE> [<path>]\n"
		"  dump <HIVE> [<path>] [--depth N]\n"
		"HIVE: HKLM | HKCU | HKCR | HKU.   Read-only.\n"
		"credentials: %s\n",
		argv0, tool_creds_usage());
}

int main(int argc, char **argv)
{
	if (version_flag(argc, argv, "rapi-reg"))
		return 0;
	tool_creds_t creds;
	tool_creds_init(&creds);

	const char *pos[5];
	int npos = 0, depth = 3;

	for (int i = 1; i < argc; i++) {
		int r = tool_creds_parse_option(&creds, argc, argv, &i);
		if (r < 0)
			return 2;
		if (r > 0)
			continue;
		if (!strcmp(argv[i], "--depth") && i + 1 < argc) {
			depth = atoi(argv[++i]);
			if (depth < 0 || depth > MAX_DEPTH) {
				fprintf(stderr, "--depth must be 0..%d\n", MAX_DEPTH);
				return 2;
			}
		} else if (argv[i][0] == '-' && argv[i][1] != '\0') {
			fprintf(stderr, "unknown option '%s'\n", argv[i]);
			usage(argv[0]);
			return 2;
		} else if (npos < 5) {
			pos[npos++] = argv[i];
		} else {
			usage(argv[0]);
			return 2;
		}
	}
	if (npos < 3) {
		usage(argv[0]);
		return 2;
	}

	const char *device_ip = pos[0], *cmd = pos[1];
	rapi_hkey_t hive;
	if (!parse_hive(pos[2], &hive)) {
		fprintf(stderr, "unknown hive '%s' (want HKLM, HKCU, HKCR or HKU)\n", pos[2]);
		return 2;
	}
	char path[MAX_PATH_LEN] = "";
	if (npos > 3)
		normalize_path(pos[3], path, sizeof(path));

	bool is_get = !strcmp(cmd, "get"), is_ls = !strcmp(cmd, "ls"), is_dump = !strcmp(cmd, "dump");
	if (!is_get && !is_ls && !is_dump) {
		usage(argv[0]);
		return 2;
	}
	if (is_get && npos < 4) {
		fprintf(stderr, "get needs a path\n");
		return 2;
	}

	if (!tool_creds_resolve(&creds))
		return 1;
	rapi_session_t *s = NULL;
	rapi_session_open_result_t r = rapi_session_open(device_ip, tool_creds_password(&creds), creds.key, &s);
	tool_creds_wipe(&creds);
	if (r == RAPI_SESSION_ACCESS_DENIED) {
		fprintf(stderr, "device rejected the password (or requires one: see --password-fd / -W)\n");
		return 1;
	}
	if (r != RAPI_SESSION_OK) {
		fprintf(stderr, "failed to open RAPI session to %s:%d (result=%d) — is the PPP link up and is "
			"something else already holding a RAPI connection open?\n", device_ip, RAPI_PORT, r);
		return 1;
	}

	int rc;
	if (is_get)
		rc = cmd_get(s, hive, path, npos > 4 ? pos[4] : NULL);
	else if (is_ls)
		rc = cmd_ls(s, hive, path);
	else
		rc = dump_tree(s, hive, path, 0, depth) ? 1 : 0;

	rapi_session_close(s);
	return rc;
}
