/*
 * DisViewer - client executable Windows.
 *
 * Se connecte au serveur web DisViewer et reste en attente d'ordres.
 * Envoie au serveur, toutes les 2 s : nom d'utilisateur, temps d'inactivite,
 * titre de la fenetre active et ping (aller-retour de la requete).
 * Aucune dependance externe : API Windows seulement (WinHTTP, USER32,
 * GDI32, SHELL32, ADVAPI32).
 *
 * Windows : au lancement, une petite fenetre s'ouvre avec deux boutons :
 *   - "Quitter et fermer" : deconnecte et arrete tout (desactive la persistance).
 *   - "Mode persistance"  : active / desactive les trois comportements :
 *       * reste en arriere-plan avec une icone pres de l'heure,
 *       * demarre avec Windows (cle de registre HKCU ...\Run),
 *       * redemarre tout seul s'il est arrete (processus surveillant).
 *   Fermer la fenetre par la croix quitte le client.
 *
 * Compilation (Windows, w64devkit) :
 *   gcc -Os -s -mwindows -o disviewer-client.exe main.c -lwinhttp -lshell32 -ladvapi32 -lgdi32 -luser32
 *
 * Utilisation :
 *   disviewer-client -server http://ADRESSE:3000 [-name NOM]
 *   (ou variable d'environnement DISVIEWER_SERVER)
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#include <winhttp.h>

#if defined(__x86_64__) || defined(_M_X64)
#define ARCH_NAME "amd64"
#elif defined(__aarch64__) || defined(_M_ARM64)
#define ARCH_NAME "arm64"
#elif defined(__i386__) || defined(_M_IX86)
#define ARCH_NAME "386"
#else
#define ARCH_NAME "unknown"
#endif

#ifndef DEFAULT_SERVER
#define DEFAULT_SERVER "http://localhost:3000"
#endif
/* Nom du mutex (une seule instance par poste). Le Builder en genere un
   a la compilation ; cette valeur est le nom par defaut. */
#ifndef DEFAULT_MUTEX
#define DEFAULT_MUTEX "DisViewerClientInstance"
#endif
#define RETRY_DELAY_SEC 2
#define STATUS_INTERVAL_SEC 2
#define LINE_MAX_LEN 8192

/* Etat partage entre les threads du client. */
static char g_id[32];
static char g_host[256];
static int g_port = 80;
static char g_stream_path[1024];
static char g_user[64];
static volatile int g_connected = 0;

/* ------------------------------------------------------------------ */
/* Petits utilitaires                                                  */
/* ------------------------------------------------------------------ */

static void sleep_seconds(int seconds) {
    Sleep((DWORD)seconds * 1000);
}

static uint64_t now_ms(void) {
    return (uint64_t)GetTickCount64();
}

static void copy_lower(const char *in, char *out, size_t outlen) {
    size_t i = 0;
    for (; in[i] && i + 1 < outlen; i++) {
        char c = in[i];
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        out[i] = c;
    }
    out[i] = 0;
}

static uint64_t fnv1a(uint64_t h, const char *s) {
    while (*s) {
        h ^= (uint64_t)(unsigned char)*s++;
        h *= 1099511628211ULL;
    }
    return h;
}

static int get_host_name(char *out, size_t len) {
    DWORD n = (DWORD)len;
    if (GetComputerNameA(out, &n) && n > 0) {
        out[n] = 0;
        return 1;
    }
    return 0;
}

static void get_user_name(char *out, size_t len) {
    DWORD n;
    out[0] = 0;
    n = GetEnvironmentVariableA("USERNAME", out, (DWORD)len);
    if (n == 0 || n >= len) out[0] = 0;
}

/* Nom de systeme lisible : "Windows 11", "Windows 10", "Windows 8.1"... */
typedef struct {
    ULONG dwOSVersionInfoSize;
    ULONG dwMajorVersion;
    ULONG dwMinorVersion;
    ULONG dwBuildNumber;
    ULONG dwPlatformId;
    WCHAR szCSDVersion[128];
} OsVersionInfoW;
typedef LONG(WINAPI *RtlGetVersionFn)(OsVersionInfoW *);

