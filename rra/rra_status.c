/* SPDX-License-Identifier: MIT */
#include "rra_status.h"

const char *rra_status_str(rra_status_t status)
{
	switch (status) {
	case RRA_OK: return "ok";
	case RRA_ERR_ARG: return "bad argument";
	case RRA_ERR_NOMEM: return "out of memory";
	case RRA_ERR_IO: return "I/O error";
	case RRA_ERR_TIMEOUT: return "timed out";
	case RRA_ERR_CLOSED: return "connection closed by peer";
	case RRA_ERR_PROTOCOL: return "protocol error";
	case RRA_ERR_LIMIT: return "limit exceeded";
	case RRA_ERR_PEER: return "unexpected peer address";
	case RRA_ERR_BIND: return "listener bind failed";
	case RRA_ERR_READ_ONLY: return "refused by read-only gate";
	case RRA_ERR_NOT_FOUND: return "not found";
	case RRA_ERR_STORE: return "capture store error";
	case RRA_ERR_DEVICE: return "device reported an error";
	case RRA_ERR_VERIFY: return "verification after a write failed";
	}
	return "unknown status";
}
