/* SPDX-License-Identifier: MIT */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include "connectivity_manager.h"
#include "provider_registry.h"
#include "../../support/log.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct connectivity_link {
	connectivity_manager_t *manager;
	const connectivity_provider_t *provider;
	syncd_connection_t connection;
	connectivity_link_state_t state;
	char key[128];
	char net_id[FIREWALL_ID_MAX]; /* the key as the network manager knows it (see link_net_id()) */
	bool has_lease;
	bool network_registered;
	bool claimed;
	char device_id[CONNECTIVITY_DEVICE_ID_MAX];
	char device_name[128];
	char alternative[96];
};

struct connectivity_manager {
	pthread_mutex_t lock;
	network_manager_t *network;
	connectivity_link_t *links[CONNECTIVITY_MANAGER_MAX_LINKS];
};

const char *connectivity_connect_result_name(connectivity_connect_result_t result)
{
	switch (result) {
	case CONNECTIVITY_CONNECT_OK:          return "ok";
	case CONNECTIVITY_CONNECT_NO_PROVIDER: return "no provider for this candidate";
	case CONNECTIVITY_CONNECT_BUSY:        return "adapter already has a live link";
	case CONNECTIVITY_CONNECT_OPEN_FAILED: return "provider could not start the link";
	case CONNECTIVITY_CONNECT_ERROR:       break;
	}
	return "error";
}

void connectivity_device_id(const char *device_name, const char *pseudo_guid, char *out, size_t out_size)
{
	if (!out || out_size == 0)
		return;
	snprintf(out, out_size, "%s|%s", pseudo_guid ? pseudo_guid : "", device_name ? device_name : "");
}

connectivity_manager_t *connectivity_manager_create(network_manager_t *network)
{
	connectivity_manager_t *m = calloc(1, sizeof(*m));
	if (!m)
		return NULL;
	pthread_mutex_init(&m->lock, NULL);
	m->network = network;
	return m;
}

void connectivity_manager_destroy(connectivity_manager_t *m)
{
	if (!m)
		return;
	pthread_mutex_lock(&m->lock);
	int left = 0;
	for (int i = 0; i < CONNECTIVITY_MANAGER_MAX_LINKS; i++)
		if (m->links[i])
			left++;
	pthread_mutex_unlock(&m->lock);
	if (left > 0) {
		/* Their owning threads still hold pointers into this manager; leaking
		 * it is the only safe thing left to do. Only reachable when the daemon
		 * exits while a session thread is wedged past the shutdown grace. */
		sr_warning("connectivity: manager destroyed with %d link(s) still open; leaving them to their sessions",
			left);
		return;
	}
	connectivity_registry_reset();
	pthread_mutex_destroy(&m->lock);
	free(m);
}

bool connectivity_manager_register_provider(connectivity_manager_t *m, const connectivity_provider_ops_t *ops,
	void *context)
{
	if (!m)
		return false;
	return connectivity_registry_register(ops, context);
}

const connectivity_provider_t *connectivity_manager_select(connectivity_manager_t *m,
	const connectivity_candidate_t *candidate)
{
	if (!m || !candidate)
		return NULL;

	if (candidate->provider && candidate->provider[0])
		return connectivity_registry_find(candidate->provider);

	if (candidate->transport != SYNCD_TRANSPORT_UNKNOWN)
		return connectivity_registry_find_by_transport(candidate->transport);

	/* No transport named. A device node is all we know: the first registered
	 * provider that drives a tty takes it. Registration order is the
	 * preference order (usb-serial first). */
	if (candidate->device_path && candidate->device_path[0]) {
		for (size_t i = 0; i < connectivity_registry_count(); i++) {
			const connectivity_provider_t *p = connectivity_registry_at(i);
			if (p->ops->capabilities & CONNECTIVITY_CAP_HAS_TTY)
				return p;
		}
	}
	return NULL;
}

static void candidate_key(const connectivity_candidate_t *c, char *out, size_t out_size)
{
	/* The device path first: it is what Phase 2 keyed address leases and
	 * firewall state on ("/dev/ttyUSB0" -> rules tagged syncd:ttyUSB0), and
	 * that must not change under an existing setup. */
	if (c->device_path && c->device_path[0])
		snprintf(out, out_size, "%s", c->device_path);
	else if (c->adapter_id && c->adapter_id[0])
		snprintf(out, out_size, "%s", c->adapter_id);
	else
		out[0] = '\0';
}

