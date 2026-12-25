/* SPDX-License-Identifier: MIT */
/* dav_ical.c -- see dav_ical.h. */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "dav_ical.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#define SLACK_SECONDS (14 * 3600)
#define DAY 86400
#define RECUR_MAX_STEPS 200000

/* ---- content lines ---- */

bool dav_lines_init(dav_lines_t *lines, const char *text, size_t len)
{
	lines->text = malloc(len + 1);
	lines->len = 0;
	lines->pos = 0;
	if (!lines->text)
		return false;
	size_t o = 0;
	for (size_t i = 0; i < len; i++) {
		/* a line break followed by a space or tab is a fold: drop all of it */
		if (text[i] == '\r' && i + 2 < len && text[i + 1] == '\n' && (text[i + 2] == ' ' || text[i + 2] == '\t')) {
			i += 2;
			continue;
		}
		if (text[i] == '\n' && i + 1 < len && (text[i + 1] == ' ' || text[i + 1] == '\t')) {
			i += 1;
			continue;
		}
		lines->text[o++] = text[i] ? text[i] : ' ';
	}
	lines->text[o] = '\0';
	lines->len = o;
	return true;
}

void dav_lines_free(dav_lines_t *lines)
{
	free(lines->text);
	lines->text = NULL;
	lines->len = lines->pos = 0;
}

bool dav_lines_next(dav_lines_t *lines, dav_line_t *out)
{
	while (lines->pos < lines->len) {
		const char *s = lines->text + lines->pos;
		const char *nl = memchr(s, '\n', lines->len - lines->pos);
		size_t n = nl ? (size_t)(nl - s) : lines->len - lines->pos;
		lines->pos += n + (nl ? 1 : 0);
		if (n && s[n - 1] == '\r')
			n--;
		if (n == 0)
			continue;
		/* name ends at the first ';' or ':'; the value starts at the first ':' outside quotes */
		size_t i = 0;
		while (i < n && s[i] != ';' && s[i] != ':')
			i++;
		if (i == n || i == 0)
			continue; /* not a content line */
		size_t name_len = i;
		bool quoted = false;
		while (i < n && (quoted || s[i] != ':')) {
			if (s[i] == '"')
				quoted = !quoted;
			i++;
		}
		if (i == n)
			continue;
		const char *name = s;
		const char *dot = memchr(name, '.', name_len); /* vCard group prefix */
		if (dot) {
			name_len -= (size_t)(dot + 1 - name);
			name = dot + 1;
		}
		out->name = name;
		out->name_len = name_len;
		out->params = s + (size_t)(name + name_len - s);
		out->params_len = i - (size_t)(name + name_len - s);
		out->value = s + i + 1;
		out->value_len = n - i - 1;
		return true;
	}
	return false;
}

bool dav_line_is(const dav_line_t *line, const char *name)
{
	size_t n = strlen(name);
	return line->name_len == n && strncasecmp(line->name, name, n) == 0;
}

static bool value_is(const dav_line_t *line, const char *text)
{
	size_t n = strlen(text);
	size_t len = line->value_len;
	while (len && (line->value[len - 1] == ' ' || line->value[len - 1] == '\t'))
		len--;
	return len == n && strncasecmp(line->value, text, n) == 0;
}

/* Copies a TEXT value, resolving \n \, \; \\ and replacing control characters. */
static void copy_text_value(const dav_line_t *line, char *out, size_t out_size)
{
	size_t o = 0;
	for (size_t i = 0; i < line->value_len && o + 1 < out_size; i++) {
		char c = line->value[i];
		if (c == '\\' && i + 1 < line->value_len) {
			c = line->value[++i];
			if (c == 'n' || c == 'N')
				c = ' ';
		}
		if ((unsigned char)c < 0x20)
			c = ' ';
		out[o++] = c;
	}
	/* never cut a UTF-8 sequence in half */
	while (o && ((unsigned char)out[o - 1] & 0xC0) == 0x80 && o + 1 >= out_size)
		o--;
	if (o && o + 1 >= out_size && ((unsigned char)out[o - 1] & 0xC0) == 0xC0)
		o--;
	out[o] = '\0';
}

/* ---- dates ---- */

