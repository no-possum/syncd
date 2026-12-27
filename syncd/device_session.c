/* SPDX-License-Identifier: MIT */
/*
 * device_session.c — see device_session.h. The body below is syncd/main.c's
 * run_device_session() as validated on hardware (USB, password, RAPI probe,
 * supervised FUSE mount, PPP-NAT), with two substitutions:
 *   - ppp_link_* + address allocator + network manager calls are replaced by
 *     the connectivity manager, which performs the same calls in the same
 *     order behind a transport-neutral interface;
 *   - session_orchestrator_resolve(tty, local, remote) is replaced by
 *     session_orchestrator_resolve_connection(descriptor).
 * and one addition: the duplicate-device check after identity resolution.
 * Comments describing real-hardware findings are kept with the code they
 * explain.
 */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "mount_user.h"
#include "device_session.h"

#include "../identity/fuse_mount.h"
#include "../identity/session_orchestrator.h"
#include "../rapi/ops/version_ops.h"
#include "../rapi/session/rapi_session.h"
#include "../support/log.h"
#include "../support/secure.h"

#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* Mount supervision limits (see device_session_run()). */
#define FUSE_MAX_DEATHS 5            /* rapi-fuse dying/failing to start this many times -> stop trying */
#define FUSE_RETRY_INTERVAL_SECONDS 10
#define FUSE_START_SETTLE_MS 2000    /* rapi-fuse opens its device session BEFORE it mounts anything, so
                                      * dying inside this window means it never got a session */

/* Serializes "link being established .. identity resolved" across sessions:
 * the shared DCCM listener must have exactly one consumer at a time. See
 * device_session.h. */
static pthread_mutex_t g_bringup_lock = PTHREAD_MUTEX_INITIALIZER;

const char *device_session_state_name(device_session_state_t state)
{
	switch (state) {
	case DEVICE_SESSION_CANDIDATE:     return "candidate";
	case DEVICE_SESSION_CONNECTING:    return "connecting";
	case DEVICE_SESSION_LINK_READY:    return "link-ready";
	case DEVICE_SESSION_DCCM_WAIT:     return "dccm-wait";
	case DEVICE_SESSION_IDENTIFIED:    return "identified";
	case DEVICE_SESSION_AUTHENTICATED: return "authenticated";
	case DEVICE_SESSION_READY:         return "ready";
	case DEVICE_SESSION_CLOSING:       return "closing";
	case DEVICE_SESSION_CLOSED:        return "closed";
	}
	return "unknown";
}

void device_session_config_defaults(device_session_config_t *config)
{
	memset(config, 0, sizeof(*config));
	config->dccm_listener = -1;
	config->link_ready_timeout_seconds = 30;
	config->dccm_timeout_seconds = 60;
	config->duplicate_wait_seconds = 15;
	config->rapi_probe_enabled = true;
	config->rapi_wait_seconds = 20;
	config->fuse_mount_enabled = true;
	config->fuse_read_write = true;
	config->rapi_fuse_path = "rapi-fuse";
	config->mount_user = NULL; /* work it out at attach time */
}

/* Everything one running session carries around. */
typedef struct {
	const device_session_config_t *config;
	const volatile sig_atomic_t *stop_requested;
	const char *label;
	const char *adapter_id;
	connectivity_link_t *link;
	const device_profile_t *profile;   /* NULL until identified */
	dccm_control_conn_t *control;
	device_session_state_t state;
} session_t;

static bool should_stop(const session_t *s)
{
	return (s->config->shutdown_requested && *s->config->shutdown_requested) ||
		(s->stop_requested && *s->stop_requested);
}