/* The network manager's link ids are shorter than a session key can be (a
 * udev DEVPATH used as the key of a tty-less link, for instance). A tty path
 * always fits and is passed through unchanged — "/dev/ttyUSB0", as in
 * Phase 2. A longer key keeps its tail, which is the distinctive end of a
 * device path. The same id is used for link_up and link_down. */
static void link_net_id(const char *key, char *out, size_t out_size)
{
	size_t len = strlen(key);
	snprintf(out, out_size, "%s", len < out_size ? key : key + (len - (out_size - 1)));
}

connectivity_connect_result_t connectivity_manager_open(connectivity_manager_t *m,
	const connectivity_candidate_t *candidate, connectivity_link_t **out_link)
{
	if (out_link)
		*out_link = NULL;
	if (!m || !candidate || !out_link)
		return CONNECTIVITY_CONNECT_ERROR;

	const connectivity_provider_t *provider = connectivity_manager_select(m, candidate);
	if (!provider) {
		sr_error("connectivity: no provider for candidate (transport=%s, device=%s)",
			syncd_transport_name(candidate->transport),
			candidate->device_path ? candidate->device_path : "-");
		return CONNECTIVITY_CONNECT_NO_PROVIDER;
	}

	connectivity_link_t *link = calloc(1, sizeof(*link));
	if (!link)
		return CONNECTIVITY_CONNECT_ERROR;
	link->manager = m;
	link->provider = provider;
	link->state = CONNECTIVITY_LINK_OPENING;
	candidate_key(candidate, link->key, sizeof(link->key));
	link_net_id(link->key, link->net_id, sizeof(link->net_id));
	if (link->key[0] == '\0') {
		sr_error("connectivity: candidate has neither a device path nor an adapter id");
		free(link);
		return CONNECTIVITY_CONNECT_ERROR;
	}

	/* Reserve the table slot (and with it the adapter) before anything slow. */
	pthread_mutex_lock(&m->lock);
	int free_index = -1;
	bool busy = false;
	for (int i = 0; i < CONNECTIVITY_MANAGER_MAX_LINKS; i++) {
		if (!m->links[i]) {
			if (free_index < 0)
				free_index = i;
		} else if (strcmp(m->links[i]->key, link->key) == 0) {
			busy = true;
		}
	}
	if (!busy && free_index >= 0)
		m->links[free_index] = link;
	pthread_mutex_unlock(&m->lock);

	if (busy) {
		sr_warning("connectivity: %s already has a live link; not opening a second one", link->key);
		free(link);
		return CONNECTIVITY_CONNECT_BUSY;
	}
	if (free_index < 0) {
		sr_error("connectivity: link table full (%d)", CONNECTIVITY_MANAGER_MAX_LINKS);
		free(link);
		return CONNECTIVITY_CONNECT_ERROR;
	}

	connectivity_target_t target;
	memset(&target, 0, sizeof(target));
	target.adapter_id = candidate->adapter_id;
	target.device_path = candidate->device_path;
	target.link_name = candidate->link_name ? candidate->link_name : CONNECTIVITY_DEFAULT_LINK_NAME;

	/* Address pair: leased from the allocator, keyed by this link. The
	 * provider's hint only picks the slot in the legacy profile, so ttyUSB0
	 * keeps the hardware-proven .1/.129 pair. */
	address_lease_t lease;
	if (m->network) {
		int hint = provider->ops->address_slot_hint
			? provider->ops->address_slot_hint(provider->context, &target) : -1;
		address_alloc_result_t r = address_allocator_acquire(network_manager_allocator(m->network),
			link->key, hint, &lease);
		if (r == ADDRESS_ALLOC_OK) {
			link->has_lease = true;
			target.local_ip = lease.local_ip;
			target.remote_ip = lease.remote_ip;
		} else {
			sr_warning("[%s] address allocator could not provide a pair (result=%d); "
				"falling back to the provider's own addresses", link->key, (int)r);
		}
	}

	/* Opened into a private descriptor and published under the lock, so a
	 * concurrent snapshot never reads a half-written one. */
	syncd_connection_t opened;
	memset(&opened, 0, sizeof(opened));
	connectivity_open_result_t open_result = provider->ops->open(provider->context, &target, &opened);
	if (open_result == CONNECTIVITY_OPEN_OK) {
		pthread_mutex_lock(&m->lock);
		link->connection = opened;
		pthread_mutex_unlock(&m->lock);
	}
	if (open_result != CONNECTIVITY_OPEN_OK) {
		sr_error("[%s] provider '%s' failed to open the link (result=%d)", link->key, provider->ops->name,
			(int)open_result);
		if (link->has_lease)
			address_allocator_release(network_manager_allocator(m->network), link->key);
		pthread_mutex_lock(&m->lock);
		m->links[free_index] = NULL;
		pthread_mutex_unlock(&m->lock);
		free(link);
		return CONNECTIVITY_CONNECT_OPEN_FAILED;
	}

	*out_link = link;
	return CONNECTIVITY_CONNECT_OK;
}

