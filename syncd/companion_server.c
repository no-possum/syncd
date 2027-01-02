/* SPDX-License-Identifier: MIT */
/*
 * companion_server.c -- see companion_server.h and docs/SYNCD_COMPANION.md.
 *
 * The device can ask for exactly three things: a sync run, its own settings,
 * and a change to one of those settings. Every request the API sees is built
 * here; nothing the device sends is forwarded.
 */
#define _GNU_SOURCE
#include "companion_server.h"

#include "../api/sjson.h"
#include "../identity/device_registry.h"
#include "../support/log.h"
#include "../sync/sync_prefs.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#define SLOTS 8
#define QUEUE 32
#define DEFAULT_PORT 8765

typedef struct {
	/* set by the session hook, under g_lock */
	bool wanted;
	bool quit; /* ask the device program to exit */
	unsigned generation;
	char session[128], device[128], host[64], peer[64];
	/* owned by the server thread */
	unsigned open_generation;
	int listener, client;
	bool ready;
	char in[256];
	size_t used;
	/* what the icon shows; kept while no client is connected */
	const char *state;
	char text[120];
} slot_t;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_queue_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_t g_thread;
static bool g_running, g_stopping;
static int g_wake[2] = {-1, -1};
static int g_port;
static char g_profile_dir[512];
static syncd_api_t *g_api;
static api_conn_t g_conn;
static slot_t g_slots[SLOTS];
static char *g_events[QUEUE];
static int g_event_count;

static void wake(void)
{
	if (write(g_wake[1], "w", 1) < 0) { /* full pipe: already awake */ }
}

/* Called with the core's lock held: only queue. */
static void push_event(api_conn_t *conn, const char *line)
{
	(void)conn;
	pthread_mutex_lock(&g_queue_lock);
	if (g_event_count < QUEUE && (g_events[g_event_count] = strdup(line)))
		g_event_count++;
	pthread_mutex_unlock(&g_queue_lock);
	wake();
}

static void drop_client(slot_t *s)
{
	if (s->client >= 0)
		close(s->client);
	s->client = -1;
	s->ready = false;
	s->used = 0;
}