typedef struct {
	bool present;
	bool is_date; /* VALUE=DATE */
	bool is_utc;
	int64_t t; /* wall-clock fields read as if UTC */
} ical_time_t;

static bool digits(const char *s, size_t n, int *out)
{
	int v = 0;
	for (size_t i = 0; i < n; i++) {
		if (s[i] < '0' || s[i] > '9')
			return false;
		v = v * 10 + (s[i] - '0');
	}
	*out = v;
	return true;
}

static bool parse_time(const char *s, size_t len, ical_time_t *out)
{
	memset(out, 0, sizeof(*out));
	while (len && (s[len - 1] == ' ' || s[len - 1] == '\t'))
		len--;
	int y, mo, d, h = 0, mi = 0, sec = 0;
	if (len < 8 || !digits(s, 4, &y) || !digits(s + 4, 2, &mo) || !digits(s + 6, 2, &d))
		return false;
	if (len == 8) {
		out->is_date = true;
	} else {
		if (len < 15 || (s[8] != 'T' && s[8] != 't') || !digits(s + 9, 2, &h) || !digits(s + 11, 2, &mi) ||
			!digits(s + 13, 2, &sec))
			return false;
		if (len == 16 && (s[15] == 'Z' || s[15] == 'z'))
			out->is_utc = true;
		else if (len != 15)
			return false;
	}
	if (y < 1601 || y > 9999 || mo < 1 || mo > 12 || d < 1 || d > 31 || h > 23 || mi > 59 || sec > 60)
		return false;
	struct tm tm = {.tm_year = y - 1900, .tm_mon = mo - 1, .tm_mday = d, .tm_hour = h, .tm_min = mi, .tm_sec = sec};
	out->t = (int64_t)timegm(&tm);
	out->present = true;
	return true;
}

bool dav_ical_parse_utc(const char *text, int64_t *out)
{
	ical_time_t t;
	if (!text || !parse_time(text, strlen(text), &t) || !t.is_utc)
		return false;
	*out = t.t;
	return true;
}

static void line_time(const dav_line_t *line, ical_time_t *out)
{
	if (!parse_time(line->value, line->value_len, out))
		memset(out, 0, sizeof(*out));
}

/* DURATION: [+-]P[nW][nD][T[nH][nM][nS]] */
static bool parse_duration(const char *s, size_t len, int64_t *out)
{
	size_t i = 0;
	int sign = 1;
	if (i < len && (s[i] == '+' || s[i] == '-'))
		sign = s[i++] == '-' ? -1 : 1;
	if (i >= len || (s[i] != 'P' && s[i] != 'p'))
		return false;
	i++;
	int64_t total = 0, num = 0;
	bool have_num = false;
	for (; i < len; i++) {
		char c = s[i];
		if (c >= '0' && c <= '9') {
			if (num > 100000000)
				return false;
			num = num * 10 + (c - '0');
			have_num = true;
			continue;
		}
		int64_t unit;
		switch (c) {
		case 'T': case 't':
			if (have_num)
				return false;
			continue;
		case 'W': case 'w': unit = 7 * DAY; break;
		case 'D': case 'd': unit = DAY; break;
		case 'H': case 'h': unit = 3600; break;
		case 'M': case 'm': unit = 60; break;
		case 'S': case 's': unit = 1; break;
		case ' ': case '\t': continue;
		default: return false;
		}
		if (!have_num)
			return false;
		total += num * unit;
		num = 0;
		have_num = false;
	}
	*out = sign * total;
	return true;
}

/* ---- components ---- */

typedef struct {
	ical_time_t start, end, due;
	bool have_duration;
	int64_t duration;
	char rrule[256];
	bool have_rrule, have_rdate;
} comp_times_t;

static void comp_line(comp_times_t *c, const dav_line_t *line)
{
	if (dav_line_is(line, "DTSTART")) {
		line_time(line, &c->start);
	} else if (dav_line_is(line, "DTEND")) {
		line_time(line, &c->end);
	} else if (dav_line_is(line, "DUE")) {
		line_time(line, &c->due);
	} else if (dav_line_is(line, "DURATION")) {
		c->have_duration = parse_duration(line->value, line->value_len, &c->duration);
	} else if (dav_line_is(line, "RRULE")) {
		c->have_rrule = true;
		size_t n = line->value_len < sizeof(c->rrule) - 1 ? line->value_len : sizeof(c->rrule) - 1;
		memcpy(c->rrule, line->value, n);
		c->rrule[n] = '\0';
		if (line->value_len >= sizeof(c->rrule))
			strcpy(c->rrule, "X-TOO-LONG=1"); /* unknown part: handled conservatively */
	} else if (dav_line_is(line, "RDATE")) {
		c->have_rdate = true;
	}
}