static void get_os_name(char *out, size_t outlen) {
    HMODULE ntdll = GetModuleHandleA("ntdll.dll");
    OsVersionInfoW info;
    memset(&info, 0, sizeof info);
    info.dwOSVersionInfoSize = sizeof info;
    if (ntdll) {
        RtlGetVersionFn fn = (RtlGetVersionFn)(void *)GetProcAddress(ntdll, "RtlGetVersion");
        if (fn && fn(&info) == 0) {
            const char *name = "Windows";
            if (info.dwMajorVersion == 10 && info.dwBuildNumber >= 22000) name = "Windows 11";
            else if (info.dwMajorVersion == 10) name = "Windows 10";
            else if (info.dwMajorVersion == 6 && info.dwMinorVersion == 3) name = "Windows 8.1";
            else if (info.dwMajorVersion == 6 && info.dwMinorVersion == 2) name = "Windows 8";
            else if (info.dwMajorVersion == 6 && info.dwMinorVersion == 1) name = "Windows 7";
            snprintf(out, outlen, "%s", name);
            return;
        }
    }
    snprintf(out, outlen, "Windows");
}

/* Secondes depuis la derniere action souris/clavier. -1 si indisponible. */
static int get_idle_seconds(void) {
    LASTINPUTINFO lii;
    lii.cbSize = sizeof lii;
    if (!GetLastInputInfo(&lii)) return -1;
    {
        DWORD diff = GetTickCount() - lii.dwTime;
        return (int)(diff / 1000);
    }
}

/* Titre de la fenetre active, en UTF-8. Vide si indisponible. */
static void get_active_caption(char *out, size_t outlen) {
    HWND hwnd = GetForegroundWindow();
    wchar_t wtitle[128];
    int n;
    out[0] = 0;
    if (!hwnd || outlen < 2) return;
    n = GetWindowTextW(hwnd, wtitle, 128);
    if (n <= 0) return;
    if (WideCharToMultiByte(CP_UTF8, 0, wtitle, -1, out, (int)outlen, NULL, NULL) <= 0) {
        out[0] = 0;
        return;
    }
    {
        char *p;
        for (p = out; *p; p++) {
            if ((unsigned char)*p < 0x20) *p = ' ';
        }
    }
}

/* Meme identifiant entre deux lancements, pour que l'interface retrouve
 * l'entree du client. */
static void make_id(const char *name, const char *os_name, char *out, size_t outlen) {
    static const char hexd[] = "0123456789abcdef";
    char lname[256];
    char luser[128];
    char los[64];
    uint64_t h = 14695981039346656037ULL;
    size_t i;

    if (outlen < 17) {
        if (outlen) out[0] = 0;
        return;
    }
    copy_lower(name, lname, sizeof lname);
    copy_lower(g_user, luser, sizeof luser);
    copy_lower(os_name, los, sizeof los);

    h = fnv1a(h, lname);
    h = fnv1a(h, "|");
    h = fnv1a(h, luser);
    h = fnv1a(h, "|");
    h = fnv1a(h, los);

    for (i = 0; i < 16; i++) {
        out[15 - i] = hexd[(h >> (i * 4)) & 0xF];
    }
    out[16] = 0;
}

static void url_encode(const char *in, char *out, size_t outlen) {
    static const char hex[] = "0123456789ABCDEF";
    size_t o = 0;
    for (; *in && o + 4 < outlen; in++) {
        unsigned char c = (unsigned char)*in;
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
            out[o++] = (char)c;
        } else {
            out[o++] = '%';
            out[o++] = hex[c >> 4];
            out[o++] = hex[c & 15];
        }
    }
    out[o] = 0;
}

/* Construit le chemin /api/client/status avec les parametres encodes. */
static int build_status_path(char *out, size_t outlen, int idle, const char *caption, int ping) {
    char enc_user[256];
    char enc_caption[1536];
    int len;

    url_encode(g_user, enc_user, sizeof enc_user);
    url_encode(caption ? caption : "", enc_caption, sizeof enc_caption);
    len = snprintf(out, outlen, "/api/client/status?id=%s&user=%s&idle=%d&caption=%s",
                   g_id, enc_user, idle, enc_caption);
    if (len <= 0 || (size_t)len >= outlen) return 0;
    if (ping >= 0 && (size_t)len + 16 < outlen) {
        snprintf(out + len, outlen - (size_t)len, "&ping=%d", ping);
    }
    return 1;
}