bool connectivity_manager_wait_ready(connectivity_manager_t *m, connectivity_link_t *link, int timeout_seconds)
{
	if (!m || !link)
		return false;
	const connectivity_provider_ops_t *ops = link->provider->ops;
	if (ops->wait_ready) {
		/* The provider writes interface_name/has_ip into a private copy so a
		 * concurrent snapshot never reads a half-written descriptor. */
		syncd_connection_t working = link->connection;
		bool ready = ops->wait_ready(link->provider->context, &working, timeout_seconds);
		pthread_mutex_lock(&m->lock);
		link->connection = working;
		if (ready)
			link->state = CONNECTIVITY_LINK_READY;
		pthread_mutex_unlock(&m->lock);
		return ready;
	}
	pthread_mutex_lock(&m->lock);
	link->connection.has_ip = link->connection.remote_ip[0] != '\0';
	link->state = CONNECTIVITY_LINK_READY;
	pthread_mutex_unlock(&m->lock);
	return true;
}

int connectivity_manager_network_up(connectivity_manager_t *m, connectivity_link_t *link,
	network_link_status_t *status)
{
	if (status)
		memset(status, 0, sizeof(*status));
	if (!m || !link || !m->network)
		return -2;
	if (link->connection.interface_name[0] == '\0') {
		sr_warning("[%s] could not find the interface carrying %s; network services not started",
			link->key, link->connection.local_ip);
		return -2;
	}

	network_link_t nl;
	memset(&nl, 0, sizeof(nl));
	if (strlen(link->connection.local_ip) >= sizeof(nl.local_ip) ||
	    strlen(link->connection.remote_ip) >= sizeof(nl.peer_ip)) {
		sr_warning("[%s] link addresses are not IPv4; network services not started", link->key);
		return -2;
	}
	memcpy(nl.id, link->net_id, sizeof(nl.id)); /* sanitised by the manager (-> "ttyUSB0") */
	snprintf(nl.ifname, sizeof(nl.ifname), "%s", link->connection.interface_name);
	memcpy(nl.local_ip, link->connection.local_ip, strlen(link->connection.local_ip) + 1);
	memcpy(nl.peer_ip, link->connection.remote_ip, strlen(link->connection.remote_ip) + 1);

	network_link_status_t local_status;
	int rc = network_manager_link_up(m->network, &nl, status ? status : &local_status);
	if (rc >= 0) {
		pthread_mutex_lock(&m->lock);
		link->network_registered = true;
		pthread_mutex_unlock(&m->lock);
	}
	return rc;
}

static void fill_info(const connectivity_link_t *link, connectivity_link_info_t *info)
{
	memset(info, 0, sizeof(*info));
	snprintf(info->key, sizeof(info->key), "%s", link->key);
	info->connection = link->connection;
	info->connection.provider_context = NULL;
	info->state = link->state;
	info->network_registered = link->network_registered;
	snprintf(info->device_id, sizeof(info->device_id), "%s", link->device_id);
	snprintf(info->device_name, sizeof(info->device_name), "%s", link->device_name);
	snprintf(info->alternative, sizeof(info->alternative), "%s", link->alternative);
}

/* Caller holds the lock. Returns the link (other than `self`) holding `device_id`. */
static connectivity_link_t *find_holder(connectivity_manager_t *m, const connectivity_link_t *self,
	const char *device_id)
{
	for (int i = 0; i < CONNECTIVITY_MANAGER_MAX_LINKS; i++) {
		connectivity_link_t *other = m->links[i];
		if (other && other != self && other->claimed && strcmp(other->device_id, device_id) == 0)
			return other;
	}
	return NULL;
}

/* Caller holds the lock. A CLOSING link's provider state may already be
 * gone, so it is never asked; anything else is asked directly. */
static bool holder_is_healthy(connectivity_link_t *holder)
{
	if (holder->state == CONNECTIVITY_LINK_CLOSING)
		return false;
	const connectivity_provider_ops_t *ops = holder->provider->ops;
	return ops->is_alive ? ops->is_alive(holder->provider->context, &holder->connection) : true;
}