static int64_t slack_of(const ical_time_t *t)
{
	return t->is_utc ? 0 : SLACK_SECONDS;
}

/* The event's first instance as [start, end]. */
static void event_span(const comp_times_t *c, int64_t *start, int64_t *end)
{
	*start = c->start.t;
	if (c->end.present && c->end.t >= c->start.t)
		*end = c->end.t;
	else if (c->have_duration && c->duration > 0)
		*end = c->start.t + c->duration;
	else if (c->start.is_date)
		*end = c->start.t + DAY;
	else
		*end = c->start.t;
}

static bool span_overlaps(int64_t s, int64_t e, int64_t slack, int64_t rs, int64_t re)
{
	bool before_end = re == DAV_TIME_MAX || s - slack < re;
	bool after_start = rs == DAV_TIME_MIN || e + slack > rs || (e == s && s + slack >= rs);
	return before_end && after_start;
}

static int weekday_index(const char *two)
{
	static const char *names[] = {"SU", "MO", "TU", "WE", "TH", "FR", "SA"};
	for (int i = 0; i < 7; i++)
		if (strncasecmp(two, names[i], 2) == 0)
			return i;
	return -1;
}

/* True if some instance of the recurring span may overlap [rs, re). */
static bool recur_overlaps(int64_t first, int64_t dur, int64_t slack, const char *rrule, int64_t rs, int64_t re)
{
	enum { F_NONE, F_DAILY, F_WEEKLY, F_MONTHLY, F_YEARLY } freq = F_NONE;
	long interval = 1, count = 0;
	bool have_until = false, complex = false;
	int64_t until = 0;
	unsigned day_mask = 0;
	int wkst = 1;

	char copy[256];
	snprintf(copy, sizeof(copy), "%s", rrule);
	char *save = NULL;
	for (char *part = strtok_r(copy, ";", &save); part; part = strtok_r(NULL, ";", &save)) {
		while (*part == ' ')
			part++;
		char *eq = strchr(part, '=');
		if (!eq) {
			complex = true;
			continue;
		}
		*eq = '\0';
		const char *val = eq + 1;
		if (!strcasecmp(part, "FREQ")) {
			if (!strcasecmp(val, "DAILY"))
				freq = F_DAILY;
			else if (!strcasecmp(val, "WEEKLY"))
				freq = F_WEEKLY;
			else if (!strcasecmp(val, "MONTHLY"))
				freq = F_MONTHLY;
			else if (!strcasecmp(val, "YEARLY"))
				freq = F_YEARLY;
			else
				complex = true;
		} else if (!strcasecmp(part, "INTERVAL")) {
			interval = strtol(val, NULL, 10);
			if (interval < 1 || interval > 100000)
				complex = true;
		} else if (!strcasecmp(part, "COUNT")) {
			count = strtol(val, NULL, 10);
			if (count < 1)
				complex = true;
		} else if (!strcasecmp(part, "UNTIL")) {
			ical_time_t u;
			if (parse_time(val, strlen(val), &u)) {
				have_until = true;
				until = u.t + (u.is_date ? DAY : 0) + SLACK_SECONDS; /* UNTIL may be UTC while DTSTART is local */
			} else {
				complex = true;
			}
		} else if (!strcasecmp(part, "BYDAY")) {
			for (const char *p = val; *p;) {
				int wd = strlen(p) >= 2 ? weekday_index(p) : -1;
				if (wd < 0) {
					complex = true; /* "1MO", "-1FR": positions within a month or year */
					break;
				}
				day_mask |= 1u << wd;
				p += 2;
				if (*p == ',')
					p++;
				else if (*p) {
					complex = true;
					break;
				}
			}
		} else if (!strcasecmp(part, "WKST")) {
			int wd = strlen(val) >= 2 ? weekday_index(val) : -1;
			if (wd < 0)
				complex = true;
			else
				wkst = wd;
		} else {
			complex = true; /* BYMONTH, BYMONTHDAY, BYSETPOS, ... */
		}
	}
	if (freq == F_NONE || (day_mask && freq != F_WEEKLY))
		complex = true;

	if (re != DAV_TIME_MAX && first - slack >= re)
		return false; /* nothing recurs before its first instance */
	if (complex)
		return rs == DAV_TIME_MIN || !have_until || until + dur + slack > rs;
	if (rs == DAV_TIME_MIN)
		return true;
	if (!count && !have_until && re == DAV_TIME_MAX)
		return true; /* goes on forever, the range is open-ended */

	time_t first_t = (time_t)first;
	struct tm base;
	gmtime_r(&first_t, &base);
	long made = 0;
	for (long step = 0; step < RECUR_MAX_STEPS; step++) {
		int64_t s;
		if (freq == F_DAILY) {
			s = first + (int64_t)step * interval * DAY;
		} else if (freq == F_WEEKLY && !day_mask) {
			s = first + (int64_t)step * interval * 7 * DAY;
		} else if (freq == F_WEEKLY) {
			/* step counts days; keep the ones on a listed weekday in an "on" week */
			s = first + (int64_t)step * DAY;
			int wd = (int)((base.tm_wday + step) % 7);
			long week = (step + ((base.tm_wday - wkst + 7) % 7)) / 7;
			if (week % interval != 0 || !(day_mask & (1u << wd))) {
				if (re != DAV_TIME_MAX && s - slack >= re)
					return false;
				continue;
			}
		} else {
			struct tm tm = base;
			if (freq == F_MONTHLY) {
				long months = base.tm_mon + step * interval;
				tm.tm_year = base.tm_year + (int)(months / 12);
				tm.tm_mon = (int)(months % 12);
			} else {
				tm.tm_year = base.tm_year + (int)(step * interval);
			}
			if (tm.tm_year > 9999 - 1900)
				return false;
			int want_mon = tm.tm_mon, want_day = tm.tm_mday;
			s = (int64_t)timegm(&tm);
			if (tm.tm_mon != want_mon || tm.tm_mday != want_day) {
				/* the 31st in a short month, 29 February in a common year: no instance.
				 * Its normalised time is still a valid lower bound for stopping. */
				if (re != DAV_TIME_MAX && s - slack >= re)
					return false;
				continue;
			}
		}
		if (re != DAV_TIME_MAX && s - slack >= re)
			return false;
		if (have_until && s > until)
			return false;
		if (count && made >= count)
			return false;
		made++;
		if (s + dur + slack > rs || (dur == 0 && s + slack >= rs))
			return true;
	}
	return true; /* gave up counting: assume it may match */
}