static void say(slot_t *s, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void say(slot_t *s, const char *fmt, ...)
{
	char line[256];
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(line, sizeof(line) - 1, fmt, ap);
	va_end(ap);
	if (s->client < 0 || n < 0)
		return;
	if (n > (int)sizeof(line) - 2)
		n = sizeof(line) - 2;
	for (int i = 0; i < n; i++)
		if (line[i] == '\n' || line[i] == '\r')
			line[i] = ' ';
	line[n++] = '\n';
	if (send(s->client, line, (size_t)n, MSG_NOSIGNAL | MSG_DONTWAIT) != n)
		drop_client(s);
}

static void show(slot_t *s, const char *state, const char *text)
{
	s->state = state;
	snprintf(s->text, sizeof(s->text), "%s", text);
	if (s->ready)
		say(s, "state %s", s->state);
	if (s->ready)
		say(s, "text %s", s->text);
}

/* One request to the core, as the companion. Returns the parsed reply. */
static sjson_value_t *call(const char *method, const char *params)
{
	char request[768];
	int n = snprintf(request, sizeof(request), "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"%s\",\"params\":%s}",
		method, params);
	if (n < 0 || n >= (int)sizeof(request))
		return NULL;
	char *reply = syncd_api_handle(g_api, &g_conn, request, (size_t)n);
	char err[64];
	sjson_value_t *v = reply ? sjson_parse(reply, strlen(reply), err, sizeof(err)) : NULL;
	free(reply);
	return v;
}

static const char *error_text(const sjson_value_t *reply)
{
	const sjson_value_t *e = sjson_get(reply, "error");
	if (!reply)
		return "no answer from syncd";
	return e ? sjson_get_string(e, "message", "request failed") : NULL;
}

/* {"device":NAME [, extra_key: value]} with the name properly escaped */
static void device_params(sjson_out_t *o, const slot_t *s, const char *stream, const char *value)
{
	sjson_out_init(o);
	sjson_object_begin(o);
	sjson_kv_string(o, "device", s->device);
	if (stream && !strcmp(stream, "automatic")) {
		sjson_kv_string(o, "automatic", value);
	} else if (stream) {
		sjson_key(o, "streams");
		sjson_object_begin(o);
		sjson_kv_string(o, stream, value);
		sjson_object_end(o);
	}
	sjson_object_end(o);
}

/* Reads (stream NULL) or changes a preference, then tells the device what is
 * in effect, which may differ from what it asked for. */
static void settings(slot_t *s, const char *stream, const char *value)
{
	sjson_out_t o;
	device_params(&o, s, stream, value);
	sjson_value_t *reply = call(stream ? "sync.prefs.set" : "sync.prefs.get", sjson_out_text(&o));
	sjson_out_free(&o);
	const sjson_value_t *dev = sjson_get(sjson_get(reply, "result"), "device");
	if (!dev) {
		const char *why = error_text(reply);
		say(s, "text %s", why ? why : "settings unavailable");
	} else {
		say(s, "setting automatic %d Sync on dock", sjson_get_bool(dev, "automatic_effective", false));
		const sjson_value_t *streams = sjson_get(dev, "streams");
		for (const sjson_value_t *m = streams ? streams->first_child : NULL; m; m = m->next)
			say(s, "setting %s %d %c%s", m->key, sjson_get_bool(m, "effective", false),
				m->key[0] >= 'a' && m->key[0] <= 'z' ? m->key[0] - 32 : m->key[0], m->key + 1);
	}
	sjson_free(reply);
}

static void sync_now(slot_t *s)
{
	sjson_out_t o;
	device_params(&o, s, NULL, NULL);
	sjson_value_t *reply = call("sync.run", sjson_out_text(&o));
	sjson_out_free(&o);
	const char *why = error_text(reply);
	if (why)
		show(s, "alert", why);
	sjson_free(reply);
}

/* The partnership's token; created on first use, readable by root only. */
static bool load_token(const char *device, char *out, size_t size)
{
	char path[640];
	device_registry_sidecar_path(g_profile_dir, device, ".companion", path, sizeof(path));
	FILE *f = fopen(path, "r");
	if (f) {
		bool ok = fgets(out, (int)size, f) != NULL;
		fclose(f);
		if (ok)
			out[strcspn(out, "\r\n")] = '\0';
		return ok && strlen(out) >= 8;
	}
	unsigned char raw[16];
	FILE *r = errno == ENOENT ? fopen("/dev/urandom", "r") : NULL;
	bool ok = r && fread(raw, 1, sizeof(raw), r) == sizeof(raw) && size > 2 * sizeof(raw);
	if (r)
		fclose(r);
	if (!ok)
		return false;
	for (size_t i = 0; i < sizeof(raw); i++)
		snprintf(out + 2 * i, 3, "%02x", raw[i]);
	int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
	if (fd < 0)
		return false;
	ok = dprintf(fd, "%s\n", out) > 0;
	close(fd);
	if (ok)
		sr_info("companion: new token for '%s' in %s", device, path);
	return ok;
}

static void device_line(slot_t *s, char *line)
{
	if (!s->ready) {
		char token[72];
		if (!strncmp(line, "hello 1 ", 8) && load_token(s->device, token, sizeof(token)) &&
		    !strcmp(line + 8, token)) {
			s->ready = true;
			say(s, "welcome 1");
			if (s->ready)
				say(s, "state %s", s->state);
			if (s->ready)
				say(s, "text %s", s->text);
			if (s->ready)
				settings(s, NULL, NULL);
		} else {
			sr_warning("companion: refused a connection for '%s' (token or protocol version)", s->device);
			say(s, "refused token");
			drop_client(s);
		}
		return;
	}
	char key[24];
	int on;
	sync_stream_t stream;
	int version;
	if (!strcmp(line, "ping"))
		say(s, "pong");
	else if (sscanf(line, "version %d", &version) == 1)
		sr_info("companion: '%s' runs program version %d", s->device, version);
	else if (!strcmp(line, "sync.request"))
		sync_now(s);
	else if (!strcmp(line, "settings.get"))
		settings(s, NULL, NULL);
	else if (sscanf(line, "set %23s %d", key, &on) == 2 &&
		 (!strcmp(key, "automatic") || sync_stream_parse(key, &stream)))
		settings(s, key, on ? "on" : "off");
}

static void read_client(slot_t *s)
{
	char buf[128];
	ssize_t n = recv(s->client, buf, sizeof(buf), MSG_DONTWAIT);
	if (n <= 0) {
		if (n == 0 || (errno != EAGAIN && errno != EINTR))
			drop_client(s);
		return;
	}
	for (ssize_t i = 0; i < n && s->client >= 0; i++) {
		if (buf[i] == '\n') {
			s->in[s->used] = '\0';
			s->used = 0;
			device_line(s, s->in);
		} else if (s->used < sizeof(s->in) - 1) {
			s->in[s->used++] = buf[i];
		} else {
			drop_client(s);
		}
	}
}

static void handle_event(const char *line)
{
	char err[64];
	sjson_value_t *v = sjson_parse(line, strlen(line), err, sizeof(err));
	const sjson_value_t *p = sjson_get(v, "params");
	const char *topic = sjson_get_string(p, "topic", "");
	const char *device = sjson_get_string(p, "device", "");
	const sjson_value_t *data = sjson_get(p, "data");
	for (int i = 0; i < SLOTS; i++) {
		slot_t *s = &g_slots[i];
		if (s->listener < 0 || strcasecmp(s->device, device))
			continue;
		if (!strcmp(topic, "sync.started")) {
			show(s, "sync", "Syncing...");
		} else if (!strcmp(topic, "sync.progress")) {
			const char *phase = sjson_get_string(data, "phase", "");
			char text[120];
			snprintf(text, sizeof(text), "Syncing: %s %s", phase, sjson_get_string(data, "datastore", ""));
			if (strcmp(phase, "done"))
				show(s, "sync", text);
			else
				show(s, "idle", "Connected");
		} else if (!strcmp(topic, "sync.finished")) {
			const sjson_value_t *report = sjson_get(data, "report");
			const char *result = sjson_get_string(report, "result", "");
			char text[120];
			if (!strcmp(result, "ok")) {
				time_t now = time(NULL);
				struct tm tm;
				strftime(text, sizeof(text), "Last sync %d %b %H:%M", localtime_r(&now, &tm));
				show(s, "idle", text);
			} else {
				snprintf(text, sizeof(text), "Sync %s: %s", result, sjson_get_string(report, "error", ""));
				show(s, "alert", text);
			}
		} else if (!strcmp(topic, "prefs.changed") && s->ready) {
			settings(s, NULL, NULL);
		}
	}
	sjson_free(v);
}

static void close_slot(slot_t *s)
{
	drop_client(s);
	if (s->listener >= 0)
		close(s->listener);
	s->listener = -1;
}

/* Make the open listeners match what the session hook asked for. */
static void reconcile(void)
{
	pthread_mutex_lock(&g_lock);
	for (int i = 0; i < SLOTS; i++) {
		slot_t *s = &g_slots[i];
		if (s->quit) {
			s->quit = false;
			if (s->ready)
				say(s, "quit");
		}
		if (s->open_generation == s->generation)
			continue;
		s->open_generation = s->generation;
		close_slot(s);
		if (!s->wanted)
			continue;
		struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)g_port)};
		int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0), yes = 1;
		if (fd >= 0)
			setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
		if (fd < 0 || inet_pton(AF_INET, s->host, &a.sin_addr) != 1 ||
		    bind(fd, (struct sockaddr *)&a, sizeof(a)) || listen(fd, 2)) {
			sr_warning("companion: cannot listen on %s:%d: %s", s->host, g_port, strerror(errno));
			if (fd >= 0)
				close(fd);
			continue;
		}
		s->listener = fd;
		s->state = "idle";
		snprintf(s->text, sizeof(s->text), "Connected");
		sr_info("companion: listening for '%s' on %s:%d", s->device, s->host, g_port);
	}
	pthread_mutex_unlock(&g_lock);
}

