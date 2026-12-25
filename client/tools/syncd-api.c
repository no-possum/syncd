/* SPDX-License-Identifier: MIT */
/*
 * syncd-api -- a small command-line client for Syncd's public API. It is both
 * a working example of libsyncd-client and the tool the hardware checklist
 * uses. It needs no root: membership of the `syncd` group is enough.
 *
 *   syncd-api status                      daemon, API version, your role
 *   syncd-api devices                     known devices and live sessions
 *   syncd-api collections [DEVICE]        what the canonical store holds
 *   syncd-api items DEVICE KIND [SINCE]   items changed after cursor SINCE
 *                                         (KIND: files, contacts, calendar, tasks, or the datastore name)
 *   syncd-api get UID                     one item with its decoded text
 *   syncd-api put DEVICE KIND MEDIA FILE [UID]   store a text item from FILE ("-" = stdin)
 *   syncd-api delete UID
 *   syncd-api watch [TOPIC...]            print events as they happen (default: all)
 *   syncd-api call METHOD [JSON-PARAMS]   any method, raw JSON result
 *   syncd-api run METHOD [JSON-PARAMS] [FILE]   a method that works on the device: waits for its operation,
 *                                         prints the result, and stores its output (a file's content) in FILE
 *
 * Options (before the command): --socket PATH
 */
#include "../syncd_client.h"
#include "../../support/version_flag.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* KIND may be given as the store's kind name or as the device's datastore name
 * (Contact, Appointment, Task, File), in any case. */
static const char *kind_alias(const char *k)
{
	static const struct {
		const char *alias, *kind;
	} map[] = {{"file", "files"}, {"contact", "contacts"}, {"appointment", "calendar"},
		{"appointments", "calendar"}, {"task", "tasks"}};
	for (size_t i = 0; i < sizeof map / sizeof map[0]; i++)
		if (strcasecmp(k, map[i].alias) == 0)
			return map[i].kind;
	return k;
}

static int usage(void)
{
	fprintf(stderr,
		"usage: syncd-api [--socket PATH] COMMAND ...\n"
		"  status | devices | collections [DEVICE] | items DEVICE KIND [SINCE] | get UID\n"
		"  put DEVICE KIND MEDIA-TYPE FILE [UID] | delete UID | watch [TOPIC...] | call METHOD [JSON]\n"
		"  run METHOD [JSON] [FILE]\n");
	return 2;
}

static int failed(syncd_client_t *c, const char *what)
{
	const syncd_error_t *e = syncd_client_last_error(c);
	fprintf(stderr, "syncd-api: %s: %s (%s)\n", what, e->message, e->code);
	return 1;
}

static int run_operation(syncd_client_t *c, const char *method, const char *params, const char *file)
{
	syncd_operation_t op;
	if (syncd_client_run(c, method, params, 0, &op) != 0)
		return failed(c, method);
	printf("%s\n", op.result_json ? op.result_json : "null");
	int rc = 0;
	if (file) {
		uint8_t *data = NULL;
		size_t length = 0;
		if (syncd_client_operation_output(c, op.id, &data, &length) != 0) {
			rc = failed(c, "fetching the output");
		} else {
			FILE *f = fopen(file, "wb");
			bool ok = f && fwrite(data, 1, length, f) == length;
			if (f && fclose(f) != 0)
				ok = false;
			if (!ok) {
				perror(file);
				rc = 1;
			}
			free(data);
		}
	}
	syncd_operation_release(&op);
	return rc;
}

static char *read_file(const char *path)
{
	FILE *f = strcmp(path, "-") == 0 ? stdin : fopen(path, "rb");
	if (!f)
		return NULL;
	size_t cap = 65536, len = 0;
	char *buf = malloc(cap);
	size_t n;
	while (buf && (n = fread(buf + len, 1, cap - len - 1, f)) > 0) {
		len += n;
		if (len + 1 == cap) {
			char *grown = realloc(buf, cap *= 2);
			if (!grown) {
				free(buf);
				buf = NULL;
			} else {
				buf = grown;
			}
		}
	}
	if (f != stdin)
		fclose(f);
	if (buf)
		buf[len] = '\0';
	return buf;
}