static bool event_in_range(const comp_times_t *c, int64_t rs, int64_t re)
{
	if (!c->start.present)
		return true; /* nothing to test against */
	int64_t s, e;
	event_span(c, &s, &e);
	int64_t slack = slack_of(&c->start);
	if (c->have_rrule)
		return recur_overlaps(s, e - s, slack, c->rrule, rs, re);
	if (c->have_rdate)
		return re == DAV_TIME_MAX || s - slack < re;
	return span_overlaps(s, e, slack, rs, re);
}

/* RFC 4791 section 9.9, the rows that involve DTSTART, DURATION and DUE. A
 * task with none of them always matches. */
static bool todo_in_range(const comp_times_t *c, int64_t rs, int64_t re)
{
	if (c->start.present && c->have_rrule)
		return recur_overlaps(c->start.t, 0, SLACK_SECONDS + (c->due.present && c->due.t > c->start.t ? c->due.t - c->start.t : 0),
			c->rrule, rs, re);
	if (c->start.present && c->due.present) {
		int64_t slack = slack_of(&c->start);
		int64_t due = c->due.t + (c->due.is_date ? DAY : 0);
		return span_overlaps(c->start.t, due > c->start.t ? due : c->start.t, slack, rs, re);
	}
	if (c->start.present && c->have_duration) {
		int64_t e = c->start.t + (c->duration > 0 ? c->duration : 0);
		return span_overlaps(c->start.t, e, slack_of(&c->start), rs, re);
	}
	if (c->start.present)
		return span_overlaps(c->start.t, c->start.t + (c->start.is_date ? DAY : 0), slack_of(&c->start), rs, re);
	if (c->due.present) {
		int64_t due = c->due.t + (c->due.is_date ? DAY : 0);
		return span_overlaps(due, due, slack_of(&c->due), rs, re);
	}
	return true;
}