static void accept_client(slot_t *s)
{
	struct sockaddr_in a;
	socklen_t len = sizeof(a);
	int fd = accept4(s->listener, (struct sockaddr *)&a, &len, SOCK_CLOEXEC);
	if (fd < 0)
		return;
	char from[64] = "";
	inet_ntop(AF_INET, &a.sin_addr, from, sizeof(from));
	if (strcmp(from, s->peer)) {
		close(fd);
		return;
	}
	drop_client(s); /* the newest connection wins: the old one died in a suspend */
	s->client = fd;
}

static void *serve(void *unused)
{
	(void)unused;
	for (;;) {
		pthread_mutex_lock(&g_lock);
		bool stop = g_stopping;
		pthread_mutex_unlock(&g_lock);
		if (stop)
			break;
		reconcile();

		char *events[QUEUE];
		pthread_mutex_lock(&g_queue_lock);
		int count = g_event_count;
		memcpy(events, g_events, sizeof(events[0]) * (size_t)count);
		g_event_count = 0;
		pthread_mutex_unlock(&g_queue_lock);
		for (int i = 0; i < count; i++) {
			handle_event(events[i]);
			free(events[i]);
		}

		struct pollfd fds[1 + 2 * SLOTS] = {{.fd = g_wake[0], .events = POLLIN}};
		for (int i = 0; i < SLOTS; i++) {
			fds[1 + 2 * i] = (struct pollfd){.fd = g_slots[i].listener, .events = POLLIN};
			fds[2 + 2 * i] = (struct pollfd){.fd = g_slots[i].client, .events = POLLIN};
		}
		if (poll(fds, 1 + 2 * SLOTS, -1) <= 0)
			continue;
		if (fds[0].revents) {
			char junk[64];
			if (read(g_wake[0], junk, sizeof(junk)) < 0) { /* nothing to do */ }
		}
		for (int i = 0; i < SLOTS; i++) {
			if (fds[2 + 2 * i].revents && g_slots[i].client >= 0)
				read_client(&g_slots[i]);
			if (fds[1 + 2 * i].revents)
				accept_client(&g_slots[i]);
		}
	}
	for (int i = 0; i < SLOTS; i++)
		close_slot(&g_slots[i]);
	return NULL;
}

