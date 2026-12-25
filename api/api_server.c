/* SPDX-License-Identifier: MIT */
/* api_server.c -- see api_server.h. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE /* struct ucred, getgrouplist */
#endif
#include "api_server.h"

#include "../support/log.h"

#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <poll.h>
#include <pthread.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

typedef struct client {
	api_conn_t conn; /* first member: the core hands this pointer back to push() */
	syncd_api_server_t *server;
	int fd;
	int wake[2]; /* self-pipe: an event was queued */
	pthread_mutex_t lock;
	char *queue[SYNCD_API_EVENT_QUEUE];
	int queued;
	bool overflowed;
} client_t;

struct syncd_api_server {
	syncd_api_t *api;
	syncd_api_config_t config;
	int listen_fd;
	int stop_pipe[2];
	pthread_t thread;
	pthread_mutex_t lock;
	pthread_cond_t idle;
	client_t *clients[SYNCD_API_MAX_CLIENTS];
	int client_count;
	bool stopping;
};

static bool user_in_group(uid_t uid, gid_t primary, const char *group_name)
{
	if (!group_name || !*group_name)
		return false;
	struct group grp, *found = NULL;
	char gbuf[4096];
	if (getgrnam_r(group_name, &grp, gbuf, sizeof(gbuf), &found) != 0 || !found)
		return false;
	if (found->gr_gid == primary)
		return true;
	struct passwd pw, *pwd = NULL;
	char pbuf[4096];
	if (getpwuid_r(uid, &pw, pbuf, sizeof(pbuf), &pwd) != 0 || !pwd)
		return false;
	gid_t groups[256];
	int n = 256;
	if (getgrouplist(pwd->pw_name, primary, groups, &n) < 0)
		n = 256; /* more than 256 groups: check the ones that fit */
	for (int i = 0; i < n; i++)
		if (groups[i] == found->gr_gid)
			return true;
	return false;
}

api_role_t syncd_api_role_for(const syncd_api_config_t *config, uid_t uid, gid_t gid)
{
	if (config->test_force_role >= 0)
		return (api_role_t)config->test_force_role;
	if (uid == 0 || uid == geteuid())
		return API_ROLE_ADMIN;
	if (user_in_group(uid, gid, config->admin_group))
		return API_ROLE_ADMIN;
	if (user_in_group(uid, gid, config->socket_group))
		return API_ROLE_USER;
	if (user_in_group(uid, gid, config->read_group))
		return API_ROLE_READER;
	return API_ROLE_NONE;
}

/* Called by the core with its lock held: queue and wake, never block. */
static void client_push(api_conn_t *conn, const char *line)
{
	client_t *cl = (client_t *)conn;
	pthread_mutex_lock(&cl->lock);
	if (cl->queued == SYNCD_API_EVENT_QUEUE) {
		cl->overflowed = true;
	} else {
		char *copy = strdup(line);
		if (copy)
			cl->queue[cl->queued++] = copy;
		else
			cl->overflowed = true;
	}
	pthread_mutex_unlock(&cl->lock);
	char byte = 1;
	if (write(cl->wake[1], &byte, 1) < 0) {
		/* pipe full: a wake-up is already pending */
	}
}

static bool send_line(int fd, const char *text)
{
	size_t len = strlen(text);
	struct iovec iov[2] = {{(void *)text, len}, {(void *)"\n", 1}};
	size_t total = len + 1, sent = 0;
	while (sent < total) {
		struct msghdr msg = {0};
		struct iovec part[2];
		int parts = 0;
		size_t skip = sent;
		for (int i = 0; i < 2; i++) {
			if (skip >= iov[i].iov_len) {
				skip -= iov[i].iov_len;
				continue;
			}
			part[parts].iov_base = (char *)iov[i].iov_base + skip;
			part[parts].iov_len = iov[i].iov_len - skip;
			parts++;
			skip = 0;
		}
		msg.msg_iov = part;
		msg.msg_iovlen = (size_t)parts;
		ssize_t n = sendmsg(fd, &msg, MSG_NOSIGNAL);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			return false; /* includes the send timeout: the caller is not reading */
		}
		sent += (size_t)n;
	}
	return true;
}

/* Sends everything queued for this caller. false = the connection is dead. */
static bool client_flush_events(client_t *cl)
{
	char drain[64];
	while (read(cl->wake[0], drain, sizeof(drain)) > 0)
		;
	for (;;) {
		char *lines[SYNCD_API_EVENT_QUEUE];
		pthread_mutex_lock(&cl->lock);
		int n = cl->queued;
		memcpy(lines, cl->queue, (size_t)n * sizeof(lines[0]));
		cl->queued = 0;
		bool overflowed = cl->overflowed;
		cl->overflowed = false;
		pthread_mutex_unlock(&cl->lock);
		if (n == 0 && !overflowed)
			return true;
		bool ok = true;
		for (int i = 0; i < n; i++) {
			if (ok)
				ok = send_line(cl->fd, lines[i]);
			free(lines[i]);
		}
		if (ok && overflowed)
			ok = send_line(cl->fd, "{\"jsonrpc\":\"2.0\",\"method\":\"event\",\"params\":{\"seq\":0,\"topic\":\"events.overflow\","
								   "\"data\":{\"reason\":\"events were dropped; resynchronise with store.changes\"}}}");
		if (!ok)
			return false;
	}
}

