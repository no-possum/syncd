/* SPDX-License-Identifier: MIT */
/* device_app against an in-memory device that refuses to delete a
 * running program, as CE does. */
#include "../device_app.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define EXE DEVICE_APPS_DIR "\\synccomp.exe"
#define CFG DEVICE_APPS_DIR "\\synccomp.cfg"

static struct node { char path[128]; char data[64]; bool used, dir; } fs[16];
static bool running, launched, obeys_quit;

static struct node *find(const char *p)
{
	for (int i = 0; i < 16; i++)
		if (fs[i].used && !strcmp(fs[i].path, p))
			return &fs[i];
	return NULL;
}

static struct node *add(const char *p)
{
	struct node *n = find(p);
	for (int i = 0; !n && i < 16; i++)
		if (!fs[i].used)
			n = &fs[i];
	assert(n);
	memset(n, 0, sizeof(*n));
	n->used = true;
	snprintf(n->path, sizeof(n->path), "%s", p);
	return n;
}

uint32_t rapi_op_get_file_attributes(rapi_session_t *s, const char *p, uint32_t *le)
{
	(void)s;
	(void)le;
	struct node *n = find(p);
	return n ? (n->dir ? RAPI_FILE_ATTRIBUTE_DIRECTORY : 0) : RAPI_INVALID_FILE_SIZE;
}
bool rapi_op_create_directory(rapi_session_t *s, const char *p, uint32_t *le)
{
	(void)s;
	(void)le;
	add(p)->dir = true;
	return true;
}
bool rapi_op_remove_directory(rapi_session_t *s, const char *p, uint32_t *le)
{
	(void)s;
	(void)le;
	for (int i = 0; i < 16; i++)
		if (fs[i].used && !strncmp(fs[i].path, p, strlen(p)) && fs[i].path[strlen(p)] == '\\')
			return false;
	struct node *n = find(p);
	if (n)
		n->used = false;
	return true;
}
rapi_handle_t rapi_op_create_file(rapi_session_t *s, const char *p, uint32_t access, uint32_t share,
	uint32_t how, uint32_t flags, rapi_handle_t template_file, uint32_t *le)
{
	(void)s; (void)access; (void)share; (void)how; (void)flags; (void)template_file; (void)le;
	return (rapi_handle_t)(add(p) - fs + 1);
}
bool rapi_op_write_file(rapi_session_t *s, rapi_handle_t h, const void *data, uint32_t n,
	uint32_t *written, uint32_t *le)
{
	(void)s;
	(void)le;
	struct node *f = &fs[h - 1];
	assert(strlen(f->data) + n < sizeof(f->data));
	memcpy(f->data + strlen(f->data), data, n);
	*written = n;
	return true;
}
bool rapi_op_close_handle(rapi_session_t *s, rapi_handle_t h, uint32_t *le)
{
	(void)s; (void)h; (void)le;
	return true;
}
bool rapi_op_delete_file(rapi_session_t *s, const char *p, uint32_t *le)
{
	(void)s;
	struct node *n = find(p);
	if (!n || (running && !strcmp(p, EXE))) {
		if (le)
			*le = n ? 0x20 : 0x02;
		return false;
	}
	n->used = false;
	return true;
}
bool rapi_op_move_file(rapi_session_t *s, const char *from, const char *to, uint32_t *le)
{
	(void)s;
	(void)le;
	struct node *n = find(from);
	if (!n || find(to))
		return false;
	snprintf(n->path, sizeof(n->path), "%s", to);
	return true;
}
sys_status_t rapi_op_get_special_folder_path(rapi_session_t *s, int32_t csidl, uint32_t units,
	char **out, uint32_t *le)
{
	(void)s; (void)units; (void)le;
	assert(csidl == RAPI_CSIDL_STARTUP);
	*out = strdup("\\Windows\\StartUp");
	return SYS_OK;
}
sys_status_t rapi_op_create_shortcut(rapi_session_t *s, const char *link, const char *target, uint32_t *le)
{
	(void)s;
	(void)le;
	snprintf(add(link)->data, 64, "%s", target);
	return SYS_OK;
}
sys_status_t rapi_op_create_process(rapi_session_t *s, const char *app, const char *cmd,
	sys_process_info_t *out, uint32_t *le)
{
	(void)s; (void)cmd; (void)out; (void)le;
	launched = find(app) != NULL;
	return SYS_OK;
}
int sys_process_release(rapi_session_t *s, sys_process_info_t *info)
{
	(void)s; (void)info;
	return 0;
}

static void quit(void *ctx)
{
	(void)ctx;
	if (obeys_quit)
		running = false;
}

int main(void)
{
	device_app_result_t r;
	assert(!strcmp(device_app_arch(5, 4, 2577), "arm"));
	assert(!strcmp(device_app_arch(4, 3, 10003), "sh3"));
	assert(!strcmp(device_app_arch(4, 4, 10005), "sh4"));
	assert(!strcmp(device_app_arch(1, 4, 4000), "mips"));
	assert(!device_app_arch(99, 0, 0));
	const uint8_t *v1 = (const uint8_t *)"MZ-one", *v2 = (const uint8_t *)"MZ-two";

	assert(device_app_install(NULL, &DEVICE_APP_COMPANION, v1, 6, "10.0.0.1 8765 t\n", quit, NULL, &r));
	assert(r.started && launched);
	assert(!strcmp(find(EXE)->data, "MZ-one"));
	assert(!strcmp(find(CFG)->data, "10.0.0.1 8765 t\n"));
	assert(!strcmp(find("\\Windows\\StartUp\\Syncd.lnk")->data, "\"" EXE "\""));

	/* update while it runs: it is asked to exit first */
	running = obeys_quit = true;
	assert(device_app_install(NULL, &DEVICE_APP_COMPANION, v2, 6, "c\n", quit, NULL, &r));
	assert(!strcmp(find(EXE)->data, "MZ-two"));

	/* one that will not exit keeps its program, and no partial copy is left */
	running = true;
	obeys_quit = false;
	assert(!device_app_install(NULL, &DEVICE_APP_COMPANION, v1, 6, "c\n", quit, NULL, &r) && r.busy);
	assert(!strcmp(find(EXE)->data, "MZ-two"));
	assert(!find(EXE ".new"));

	running = false;
	assert(device_app_remove(NULL, &DEVICE_APP_COMPANION, quit, NULL, &r));
	for (int i = 0; i < 16; i++)
		assert(!fs[i].used);

	/* a second app with no settings or StartUp entry shares the folder */
	const device_app_t other = {"other.exe", NULL, NULL};
	assert(device_app_install(NULL, &DEVICE_APP_COMPANION, v1, 6, "c\n", quit, NULL, &r));
	assert(device_app_install(NULL, &other, v2, 6, NULL, NULL, NULL, &r));
	assert(device_app_remove(NULL, &other, NULL, NULL, &r));
	assert(find(EXE) && find(CFG) && !find(DEVICE_APPS_DIR "\\other.exe"));

	puts("device_app: ok");
	return 0;
}
