/* SPDX-License-Identifier: MIT */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "session_directory.h"
#include "../support/secure.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

typedef enum { PW_IDLE = 0, PW_OFFERED, PW_TAKEN } pw_phase_t;

typedef struct {
	bool in_use;
	session_entry_t entry;
	pw_phase_t pw_phase;
	char pw[SESSION_PASSWORD_MAX];
	unsigned pw_generation; /* which offer is in flight (see g_verdicts) */
} slot_t;

static slot_t g_slots[SESSION_DIRECTORY_MAX];
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cond;

/* Verdicts are parked HERE, keyed by offer number, not in the slot: the
 * session thread typically reports "rejected" or "failed" and removes its
 * entry in the same breath, before the offerer has woken up to read it. */
#define VERDICT_RING 8
static unsigned g_next_generation;
static struct {
	unsigned generation; /* 0 = empty */
	session_pw_result_t result;
} g_verdicts[VERDICT_RING];

static void park_verdict_locked(unsigned generation, session_pw_result_t result)
{
	g_verdicts[generation % VERDICT_RING].generation = generation;
	g_verdicts[generation % VERDICT_RING].result = result;
	pthread_cond_broadcast(&g_cond);
}
static pthread_once_t g_cond_once = PTHREAD_ONCE_INIT;

/* CLOCK_MONOTONIC condvar: a wall-clock jump (the Pi has no RTC and steps its
 * clock when NTP arrives) must not stretch or cut the verdict wait. */
static void init_cond(void)
{
	pthread_condattr_t attr;
	pthread_condattr_init(&attr);
	pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
	pthread_cond_init(&g_cond, &attr);
	pthread_condattr_destroy(&attr);
}

const char *session_state_str(session_state_t state)
{
	switch (state) {
	case SESSION_STATE_NEED_PASSWORD: return "need-password";
	case SESSION_STATE_READY: return "ready";
	}
	return "unknown";
}

const char *session_pw_result_str(session_pw_result_t r)
{
	switch (r) {
	case SESSION_PW_ACCEPTED: return "accepted";
	case SESSION_PW_REJECTED: return "rejected by the device";
	case SESSION_PW_NO_SESSION: return "no session is waiting for a password";
	case SESSION_PW_AMBIGUOUS: return "several sessions are waiting for a password; name the device";
	case SESSION_PW_BUSY: return "another password is already being tried for that session";
	case SESSION_PW_TIMEOUT: return "the session did not answer in time";
	case SESSION_PW_FAILED: return "I/O error while sending the password to the device";
	}
	return "unknown";
}

static slot_t *find_slot_locked(const char *id)
{
	for (int i = 0; i < SESSION_DIRECTORY_MAX; i++)
		if (g_slots[i].in_use && strcmp(g_slots[i].entry.id, id) == 0)
			return &g_slots[i];
	return NULL;
}

bool session_directory_publish(const session_entry_t *entry)
{
	if (!entry || entry->id[0] == '\0')
		return false;
	pthread_once(&g_cond_once, init_cond);
	pthread_mutex_lock(&g_lock);
	slot_t *slot = find_slot_locked(entry->id);
	if (!slot) {
		for (int i = 0; i < SESSION_DIRECTORY_MAX && !slot; i++)
			if (!g_slots[i].in_use)
				slot = &g_slots[i];
		if (slot) {
			memset(slot, 0, sizeof(*slot));
			slot->in_use = true;
		}
	}
	if (slot) {
		slot->entry = *entry;
		slot->entry.since = time(NULL);
	}
	pthread_mutex_unlock(&g_lock);
	return slot != NULL;
}

static void copy_str(char *dst, size_t dst_size, const char *src)
{
	snprintf(dst, dst_size, "%s", src ? src : "");
}

bool session_directory_publish_profile(const char *id, const device_profile_t *profile, const char *local_ip,
	const char *remote_ip, uint8_t pw_key, session_state_t state)
{
	session_entry_t e;
	memset(&e, 0, sizeof(e));
	copy_str(e.id, sizeof(e.id), id);
	if (profile) {
		copy_str(e.device_name, sizeof(e.device_name), profile->name);
		copy_str(e.model_name, sizeof(e.model_name), profile->model_name);
		copy_str(e.pseudo_guid, sizeof(e.pseudo_guid), profile->pseudo_guid);
		e.current_partner_id = profile->current_partner_id;
	}
	copy_str(e.local_ip, sizeof(e.local_ip), local_ip);
	copy_str(e.remote_ip, sizeof(e.remote_ip), remote_ip);
	e.pw_key = pw_key;
	e.state = state;
	return session_directory_publish(&e);
}

void session_directory_remove(const char *id)
{
	if (!id)
		return;
	pthread_once(&g_cond_once, init_cond);
	pthread_mutex_lock(&g_lock);
	slot_t *slot = find_slot_locked(id);
	if (slot) {
		/* Someone may still be waiting on a verdict for this session. */
		if (slot->pw_phase == PW_OFFERED || slot->pw_phase == PW_TAKEN)
			park_verdict_locked(slot->pw_generation, SESSION_PW_FAILED);
		sr_secure_zero(slot->pw, sizeof(slot->pw));
		slot->in_use = false;
	}
	pthread_mutex_unlock(&g_lock);
}

