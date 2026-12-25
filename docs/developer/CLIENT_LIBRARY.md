# The C client library

`libsyncd-client.a` with `syncd_client.h` is a small blocking client for the [public API](../SYNCD_API.md). It needs libc and
nothing else. The header is the reference; this page shows how it is meant to be used. Read
[API_CONCEPTS.md](API_CONCEPTS.md) first.

```
cc my-app.c $(pkg-config --cflags --libs syncd-client) -o my-app
```

The library is static: a program must be rebuilt to get a newer one. If pkg-config does not find it, add
`/usr/local/lib/pkgconfig` to `PKG_CONFIG_PATH`.

In another language no library is needed: the API is one JSON object per line on a unix socket.
`client/examples/watch.py` is a complete client in 30 lines.

## Connect

```c
#include <syncd_client.h>

syncd_client_t *c;
char err[300];
if (syncd_client_connect(&c, NULL, "my-app/1.0", err, sizeof(err)) != 0) {
	fprintf(stderr, "%s\n", err);
	return 1;
}
if (!syncd_client_has(c, "store")) { /* this daemon has no store */ }
...
syncd_client_close(c);
```

`NULL` for the socket means `$SYNCD_API_SOCKET`, or `/run/syncd/api.sock`. The name you give appears in the history of items
you change. `syncd_client_role()` tells you what you may do.

## Errors

Calls return 0 for success and -1 for failure. `syncd_client_last_error()` then has a `code` to test and a `message` for people.
`io` means the connection is gone: close the client and connect again. On `conflict`, `current_rev` holds the item's present revision.

## Read

| Function | Gives |
|---|---|
| `syncd_client_devices` | known devices, connected or not |
| `syncd_client_collections` | collections with their counters; device `NULL` = all |
| `syncd_client_changes` | what changed since a cursor; 0 = everything |
| `syncd_client_get` | one item with its text |

Arrays come from `malloc`: `free()` them. Release an item from `syncd_client_get` with `syncd_item_release()`.

```c
uint64_t cursor = load_cursor();        /* 0 the first time */
bool more = true;
while (more) {
	syncd_item_t *items;
	size_t n;
	if (syncd_client_changes(c, "nada", "contacts", cursor, &items, &n, &cursor, &more) != 0)
		break;
	for (size_t i = 0; i < n; i++)
		items[i].deleted ? forget(items[i].uid) : fetch(items[i].uid);
	free(items);
}
save_cursor(cursor);
```

## Write

```c
syncd_item_t saved;
int rc = syncd_client_put_text(c, "nada", "tasks", NULL, "text/calendar", vtodo, SYNCD_REV_NEW, &saved);
```

| `expected_rev` | Meaning |
|---|---|
| a revision you read | write only if nobody changed the item since |
| `SYNCD_REV_NEW` | write only if the item does not exist |
| `SYNCD_REV_ANY` | write whatever is there |

UID `NULL` lets the daemon choose one. Success means the item is stored; `saved.pending` tells you it still has to reach the
device. `syncd_client_delete` takes the same revisions.

## Events

```c
const char *topics[] = { "store.changed", "device.*" };
syncd_client_subscribe(c, topics, 2);
syncd_event_t ev;
while (syncd_client_next_event(c, -1, &ev) == 1) {
	printf("%s %s %s\n", ev.topic, ev.device, ev.data_json);
	free(ev.data_json);
}
```

`syncd_client_fd()` gives a descriptor for your own `poll()` loop. When it is readable, call `syncd_client_next_event(c, 0, &ev)` until it
returns 0. Events that arrive while another call waits for its answer are kept for you.

## Work on the device

These calls ask the daemon to do something on the device and block until it has answered. The device `NULL` means the one that is
connected.

| Functions | For |
|---|---|
| `syncd_client_device_info`, `syncd_client_sessions`, `syncd_client_network` | version, storage and battery; connections; what is shared with the device |
| `syncd_client_files`, `_file_info`, `_file_get`, `_file_put`, `_file_delete` | files |
| `syncd_client_registry_list`, `_registry_get`, `_registry_set_text`, `_registry_set_dword` | registry |
| `syncd_client_databases`, `syncd_client_records` | databases |
| `syncd_client_partnerships`, `_partnership_create`, `_partnership_delete` | the two partnership slots |
| `syncd_client_device_methods` | what you may do now, and why not |

```c
uint8_t *data;
size_t length;
if (syncd_client_file_get(c, NULL, "\\My Documents\\note.txt", &data, &length) == 0) {
	fwrite(data, 1, length, stdout);
	free(data);
} else {
	const syncd_error_t *e = syncd_client_last_error(c);
	fprintf(stderr, "%s (%s)\n", e->message, e->code);     /* for example not_connected */
}
```

Calls that change files or the registry fail with `disabled` unless `[api] device_writes` is on. One `syncd_client_file_put` carries at
most `SYNCD_FILE_PUT_MAX` bytes. Free arrays with `free()`, except registry entries: `syncd_registry_release()`.

### Showing progress, or cancelling

Behind each of those calls is an [operation](API_CONCEPTS.md#long-operations). Start it yourself when you want to follow it:

```c
static void show(void *ctx, const syncd_operation_t *op)
{
	(void)ctx;
	if (op->total)                          /* 0 = not known */
		printf("%s %llu of %llu\n", op->phase, (unsigned long long)op->completed, (unsigned long long)op->total);
}

syncd_operation_t op, done;
if (syncd_client_operation_start(c, "device.files.get", "{\"path\":\"/My Documents/note.txt\"}", &op) == 0) {
	if (syncd_client_operation_wait(c, op.id, 0, show, NULL, &done) == 0) {
		if (!done.succeeded)
			fprintf(stderr, "%s\n", done.error_message);
		syncd_operation_release(&done);
	}
	syncd_operation_release(&op);
}
```

* `syncd_client_operation_wait` returning 0 means *finished*. Look at `succeeded`.
* `syncd_client_operation_output` fetches the bytes of a finished `device.files.get`.
* `syncd_client_operation_cancel` can answer `not_cancellable`: a change that is being made is not interrupted.
* `syncd_client_run` starts, waits and checks in one call.
* Keep the id, not the connection. Another process can look the operation up, until the daemon restarts.

## Everything else

`syncd_client_call()` calls any method with JSON text in and out:

```c
char *result;
if (syncd_client_call(c, "sync.run", "{\"wait\":true}", &result) == 0) {
	puts(result);
	free(result);
}
```

## Rules

* One client per thread. A client must not be used by two threads at once; open a second one.
* Calls block, those that work on the device for as long as the device takes. For long waits use the event descriptor.
* The library speaks one major API version, `SYNCD_CLIENT_API_MAJOR`, and the daemon refuses another.

Complete programs: `client/examples/list-contacts.c` (the store), `client/examples/copy-file.c` (an operation from start to end, with
events) and `client/tools/syncd-api.c`.