static void set_state(session_t *s, device_session_state_t state)
{
	s->state = state;
	sr_info("[%s] session state: %s", s->label, device_session_state_name(state));
	if (!s->config->on_state)
		return;

	/* Observers never get the password: hand them a scrubbed copy. */
	device_profile_t scrubbed;
	device_session_info_t info;
	memset(&info, 0, sizeof(info));
	info.state = state;
	info.label = s->label;
	info.adapter_id = s->adapter_id;
	info.connection = s->link ? connectivity_link_connection(s->link) : NULL;
	if (s->profile) {
		scrubbed = *s->profile;
		sr_secure_zero(scrubbed.cached_password, sizeof(scrubbed.cached_password));
		info.profile = &scrubbed;
	}
	info.control = (state >= DEVICE_SESSION_IDENTIFIED && state < DEVICE_SESSION_CLOSING) ? s->control : NULL;
	s->config->on_state(s->config->hook_ctx, &info);
}

static void print_profile(const device_profile_t *p)
{
	printf("Device identified:\n");
	printf("  name:             %s\n", p->name);
	printf("  platform:         %s\n", p->platform_name);
	printf("  model:            %s\n", p->model_name);
	printf("  CE version:       %u.%u\n", p->os_major, p->os_minor);
	printf("  cpu_type:         %u\n", p->cpu_type);
	printf("  current_partner:  0x%08x\n", p->current_partner_id);
	printf("  pseudo_guid:      %s\n", p->pseudo_guid);
	printf("  addresses:        local=%s remote=%s\n", p->last_local_ip, p->last_remote_ip);
	printf("  transport:        %s via %s%s%s%s%s\n", p->last_transport, p->last_provider,
		p->last_interface[0] ? ", interface " : "", p->last_interface,
		p->last_tty[0] ? ", tty " : "", p->last_tty);
}

/* Quick readiness check: can a RAPI session be opened right now? */
static bool rapi_is_ready(const char *device_ip, const char *password, uint8_t key)
{
	rapi_session_t *s = NULL;
	if (rapi_session_open(device_ip, password, key, &s) != RAPI_SESSION_OK)
		return false;
	rapi_session_close(s);
	return true;
}

/*
 * Starts rapi-fuse for this device and checks it actually survived. A bare
 * fuse_mount_start() success only means fork() worked: the child opens its
 * own RAPI session first and exits if that fails (observed: connection
 * refused, dead 2 ms after "starting"), which used to be reported as
 * "mounted". Returns NULL, with the child cleaned up, if it died.
 */
static fuse_mount_t *start_fuse_mount(const device_session_config_t *config, const char *label,
	const char *device_ip, const char *pseudo_guid, const char *password, uint8_t pw_key)
{
	char mountpoint[512];
	char user[128];
	if (config->mount_user)
		snprintf(user, sizeof(user), "%s", config->mount_user);
	else
		mount_user_resolve(user, sizeof(user));
	snprintf(mountpoint, sizeof(mountpoint), "/run/media/%s/syncd-%s", user, pseudo_guid);

	/* The same password/key already negotiated on the DCCM connection (and
	 * used for the RAPI probe) go to rapi-fuse through an inherited pipe —
	 * see fuse_mount.h. A locked device mounts too. */
	fuse_mount_t *m = fuse_mount_start(config->rapi_fuse_path, device_ip, mountpoint, user, config->fuse_read_write,
		password, pw_key);
	if (!m) {
		sr_warning("[%s] failed to start rapi-fuse", label);
		return NULL;
	}

	for (int waited = 0; waited < FUSE_START_SETTLE_MS && fuse_mount_is_alive(m); waited += 100)
		usleep(100 * 1000);

	if (!fuse_mount_is_alive(m)) {
		sr_warning("[%s] rapi-fuse exited right after starting (its own message is above) — no mount",
			label);
		fuse_mount_stop(m); /* also clears any stale mount it left behind */
		return NULL;
	}

	printf("[%s] mounted %s at %s\n", label, config->fuse_read_write ? "read-write" : "read-only",
		fuse_mount_path(m));
	return m;
}