int main(int argc, char **argv)
{
	if (version_flag(argc, argv, "syncd-api"))
		return 0;
	const char *socket_path = NULL;
	int a = 1;
	if (a + 1 < argc && strcmp(argv[a], "--socket") == 0) {
		socket_path = argv[a + 1];
		a += 2;
	}
	if (a >= argc)
		return usage();
	const char *cmd = argv[a++];
	int left = argc - a;
	char **args = argv + a;

	syncd_client_t *c = NULL;
	char err[300];
	if (syncd_client_connect(&c, socket_path, "syncd-api", err, sizeof(err)) != 0) {
		fprintf(stderr, "syncd-api: %s\n", err);
		return 1;
	}
	int rc = 0;

	if (strcmp(cmd, "status") == 0) {
		char *json = NULL;
		if (syncd_client_call(c, "syncd.status", NULL, &json) != 0)
			rc = failed(c, "status");
		else {
			printf("daemon %s, API %s, your role: %s\n%s\n", syncd_client_daemon_version(c), syncd_client_api_version(c),
				syncd_client_role(c), json);
			free(json);
		}
	} else if (strcmp(cmd, "devices") == 0) {
		syncd_device_t *d = NULL;
		size_t n = 0;
		if (syncd_client_devices(c, &d, &n) != 0)
			rc = failed(c, "devices");
		else {
			if (n == 0)
				printf("no devices known yet\n");
			for (size_t i = 0; i < n; i++)
				printf("%-16s %-24s partner %s  %s%s%s%s\n", d[i].device, d[i].model, d[i].partner_id,
					d[i].connected ? "CONNECTED " : "not connected, last seen ", d[i].connected ? d[i].state : d[i].last_seen,
					d[i].connected ? " at " : "", d[i].connected ? d[i].device_address : "");
			free(d);
		}
	} else if (strcmp(cmd, "collections") == 0) {
		syncd_collection_t *col = NULL;
		size_t n = 0;
		if (syncd_client_collections(c, left > 0 ? args[0] : NULL, &col, &n) != 0)
			rc = failed(c, "collections");
		else {
			printf("%-16s %-10s %-12s %8s %8s %8s\n", "DEVICE", "KIND", "DATASTORE", "ITEMS", "PENDING", "CURSOR");
			for (size_t i = 0; i < n; i++)
				printf("%-16s %-10s %-12s %8llu %8llu %8llu\n", col[i].device, col[i].kind, col[i].rra_datastore,
					(unsigned long long)col[i].items, (unsigned long long)col[i].pending, (unsigned long long)col[i].seq);
			free(col);
		}
	} else if (strcmp(cmd, "items") == 0 && left >= 2) {
		uint64_t since = left > 2 ? strtoull(args[2], NULL, 10) : 0, cursor = since;
		bool more = true;
		while (more && rc == 0) {
			syncd_item_t *it = NULL;
			size_t n = 0;
			if (syncd_client_changes(c, args[0], kind_alias(args[1]), cursor, &it, &n, &cursor, &more) != 0) {
				rc = failed(c, "items");
				break;
			}
			for (size_t i = 0; i < n; i++)
				printf("%-36s rev %-5llu %-8s %-7s %s%s\n", it[i].uid, (unsigned long long)it[i].rev,
					it[i].deleted ? "DELETED" : it[i].origin, it[i].pending ? "pending" : "synced",
					it[i].kind[0] == 'f' ? it[i].path : it[i].summary, it[i].media_type[0] ? "" : "  (raw only)");
			free(it);
		}
		if (rc == 0)
			printf("cursor: %llu\n", (unsigned long long)cursor);
	} else if (strcmp(cmd, "get") == 0 && left >= 1) {
		syncd_item_t it;
		if (syncd_client_get(c, args[0], &it) != 0)
			rc = failed(c, "get");
		else {
			printf("uid: %s\ndevice: %s\nkind: %s\nrev: %llu\norigin: %s\nmodified: %s\ndevice object: %s\npending: %s\n"
				   "media type: %s\nraw bytes: %llu\n",
				it.uid, it.device, it.kind, (unsigned long long)it.rev, it.origin, it.modified,
				it.object_id[0] ? it.object_id : "(none)", it.pending ? "yes" : "no",
				it.media_type[0] ? it.media_type : "(not decoded)", (unsigned long long)it.raw_length);
			if (it.deleted)
				printf("state: DELETED (%s); the content below is the last version before the delete\n",
					strcmp(it.origin, "device") == 0 ? "deleted on the device" : "deleted from the host side");
			if (it.text)
				printf("----\n%s%s", it.text, it.text_length && it.text[it.text_length - 1] == '\n' ? "" : "\n");
			else if (it.deleted)
				printf("(no decoded text kept; the raw payload is available with:\n"
					"  syncd-api call store.get '{\"uid\":\"%s\",\"raw\":true}')\n", it.uid);
			syncd_item_release(&it);
		}
	} else if (strcmp(cmd, "put") == 0 && left >= 4) {
		char *text = read_file(args[3]);
		if (!text) {
			fprintf(stderr, "syncd-api: cannot read %s\n", args[3]);
			rc = 1;
		} else {
			syncd_item_t it;
			if (syncd_client_put_text(c, args[0], kind_alias(args[1]), left > 4 ? args[4] : NULL, args[2], text, SYNCD_REV_ANY, &it) != 0)
				rc = failed(c, "put");
			else
				printf("stored %s at rev %llu%s\n", it.uid, (unsigned long long)it.rev,
					it.pending ? " (waiting to be sent to the device)" : "");
			free(text);
		}
	} else if (strcmp(cmd, "delete") == 0 && left >= 1) {
		if (syncd_client_delete(c, args[0], SYNCD_REV_ANY) != 0)
			rc = failed(c, "delete");
		else
			printf("deleted %s\n", args[0]);
	} else if (strcmp(cmd, "watch") == 0) {
		const char *all[] = {"*"};
		if (syncd_client_subscribe(c, left > 0 ? (const char *const *)args : all, left > 0 ? (size_t)left : 1) != 0)
			rc = failed(c, "watch");
		else {
			setvbuf(stdout, NULL, _IOLBF, 0);
			printf("watching; press Ctrl-C to stop\n");
			syncd_event_t ev;
			while (syncd_client_next_event(c, -1, &ev) == 1) {
				printf("#%llu %-24s %-12s %s\n", (unsigned long long)ev.seq, ev.topic, ev.device, ev.data_json ? ev.data_json : "");
				free(ev.data_json);
			}
			rc = failed(c, "watch");
		}
	} else if (strcmp(cmd, "call") == 0 && left >= 1) {
		char *json = NULL;
		if (syncd_client_call(c, args[0], left > 1 ? args[1] : NULL, &json) != 0)
			rc = failed(c, args[0]);
		else {
			printf("%s\n", json);
			free(json);
		}
	} else if (strcmp(cmd, "run") == 0 && left >= 1) {
		rc = run_operation(c, args[0], left > 1 ? args[1] : NULL, left > 2 ? args[2] : NULL);
	} else {
		rc = usage();
	}
	syncd_client_close(c);
	return rc;
}