/* Extrait une chaine d'un petit objet JSON plat. */
static int json_string(const char *json, const char *key, char *out, size_t outlen) {
    char pattern[64];
    const char *p;
    size_t o = 0;

    snprintf(pattern, sizeof pattern, "\"%s\":", key);
    p = strstr(json, pattern);
    if (!p || outlen == 0) return 0;
    p += strlen(pattern);
    while (*p == ' ') p++;
    if (*p != '"') return 0;
    p++;
    while (*p && *p != '"' && o + 1 < outlen) {
        if (*p == '\\' && p[1]) {
            p++;
            switch (*p) {
                case 'n': out[o++] = '\n'; break;
                case 't': out[o++] = '\t'; break;
                case 'r': out[o++] = '\r'; break;
                default: out[o++] = *p; break;
            }
            p++;
        } else {
            out[o++] = *p++;
        }
    }
    out[o] = 0;
    return 1;
}

static int parse_server_url(const char *url, char *host, size_t hostlen, int *port) {
    const char *p = url;
    const char *end;
    const char *colon;
    size_t hl;

    if (strncmp(p, "http://", 7) != 0) return 0;
    p += 7;
    end = p + strcspn(p, "/?#");
    colon = memchr(p, ':', (size_t)(end - p));
    if (colon) {
        hl = (size_t)(colon - p);
        *port = atoi(colon + 1);
        if (*port <= 0 || *port > 65535) return 0;
    } else {
        hl = (size_t)(end - p);
        *port = 80;
    }
    if (hl == 0 || hl >= hostlen) return 0;
    memcpy(host, p, hl);
    host[hl] = 0;
    return 1;
}

/* ------------------------------------------------------------------ */
/* Flux SSE                                                            */
/* ------------------------------------------------------------------ */

typedef struct {
    char buf[LINE_MAX_LEN];
    size_t len;
} LineReader;

static void process_line(const char *line) {
    const char *json;

    if (strncmp(line, "data:", 5) != 0) return;
    json = line + 5;
    while (*json == ' ') json++;

    if (strstr(json, "\"type\":\"hello\"")) {
        char id[80];
        if (json_string(json, "id", id, sizeof id)) {
            printf("Statut : en attente (id %s)\n", id);
        }
        fflush(stdout);
    } else if (strstr(json, "\"type\":\"order\"")) {
        /* Les ordres arriveront ici (afficher un message, etc.). */
        char action[64];
        if (json_string(json, "action", action, sizeof action)) {
            printf("Ordre recu : %s\n", action);
        }
        fflush(stdout);
    }
}

static void feed_lines(LineReader *r, const char *data, size_t n) {
    size_t i;
    for (i = 0; i < n; i++) {
        char c = data[i];
        if (c == '\n') {
            while (r->len > 0 && (r->buf[r->len - 1] == '\r' || r->buf[r->len - 1] == '\n')) {
                r->len--;
            }
            r->buf[r->len] = 0;
            process_line(r->buf);
            r->len = 0;
        } else if (r->len + 1 < sizeof r->buf) {
            r->buf[r->len++] = c;
        }
    }
}

/* ------------------------------------------------------------------ */
/* Options de la ligne de commande                                     */
/* ------------------------------------------------------------------ */

typedef struct {
    const char *server;
    const char *name;
    int tray;
    long watchdog_pid;
    int help;
    int bad;
} Options;

static void parse_args(int argc, char **argv, Options *o) {
    int i;
    memset(o, 0, sizeof *o);
    o->server = getenv("DISVIEWER_SERVER");
    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-server") == 0 && i + 1 < argc) {
            o->server = argv[++i];
        } else if (strcmp(argv[i], "-name") == 0 && i + 1 < argc) {
            o->name = argv[++i];
        } else if (strcmp(argv[i], "-tray") == 0) {
            o->tray = 1;
        } else if (strcmp(argv[i], "-watchdog") == 0 && i + 1 < argc) {
            o->watchdog_pid = atol(argv[++i]);
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            o->help = 1;
        } else {
            o->bad = 1;
        }
    }
    if (!o->server || !*o->server) o->server = DEFAULT_SERVER;
}

/* Prepare le nom, le systeme, l'identifiant et le chemin du flux.
 * Rend 0 si l'adresse du serveur est refusee. */
static int init_client(const Options *o) {
    char name[128];
    char os_name[40];
    char enc_name[512];
    char enc_os[128];

    if (!parse_server_url(o->server, g_host, sizeof g_host, &g_port)) return 0;

    if (o->name && *o->name) {
        snprintf(name, sizeof name, "%s", o->name);
    } else if (!get_host_name(name, sizeof name)) {
        snprintf(name, sizeof name, "client");
    }

    get_user_name(g_user, sizeof g_user);
    get_os_name(os_name, sizeof os_name);
    make_id(name, os_name, g_id, sizeof g_id);
    url_encode(name, enc_name, sizeof enc_name);
    url_encode(os_name, enc_os, sizeof enc_os);
    snprintf(g_stream_path, sizeof g_stream_path,
             "/api/client/stream?id=%s&name=%s&os=%s&arch=%s",
             g_id, enc_name, enc_os, ARCH_NAME);
    return 1;
}

