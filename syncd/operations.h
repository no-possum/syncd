/* SPDX-License-Identifier: MIT */
/*
 * operations.h -- the daemon's job manager: every piece of device work that a
 * client can start, watch, fetch the result of and (where that is safe) cancel.
 *
 * One operation is one unit of work on one device. States:
 *
 *     queued -> running -> succeeded | failed
 *        \         \-> cancel_requested -> cancelled (or succeeded / failed, if
 *         \                                 it finished before it saw the request)
 *          \-> cancelled | failed           (never ran)
 *
 * Serialization: at most one operation per device runs at a time, in the order
 * they were started. A synchronization counts as one: it is started by
 * sync_service on its own thread and joins the same queue through the
 * "external" calls below. Operations on different devices run in parallel.
 *
 * Clients: an operation belongs to the daemon, not to the connection that
 * started it. If that client disconnects, the operation carries on and any
 * client can still look it up. Finished operations are kept in memory (the
 * newest OPERATIONS_KEEP, and at most OPERATIONS_OUTPUT_TOTAL bytes of
 * output); nothing survives a daemon restart, and ids are never reused across
 * restarts, so an old id answers not_found and not somebody else's result.
 *
 * API surface registered here: operation.list, operation.get,
 * operation.status, operation.read, operation.cancel; events operation.started,
 * operation.progress, operation.finished. An event is always sent after the
 * state it reports can be queried.
 */
#ifndef SYNCD_OPERATIONS_H
#define SYNCD_OPERATIONS_H

#include "../api/api_core.h"
#include "../api/sjson.h"

#include <stdbool.h>
#include <sys/types.h>
#include <stddef.h>
#include <stdint.h>

#define OPERATION_ID_SIZE 40
#define OPERATIONS_KEEP 256                         /* finished ones included */
#define OPERATIONS_MAX_PENDING 64                   /* queued + running, all devices */
#define OPERATIONS_MAX_PENDING_PER_DEVICE 32
#define OPERATIONS_OUTPUT_TOTAL (32u * 1024 * 1024) /* retained output of finished operations */
/* A result has to fit one API message with room to spare: list-shaped results
 * stop at the soft limit and say where to continue. */
#define OPERATION_RESULT_SOFT_MAX (640u * 1024)
#define OPERATION_RESULT_MAX (1000u * 1024)
#define OPERATION_WAIT_MAX_SECONDS 50               /* below the client library's 60 s call timeout */

typedef enum {
	OPERATION_QUEUED = 0,
	OPERATION_RUNNING,
	OPERATION_CANCEL_REQUESTED,
	OPERATION_SUCCEEDED,
	OPERATION_FAILED,
	OPERATION_CANCELLED,
} operation_state_t;
const char *operation_state_str(operation_state_t state);

typedef struct operation operation_t;

/* Registers the operation.* methods. Call after syncd_api_runtime_start();
 * false when the API is not running. */
bool operations_start(void);
/* Refuses new work, stops what is running (cancel flag, and the abort
 * descriptor is shut down), wakes waiting clients and waits for the workers.
 * Call before syncd_api_runtime_stop(). */
void operations_stop(void);

/* ---------------- work run by the job manager ---------------- */

/* Runs on a thread of its own once the device is free. Writes one JSON value
 * into `result` and returns true, or fills `err` and returns false; err->name
 * "cancelled" ends the operation as cancelled. */
typedef bool (*operation_fn)(operation_t *op, void *ctx, sjson_out_t *result, syncd_api_error_t *err);

typedef struct {
	const char *type;       /* the method that started it, e.g. "device.files.get" */
	const char *device;     /* serialization key; compared case-insensitively */
	const char *session_id; /* the device session it depends on */
	const char *target;     /* what it works on (a path, a key), for people; may be NULL */
	bool cancellable;       /* the function polls operation_cancelled() and stops cleanly */
	operation_fn run;
	void *ctx;
	void (*free_ctx)(void *ctx); /* called exactly once, also when submit fails */
} operation_request_t;

/* Queues the work. The caller recorded as its owner is the API client whose
 * request is being handled on this thread, else the daemon itself. */
bool operations_submit(const operation_request_t *request, char id[OPERATION_ID_SIZE], syncd_api_error_t *err);

/* For the operation function: */
bool operation_cancelled(operation_t *op);
/* Who asked for it (0 also when the daemon started it). */
uid_t operation_uid(const operation_t *op);
/* From here on the operation can no longer be cancelled. false when a cancel
 * request got in first: the caller must stop instead. */
bool operation_commit(operation_t *op);
/* total 0 = unknown. Events are rate-limited; the queryable state is not. */
void operation_progress(operation_t *op, const char *phase, uint64_t completed, uint64_t total);
/* A descriptor to shut down if the device goes away or the daemon stops, so a
 * blocked read ends at once. Set it to -1 BEFORE closing the descriptor. */
void operation_set_abort_fd(operation_t *op, int fd);
/* The device session ended (or the daemon is stopping) while this was running. */
bool operation_aborted(operation_t *op);
/* Hands over bytes for operation.read (malloc'd; ownership moves). */
void operation_set_output(operation_t *op, uint8_t *data, size_t length);

/* A device session is going away: its queued operations fail, its running
 * operation is aborted. External operations are left to their owner. */
void operations_session_gone(const char *session_id);

/* ---------------- work that has its own thread (sync_service) ---------------- */

/* Called without any operations lock held. */
typedef void (*operation_cancel_fn)(void *ctx, const char *id);

bool operations_begin_external(const char *type, const char *device, const char *session_id, operation_cancel_fn cancel,
	void *ctx, char id[OPERATION_ID_SIZE]);
/* Blocks until it is this operation's turn on the device, then marks it
 * running. give_up is polled; false = gave up, cancelled, or stopping. An
 * unknown id (the job manager is not running) returns true at once. */
bool operations_enter(const char *id, bool (*give_up)(void *ctx), void *ctx);
void operations_report(const char *id, const char *phase, uint64_t completed, uint64_t total);
/* result_json may be NULL; err is used when state is not SUCCEEDED. */
void operations_finish(const char *id, operation_state_t state, const char *result_json, const syncd_api_error_t *err);

/* ---------------- for API methods ---------------- */

/* Writes the operation object; with_result adds "result". false = no such id. */
bool operations_write(sjson_out_t *out, const char *id, bool with_result);
/* Waits until the operation has finished. false = timeout, unknown id or stopping. */
bool operations_wait(const char *id, int seconds);
/* Queued and running operations of a device. */
int operations_active(const char *device);

#endif /* SYNCD_OPERATIONS_H */