/*
 * Registers an authenticated device's link with the network manager (through
 * the connectivity manager). Never fails the session: whatever could not be
 * activated is logged as a degraded status.
 */
static void session_network_up(session_t *s)
{
	network_link_status_t st;
	int rc = connectivity_manager_network_up(s->config->connectivity, s->link, &st);
	if (rc == -2)
		return; /* no network manager, or no interface (already warned) */

	const char *ifname = connectivity_link_connection(s->link)->interface_name;
	char summary[256];
	network_link_status_describe(&st, summary, sizeof(summary));
	if (rc == 0)
		printf("[%s] network (%s): %s\n", s->label, ifname, summary);
	else
		printf("[%s] network (%s): %s — DEGRADED: %s\n", s->label, ifname, summary, st.detail);
}

/* Takes the bring-up lock without becoming deaf to a stop request. */
static bool lock_bringup(const session_t *s)
{
	bool announced = false;
	while (pthread_mutex_trylock(&g_bringup_lock) != 0) {
		if (should_stop(s))
			return false;
		if (!announced) {
			sr_info("[%s] another device is being brought up; waiting for it to finish identity resolution",
				s->label);
			announced = true;
		}
		usleep(100 * 1000);
	}
	return true;
}

/*
 * Device-level duplicate protection. Returns true if this session now holds
 * the device identity and may go on; false if the device already has a
 * healthy session elsewhere (or we were told to stop while waiting).
 */
static bool claim_device(session_t *s, const device_profile_t *profile)
{
	char device_id[CONNECTIVITY_DEVICE_ID_MAX];
	connectivity_device_id(profile->name, profile->pseudo_guid, device_id, sizeof(device_id));

	connectivity_manager_t *cm = s->config->connectivity;
	connectivity_link_info_t holder;
	int wait_seconds = s->config->duplicate_wait_seconds < 0 ? 15 : s->config->duplicate_wait_seconds;
	bool announced = false;

	for (int waited_ms = 0;; waited_ms += 200) {
		switch (connectivity_manager_claim_device(cm, s->link, device_id, profile->name, &holder)) {
		case CONNECTIVITY_CLAIM_OK:
			return true;
		case CONNECTIVITY_CLAIM_DUPLICATE: {
			char held_on[96];
			syncd_connection_describe(&holder.connection, held_on, sizeof(held_on));
			sr_warning("[%s] device '%s' already has an active session on %s — keeping that one and "
				"closing this connection (no automatic transport switching)",
				s->label, profile->name, held_on);
			return false;
		}
		case CONNECTIVITY_CLAIM_HOLDER_CLOSING:
			break;
		default:
			sr_error("[%s] could not register device '%s' for duplicate protection", s->label, profile->name);
			return false;
		}

		/* The previous session for this device is on its way out (its link
		 * died or it is tearing down). Let it finish — its mount uses the
		 * same mountpoint — before this one continues. */
		if (should_stop(s))
			return false;
		if (waited_ms >= wait_seconds * 1000) {
			if (connectivity_manager_claim_takeover(cm, s->link, device_id, profile->name))
				return true;
			continue; /* it came back to life: the next round reports the duplicate */
		}
		if (!announced) {
			sr_info("[%s] device '%s' still has a previous session closing on %s; waiting up to %ds for it",
				s->label, profile->name, holder.key, wait_seconds);
			announced = true;
		}
		if (s->control)
			dccm_control_conn_maybe_ping(s->control); /* don't let the device drop us meanwhile */
		usleep(200 * 1000);
	}
}

