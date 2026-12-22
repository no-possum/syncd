/*
 * log.h — minimal leveled logger.
 *
 * Reference: log.c/h and synce_log.c/h in the original tree. Kept deliberately
 * small for now (architecture doc §2.6: "genuinely useful while reverse
 * engineering the wire format even if trimmed later"). No syslog integration
 * yet — that's a Phase 6+ concern once syncd exists as a real daemon.
 */
#ifndef SYNCE_REVISITED_LOG_H
#define SYNCE_REVISITED_LOG_H

typedef enum {
	SR_LOG_ERROR = 0,
	SR_LOG_WARNING = 1,
	SR_LOG_INFO = 2,
	SR_LOG_TRACE = 3,
} sr_log_level_t;

/* Set the minimum level that actually prints. Default: SR_LOG_INFO, or
 * whatever SYNCE_REVISITED_LOG_LEVEL is set to in the environment (0-3) at
 * first use. */
void sr_log_set_level(sr_log_level_t level);

void sr_log(sr_log_level_t level, const char *file, int line, const char *fmt, ...)
#if defined(__GNUC__)
	__attribute__((format(printf, 4, 5)))
#endif
	;

#define sr_error(...)   sr_log(SR_LOG_ERROR,   __FILE__, __LINE__, __VA_ARGS__)
#define sr_warning(...) sr_log(SR_LOG_WARNING, __FILE__, __LINE__, __VA_ARGS__)
#define sr_info(...)    sr_log(SR_LOG_INFO,    __FILE__, __LINE__, __VA_ARGS__)
#define sr_trace(...)   sr_log(SR_LOG_TRACE,   __FILE__, __LINE__, __VA_ARGS__)

#endif /* SYNCE_REVISITED_LOG_H */