/* ------------------------------------------------------------------ */
/* Fenetre, icone de notification, persistance, WinHTTP                */
/* ------------------------------------------------------------------ */

#define WM_TRAY_MSG (WM_APP + 1)
#define WM_STATUS_MSG (WM_APP + 2)
#define WM_PING_MSG (WM_APP + 3)

#define ID_BTN_QUIT 101
#define ID_BTN_PERSIST 102
#define ID_TRAY_OPEN 201
#define ID_TRAY_QUIT 202

#define STATUS_CONNECTING 0
#define STATUS_STANDBY 1
#define STATUS_RETRY 2

static const wchar_t *RUN_KEY = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
static const wchar_t *RUN_VALUE = L"DisViewer";

static HINSTANCE g_hinst = NULL;
static HWND g_hwnd = NULL;
static HWND g_status_label = NULL;
static HWND g_btn_persist = NULL;
static NOTIFYICONDATAW g_nid;
static int g_tray_added = 0;
static int g_conn_state = STATUS_CONNECTING;
static int g_last_ping = -1;
static int g_persist_enabled = 0;
static HANDLE g_watchdog = NULL;
static wchar_t g_exe_path[MAX_PATH];
static wchar_t w_server[512];
static wchar_t w_name[256];
static HINTERNET g_status_session = NULL;
static wchar_t g_whost[256];

/* Numero de la connexion en cours. Au reveil, on incremente ce numero :
 * une nouvelle connexion demarre tout de suite, l'ancienne est abandonnee. */
static volatile int g_gen = 0;

static void start_stream_thread(void);

static void to_wide(const char *src, wchar_t *dst, int dstlen) {
    if (MultiByteToWideChar(CP_UTF8, 0, src, -1, dst, dstlen) <= 0) dst[0] = 0;
}

/* ---- Arguments a repasser au client pour le relancer. ---- */
static void build_launch_args(int with_tray, wchar_t *out, size_t outn) {
    size_t len;
    swprintf(out, outn, L"-server \"%ls\"", w_server);
    len = wcslen(out);
    if (w_name[0] && len + wcslen(w_name) + 16 < outn) {
        swprintf(out + len, outn - len, L" -name \"%ls\"", w_name);
        len = wcslen(out);
    }
    if (with_tray && len + 8 < outn) {
        swprintf(out + len, outn - len, L" -tray");
    }
}

/* ---- Registre : demarrage automatique avec Windows. ---- */
static int reg_persist_present(void) {
    HKEY key;
    LONG r;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, RUN_KEY, 0, KEY_QUERY_VALUE, &key) != ERROR_SUCCESS) return 0;
    r = RegQueryValueExW(key, RUN_VALUE, NULL, NULL, NULL, NULL);
    RegCloseKey(key);
    return r == ERROR_SUCCESS;
}

static int reg_persist_enable(void) {
    HKEY key;
    wchar_t args[2048];
    wchar_t data[2400];
    LONG r;

    if (RegCreateKeyExW(HKEY_CURRENT_USER, RUN_KEY, 0, NULL, 0, KEY_SET_VALUE, NULL, &key, NULL) !=
        ERROR_SUCCESS) {
        return 0;
    }
    build_launch_args(1, args, 2048);
    swprintf(data, 2400, L"\"%ls\" %ls", g_exe_path, args);
    r = RegSetValueExW(key, RUN_VALUE, 0, REG_SZ, (const BYTE *)data,
                       (DWORD)((wcslen(data) + 1) * sizeof(wchar_t)));
    RegCloseKey(key);
    return r == ERROR_SUCCESS;
}

static void reg_persist_disable(void) {
    HKEY key;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, RUN_KEY, 0, KEY_SET_VALUE, &key) == ERROR_SUCCESS) {
        RegDeleteValueW(key, RUN_VALUE);
        RegCloseKey(key);
    }
}