bool dav_ical_in_range(const char *text, size_t len, const char *component, int64_t start, int64_t end)
{
	dav_lines_t lines;
	if (!dav_lines_init(&lines, text, len))
		return true;
	bool is_todo = !strcasecmp(component, "VTODO");
	bool matched = false, in_comp = false;
	int depth = 0;
	comp_times_t c;
	dav_line_t line;
	while (!matched && dav_lines_next(&lines, &line)) {
		if (dav_line_is(&line, "BEGIN")) {
			depth++;
			if (depth == 2 && value_is(&line, component)) {
				in_comp = true;
				memset(&c, 0, sizeof(c));
			}
		} else if (dav_line_is(&line, "END")) {
			if (depth == 2 && in_comp) {
				in_comp = false;
				matched = is_todo ? todo_in_range(&c, start, end) : event_in_range(&c, start, end);
			}
			if (depth > 0)
				depth--;
		} else if (in_comp && depth == 2) {
			comp_line(&c, &line);
		}
	}
	dav_lines_free(&lines);
	return matched;
}

void dav_object_inspect(const char *text, size_t len, dav_object_info_t *out)
{
	memset(out, 0, sizeof(*out));
	dav_lines_t lines;
	if (!dav_lines_init(&lines, text, len))
		return;
	int depth = 0;
	bool balanced = true, seen_outer = false, closed = false, trailing = false;
	bool in_main = false, main_done = false; /* the first VEVENT/VTODO without RECURRENCE-ID wins; else the first */
	bool cur_is_override = false, have_first = false;
	comp_times_t cur, first_times, main_times;
	char cur_uid[256] = "", cur_summary[160] = "";
	char stack[8][24];
	memset(&cur, 0, sizeof(cur));
	memset(&first_times, 0, sizeof(first_times));
	memset(&main_times, 0, sizeof(main_times));
	dav_line_t line;
	while (dav_lines_next(&lines, &line)) {
		if (closed) {
			trailing = true;
			break;
		}
		if (dav_line_is(&line, "BEGIN")) {
			char name[24];
			size_t n = line.value_len < sizeof(name) - 1 ? line.value_len : sizeof(name) - 1;
			memcpy(name, line.value, n);
			name[n] = '\0';
			while (n && (name[n - 1] == ' ' || name[n - 1] == '\t'))
				name[--n] = '\0';
			if (depth < 8)
				snprintf(stack[depth], sizeof(stack[depth]), "%s", name);
			depth++;
			if (depth == 1) {
				seen_outer = true;
				out->is_calendar = !strcasecmp(name, "VCALENDAR");
				out->is_vcard = !strcasecmp(name, "VCARD");
				if (out->is_vcard)
					out->vcards++;
			} else if (depth == 2 && out->is_calendar) {
				bool ev = !strcasecmp(name, "VEVENT"), td = !strcasecmp(name, "VTODO");
				if (ev)
					out->vevents++;
				else if (td)
					out->vtodos++;
				else if (strcasecmp(name, "VTIMEZONE") != 0)
					out->other_components++;
				in_main = ev || td;
				cur_is_override = false;
				memset(&cur, 0, sizeof(cur));
				cur_uid[0] = cur_summary[0] = '\0';
			}
			continue;
		}
		if (dav_line_is(&line, "END")) {
			if (depth == 0) {
				balanced = false;
				break;
			}
			if (depth <= 8 && !value_is(&line, stack[depth - 1]))
				balanced = false;
			if (depth == 2 && in_main) {
				if (!have_first) {
					have_first = true;
					first_times = cur;
					snprintf(out->uid, sizeof(out->uid), "%s", cur_uid);
					snprintf(out->summary, sizeof(out->summary), "%s", cur_summary);
				}
				if (!main_done && !cur_is_override) {
					main_done = true;
					main_times = cur;
					if (cur_uid[0])
						snprintf(out->uid, sizeof(out->uid), "%s", cur_uid);
					snprintf(out->summary, sizeof(out->summary), "%s", cur_summary);
				}
				in_main = false;
			}
			depth--;
			if (depth == 0)
				closed = true;
			continue;
		}
		if (depth == 1 && out->is_vcard) {
			if (dav_line_is(&line, "FN"))
				copy_text_value(&line, out->summary, sizeof(out->summary));
			else if (dav_line_is(&line, "UID"))
				copy_text_value(&line, out->uid, sizeof(out->uid));
		} else if (depth == 2 && in_main) {
			comp_line(&cur, &line);
			if (dav_line_is(&line, "UID"))
				copy_text_value(&line, cur_uid, sizeof(cur_uid));
			else if (dav_line_is(&line, "SUMMARY"))
				copy_text_value(&line, cur_summary, sizeof(cur_summary));
			else if (dav_line_is(&line, "RECURRENCE-ID"))
				cur_is_override = true;
		}
	}
	dav_lines_free(&lines);
	out->well_formed = seen_outer && closed && balanced && !trailing && (out->is_calendar || out->is_vcard);

	if (out->is_calendar && have_first) {
		const comp_times_t *c = main_done ? &main_times : &first_times;
		out->recurring = c->have_rrule || c->have_rdate;
		if (c->start.present) {
			int64_t s, e;
			event_span(c, &s, &e);
			if (!c->end.present && !c->have_duration && c->due.present && c->due.t >= s)
				e = c->due.t + (c->due.is_date ? DAY : 0);
			out->dt_start = s;
			out->dt_end = out->recurring ? 0 : e;
		} else if (c->due.present) {
			out->dt_start = out->dt_end = c->due.t;
		}
	}
}

