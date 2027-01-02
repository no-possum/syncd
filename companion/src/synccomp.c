/* Syncd companion, protocol 1: newline-framed, space-separated lines. */
#include <winsock.h>
#include <windows.h>
#include <shellapi.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include "resource.h"
#define WM_TRAY  (WM_APP+1)
#define WM_STATE (WM_APP+2)
#define WM_ASK   (WM_APP+3)
#define WM_LINE  (WM_APP+4)
#define MAXSET 6
enum { ST_OFFLINE, ST_CONNECTING, ST_IDLE, ST_SYNC, ST_ALERT };
static const WCHAR *CLS = L"SyncdCompanion";
static const WCHAR *TEXT[] = { L"Disconnected", L"Connecting...", L"Connected", L"Syncing", L"Needs attention" };
static HINSTANCE inst;
static HWND win;
static HANDLE wake;
static int state = ST_OFFLINE, frame;
static volatile LONG quit;
static volatile LONG refused;        /* the host rejected us: wait, do not hammer it */
static CRITICAL_SECTION lock;
static char out[512];               /* lines waiting for the net thread */
static volatile LONG queued;        /* sync asked for while disconnected */
static WCHAR detail[128];
static struct { char key[24]; WCHAR label[40]; int on; } set[MAXSET];
static int nset;

static void tray(DWORD op)
{
    NOTIFYICONDATA n;
    int id = state == ST_CONNECTING ? IDI_CONN1 + frame : state == ST_SYNC ? IDI_SYNC1 + frame :
             state == ST_IDLE ? IDI_IDLE : state == ST_ALERT ? IDI_ALERT : IDI_OFFLINE;
    HICON ic = (HICON)LoadImage(inst, MAKEINTRESOURCE(id), IMAGE_ICON, 16, 16, 0);
    memset(&n, 0, sizeof n);
    n.cbSize = sizeof n; n.hWnd = win; n.uID = 1;
    n.uFlags = NIF_ICON | NIF_MESSAGE; n.uCallbackMessage = WM_TRAY; n.hIcon = ic;
    Shell_NotifyIcon(op, &n);
    if (ic) DestroyIcon(ic);
}
static void post(int s) { PostMessage(win, WM_STATE, s, 0); }
static void queue(const char *m)
{
    EnterCriticalSection(&lock);
    if (strlen(out) + strlen(m) < sizeof out) strcat(out, m);
    LeaveCriticalSection(&lock);
}
static void to_ui(UINT msg, const char *utf8)
{
    WCHAR *w = calloc(256, sizeof(WCHAR));
    if (!w) return;
    MultiByteToWideChar(CP_UTF8, 0, utf8, -1, w, 255);
    PostMessage(win, msg, 0, (LPARAM)w);
}
static int put(SOCKET s, const char *m) { return send(s, m, strlen(m), 0) > 0; }

static int load_cfg(char *host, int *port, char *token);

/* The configured address first. The host's PPP address can differ between
 * connections, so every other attempt asks CE for the peer by name. */
static unsigned long host_address(const char *host, int attempt)
{
    struct hostent *e = (attempt & 1) ? gethostbyname("ppp_peer") : NULL;
    unsigned long a;
    if (e && e->h_addr_list[0]) {
        memcpy(&a, e->h_addr_list[0], sizeof a);
        return a;
    }
    return inet_addr(host);
}