static void *client_thread(void *arg)
{
	client_t *cl = arg;
	syncd_api_server_t *server = cl->server;
	char *buf = malloc(SYNCD_API_MAX_MESSAGE + 1);
	size_t have = 0;
	bool alive = buf != NULL;

	while (alive) {
		struct pollfd fds[2] = {{.fd = cl->fd, .events = POLLIN}, {.fd = cl->wake[0], .events = POLLIN}};
		if (poll(fds, 2, -1) < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (fds[1].revents && !client_flush_events(cl))
			break;
		if (!(fds[0].revents & (POLLIN | POLLHUP | POLLERR)))
			continue;
		ssize_t n = recv(cl->fd, buf + have, SYNCD_API_MAX_MESSAGE - have, 0);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			break;
		have += (size_t)n;
		/* every complete line is one request */
		size_t start = 0;
		for (;;) {
			char *nl = memchr(buf + start, '\n', have - start);
			if (!nl)
				break;
			size_t len = (size_t)(nl - (buf + start));
			if (len > 0 && buf[start + len - 1] == '\r')
				len--;
			if (len > 0) {
				char *response = syncd_api_handle(server->api, &cl->conn, buf + start, len);
				if (response) {
					alive = send_line(cl->fd, response);
					free(response);
				}
			}
			start = (size_t)(nl - buf) + 1;
			if (!alive)
				break;
		}
		memmove(buf, buf + start, have - start);
		have -= start;
		if (alive && have == SYNCD_API_MAX_MESSAGE) {
			/* a line longer than the limit: say so once and hang up */
			send_line(cl->fd, "{\"jsonrpc\":\"2.0\",\"id\":null,\"error\":{\"code\":-32600,\"message\":\"message too large\","
							  "\"data\":{\"code\":\"invalid_request\"}}}");
			break;
		}
	}

	syncd_api_conn_detach(server->api, &cl->conn);
	free(buf);
	close(cl->fd);
	close(cl->wake[0]);
	close(cl->wake[1]);
	pthread_mutex_lock(&cl->lock);
	for (int i = 0; i < cl->queued; i++)
		free(cl->queue[i]);
	pthread_mutex_unlock(&cl->lock);
	pthread_mutex_destroy(&cl->lock);

	pthread_mutex_lock(&server->lock);
	for (int i = 0; i < SYNCD_API_MAX_CLIENTS; i++)
		if (server->clients[i] == cl)
			server->clients[i] = NULL;
	server->client_count--;
	pthread_cond_broadcast(&server->idle);
	pthread_mutex_unlock(&server->lock);
	free(cl);
	return NULL;
}

static void accept_client(syncd_api_server_t *server)
{
	int fd = accept4(server->listen_fd, NULL, NULL, SOCK_CLOEXEC);
	if (fd < 0)
		return;
	struct ucred cred;
	socklen_t len = sizeof(cred);
	if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) != 0) {
		close(fd);
		return;
	}
	/* a caller that stops reading must not be able to stall a daemon thread for long */
	struct timeval tv = {.tv_sec = 5};
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

	client_t *cl = calloc(1, sizeof(*cl));
	if (!cl || pipe2(cl->wake, O_CLOEXEC | O_NONBLOCK) != 0) {
		free(cl);
		close(fd);
		return;
	}
	cl->server = server;
	cl->fd = fd;
	cl->conn.uid = cred.uid;
	cl->conn.gid = cred.gid;
	cl->conn.pid = cred.pid;
	cl->conn.role = syncd_api_role_for(&server->config, cred.uid, cred.gid);
	cl->conn.push = client_push;
	pthread_mutex_init(&cl->lock, NULL);

	pthread_mutex_lock(&server->lock);
	int slot = -1;
	for (int i = 0; i < SYNCD_API_MAX_CLIENTS && !server->stopping; i++)
		if (!server->clients[i]) {
			slot = i;
			break;
		}
	if (slot >= 0) {
		server->clients[slot] = cl;
		server->client_count++;
	}
	pthread_mutex_unlock(&server->lock);

	pthread_t thread;
	pthread_attr_t attr;
	pthread_attr_init(&attr);
	pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
	if (slot >= 0)
		syncd_api_conn_attach(server->api, &cl->conn);
	if (slot < 0 || pthread_create(&thread, &attr, client_thread, cl) != 0) {
		if (slot >= 0) {
			syncd_api_conn_detach(server->api, &cl->conn);
			pthread_mutex_lock(&server->lock);
			server->clients[slot] = NULL;
			server->client_count--;
			pthread_mutex_unlock(&server->lock);
		} else {
			send_line(fd, "{\"jsonrpc\":\"2.0\",\"id\":null,\"error\":{\"code\":-32000,\"message\":\"too many clients\","
						  "\"data\":{\"code\":\"busy\"}}}");
		}
		close(fd);
		close(cl->wake[0]);
		close(cl->wake[1]);
		pthread_mutex_destroy(&cl->lock);
		free(cl);
	}
	pthread_attr_destroy(&attr);
}