/* [services.companion] enabled, port. false = off (or a bad file, said). */
static bool load_config(const char *path)
{
	FILE *f = fopen(path ? path : "/etc/syncd/syncd.conf", "r");
	if (!f)
		return false;
	char line[256];
	bool mine = false, enabled = false, bad = false;
	g_port = DEFAULT_PORT;
	while (fgets(line, sizeof(line), f)) {
		line[strcspn(line, "#\r\n")] = '\0';
		char key[64], value[64], section[64];
		if (sscanf(line, " [%63[^]]]", section) == 1) {
			mine = !strcmp(section, "services.companion");
		} else if (mine && sscanf(line, " %63[^= \t] = %63s", key, value) == 2) {
			if (!strcmp(key, "enabled") && (!strcmp(value, "true") || !strcmp(value, "false")))
				enabled = value[0] == 't';
			else if (!strcmp(key, "port") && atoi(value) > 0 && atoi(value) < 65536)
				g_port = atoi(value);
			else
				bad = true;
		}
	}
	fclose(f);
	if (bad)
		sr_error("companion: unknown key or value in [services.companion]; not started");
	return enabled && !bad;
}

void companion_server_start(syncd_api_t *api, const char *config_path, const char *profile_dir)
{
	if (g_running || !api || !profile_dir || !load_config(config_path))
		return;
	if (pipe2(g_wake, O_CLOEXEC | O_NONBLOCK))
		return;
	g_api = api;
	g_stopping = false;
	snprintf(g_profile_dir, sizeof(g_profile_dir), "%s", profile_dir);
	for (int i = 0; i < SLOTS; i++) {
		memset(&g_slots[i], 0, sizeof(g_slots[i]));
		g_slots[i].listener = g_slots[i].client = -1;
	}
	memset(&g_conn, 0, sizeof(g_conn));
	g_conn.uid = getuid();
	g_conn.gid = getgid();
	g_conn.pid = getpid();
	g_conn.role = API_ROLE_ADMIN; /* sync.prefs.set; see the note at the top */
	g_conn.push = push_event;
	syncd_api_conn_attach(api, &g_conn);
	sjson_free(call("syncd.hello", "{\"client\":\"companion\"}"));
	sjson_free(call("events.subscribe",
		"{\"topics\":[\"sync.started\",\"sync.progress\",\"sync.finished\",\"prefs.changed\"]}"));
	if (pthread_create(&g_thread, NULL, serve, NULL)) {
		syncd_api_conn_detach(api, &g_conn);
		close(g_wake[0]);
		close(g_wake[1]);
		return;
	}
	pthread_mutex_lock(&g_lock);
	g_running = true;
	pthread_mutex_unlock(&g_lock);
}

