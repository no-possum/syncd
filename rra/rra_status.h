/* SPDX-License-Identifier: MIT */
/*
 * rra_status.h — status codes shared by every module of the native RRA
 * (Remote Replication Agent) subsystem. See docs/design/RRA_M1_DESIGN.md.
 *
 * The RRA library (CMake target `rra`) is deliberately independent of RAPI:
 * nothing under rra/ may include a rapi/ header. The one place the two meet
 * is sync/rra_pull.c.
 */
#ifndef SYNCD_RRA_STATUS_H
#define SYNCD_RRA_STATUS_H

typedef enum {
	RRA_OK = 0,
	RRA_ERR_ARG,       /* bad argument from the caller; nothing was sent */
	RRA_ERR_NOMEM,
	RRA_ERR_IO,        /* socket/file error */
	RRA_ERR_TIMEOUT,   /* a deadline passed */
	RRA_ERR_CLOSED,    /* the peer closed the connection */
	RRA_ERR_PROTOCOL,  /* the peer sent something that does not parse or is out of sequence */
	RRA_ERR_LIMIT,     /* a size/count exceeded a configured limit */
	RRA_ERR_PEER,      /* a connection came from an unexpected address */
	RRA_ERR_BIND,      /* the listener could not bind/listen */
	RRA_ERR_READ_ONLY, /* refused by the gate: not a read message and not a write message the session's
	                    * write policy allows; nothing was sent */
	RRA_ERR_NOT_FOUND, /* e.g. no datastore with the requested name */
	RRA_ERR_STORE,     /* the raw capture store could not persist or verify an object */
	RRA_ERR_DEVICE,    /* the device answered with an error (0x6E) or refused activation */
	RRA_ERR_VERIFY,    /* a write was sent, but what the device answered or returned afterwards does not match */
} rra_status_t;

const char *rra_status_str(rra_status_t status);

#endif /* SYNCD_RRA_STATUS_H */