static void *server_thread(void *arg)
{
	syncd_api_server_t *server = arg;
	for (;;) {
		struct pollfd fds[2] = {{.fd = server->listen_fd, .events = POLLIN}, {.fd = server->stop_pipe[0], .events = POLLIN}};
		if (poll(fds, 2, -1) < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (fds[1].revents)
			break;
		if (fds[0].revents & POLLIN)
			accept_client(server);
	}
	return NULL;
}

syncd_api_server_t *syncd_api_server_start(syncd_api_t *api, const syncd_api_config_t *config, char *err,
	size_t err_size)
{
	struct sockaddr_un addr = {.sun_family = AF_UNIX};
	if (strlen(config->socket_path) >= sizeof(addr.sun_path)) {
		snprintf(err, err_size, "socket path too long: %s", config->socket_path);
		return NULL;
	}
	memcpy(addr.sun_path, config->socket_path, strlen(config->socket_path) + 1);

	/* never take the socket away from a daemon that is alive */
	int probe = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (probe >= 0) {
		bool in_use = connect(probe, (struct sockaddr *)&addr, sizeof(addr)) == 0;
		close(probe);
		if (in_use) {
			snprintf(err, err_size, "another syncd is already serving %s", config->socket_path);
			return NULL;
		}
	}

	syncd_api_server_t *server = calloc(1, sizeof(*server));
	if (!server) {
		snprintf(err, err_size, "out of memory");
		return NULL;
	}
	server->api = api;
	server->config = *config;
	server->listen_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (server->listen_fd < 0 || pipe2(server->stop_pipe, O_CLOEXEC) != 0) {
		snprintf(err, err_size, "socket: %s", strerror(errno));
		if (server->listen_fd >= 0)
			close(server->listen_fd);
		free(server);
		return NULL;
	}
	unlink(config->socket_path);
	/* created 0600 by the umask, widened only after the group is in place */
	mode_t old = umask(0177);
	int rc = bind(server->listen_fd, (struct sockaddr *)&addr, sizeof(addr));
	umask(old);
	if (rc != 0 || listen(server->listen_fd, 16) != 0) {
		snprintf(err, err_size, "cannot listen on %s: %s", config->socket_path, strerror(errno));
		close(server->listen_fd);
		close(server->stop_pipe[0]);
		close(server->stop_pipe[1]);
		free(server);
		return NULL;
	}

	mode_t mode = 0600;
	if (config->socket_group[0] && (config->socket_mode & 0070)) {
		struct group grp, *found = NULL;
		char gbuf[4096];
		if (getgrnam_r(config->socket_group, &grp, gbuf, sizeof(gbuf), &found) == 0 && found) {
			if (chown(config->socket_path, (uid_t)-1, found->gr_gid) == 0)
				mode = (mode_t)config->socket_mode;
			else
				sr_warning("api: cannot give %s to group '%s' (%s); it stays owner-only", config->socket_path,
					config->socket_group, strerror(errno));
		} else {
			sr_warning("api: group '%s' does not exist; %s stays owner-only. Create it with: groupadd %s",
				config->socket_group, config->socket_path, config->socket_group);
		}
	} else {
		mode = (mode_t)(config->socket_mode & 0700);
	}
	chmod(config->socket_path, mode);

	pthread_mutex_init(&server->lock, NULL);
	pthread_cond_init(&server->idle, NULL);
	if (pthread_create(&server->thread, NULL, server_thread, server) != 0) {
		snprintf(err, err_size, "cannot start the API thread");
		close(server->listen_fd);
		close(server->stop_pipe[0]);
		close(server->stop_pipe[1]);
		unlink(config->socket_path);
		free(server);
		return NULL;
	}
	sr_info("api: serving JSON-RPC on %s (mode %04o)", config->socket_path, (unsigned)mode);
	return server;
}

void syncd_api_server_stop(syncd_api_server_t *server)
{
	if (!server)
		return;
	char byte = 1;
	if (write(server->stop_pipe[1], &byte, 1) < 0) {
		/* the thread is gone already */
	}
	pthread_join(server->thread, NULL);

	pthread_mutex_lock(&server->lock);
	server->stopping = true;
	for (int i = 0; i < SYNCD_API_MAX_CLIENTS; i++)
		if (server->clients[i])
			shutdown(server->clients[i]->fd, SHUT_RDWR);
	while (server->client_count > 0)
		pthread_cond_wait(&server->idle, &server->lock);
	pthread_mutex_unlock(&server->lock);

	close(server->listen_fd);
	close(server->stop_pipe[0]);
	close(server->stop_pipe[1]);
	unlink(server->config.socket_path);
	pthread_mutex_destroy(&server->lock);
	pthread_cond_destroy(&server->idle);
	free(server);
}
