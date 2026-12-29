/* Options de la ligne de commande, chemins locaux et configuration (agent.ini). */
#include "client.h"
#include <stdarg.h>

Client g_client;
HANDLE g_stop_event = NULL;
HANDLE g_wake_event = NULL;

/* Port en chiffres seulement (1 a 65535). Rend 0 si invalide. */
static int parse_port(const char *s, size_t len, int *port) {
    int value = 0;
    size_t i;

    if (len == 0 || len > 5) return 0;
    for (i = 0; i < len; i++) {
        if (s[i] < '0' || s[i] > '9') return 0;
        value = value * 10 + (s[i] - '0');
    }
    if (value < 1 || value > 65535) return 0;
    *port = value;
    return 1;
}

/* https://ADRESSE[:PORT] ou http://ADRESSE[:PORT] -> host + port + tls.
 * Rend 0 si l'adresse est refusee. */
int parse_server_url(const char *url, char *host, size_t hostlen, int *port, int *tls) {
    const char *p = url;
    const char *end;
    const char *colon;
    size_t hl;

    if (strncmp(p, "https://", 8) == 0) {
        *tls = 1;
        p += 8;
    } else if (strncmp(p, "http://", 7) == 0) {
        *tls = 0;
        p += 7;
    } else {
        return 0;
    }
    end = p + strcspn(p, "/?#");
    colon = memchr(p, ':', (size_t)(end - p));
    if (colon) {
        hl = (size_t)(colon - p);
        if (!parse_port(colon + 1, (size_t)(end - colon - 1), port)) return 0;
    } else {
        hl = (size_t)(end - p);
        *port = *tls ? 443 : 80;
    }
    if (hl == 0 || hl >= hostlen) return 0;
    memcpy(host, p, hl);
    host[hl] = 0;
    return 1;
}

static void copy_w(wchar_t *dst, size_t dstn, const wchar_t *src) {
    if (dstn == 0) return;
    wcsncpy(dst, src ? src : L"", dstn - 1);
    dst[dstn - 1] = 0;
}

void parse_args(Options *o) {
    int argc = 0, i;
    LPWSTR *argv;

    memset(o, 0, sizeof *o);
    argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv) return;
    for (i = 1; i < argc; i++) {
        const wchar_t *a = argv[i];
        if (wcscmp(a, L"-service") == 0) {
            o->mode = MODE_SERVICE;
        } else if (wcscmp(a, L"-console") == 0) {
            o->mode = MODE_CONSOLE;
        } else if (wcscmp(a, L"-enroll") == 0) {
            o->mode = MODE_ENROLL;
        } else if (wcscmp(a, L"-import") == 0 && i + 1 < argc) {
            o->mode = MODE_IMPORT;
            copy_w(o->arg1, 2048, argv[++i]);
        } else if (wcscmp(a, L"-install") == 0) {
            o->mode = MODE_INSTALL;
        } else if (wcscmp(a, L"-uninstall") == 0) {
            o->mode = MODE_UNINSTALL;
        } else if (wcscmp(a, L"-version") == 0) {
            o->mode = MODE_VERSION;
        } else if (wcscmp(a, L"-h") == 0 || wcscmp(a, L"--help") == 0) {
            o->mode = MODE_HELP;
        } else if (wcscmp(a, L"-banner") == 0 && i + 3 < argc) {
            o->mode = MODE_BANNER;
            copy_w(o->arg1, 2048, argv[++i]);
            copy_w(o->arg2, 512, argv[++i]);
            copy_w(o->arg3, 512, argv[++i]);
        } else if (wcscmp(a, L"-message") == 0 && i + 1 < argc) {
            o->mode = MODE_MESSAGE;
            copy_w(o->arg1, 2048, argv[++i]);
        } else if (wcscmp(a, L"-apply-update") == 0 && i + 3 < argc) {
            o->mode = MODE_APPLY_UPDATE;
            copy_w(o->arg1, 2048, argv[++i]);
            copy_w(o->arg2, 512, argv[++i]);
            copy_w(o->arg3, 512, argv[++i]);
        } else if (wcscmp(a, L"-server") == 0 && i + 1 < argc) {
            copy_w(o->server, 512, argv[++i]);
        } else if (wcscmp(a, L"-token") == 0 && i + 1 < argc) {
            copy_w(o->token, 256, argv[++i]);
        } else if (wcscmp(a, L"-name") == 0 && i + 1 < argc) {
            copy_w(o->name, 128, argv[++i]);
        } else {
            o->bad = 1;
        }
    }
    LocalFree(argv);
    if (!o->server[0]) {
        wchar_t env[512];
        DWORD n = GetEnvironmentVariableW(L"DISVIEWER_SERVER", env, 512);
        if (n > 0 && n < 512) copy_w(o->server, 512, env);
        else to_wide(DEFAULT_SERVER, o->server, 512);
    }
    if (!o->token[0]) {
        wchar_t env[256];
        DWORD n = GetEnvironmentVariableW(L"DISVIEWER_TOKEN", env, 256);
        if (n > 0 && n < 256) copy_w(o->token, 256, env);
    }
    if (!o->name[0]) {
        wchar_t env[128];
        DWORD n = GetEnvironmentVariableW(L"DISVIEWER_NAME", env, 128);
        if (n > 0 && n < 128) copy_w(o->name, 128, env);
    }
}