device_session_result_t device_session_run(const device_session_config_t *config,
	const connectivity_candidate_t *candidate, const volatile sig_atomic_t *stop_requested)
{
	if (!config || !config->connectivity || !candidate || !config->profile_dir) {
		sr_error("device_session_run: missing configuration");
		return DEVICE_SESSION_FAILED;
	}

	char label[128];
	snprintf(label, sizeof(label), "%s",
		(candidate->device_path && candidate->device_path[0]) ? candidate->device_path
		: (candidate->adapter_id && candidate->adapter_id[0]) ? candidate->adapter_id : "device");

	session_t session;
	memset(&session, 0, sizeof(session));
	session.config = config;
	session.stop_requested = stop_requested;
	session.label = label;
	session.adapter_id = candidate->adapter_id;
	session_t *s = &session;

	connectivity_manager_t *cm = config->connectivity;
	device_session_result_t failure = DEVICE_SESSION_FAILED;

	set_state(s, DEVICE_SESSION_CANDIDATE);

	/* --- serialized window: link establishment .. identity resolution --- */
	if (!lock_bringup(s)) {
		set_state(s, DEVICE_SESSION_CLOSED);
		return DEVICE_SESSION_FAILED;
	}

	/* Provider selection + address lease + link start (for usb-serial:
	 * pppd, with the same command line as before). */
	connectivity_connect_result_t open_result = connectivity_manager_open(cm, candidate, &s->link);
	if (open_result != CONNECTIVITY_CONNECT_OK) {
		pthread_mutex_unlock(&g_bringup_lock);
		if (open_result == CONNECTIVITY_CONNECT_OPEN_FAILED)
			fprintf(stderr, "[%s] failed to bring up pppd (result=%d) — is pppd installed and are you root "
				"(or does it have the needed capabilities)?\n", label, (int)open_result);
		else
			fprintf(stderr, "[%s] could not start a connection: %s\n", label,
				connectivity_connect_result_name(open_result));
		set_state(s, DEVICE_SESSION_CLOSED);
		return DEVICE_SESSION_FAILED;
	}
	const syncd_connection_t *connection = connectivity_link_connection(s->link);
	set_state(s, DEVICE_SESSION_CONNECTING);

	long link_pid = connectivity_link_process_id(s->link);
	if (link_pid >= 0)
		printf("[%s] pppd running (pid %ld), local=%s remote=%s — waiting for IPCP to actually complete...\n",
			label, link_pid, connection->local_ip, connection->remote_ip);
	else
		printf("[%s] %s link started, local=%s remote=%s — waiting for it to become ready...\n",
			label, syncd_transport_name(connection->type), connection->local_ip, connection->remote_ip);

	/* The real confirmation, not just the grace period the provider already
	 * applied — see ppp_link.h's citation of synce-device-manager.c's
	 * check_interface_cb(). (Through the provider this now also gives up
	 * early if pppd exits while we wait.) */
	int ready_timeout = config->link_ready_timeout_seconds > 0 ? config->link_ready_timeout_seconds : 30;
	if (!connectivity_manager_wait_ready(cm, s->link, ready_timeout)) {
		pthread_mutex_unlock(&g_bringup_lock);
		fprintf(stderr, "[%s] IPCP did not complete within %d seconds\n", label, ready_timeout);
		goto fail_link;
	}
	printf("[%s] IPCP confirmed up.\n", label);
	set_state(s, DEVICE_SESSION_LINK_READY);

	/* --- listen for the device's own callback (no trigger for legacy — see
	 * transport/ppp/ppp_link.h and identity/session_orchestrator.h) --- */
	int dccm_timeout = config->dccm_timeout_seconds > 0 ? config->dccm_timeout_seconds : 60;
	printf("[%s] waiting for the device to connect back (up to %ds)...\n", label, dccm_timeout);
	set_state(s, DEVICE_SESSION_DCCM_WAIT);
	orchestrator_outcome_t outcome = {0};
	orchestrator_result_t result = session_orchestrator_resolve_connection(config->dccm_listener, connection,
		config->profile_dir, false /* no trigger for legacy */, dccm_timeout, &outcome);
	pthread_mutex_unlock(&g_bringup_lock);
	/* --- end of the serialized window --- */

	s->control = outcome.conn;
	if (outcome.conn) {
		/* CONNECTED, AUTHENTICATED or NEED_PASSWORD: we know who this is. */
		s->profile = &outcome.profile;
		set_state(s, DEVICE_SESSION_IDENTIFIED);

		/* Duplicate protection, before anyone is asked for a password. */
		if (!claim_device(s, &outcome.profile)) {
			failure = DEVICE_SESSION_DUPLICATE;
			goto fail_conn;
		}
	}

	if (result == ORCHESTRATOR_NEED_PASSWORD) {
		if (!config->obtain_password) {
			sr_warning("[%s] device '%s' requires a password — no interactive prompt in daemon mode yet, disconnecting",
				label, outcome.profile.name);
			goto fail_conn;
		}

		device_session_info_t info;
		device_profile_t scrubbed = outcome.profile;
		sr_secure_zero(scrubbed.cached_password, sizeof(scrubbed.cached_password));
		memset(&info, 0, sizeof(info));
		info.state = s->state;
		info.label = label;
		info.adapter_id = candidate->adapter_id;
		info.connection = connection;
		info.profile = &scrubbed;
		info.control = outcome.conn;

		char accepted[sizeof(outcome.profile.cached_password)];
		accepted[0] = '\0';
		if (config->obtain_password(config->hook_ctx, &info, accepted, sizeof(accepted))) {
			result = ORCHESTRATOR_AUTHENTICATED;
			if (accepted[0]) {
				/* Persist the now-known-good password (session_orchestrator
				 * already upserted everything else about this device). */
				snprintf(outcome.profile.cached_password, sizeof(outcome.profile.cached_password), "%s", accepted);
				device_registry_upsert(config->profile_dir, &outcome.profile);
			}
		}
		sr_secure_zero(accepted, sizeof(accepted));
	}

	if (result != ORCHESTRATOR_CONNECTED && result != ORCHESTRATOR_AUTHENTICATED) {
		fprintf(stderr, "[%s] did not reach a connected state (result=%d)\n", label, result);
		goto fail_conn;
	}

	print_profile(&outcome.profile);
	/* The accepted password lives on in the DCCM connection (needed below to
	 * open RAPI/FUSE) and in the registry; this copy has done its job. */
	sr_secure_zero(outcome.profile.cached_password, sizeof(outcome.profile.cached_password));
	printf("[%s] connected.\n", label);
	set_state(s, DEVICE_SESSION_AUTHENTICATED);

	/* --- Phase 2: optional network services for this (now authenticated)
	 * device. Independent of everything below. --- */
	session_network_up(s);

	/* --- M2: bring the port-990 RAPI session up automatically (see
	 * syncd/main.c's header comment). Real-hardware finding, 2026-09-25
	 * (Jornada 720): the device's RAPI listener has not so far proven
	 * reliably up the instant DCCM connects (one run got ECONNREFUSED where a
	 * later run against the same device succeeded), and the DCCM control
	 * connection has been observed going dead (EPIPE on its keepalive write)
	 * a few seconds after this block ran. Root cause not yet isolated — see
	 * --no-rapi-probe for the A/B test. Two mitigations applied either way:
	 * retry a plain connection refusal a few times rather than treating the
	 * first one as final, and don't hold the RAPI session open past this
	 * probe — nothing yet needs it alive for the device's whole lifetime, and
	 * doing so is the one new thing this block was introducing into the
	 * window where the control connection has been seen to die. */
	rapi_session_t *rapi = NULL;
	const char *dev_ip = connection->remote_ip;
	const char *dev_password = dccm_control_conn_cached_password(outcome.conn);
	uint8_t dev_pw_key = dccm_control_conn_pw_key(outcome.conn);
	if (!config->rapi_probe_enabled) {
		sr_info("[%s] RAPI auto-probe disabled (--no-rapi-probe)", label);
	} else {
		rapi_session_open_result_t rapi_result = RAPI_SESSION_CONNECT_FAILED;
		time_t wait_start = time(NULL);
		time_t deadline = wait_start + config->rapi_wait_seconds;
		for (int attempt = 1;; attempt++) {
			rapi_result = rapi_session_open(dev_ip, dev_password, dev_pw_key, &rapi);
			if (rapi_result == RAPI_SESSION_OK)
				break;
			if (rapi_result != RAPI_SESSION_CONNECT_FAILED)
				break; /* access-denied or a local I/O error — retrying won't help */
			if (time(NULL) >= deadline || should_stop(s))
				break;
			if (!connectivity_link_is_alive(s->link)) {
				sr_warning("[%s] pppd exited while waiting for RAPI; giving up on this connection", label);
				break;
			}
			sr_info("[%s] RAPI port %d not accepting connections yet (attempt %d, %ds of %ds), retrying...",
				label, RAPI_PORT, attempt, (int)(time(NULL) - wait_start), config->rapi_wait_seconds);
			/* This wait can now be long: keep the DCCM keepalive going so the
			 * device doesn't drop the control connection while we wait. */
			dccm_control_conn_maybe_ping(outcome.conn);
			sleep(1);
		}

		if (rapi_result != RAPI_SESSION_OK) {
			sr_warning("[%s] RAPI session (port %d) did not come up within %ds (result=%d) — it will be "
				"re-checked while the device stays connected, and the mount started once it answers",
				label, RAPI_PORT, config->rapi_wait_seconds, rapi_result);
			rapi = NULL;
		} else {
			rapi_version_info_t version;
			if (rapi_op_get_version_ex(rapi, &version, NULL)) {
				printf("[%s] RAPI available: CE %u.%u build %u (%s)\n",
					label, version.major_version, version.minor_version,
					version.build_number,
					outcome.profile.model_name[0] ? outcome.profile.model_name : "unknown model");
				rapi_version_info_free(&version);
			} else {
				sr_warning("[%s] RAPI session opened but the CeGetVersionEx probe failed", label);
			}
			rapi_session_close(rapi);
			rapi = NULL;
		}
	}

	/* --- M4/M5: FUSE mount, SUPERVISED rather than fire-and-forget.
	 *
	 * Concurrent RAPI sessions are confirmed fine on real hardware
	 * (2026-10-13: rapi-cedb ran repeatedly while a rapi-fuse mount held its
	 * own persistent session), so the old rule of never opening the mount
	 * while the probe session is open no longer matters here — the probe is
	 * closed above anyway.
	 *
	 * From a real-hardware failure: the device's port 990 refused every
	 * connection after a perfectly good DCCM handshake. The mount is only
	 * attempted when a RAPI session can actually be opened; the child is
	 * checked to have survived its start; if it later dies (or never got
	 * going) the tick below cleans up after it — including any stale mount —
	 * and tries again, throttled and bounded. The mountpoint is keyed by
	 * pseudo_guid rather than the device's display name so this doesn't need
	 * a second name sanitizer alongside device_registry.c's. */
	bool fuse_wanted = config->fuse_mount_enabled;
	fuse_mount_t *mount = NULL;
	int fuse_failures = 0;
	time_t fuse_next_try = 0, fuse_last_note = 0;
	int rapi_probe_interval = FUSE_RETRY_INTERVAL_SECONDS; /* backs off while 990 stays refused */
	if (!fuse_wanted)
		sr_info("[%s] FUSE mount disabled (--no-fuse-mount)", label);

	set_state(s, DEVICE_SESSION_READY);

	/* Keepalive tick until stopped, the link dies, or the device stops
	 * responding — see syncd/main.c's header comment on disconnect detection
	 * deliberately not using libudev. */
	while (!should_stop(s)) {
		if (!dccm_control_conn_maybe_ping(outcome.conn))
			sr_warning("[%s] keepalive ping failed to send", label);
		if (dccm_control_conn_ping_timed_out(outcome.conn)) {
			if (dccm_control_conn_peer_closed(outcome.conn))
				fprintf(stderr, "[%s] device closed the DCCM control connection\n", label);
			else
				fprintf(stderr, "[%s] device stopped answering keepalive pings (%d unanswered)\n",
					label, dccm_control_conn_unanswered_pings(outcome.conn));
			break;
		}
		if (!connectivity_link_is_alive(s->link)) {
			if (link_pid >= 0)
				fprintf(stderr, "[%s] pppd exited unexpectedly\n", label);
			else
				fprintf(stderr, "[%s] link went down unexpectedly\n", label);
			break;
		}
		network_manager_tick(config->network); /* cheap, rate-limited, NULL-safe */

		if (fuse_wanted) {
			time_t now = time(NULL);

			if (mount && !fuse_mount_is_alive(mount)) {
				sr_warning("[%s] rapi-fuse exited while the device was connected; cleaning up its mount",
					label);
				fuse_mount_stop(mount);
				mount = NULL;
				fuse_failures++;
				fuse_next_try = now + FUSE_RETRY_INTERVAL_SECONDS;
			}

			if (!mount && fuse_failures >= FUSE_MAX_DEATHS) {
				sr_error("[%s] rapi-fuse failed %d times; giving up on the mount for this connection "
					"(file access via the filesystem is unavailable until the device reconnects)",
					label, fuse_failures);
				fuse_wanted = false;
			} else if (!mount && now >= fuse_next_try) {
				if (config->rapi_probe_enabled && !rapi_is_ready(dev_ip, dev_password, dev_pw_key)) {
					/* Each probe is a connect+close the device's rapisrv has to service;
					 * don't keep poking a listener that isn't there. */
					fuse_next_try = now + rapi_probe_interval;
					if (rapi_probe_interval < 60)
						rapi_probe_interval = rapi_probe_interval * 2 > 60 ? 60 : rapi_probe_interval * 2;
					if (now - fuse_last_note >= 30) {
						unsigned sent = dccm_control_conn_pings_sent(outcome.conn);
						unsigned replies = dccm_control_conn_ping_replies(outcome.conn);
						sr_warning("[%s] device RAPI port %d is still refusing connections; the mount is "
							"waiting for it%s", label, RAPI_PORT,
							(sent > 0 && replies > 0)
								? " (control link is healthy — the device-side RAPI listener is down)"
								: "");
						fuse_last_note = now;
					}
				} else {
					rapi_probe_interval = FUSE_RETRY_INTERVAL_SECONDS;
					mount = start_fuse_mount(config, label, dev_ip, outcome.profile.pseudo_guid,
						dev_password, dev_pw_key);
					if (!mount) {
						fuse_failures++;
						fuse_next_try = now + FUSE_RETRY_INTERVAL_SECONDS;
					}
				}
			}
		}
		sleep(1);
	}

	printf("[%s] shutting down...\n", label);
	set_state(s, DEVICE_SESSION_CLOSING);
	if (mount)
		fuse_mount_stop(mount); /* before the link goes down, not after — see comment above */
	if (rapi)
		rapi_session_close(rapi);
	dccm_control_conn_free(outcome.conn);
	s->control = NULL;
	connectivity_manager_close(cm, s->link); /* network services, pppd, address lease, identity claim */
	s->link = NULL;
	set_state(s, DEVICE_SESSION_CLOSED);
	return DEVICE_SESSION_ENDED;

fail_conn:
	set_state(s, DEVICE_SESSION_CLOSING);
	if (outcome.conn)
		dccm_control_conn_free(outcome.conn);
	s->control = NULL;
	sr_secure_zero(outcome.profile.cached_password, sizeof(outcome.profile.cached_password));
fail_link:
	connectivity_manager_close(cm, s->link);
	s->link = NULL;
	set_state(s, DEVICE_SESSION_CLOSED);
	return failure;
}