void companion_server_stop(void)
{
	pthread_mutex_lock(&g_lock);
	bool running = g_running;
	g_running = false;
	g_stopping = true;
	pthread_mutex_unlock(&g_lock);
	if (!running)
		return;
	wake();
	pthread_join(g_thread, NULL);
	syncd_api_conn_detach(g_api, &g_conn);
	for (int i = 0; i < g_event_count; i++)
		free(g_events[i]);
	g_event_count = 0;
	close(g_wake[0]);
	close(g_wake[1]);
}

/* Caller holds g_lock. */
static slot_t *slot_for_device(const char *device)
{
	for (int i = 0; g_running && i < SLOTS; i++)
		if (g_slots[i].wanted && !strcasecmp(g_slots[i].device, device))
			return &g_slots[i];
	return NULL;
}

bool companion_server_endpoint(const char *device, char *host, size_t host_size, int *port,
	char *token, size_t token_size)
{
	pthread_mutex_lock(&g_lock);
	slot_t *s = slot_for_device(device);
	if (s) {
		snprintf(host, host_size, "%s", s->host);
		*port = g_port;
	}
	bool ok = s && load_token(s->device, token, token_size);
	pthread_mutex_unlock(&g_lock);
	return ok;
}

void companion_server_quit(const char *device)
{
	pthread_mutex_lock(&g_lock);
	slot_t *s = slot_for_device(device);
	if (s) {
		s->quit = true;
		wake();
	}
	pthread_mutex_unlock(&g_lock);
}

void companion_server_device_state(const char *session_id, const char *state, const char *device_name,
	const char *host_address, const char *device_address)
{
	bool ready = state && !strcmp(state, "ready");
	bool gone = state && (!strcmp(state, "closing") || !strcmp(state, "closed"));
	if (!session_id || (!ready && !gone))
		return;
	if (ready && (!device_name || !*device_name || !host_address || !device_address))
		return;
	pthread_mutex_lock(&g_lock);
	slot_t *s = NULL, *unused = NULL;
	for (int i = 0; g_running && i < SLOTS; i++) {
		if (g_slots[i].wanted && !strcmp(g_slots[i].session, session_id))
			s = &g_slots[i];
		else if (!g_slots[i].wanted && !unused)
			unused = &g_slots[i];
	}
	if (ready && !s)
		s = unused;
	if (s) {
		s->wanted = ready;
		s->generation++;
		if (ready) {
			snprintf(s->session, sizeof(s->session), "%s", session_id);
			snprintf(s->device, sizeof(s->device), "%s", device_name);
			snprintf(s->host, sizeof(s->host), "%s", host_address);
			snprintf(s->peer, sizeof(s->peer), "%s", device_address);
		}
		wake();
	}
	pthread_mutex_unlock(&g_lock);
}