/* ---- Processus surveillant : relance le client s'il est arrete. ---- */
static void watchdog_start(void) {
    wchar_t args[2048];
    wchar_t cmd[2600];
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;

    if (g_watchdog) return;
    build_launch_args(0, args, 2048);
    swprintf(cmd, 2600, L"\"%ls\" -watchdog %lu %ls", g_exe_path,
             (unsigned long)GetCurrentProcessId(), args);
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    memset(&pi, 0, sizeof pi);
    if (CreateProcessW(g_exe_path, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
        g_watchdog = pi.hProcess;
        if (pi.hThread) CloseHandle(pi.hThread);
    }
}

static void watchdog_stop(void) {
    if (!g_watchdog) return;
    TerminateProcess(g_watchdog, 0);
    CloseHandle(g_watchdog);
    g_watchdog = NULL;
}

/* Tourne dans le processus surveillant : attend la fin du client,
 * puis le relance en arriere-plan. */
static int run_watchdog(DWORD parent_pid) {
    HANDLE parent = OpenProcess(SYNCHRONIZE, FALSE, parent_pid);
    wchar_t args[2048];
    wchar_t cmd[2600];
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;

    if (parent) {
        WaitForSingleObject(parent, INFINITE);
        CloseHandle(parent);
    }
    build_launch_args(1, args, 2048);
    swprintf(cmd, 2600, L"\"%ls\" %ls", g_exe_path, args);
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    memset(&pi, 0, sizeof pi);
    if (CreateProcessW(g_exe_path, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
        if (pi.hProcess) CloseHandle(pi.hProcess);
        if (pi.hThread) CloseHandle(pi.hThread);
    }
    return 0;
}

/* ---- Icone pres de l'heure. ---- */
static void tray_add(void) {
    if (g_tray_added || !g_hwnd) return;
    memset(&g_nid, 0, sizeof g_nid);
    g_nid.cbSize = sizeof g_nid;
    g_nid.hWnd = g_hwnd;
    g_nid.uID = 1;
    g_nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    g_nid.uCallbackMessage = WM_TRAY_MSG;
    g_nid.hIcon = LoadIconW(NULL, IDI_APPLICATION);
    swprintf(g_nid.szTip, 128, L"DisViewer — en attente");
    Shell_NotifyIconW(NIM_ADD, &g_nid);
    g_tray_added = 1;
}

static void tray_remove(void) {
    if (!g_tray_added) return;
    Shell_NotifyIconW(NIM_DELETE, &g_nid);
    g_tray_added = 0;
}

static void tray_balloon(const wchar_t *text) {
    if (!g_tray_added) return;
    g_nid.uFlags = NIF_INFO;
    swprintf(g_nid.szInfoTitle, 64, L"DisViewer");
    swprintf(g_nid.szInfo, 256, L"%ls", text);
    g_nid.dwInfoFlags = NIIF_INFO;
    Shell_NotifyIconW(NIM_MODIFY, &g_nid);
}

/* ---- Textes de la fenetre. ---- */
static void update_status_label(void) {
    wchar_t buf[256];
    switch (g_conn_state) {
        case STATUS_STANDBY:
            if (g_last_ping >= 0) {
                swprintf(buf, 256, L"Connecté — en attente d'ordres · %d ms", g_last_ping);
            } else {
                swprintf(buf, 256, L"Connecté — en attente d'ordres");
            }
            break;
        case STATUS_RETRY:
            swprintf(buf, 256, L"Déconnecté — nouvelle tentative dans %d s…", RETRY_DELAY_SEC);
            break;
        default:
            swprintf(buf, 256, L"Connexion au serveur…");
            break;
    }
    if (g_status_label) SetWindowTextW(g_status_label, buf);
    if (g_tray_added) {
        const wchar_t *tip = L"déconnecté";
        if (g_conn_state == STATUS_STANDBY) tip = L"en attente";
        else if (g_conn_state == STATUS_CONNECTING) tip = L"connexion…";
        g_nid.uFlags = NIF_TIP;
        swprintf(g_nid.szTip, 128, L"DisViewer — %ls", tip);
        Shell_NotifyIconW(NIM_MODIFY, &g_nid);
    }
}

static void update_persist_button(void) {
    if (g_btn_persist) {
        SetWindowTextW(g_btn_persist,
                       g_persist_enabled ? L"Désactiver la persistance" : L"Mode persistance");
    }
}

/* Appele depuis le thread du flux : previent la fenetre. */
static void report_status(int code) {
    if (g_hwnd) PostMessageW(g_hwnd, WM_STATUS_MSG, (WPARAM)code, 0);
}

static void show_main_window(void) {
    ShowWindow(g_hwnd, SW_RESTORE);
    SetForegroundWindow(g_hwnd);
}

/* Quitter et fermer : tout arreter, y compris la persistance. */
static void do_quit(void) {
    tray_remove();
    if (g_persist_enabled) {
        watchdog_stop();
        reg_persist_disable();
        g_persist_enabled = 0;
    }
    ExitProcess(0);
}

static void toggle_persistence(void) {
    if (!g_persist_enabled) {
        if (!reg_persist_enable()) {
            MessageBoxW(g_hwnd, L"Impossible d'écrire dans le registre Windows.", L"DisViewer",
                        MB_OK | MB_ICONWARNING);
            return;
        }
        g_persist_enabled = 1;
        watchdog_start();
        update_persist_button();
        tray_balloon(L"Le client continue en arrière-plan. Double-cliquez sur l'icône près de l'heure pour rouvrir la fenêtre.");
        ShowWindow(g_hwnd, SW_HIDE);
    } else {
        reg_persist_disable();
        watchdog_stop();
        g_persist_enabled = 0;
        update_persist_button();
        show_main_window();
    }
}

static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_COMMAND:
            switch (LOWORD(wp)) {
                case ID_BTN_QUIT:
                    do_quit();
                    return 0;
                case ID_BTN_PERSIST:
                    toggle_persistence();
                    return 0;
                case ID_TRAY_OPEN:
                    show_main_window();
                    return 0;
                case ID_TRAY_QUIT:
                    do_quit();
                    return 0;
            }
            return 0;
        case WM_CLOSE:
            do_quit();
            return 0;
        case WM_TRAY_MSG:
            if (lp == WM_LBUTTONDBLCLK) {
                show_main_window();
            } else if (lp == WM_RBUTTONUP) {
                HMENU menu = CreatePopupMenu();
                POINT pt;
                AppendMenuW(menu, MF_STRING, ID_TRAY_OPEN, L"Ouvrir la fenêtre");
                AppendMenuW(menu, MF_STRING, ID_TRAY_QUIT, L"Quitter et fermer");
                GetCursorPos(&pt);
                SetForegroundWindow(hwnd);
                TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, pt.x, pt.y, 0, hwnd, NULL);
                DestroyMenu(menu);
                PostMessageW(hwnd, WM_NULL, 0, 0);
            }
            return 0;
        case WM_STATUS_MSG:
            g_conn_state = (int)wp;
            if (g_conn_state != STATUS_STANDBY) g_last_ping = -1;
            update_status_label();
            return 0;
        case WM_PING_MSG:
            g_last_ping = (int)wp;
            update_status_label();
            return 0;
        case WM_POWERBROADCAST:
            /* Retour de veille : on se reconnecte tout de suite. */
            if (wp == PBT_APMRESUMEAUTOMATIC || wp == PBT_APMRESUMESUSPEND ||
                wp == PBT_APMRESUMECRITICAL) {
                start_stream_thread();
                return TRUE;
            }
            break;
        case WM_DESTROY:
            tray_remove();
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static int gui_init(void) {
    WNDCLASSW wc;
    HFONT font;
    HFONT font_bold;
    HWND title;
    HWND btn_quit;
    int w = 400;
    int h = 210;
    int sx;
    int sy;

    g_hinst = GetModuleHandleW(NULL);
    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = g_hinst;
    wc.lpszClassName = L"DisViewerClient";
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.hIcon = LoadIconW(NULL, IDI_APPLICATION);
    if (!RegisterClassW(&wc)) return 0;

    sx = (GetSystemMetrics(SM_CXSCREEN) - w) / 2;
    sy = (GetSystemMetrics(SM_CYSCREEN) - h) / 2;
    g_hwnd = CreateWindowExW(0, L"DisViewerClient", L"DisViewer",
                             WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX, sx, sy, w, h,
                             NULL, NULL, g_hinst, NULL);
    if (!g_hwnd) return 0;

    font = CreateFontW(-15, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                       OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                       DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
    font_bold = CreateFontW(-18, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                            OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                            DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");

    title = CreateWindowExW(0, L"STATIC", L"DisViewer — client", WS_CHILD | WS_VISIBLE, 20, 16, 340,
                            26, g_hwnd, NULL, g_hinst, NULL);
    SendMessageW(title, WM_SETFONT, (WPARAM)font_bold, TRUE);

    g_status_label = CreateWindowExW(0, L"STATIC", L"Connexion au serveur…", WS_CHILD | WS_VISIBLE,
                                     20, 52, 360, 24, g_hwnd, NULL, g_hinst, NULL);
    SendMessageW(g_status_label, WM_SETFONT, (WPARAM)font, TRUE);

    btn_quit = CreateWindowExW(0, L"BUTTON", L"Quitter et fermer",
                               WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON, 20, 120, 150, 34,
                               g_hwnd, (HMENU)(INT_PTR)ID_BTN_QUIT, g_hinst, NULL);
    SendMessageW(btn_quit, WM_SETFONT, (WPARAM)font, TRUE);

    g_btn_persist = CreateWindowExW(0, L"BUTTON", L"Mode persistance",
                                    WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON, 185, 120, 195,
                                    34, g_hwnd, (HMENU)(INT_PTR)ID_BTN_PERSIST, g_hinst, NULL);
    SendMessageW(g_btn_persist, WM_SETFONT, (WPARAM)font, TRUE);

    update_persist_button();
    tray_add();
    update_status_label();
    return 1;
}

static int gui_message_loop(void) {
    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return (int)msg.wParam;
}

/* Flux principal : reste connecte et lit les evenements.
 * "gen" est le numero de cette connexion. Si g_gen change (reveil de
 * l'ordinateur), cette connexion est abandonnee sans toucher au statut. */
static void run_stream(int gen) {
    wchar_t wpath[1024];
    HINTERNET session = NULL;
    HINTERNET conn = NULL;
    HINTERNET req = NULL;
    DWORD status = 0;
    DWORD status_size = sizeof status;
    LineReader reader;
    char buf[2048];
    DWORD n = 0;

    if (gen != g_gen) return;
    to_wide(g_stream_path, wpath, 1024);

    session = WinHttpOpen(L"DisViewer/1.0", WINHTTP_ACCESS_TYPE_NO_PROXY,
                          WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) goto done;
    /* Recevoir 60 s : le serveur envoie un signe de vie toutes les 20 s. */
    WinHttpSetTimeouts(session, 5000, 5000, 5000, 60000);

    conn = WinHttpConnect(session, g_whost, (INTERNET_PORT)g_port, 0);
    if (!conn) goto done;

    req = WinHttpOpenRequest(conn, L"GET", wpath, NULL, WINHTTP_NO_REFERER,
                             WINHTTP_DEFAULT_ACCEPT_TYPES, 0);
    if (!req) goto done;
    WinHttpAddRequestHeaders(req, L"Accept: text/event-stream\r\nCache-Control: no-cache",
                             (DWORD)-1, WINHTTP_ADDREQ_FLAG_ADD);

    if (!WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(req, NULL)) {
        goto done;
    }

    WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                        WINHTTP_HEADER_NAME_BY_INDEX, &status, &status_size,
                        WINHTTP_NO_HEADER_INDEX);
    if (status != 200 || gen != g_gen) goto done;

    g_connected = 1;
    report_status(STATUS_STANDBY);

    reader.len = 0;
    while (WinHttpReadData(req, buf, sizeof buf, &n) && n > 0) {
        feed_lines(&reader, buf, n);
    }

    /* Fin de connexion ou echec : meme chemin pour tous les cas. */
done:
    if (req) WinHttpCloseHandle(req);
    if (conn) WinHttpCloseHandle(conn);
    if (session) WinHttpCloseHandle(session);
    if (gen == g_gen) {
        g_connected = 0;
        report_status(STATUS_RETRY);
    }
}

/* Envoie les infos du client. Rend la duree de l'aller-retour en ms,
 * ou -1 en cas d'echec. */
static int send_status(int idle, const char *caption, int ping) {
    char path[3072];
    wchar_t wpath[3072];
    HINTERNET conn = NULL;
    HINTERNET req = NULL;
    DWORD status = 0;
    DWORD status_size = sizeof status;
    char body[128];
    DWORD n = 0;
    uint64_t t0;
    int rtt = -1;

    if (!g_status_session) return -1;
    if (!build_status_path(path, sizeof path, idle, caption, ping)) return -1;
    if (MultiByteToWideChar(CP_UTF8, 0, path, -1, wpath, 3072) <= 0) return -1;

    t0 = now_ms();
    conn = WinHttpConnect(g_status_session, g_whost, (INTERNET_PORT)g_port, 0);
    if (!conn) return -1;
    req = WinHttpOpenRequest(conn, L"GET", wpath, NULL, WINHTTP_NO_REFERER,
                             WINHTTP_DEFAULT_ACCEPT_TYPES, 0);
    if (!req) {
        WinHttpCloseHandle(conn);
        return -1;
    }
    if (WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
        WinHttpReceiveResponse(req, NULL)) {
        WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &status, &status_size,
                            WINHTTP_NO_HEADER_INDEX);
        WinHttpReadData(req, body, sizeof body, &n);
        if (status == 200) {
            rtt = (int)(now_ms() - t0);
        }
    }
    WinHttpCloseHandle(req);
    WinHttpCloseHandle(conn);
    return rtt;
}

static DWORD WINAPI stream_thread(LPVOID arg) {
    int gen = (int)(intptr_t)arg;
    while (gen == g_gen) {
        run_stream(gen);
        if (gen != g_gen) break;
        sleep_seconds(RETRY_DELAY_SEC);
    }
    return 0;
}

/* Ouvre une nouvelle connexion tout de suite, sans attendre.
 * Utilise au demarrage et au reveil de l'ordinateur. */
static void start_stream_thread(void) {
    int gen = ++g_gen;
    HANDLE h;
    g_connected = 0;
    report_status(STATUS_CONNECTING);
    h = CreateThread(NULL, 0, stream_thread, (LPVOID)(intptr_t)gen, 0, NULL);
    if (h) CloseHandle(h);
}

static DWORD WINAPI status_thread(LPVOID arg) {
    int last_ping = -1;
    (void)arg;
    for (;;) {
        if (g_connected) {
            char caption[512];
            int idle;
            int rtt;
            idle = get_idle_seconds();
            get_active_caption(caption, sizeof caption);
            rtt = send_status(idle, caption, last_ping);
            last_ping = (rtt >= 0) ? rtt : -1;
            if (rtt >= 0 && g_hwnd) PostMessageW(g_hwnd, WM_PING_MSG, (WPARAM)rtt, 0);
        } else {
            last_ping = -1;
        }
        sleep_seconds(STATUS_INTERVAL_SEC);
    }
    return 0;
}

static int win_main(int argc, char **argv) {
    Options o;
    HANDLE mutex;

    parse_args(argc, argv, &o);
    if (o.help || o.bad) {
        MessageBoxW(NULL,
                    L"Usage : disviewer-client.exe -server http://ADRESSE:3000 [-name NOM]",
                    L"DisViewer", MB_OK | MB_ICONINFORMATION);
        return o.bad ? 1 : 0;
    }
    if (!init_client(&o)) {
        wchar_t msg[600];
        wchar_t wurl[300];
        to_wide(o.server, wurl, 300);
        swprintf(msg, 600,
                 L"Adresse refusée : %ls\n\nUtilise une adresse http://, par exemple http://192.168.1.10:3000",
                 wurl);
        MessageBoxW(NULL, msg, L"DisViewer", MB_OK | MB_ICONWARNING);
        return 1;
    }

    GetModuleFileNameW(NULL, g_exe_path, MAX_PATH);
    to_wide(o.server, w_server, 512);
    w_name[0] = 0;
    if (o.name && *o.name) to_wide(o.name, w_name, 256);

    if (o.watchdog_pid > 0) return run_watchdog((DWORD)o.watchdog_pid);

    /* Une seule instance a la fois. Le nom du mutex vient du Builder
       (DEFAULT_MUTEX). Le mutex reste ouvert jusqu'a la fin. */
    {
        wchar_t mname[128] = L"Local\\";
        to_wide(DEFAULT_MUTEX, mname + 6, 128 - 6);
        mutex = CreateMutexW(NULL, TRUE, mname);
        if (mutex && GetLastError() == ERROR_ALREADY_EXISTS) {
            CloseHandle(mutex);
            return 0;
        }
    }

    g_persist_enabled = reg_persist_present();
    to_wide(g_host, g_whost, 256);
    g_status_session = WinHttpOpen(L"DisViewer/1.0", WINHTTP_ACCESS_TYPE_NO_PROXY,
                                   WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (g_status_session) {
        WinHttpSetTimeouts(g_status_session, 2000, 2000, 2000, 4000);
    }

    if (!gui_init()) {
        MessageBoxW(NULL, L"Impossible de créer la fenêtre.", L"DisViewer", MB_OK | MB_ICONERROR);
        return 1;
    }

    if (g_persist_enabled) watchdog_start();

    start_stream_thread();
    {
        HANDLE h = CreateThread(NULL, 0, status_thread, NULL, 0, NULL);
        if (h) CloseHandle(h);
    }

    if (o.tray) ShowWindow(g_hwnd, SW_HIDE);

    return gui_message_loop();
}

int main(int argc, char **argv) {
    return win_main(argc, argv);
}