int session_directory_snapshot(session_entry_t *out, int max)
{
	int n = 0;
	pthread_mutex_lock(&g_lock);
	for (int i = 0; i < SESSION_DIRECTORY_MAX && n < max; i++)
		if (g_slots[i].in_use)
			out[n++] = g_slots[i].entry;
	pthread_mutex_unlock(&g_lock);
	return n;
}

/* Returns the matching slot, NULL with *ambiguous set when several match. */
static slot_t *select_locked(const char *selector, int only_state, bool *ambiguous)
{
	slot_t *match = NULL;
	*ambiguous = false;
	bool any = !selector || selector[0] == '\0';
	for (int i = 0; i < SESSION_DIRECTORY_MAX; i++) {
		slot_t *s = &g_slots[i];
		if (!s->in_use)
			continue;
		if (only_state >= 0 && (int)s->entry.state != only_state)
			continue;
		if (!any && strcmp(s->entry.id, selector) != 0 && strcasecmp(s->entry.device_name, selector) != 0)
			continue;
		if (match) {
			*ambiguous = true;
			return NULL;
		}
		match = s;
	}
	return match;
}

int session_directory_find(const char *selector, int only_state, session_entry_t *out)
{
	bool ambiguous;
	pthread_mutex_lock(&g_lock);
	slot_t *s = select_locked(selector, only_state, &ambiguous);
	if (s && out)
		*out = s->entry;
	pthread_mutex_unlock(&g_lock);
	return s ? 1 : (ambiguous ? -1 : 0);
}

session_pw_result_t session_directory_offer_password(const char *selector, const char *password, int timeout_ms)
{
	if (!password || strlen(password) >= SESSION_PASSWORD_MAX)
		return SESSION_PW_NO_SESSION;
	pthread_once(&g_cond_once, init_cond);

	struct timespec deadline;
	clock_gettime(CLOCK_MONOTONIC, &deadline);
	deadline.tv_sec += timeout_ms / 1000;
	deadline.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
	if (deadline.tv_nsec >= 1000000000L) {
		deadline.tv_sec++;
		deadline.tv_nsec -= 1000000000L;
	}

	pthread_mutex_lock(&g_lock);
	bool ambiguous;
	slot_t *s = select_locked(selector, SESSION_STATE_NEED_PASSWORD, &ambiguous);
	if (!s) {
		pthread_mutex_unlock(&g_lock);
		return ambiguous ? SESSION_PW_AMBIGUOUS : SESSION_PW_NO_SESSION;
	}
	if (s->pw_phase == PW_OFFERED || s->pw_phase == PW_TAKEN) {
		pthread_mutex_unlock(&g_lock);
		return SESSION_PW_BUSY;
	}

	char id[sizeof(s->entry.id)];
	snprintf(id, sizeof(id), "%s", s->entry.id);
	snprintf(s->pw, sizeof(s->pw), "%s", password);
	s->pw_phase = PW_OFFERED;
	if (++g_next_generation == 0)
		g_next_generation = 1;
	unsigned generation = s->pw_generation = g_next_generation;
	g_verdicts[generation % VERDICT_RING].generation = 0;

	session_pw_result_t result = SESSION_PW_TIMEOUT;
	for (;;) {
		if (g_verdicts[generation % VERDICT_RING].generation == generation) {
			result = g_verdicts[generation % VERDICT_RING].result;
			break;
		}
		if (pthread_cond_timedwait(&g_cond, &g_lock, &deadline) == ETIMEDOUT) {
			if (g_verdicts[generation % VERDICT_RING].generation == generation) {
				result = g_verdicts[generation % VERDICT_RING].result;
				break;
			}
			/* Not taken yet: withdraw it. Already taken: the verdict will
			 * arrive with nobody waiting, which is harmless. */
			s = find_slot_locked(id);
			if (s && s->pw_generation == generation) {
				sr_secure_zero(s->pw, sizeof(s->pw));
				s->pw_phase = PW_IDLE;
			}
			break;
		}
	}
	pthread_mutex_unlock(&g_lock);
	return result;
}

bool session_directory_take_password(const char *id, char *out, size_t out_size)
{
	bool got = false;
	pthread_mutex_lock(&g_lock);
	slot_t *s = find_slot_locked(id);
	if (s && s->pw_phase == PW_OFFERED) {
		snprintf(out, out_size, "%s", s->pw);
		sr_secure_zero(s->pw, sizeof(s->pw));
		s->pw_phase = PW_TAKEN;
		got = true;
	}
	pthread_mutex_unlock(&g_lock);
	return got;
}

void session_directory_password_verdict(const char *id, session_pw_result_t result)
{
	pthread_once(&g_cond_once, init_cond);
	pthread_mutex_lock(&g_lock);
	slot_t *s = find_slot_locked(id);
	if (s && s->pw_phase == PW_TAKEN) {
		s->pw_phase = PW_IDLE;
		park_verdict_locked(s->pw_generation, result);
	}
	pthread_mutex_unlock(&g_lock);
}