static void set_claim(connectivity_link_t *link, const char *device_id, const char *device_name)
{
	link->claimed = true;
	snprintf(link->device_id, sizeof(link->device_id), "%s", device_id);
	snprintf(link->device_name, sizeof(link->device_name), "%s", device_name ? device_name : "");
}

connectivity_claim_result_t connectivity_manager_claim_device(connectivity_manager_t *m,
	connectivity_link_t *link, const char *device_id, const char *device_name,
	connectivity_link_info_t *holder_out)
{
	if (!m || !link || !device_id || !device_id[0])
		return CONNECTIVITY_CLAIM_ERROR;

	connectivity_claim_result_t result = CONNECTIVITY_CLAIM_OK;
	pthread_mutex_lock(&m->lock);
	connectivity_link_t *holder = find_holder(m, link, device_id);
	if (!holder) {
		set_claim(link, device_id, device_name);
	} else {
		if (holder_out)
			fill_info(holder, holder_out);
		if (holder_is_healthy(holder)) {
			/* Keep the existing connection; remember what else the device
			 * was seen on. */
			syncd_connection_describe(&link->connection, holder->alternative, sizeof(holder->alternative));
			result = CONNECTIVITY_CLAIM_DUPLICATE;
		} else {
			result = CONNECTIVITY_CLAIM_HOLDER_CLOSING;
		}
	}
	pthread_mutex_unlock(&m->lock);
	return result;
}

bool connectivity_manager_claim_takeover(connectivity_manager_t *m, connectivity_link_t *link,
	const char *device_id, const char *device_name)
{
	if (!m || !link || !device_id || !device_id[0])
		return false;

	bool taken = true;
	pthread_mutex_lock(&m->lock);
	connectivity_link_t *holder = find_holder(m, link, device_id);
	if (holder && holder_is_healthy(holder)) {
		taken = false;
	} else {
		if (holder) {
			sr_warning("connectivity: '%s' taken over by %s from %s, which had not finished closing",
				device_name ? device_name : device_id, link->key, holder->key);
			holder->claimed = false;
		}
		set_claim(link, device_id, device_name);
	}
	pthread_mutex_unlock(&m->lock);
	return taken;
}

void connectivity_manager_close(connectivity_manager_t *m, connectivity_link_t *link)
{
	if (!m || !link)
		return;

	/* From here on no other thread asks this link's provider anything. */
	pthread_mutex_lock(&m->lock);
	link->state = CONNECTIVITY_LINK_CLOSING;
	pthread_mutex_unlock(&m->lock);

	/* Network services first, while the interface still exists. Safe (and
	 * done unconditionally, as before Phase 3) when nothing was registered. */
	if (m->network)
		network_manager_link_down(m->network, link->net_id);

	link->provider->ops->close(link->provider->context, &link->connection);

	if (m->network)
		address_allocator_release(network_manager_allocator(m->network), link->key);

	pthread_mutex_lock(&m->lock);
	for (int i = 0; i < CONNECTIVITY_MANAGER_MAX_LINKS; i++)
		if (m->links[i] == link)
			m->links[i] = NULL;
	pthread_mutex_unlock(&m->lock);
	free(link);
}

const syncd_connection_t *connectivity_link_connection(const connectivity_link_t *link)
{
	return &link->connection;
}

const char *connectivity_link_key(const connectivity_link_t *link)
{
	return link->key;
}

bool connectivity_link_is_alive(connectivity_link_t *link)
{
	if (!link)
		return false;
	const connectivity_provider_ops_t *ops = link->provider->ops;
	if (!ops->is_alive)
		return true;
	/* Under the lock: a claim on another thread may be asking the same
	 * provider about this link at the same moment. */
	pthread_mutex_lock(&link->manager->lock);
	bool alive = ops->is_alive(link->provider->context, &link->connection);
	pthread_mutex_unlock(&link->manager->lock);
	return alive;
}

long connectivity_link_process_id(const connectivity_link_t *link)
{
	if (!link || !link->provider->ops->process_id)
		return -1;
	return link->provider->ops->process_id(link->provider->context, &link->connection);
}

size_t connectivity_manager_snapshot(connectivity_manager_t *m, connectivity_link_info_t *out, size_t max)
{
	if (!m)
		return 0;
	size_t count = 0;
	pthread_mutex_lock(&m->lock);
	for (int i = 0; i < CONNECTIVITY_MANAGER_MAX_LINKS; i++) {
		if (!m->links[i])
			continue;
		if (out && count < max)
			fill_info(m->links[i], &out[count]);
		count++;
	}
	pthread_mutex_unlock(&m->lock);
	return count;
}