static int hello(SOCKET s, const char *token)
{
    char m[96];
    sprintf(m, "hello 1 %s\n", token);
    return put(s, m);
}
/* Owns the socket; the UI thread only sets flags. */
static DWORD WINAPI net(LPVOID unused)
{
    int attempt = 0;
    while (!quit) {
        char host[64], token[72];
        int port;
        struct sockaddr_in a;
        SOCKET s;
        /* read every time: a reinstall may have changed it */
        if (!load_cfg(host, &port, token)) {
            WaitForSingleObject(wake, 5000);
            continue;
        }
        s = socket(AF_INET, SOCK_STREAM, 0);
        memset(&a, 0, sizeof a);
        a.sin_family = AF_INET; a.sin_port = htons((unsigned short)port);
        a.sin_addr.s_addr = host_address(host, attempt++);
        if (!refused) post(ST_CONNECTING);
        if (s != INVALID_SOCKET && !connect(s, (struct sockaddr *)&a, sizeof a) && hello(s, token)) {
            char line[256], c;
            int len = 0, silent = 0, ok = 1, ready = 0;
            DWORD last = GetTickCount();
            EnterCriticalSection(&lock); out[0] = 0; LeaveCriticalSection(&lock);
            while (ok && !quit) {
                fd_set r;
                struct timeval tv = { 0, 500000 };
                int n;
                FD_ZERO(&r); FD_SET(s, &r);
                n = select(0, &r, NULL, NULL, &tv);
                if (n < 0) break;
                if (n > 0) {
                    if (recv(s, &c, 1, 0) != 1) break;
                    silent = 0;
                    if (c != '\n') { if (len < 255) line[len++] = c; continue; }
                    line[len] = 0; len = 0;
                    if (!strcmp(line, "welcome 1")) {
                        char v[32];
                        ready = 1; attempt--; refused = 0; post(ST_IDLE);
                        sprintf(v, "version %d\n", COMPANION_VERSION);
                        if (!put(s, v)) break;
                    }
                    else if (!strncmp(line, "refused", 7)) {
                        to_ui(WM_LINE, "text Refused: check token and version");
                        refused = 1; post(ST_ALERT); break;
                    }
                    else if (!ready) continue;
                    else if (!strcmp(line, "quit")) { PostMessage(win, WM_COMMAND, 4, 0); break; }
                    else if (!strcmp(line, "state idle")) post(ST_IDLE);
                    else if (!strcmp(line, "state sync")) post(ST_SYNC);
                    else if (!strcmp(line, "state alert")) post(ST_ALERT);
                    else if (strcmp(line, "pong")) to_ui(WM_LINE, line);
                }
                if (ok && ready) {
                    char m[sizeof out];
                    EnterCriticalSection(&lock); strcpy(m, out); out[0] = 0; LeaveCriticalSection(&lock);
                    if (m[0]) ok = put(s, m);
                    if (ok && InterlockedExchange((LONG *)&queued, 0)) ok = put(s, "sync.request\n");
                }
                if (ok && GetTickCount() - last >= 5000) {   /* 3 unanswered pings = dead link */
                    last = GetTickCount();
                    ok = ++silent <= 3 && put(s, "ping\n");
                }
            }
        }
        if (s != INVALID_SOCKET) closesocket(s);
        if (!refused) post(ST_OFFLINE);
        /* Refused: once a minute is enough; Reconnect retries at once. */
        WaitForSingleObject(wake, refused ? 60000 : 5000);
    }
    return 0;
}
/* "text <detail>", "prompt <id> <question>", "setting <key> <0|1> <label>" */
static void host_line(HWND h, WCHAR *w)
{
    if (!wcsncmp(w, L"text ", 5)) {
        wcsncpy(detail, w + 5, 127);
        InvalidateRect(h, NULL, TRUE);
    } else if (!wcsncmp(w, L"prompt ", 7)) {
        WCHAR *q = wcschr(w + 7, L' ');
        if (q) {
            char m[48];
            int id = (int)wcstol(w + 7, NULL, 10);
            int yes = MessageBox(h, q + 1, L"Syncd", MB_YESNO | MB_ICONQUESTION | MB_SETFOREGROUND) == IDYES;
            sprintf(m, "reply %d %s\n", id, yes ? "yes" : "no");
            queue(m);
        }
    } else if (!wcsncmp(w, L"setting ", 8)) {
        WCHAR *k = w + 8, *v = wcschr(k, L' ');
        char key[24] = "";
        int i;
        if (!v || v - k >= 24 || !v[1] || v[2] != L' ') return;
        *v = 0;
        WideCharToMultiByte(CP_UTF8, 0, k, -1, key, 23, NULL, NULL);
        for (i = 0; i < nset && strcmp(set[i].key, key); i++) ;
        if (i == MAXSET) return;
        if (i == nset) nset++;
        strcpy(set[i].key, key);
        set[i].on = v[1] == L'1';
        wcsncpy(set[i].label, v + 3, 39);
    }
}
static void settings_menu(HWND h)
{
    HMENU menu;
    RECT r;
    int i, id;
    char m[48];
    if (state == ST_OFFLINE || state == ST_CONNECTING || !nset) {
        MessageBox(h, L"Settings are available while connected.", L"Syncd", MB_OK);
        return;
    }
    menu = CreatePopupMenu();
    for (i = 0; i < nset; i++)
        AppendMenu(menu, MF_STRING | (set[i].on ? MF_CHECKED : 0), 100 + i, set[i].label);
    GetWindowRect(h, &r);
    id = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_BOTTOMALIGN, r.left + 8, r.bottom - 8, 0, h, NULL);
    DestroyMenu(menu);
    if (id >= 100 && id < 100 + nset) {     /* the host confirms with a new "setting" line */
        sprintf(m, "set %s %d\n", set[id - 100].key, !set[id - 100].on);
        queue(m);
    }
}
static void button(const WCHAR *t, int id, int x, int y)
{
    CreateWindow(L"BUTTON", t, WS_CHILD | WS_VISIBLE, x, y, 108, 28, win, (HMENU)id, inst, NULL);
}
static LRESULT CALLBACK proc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    switch (m) {
    case WM_TRAY:
        if (l == WM_LBUTTONDOWN) { ShowWindow(h, SW_SHOW); SetForegroundWindow(h); }
        return 0;
    case WM_STATE:
        if (state == ST_OFFLINE && w == ST_OFFLINE) return 0;
        state = w; frame = 0;
        if (state == ST_ALERT) MessageBeep(MB_ICONEXCLAMATION);
        tray(NIM_MODIFY); InvalidateRect(h, NULL, TRUE);
        return 0;
    case WM_TIMER:
        if (state == ST_CONNECTING || state == ST_SYNC) { frame = (frame + 1) % 4; tray(NIM_MODIFY); }
        return 0;
    case WM_LINE:
        host_line(h, (WCHAR *)l);
        free((void *)l);
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        RECT r = { 52, 10, 236, 42 };
        HDC dc = BeginPaint(h, &ps);
        DrawIconEx(dc, 10, 10, LoadIcon(NULL, state == ST_ALERT ? IDI_EXCLAMATION :
                   state == ST_OFFLINE ? IDI_HAND : IDI_ASTERISK), 32, 32, 0, NULL, DI_NORMAL);
        SetBkMode(dc, TRANSPARENT);
        DrawText(dc, TEXT[state], -1, &r, DT_SINGLELINE | DT_VCENTER);
        r.left = 8; r.top = 42; r.bottom = 70;
        DrawText(dc, detail, -1, &r, DT_WORDBREAK | DT_NOPREFIX);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_COMMAND:
        if (LOWORD(w) == 1) {
            if (state == ST_IDLE || state == ST_ALERT) queue("sync.request\n");
            else if (state != ST_SYNC) {
                queued = 1;
                wcscpy(detail, L"Will sync on next connection");
                InvalidateRect(h, NULL, TRUE);
            }
        }
        if (LOWORD(w) == 2) settings_menu(h);
        if (LOWORD(w) == 3) { refused = 0; SetEvent(wake); }
        if (LOWORD(w) == 4) DestroyWindow(h);
        return 0;
    case WM_CLOSE:
        ShowWindow(h, SW_HIDE);
        return 0;
    case WM_DESTROY:
        quit = 1; SetEvent(wake); tray(NIM_DELETE); PostQuitMessage(0);
        return 0;
    }
    return DefWindowProc(h, m, w, l);
}
/* synccomp.cfg beside the EXE: "<host-ip> <port> <token>" */
static int load_cfg(char *host, int *port, char *token)
{
    WCHAR path[MAX_PATH], *p;
    char buf[160] = "";
    DWORD got = 0;
    HANDLE f;
    GetModuleFileName(NULL, path, MAX_PATH - 16);
    p = wcsrchr(path, L'\\');
    if (!p) return 0;
    wcscpy(p + 1, L"synccomp.cfg");
    f = CreateFile(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) return 0;
    ReadFile(f, buf, sizeof buf - 1, &got, NULL);
    CloseHandle(f);
    return sscanf(buf, "%63s %d %71s", host, port, token) == 3 && *port > 0 && *port < 65536;
}
int WINAPI WinMain(HINSTANCE hi, HINSTANCE prev, LPWSTR cmd, int show)
{
    WNDCLASS wc;
    WSADATA wsa;
    MSG msg;
    RECT area;
    HANDLE th;
    DWORD tid;
    char host[64], token[72];
    int port;
    (void)prev; (void)cmd; (void)show;
    if (FindWindow(CLS, NULL)) return 0;
    if (!load_cfg(host, &port, token) || WSAStartup(MAKEWORD(1, 1), &wsa)) {
        MessageBox(NULL, L"Settings file missing. On the computer run: syncd companion install", L"Syncd", MB_OK);
        return 1;
    }
    inst = hi;
    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = proc; wc.hInstance = hi; wc.lpszClassName = CLS;
    wc.hIcon = LoadIcon(hi, MAKEINTRESOURCE(IDI_APPMAIN));
    wc.hbrBackground = (HBRUSH)GetStockObject(LTGRAY_BRUSH);
    RegisterClass(&wc);
    SystemParametersInfo(SPI_GETWORKAREA, 0, &area, 0);
    win = CreateWindow(CLS, L"Syncd", WS_POPUP | WS_CAPTION | WS_SYSMENU,
                       area.right - 244, area.bottom - 176, 240, 172, NULL, NULL, hi, NULL);
    button(L"Sync now", 1, 8, 72);  button(L"Settings", 2, 122, 72);
    button(L"Reconnect", 3, 8, 108); button(L"Exit", 4, 122, 108);
    InitializeCriticalSection(&lock);
    wake = CreateEvent(NULL, FALSE, FALSE, NULL);
    tray(NIM_ADD);
    SetTimer(win, 1, 300, NULL);
    th = CreateThread(NULL, 0, net, NULL, 0, &tid);
    while (GetMessage(&msg, NULL, 0, 0)) { TranslateMessage(&msg); DispatchMessage(&msg); }
    if (th) { WaitForSingleObject(th, 2000); CloseHandle(th); }
    WSACleanup();
    return 0;
}