int client_paths_init(void) {
    wchar_t base[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"ProgramData", base, MAX_PATH);

    if (n == 0 || n >= MAX_PATH) copy_w(base, MAX_PATH, L"C:\\ProgramData");
    GetModuleFileNameW(NULL, g_client.exe_path, MAX_PATH);
    swprintf(g_client.data_dir, MAX_PATH, L"%ls\\DisViewer", base);
    CreateDirectoryW(g_client.data_dir, NULL);
    swprintf(g_client.cfg_path, MAX_PATH, L"%ls\\agent.ini", g_client.data_dir);
    swprintf(g_client.cert_path, MAX_PATH, L"%ls\\agent.crt", g_client.data_dir);
    return 1;
}

/* ----------------------- Journal local (poste) ----------------------- */

void journal_write(const char *fmt, ...) {
    wchar_t file[MAX_PATH];
    SYSTEMTIME st;
    HANDLE h;
    char line[1400];
    int len;
    va_list ap;
    DWORD wrote = 0;

    if (!g_client.data_dir[0]) return;
    swprintf(file, MAX_PATH, L"%ls\\journal.log", g_client.data_dir);
    h = CreateFileW(file, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_ALWAYS,
                    FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return;
    GetLocalTime(&st);
    len = snprintf(line, sizeof line, "%04d-%02d-%02d %02d:%02d:%02d | pid %lu | ", st.wYear, st.wMonth, st.wDay,
                   st.wHour, st.wMinute, st.wSecond, (unsigned long)GetCurrentProcessId());
    if (len < 0) len = 0;
    if ((size_t)len < sizeof line) {
        va_start(ap, fmt);
        vsnprintf(line + len, sizeof line - (size_t)len, fmt, ap);
        va_end(ap);
    }
    line[sizeof line - 2] = 0;
    strncat(line, "\r\n", sizeof line - strlen(line) - 1);
    WriteFile(h, line, (DWORD)strlen(line), &wrote, NULL);
    CloseHandle(h);
}

void print_cli(const char *fmt, ...) {
    static int attached = 0;
    char buf[1200];
    va_list ap;

    if (!attached) {
        attached = 1;
        AttachConsole(ATTACH_PARENT_PROCESS);
    }
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    buf[sizeof buf - 1] = 0;
    {
        HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
        DWORD wrote = 0;
        if (out && out != INVALID_HANDLE_VALUE) {
            char line[1300];
            int n = snprintf(line, sizeof line, "%s\r\n", buf);
            if (n > 0) WriteFile(out, line, (DWORD)n, &wrote, NULL);
        }
    }
    journal_write("%s", buf);
}

/* ----------------------- Configuration agent.ini ----------------------- */

static void trim_crlf(char *s) {
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == '\r' || s[n - 1] == '\n' || s[n - 1] == ' ' || s[n - 1] == '\t')) s[--n] = 0;
}

