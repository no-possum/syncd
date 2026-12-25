/* SPDX-License-Identifier: MIT */
#define _DEFAULT_SOURCE /* clock_gettime/localtime_r under glibc's default profile */
#include "log.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

static sr_log_level_t g_level = SR_LOG_INFO;
static int g_level_initialized = 0;

static const char *level_name(sr_log_level_t level)
{
	switch (level) {
	case SR_LOG_ERROR:   return "ERROR";
	case SR_LOG_WARNING: return "WARN ";
	case SR_LOG_INFO:    return "INFO ";
	case SR_LOG_TRACE:   return "TRACE";
	default:             return "?????";
	}
}

void sr_log_set_level(sr_log_level_t level)
{
	g_level = level;
	g_level_initialized = 1;
}

static void ensure_level_initialized(void)
{
	if (g_level_initialized)
		return;
	g_level_initialized = 1;

	const char *env = getenv("SYNCD_LOG_LEVEL");
	if (env) {
		int v = atoi(env);
		if (v >= SR_LOG_ERROR && v <= SR_LOG_TRACE)
			g_level = (sr_log_level_t)v;
	}
}

void sr_log(sr_log_level_t level, const char *file, int line, const char *fmt, ...)
{
	ensure_level_initialized();

	if (level > g_level)
		return;

	struct timespec ts;
	clock_gettime(CLOCK_REALTIME, &ts);
	struct tm tmv;
	localtime_r(&ts.tv_sec, &tmv);

	fprintf(stderr, "%02d:%02d:%02d.%03ld [%s] %s:%d: ",
		tmv.tm_hour, tmv.tm_min, tmv.tm_sec, ts.tv_nsec / 1000000,
		level_name(level), file, line);

	va_list ap;
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);

	fputc('\n', stderr);
}
