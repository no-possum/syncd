# Extending Syncd

Decide first whether you need to change Syncd at all. A program that reads or changes contacts, appointments, tasks or files should
use the [public API](API_CONCEPTS.md) and live outside the tree. Extend the daemon when you need the device link itself, a new kind of
data, or a new way to connect.

| I want to... | Do this |
|---|---|
| use the data in an application | [CLIENT_LIBRARY.md](CLIENT_LIBRARY.md), or CalDAV / CardDAV |
| offer a new operation to programs | add an API method, or a device method if it talks to the device |
| call another device function | add a RAPI operation |
| replicate another kind of object | add a codec |
| connect in another way | add a connectivity provider |

[../architecture/OVERVIEW.md](../architecture/OVERVIEW.md) has the rules an extension must keep. There is no plug-in interface: extensions are
compiled into the daemon.

## Add an API method

A daemon component registers its methods at start-up with `syncd_api_register_method()` (`api/api_core.h`). They then go
through the same path as the built-in ones: hello, role check, error format, and a place in `syncd.describe`.

```c
static bool m_echo(void *ctx, const sjson_value_t *params, api_role_t role, sjson_out_t *out,
	syncd_api_error_t *err)
{
	const char *text = sjson_get_string(params, "text", NULL);
	if (!text) {
		err->code = -32602;                       /* invalid parameters */
		snprintf(err->name, sizeof(err->name), "invalid_params");
		snprintf(err->message, sizeof(err->message), "'text' is required");
		return false;
	}
	sjson_object_begin(out);
	sjson_kv_string(out, "text", text);
	sjson_object_end(out);
	return true;                                  /* exactly one JSON value was written */
}

syncd_api_t *api = syncd_api_runtime_api();       /* NULL when the API is off */
syncd_api_register_method(api, "example.echo", API_ROLE_READER, "Return the text", m_echo, NULL);
syncd_api_add_capability(api, "example");
```

* Name it `<subject>.<verb>`. Choose the lowest role that is safe: *reader* must not change anything, *admin* is for secrets and for
  changes to the device.
* `name` and `summary` must stay valid as long as the API runs. The limits are `SYNCD_API_MAX_EXT_METHODS` and `SYNCD_API_MAX_EXT_CAPABILITIES`.
* A method runs on the caller's connection thread, so it must be quick. Work that talks to the device is an operation: next section.
* Send events with `syncd_api_emit()`. After changing the store outside the API, call `syncd_api_notify_store_changed()`.
* Call it from `syncd/main.c` after the API runtime has started, and stop your threads before it stops.
* Document it in [../SYNCD_API.md](../SYNCD_API.md) and add a case to `api/tests/test_api.c` or a suite of your own.

## Add a device method

A method that needs the device goes into the tables of `syncd/device_api_*.c`. The common code there checks the role and
`device_writes`, finds the session, queues an [operation](API_CONCEPTS.md#long-operations), opens the RAPI connection with the stored
password, and handles `wait`. You write two functions and a line:

```c
{"device.files.info", API_ROLE_READER, false, false, parse_path, run_info, "One file or directory: size, times, attributes"},
/* name, role, needs device_writes, cancellable, check the parameters, do the work, summary */
```

* `parse` runs in the caller's thread. Refuse bad parameters there, before anything is queued.
* `run` has the RAPI session in `c->rapi` and writes one JSON value. Keep a list below `OPERATION_RESULT_SOFT_MAX` and give `next`; hand
  over file content with `operation_set_output()`.
* Report with `operation_progress()`; use total 0 when it is not known.
* Say *cancellable* only if `run` checks `dev_cancelled()` between requests. A method that changes something calls `dev_commit()` just
  before the change; after it, cancelling is refused.
* Test it against `syncd/tests/fake_rapi_device.h` in `test_device_api.c`: success, wrong role, writes off, cancel, device gone.

Work with a thread of its own, such as a synchronisation, joins the same queue with `operations_begin_external()` and
`operations_enter()` (`syncd/operations.h`).

## Add a RAPI operation

1. Put the function in the matching `rapi/ops/*_ops.c`: build the request in the session's send buffer, call, read the answer.
   Neighbouring functions show the pattern.
2. Check every length and count from the reply before using it. Return a status, and the device's last error.
3. If it can change the device, take a policy or make the caller pass an explicit permission, as the registry and database deletes do.
4. State in the header where the format comes from and whether a device has confirmed it.
5. Test the request bytes and damaged replies against the scripted fake device, as in `rapi/tests/`.

## Add a codec

The device's datastores that have no codec (for example `Inbox`) can be fetched, but not understood. To add one:

1. Write pure functions: device record to text and back. `pim/` is the model. They must not touch sockets, RAPI or the store.
2. Map the datastore name to a store kind and call your codec in `sync/sync_codec.c`. This is the only file that joins the two.
   A new kind also needs an entry in `store_kind_t`, a stream switch in `sync/sync_prefs.c` and a name in the API.
3. Keep what you do not understand. Encode as an edit of the previous record, not from nothing.
4. Say *partial* when text or record cannot be represented fully.
5. Prove writing with a scratch object on a real device before enabling it, and keep it behind a switch.

## Add a connectivity provider

A provider brings up one kind of link and fills in a `syncd_connection_t`. Everything above it stays as it is.

1. Implement `connectivity_provider_ops_t` (`connectivity/providers/provider.h`): `open`, `wait_ready`, `is_alive`, `close`. The contract is in
   the header and in [../architecture/CONNECTIVITY.md](../architecture/CONNECTIVITY.md).
2. Register it in `syncd/main.c` with `connectivity_manager_register_provider()`. The order of registration is the order of preference.
3. Arrange for candidates: a udev rule, a scan or a command-line option.
4. Do not add DCCM, RAPI, routing or identity code to a provider. They work from the connection it reports.
5. Test it with the fake device of `connectivity/tests/test_connectivity_manager.c`.

`connection.h` reserves transport types for infrared; nothing implements them.