int client_load_config(void) {
    HANDLE h;
    char buf[16384];
    DWORD got = 0;
    char *line, *next;
    char name[128];

    memset(g_client.server, 0, sizeof g_client.server);
    memset(g_client.id, 0, sizeof g_client.id);
    memset(g_client.name, 0, sizeof g_client.name);
    memset(g_client.mutex, 0, sizeof g_client.mutex);
    memset(g_client.cert_container, 0, sizeof g_client.cert_container);
    snprintf(g_client.consent_mode, sizeof g_client.consent_mode, "visible");
    snprintf(g_client.min_version, sizeof g_client.min_version, "%s", MIN_VERSION);

    h = CreateFileW(g_client.cfg_path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    if (!ReadFile(h, buf, sizeof buf - 1, &got, NULL)) {
        CloseHandle(h);
        return 0;
    }
    CloseHandle(h);
    buf[got] = 0;

    line = buf;
    while (line && *line) {
        next = strchr(line, '\n');
        if (next) *next++ = 0;
        trim_crlf(line);
        if (strncmp(line, "server=", 7) == 0) {
            snprintf(g_client.server, sizeof g_client.server, "%s", line + 7);
        } else if (strncmp(line, "id=", 3) == 0) {
            snprintf(g_client.id, sizeof g_client.id, "%s", line + 3);
        } else if (strncmp(line, "name=", 5) == 0) {
            snprintf(g_client.name, sizeof g_client.name, "%s", line + 5);
        } else if (strncmp(line, "mutex=", 6) == 0) {
            snprintf(g_client.mutex, sizeof g_client.mutex, "%s", line + 6);
        } else if (strncmp(line, "container=", 10) == 0) {
            to_wide(line + 10, g_client.cert_container, 80);
        }
        line = next;
    }

    if (!g_client.id[0] || !g_client.server[0]) return 0;
    if (!g_client.mutex[0]) snprintf(g_client.mutex, sizeof g_client.mutex, "%s", DEFAULT_MUTEX);
    if (!g_client.cert_container[0]) {
        char cname[80];
        snprintf(cname, sizeof cname, "DisViewerAgent-%s", g_client.id);
        to_wide(cname, g_client.cert_container, 80);
    }
    if (!g_client.name[0]) {
        if (!get_host_name(name, sizeof name)) snprintf(name, sizeof name, "poste");
        snprintf(g_client.name, sizeof g_client.name, "%s", name);
    }
    if (!parse_server_url(g_client.server, g_client.host, sizeof g_client.host, &g_client.port, &g_client.tls)) return 0;
    if (TLS_PIN[0] && !g_client.tls) return 0;
    to_wide(g_client.host, g_client.whost, 256);
    to_wide(g_client.server, g_client.w_server, 512);
    to_wide(g_client.name, g_client.w_name, 256);
    get_user_name(g_client.user, sizeof g_client.user);
    return 1;
}

int client_save_config(void) {
    char buf[8192];
    int len;
    HANDLE h;
    DWORD wrote = 0;
    char container[160];

    wide_to_utf8(g_client.cert_container, container, sizeof container);
    len = snprintf(buf, sizeof buf, "server=%s\nid=%s\nname=%s\nmutex=%s\ncontainer=%s\n", g_client.server,
                   g_client.id, g_client.name, g_client.mutex, container);
    if (len <= 0 || (size_t)len >= sizeof buf) return 0;
    h = CreateFileW(g_client.cfg_path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    if (!WriteFile(h, buf, (DWORD)len, &wrote, NULL) || wrote != (DWORD)len) {
        CloseHandle(h);
        return 0;
    }
    CloseHandle(h);
    return 1;
}