/* ---- text filters ---- */

static bool ascii_ieq_n(const char *a, const char *b, size_t n)
{
	return strncasecmp(a, b, n) == 0;
}

static bool text_matches(const char *value, size_t len, const dav_text_match_t *m)
{
	size_t n = strlen(m->needle);
	bool hit = false;
	switch (m->type) {
	case DAV_MATCH_EQUALS:
		hit = len == n && ascii_ieq_n(value, m->needle, n);
		break;
	case DAV_MATCH_STARTS_WITH:
		hit = len >= n && ascii_ieq_n(value, m->needle, n);
		break;
	case DAV_MATCH_ENDS_WITH:
		hit = len >= n && ascii_ieq_n(value + len - n, m->needle, n);
		break;
	case DAV_MATCH_CONTAINS:
	default:
		if (n == 0)
			hit = true;
		for (size_t i = 0; !hit && i + n <= len; i++)
			hit = ascii_ieq_n(value + i, m->needle, n);
		break;
	}
	return hit;
}

bool dav_text_prop_match(const char *text, size_t len, const char *component, const char *prop,
	const dav_text_match_t *match)
{
	dav_lines_t lines;
	if (!dav_lines_init(&lines, text, len))
		return true;
	int depth = 0;
	bool in_comp = false, present = false, any_hit = false, any_miss = false;
	dav_line_t line;
	while (dav_lines_next(&lines, &line)) {
		if (dav_line_is(&line, "BEGIN")) {
			depth++;
			if (depth == 2 && component && value_is(&line, component))
				in_comp = true;
			continue;
		}
		if (dav_line_is(&line, "END")) {
			if (depth == 2)
				in_comp = false;
			if (depth > 0)
				depth--;
			continue;
		}
		bool here = component ? (in_comp && depth == 2) : depth >= 1;
		if (!here || !dav_line_is(&line, prop))
			continue;
		present = true;
		if (!match)
			break;
		if (text_matches(line.value, line.value_len, match))
			any_hit = true;
		else
			any_miss = true;
	}
	dav_lines_free(&lines);
	if (!match)
		return present;
	/* An absent property has no value that matches, so a negated test passes. (A strict reading of
	 * RFC 4791 9.7.2 says an absent property never satisfies a prop-filter; servers differ. Hiding a
	 * task that has no STATUS from "STATUS is not CANCELLED" would lose data on the client, so this
	 * errs towards matching, like the rest of this file.) */
	if (!present)
		return match->negate;
	/* negate-condition applies per property instance: one instance that does not match is enough */
	return match->negate ? any_miss : any_hit;
}
