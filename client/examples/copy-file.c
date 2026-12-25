/* SPDX-License-Identifier: MIT */
/*
 * copy-file.c -- copy one file from the device, showing the whole life of an
 * operation: connect, find the device, ask what it can do, start the work,
 * follow its progress events, fetch the result.
 *
 *   cc copy-file.c -lsyncd-client -o copy-file
 *   ./copy-file '\My Documents\note.txt' note.txt
 */
#include <syncd_client.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failed(syncd_client_t *c, const char *what)
{
	const syncd_error_t *e = syncd_client_last_error(c);
	fprintf(stderr, "%s: %s (%s)\n", what, e->message, e->code);
	syncd_client_close(c);
	return 1;
}

/* Paths hold backslashes: a real program lets its JSON library do this. */
static void json_escape(char *out, size_t size, const char *text)
{
	size_t n = 0;
	for (; *text && n + 3 < size; text++) {
		if (*text == '\\' || *text == '"')
			out[n++] = '\\';
		out[n++] = *text;
	}
	out[n] = '\0';
}

int main(int argc, char **argv)
{
	if (argc != 3) {
		fprintf(stderr, "usage: %s DEVICE-PATH LOCAL-FILE\n", argv[0]);
		return 2;
	}
	syncd_client_t *c;
	char err[300];
	if (syncd_client_connect(&c, NULL, "copy-file-example", err, sizeof(err)) != 0) {
		fprintf(stderr, "%s\n", err);
		return 1;
	}

	/* the connected device */
	syncd_device_t *devices;
	size_t n;
	char device[128] = "";
	if (syncd_client_devices(c, &devices, &n) != 0)
		return failed(c, "listing devices");
	for (size_t i = 0; i < n; i++)
		if (devices[i].connected)
			snprintf(device, sizeof(device), "%s", devices[i].device);
	free(devices);
	if (!device[0]) {
		fprintf(stderr, "no device is connected\n");
		syncd_client_close(c);
		return 1;
	}

	/* may we do this? */
	syncd_device_method_t *methods;
	bool can = false;
	if (syncd_client_device_methods(c, device, &methods, &n) != 0)
		return failed(c, "asking what is possible");
	for (size_t i = 0; i < n; i++)
		if (strcmp(methods[i].method, "device.files.get") == 0) {
			can = methods[i].available;
			if (!can)
				fprintf(stderr, "not possible now: %s\n", methods[i].reason);
		}
	free(methods);
	if (!can) {
		syncd_client_close(c);
		return 1;
	}

	/* Subscribe first, so no event of our operation can be missed. */
	const char *topics[] = {"operation.*"};
	if (syncd_client_subscribe(c, topics, 1) != 0)
		return failed(c, "subscribing");
	char path[1200], params[1500];
	json_escape(path, sizeof(path), argv[1]);
	snprintf(params, sizeof(params), "{\"path\":\"%s\"}", path); /* one device is connected: no need to name it */
	syncd_operation_t op;
	if (syncd_client_operation_start(c, "device.files.get", params, &op) != 0)
		return failed(c, "starting");
	fprintf(stderr, "%s: %s\n", op.id, op.state);

	/* Events say when to look; the operation itself is the record. */
	while (!op.finished) {
		syncd_event_t ev;
		int rc = syncd_client_next_event(c, 5000, &ev);
		if (rc < 0)
			return failed(c, "waiting");
		if (rc == 1)
			free(ev.data_json);
		char id[sizeof(op.id)];
		memcpy(id, op.id, sizeof(id));
		syncd_operation_release(&op);
		if (syncd_client_operation_get(c, id, 0, &op) != 0)
			return failed(c, "asking for the state");
		fprintf(stderr, "%s: %s %s %llu/%llu\n", op.id, op.state, op.phase, (unsigned long long)op.completed,
			(unsigned long long)op.total);
	}
	if (!op.succeeded) {
		fprintf(stderr, "failed: %s (%s)\n", op.error_message, op.error_code);
		syncd_client_close(c);
		return 1;
	}

	uint8_t *data;
	size_t length;
	if (syncd_client_operation_output(c, op.id, &data, &length) != 0)
		return failed(c, "fetching the content");
	syncd_operation_release(&op);
	FILE *f = fopen(argv[2], "wb");
	bool ok = f && fwrite(data, 1, length, f) == length;
	if (f && fclose(f) != 0)
		ok = false;
	free(data);
	syncd_client_close(c);
	if (!ok) {
		perror(argv[2]);
		return 1;
	}
	printf("%zu bytes\n", length);
	return 0;
}
