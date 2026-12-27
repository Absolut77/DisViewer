/*
 * DisViewer - client executable.
 *
 * Se connecte au serveur web DisViewer et reste en attente d'ordres.
 * Envoie au serveur, toutes les 2 s : nom d'utilisateur, temps d'inactivite,
 * titre de la fenetre active et ping (aller-retour de la requete).
 * Aucune dependance externe :
 *   - Windows        : WinHTTP + API Windows (winhttp.dll, user32, kernel32).
 *   - Linux / macOS  : sockets BSD + pthreads.
 *
 * Compilation :
 *   Windows : gcc -Os -s -o disviewer-client.exe main.c -lwinhttp
 *   Linux   : cc  -Os -s -pthread -o disviewer-client main.c
 *
 * Utilisation :
 *   disviewer-client -server http://ADRESSE:3000 [-name NOM]
 *   (ou variable d'environnement DISVIEWER_SERVER)
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winhttp.h>
#else
#include <netdb.h>
#include <pthread.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
#endif

#if defined(__x86_64__) || defined(_M_X64)
#define ARCH_NAME "amd64"
#elif defined(__aarch64__) || defined(_M_ARM64)
#define ARCH_NAME "arm64"
#elif defined(__i386__) || defined(_M_IX86)
#define ARCH_NAME "386"
#else
#define ARCH_NAME "unknown"
#endif

#define DEFAULT_SERVER "http://localhost:3000"
#define RETRY_DELAY_SEC 2
#define STATUS_INTERVAL_SEC 2
#define LINE_MAX_LEN 8192

/* Etat partage entre le thread du flux et la boucle de statut. */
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
#ifdef _WIN32
    Sleep((DWORD)seconds * 1000);
#else
    sleep((unsigned)seconds);
#endif
}

static uint64_t now_ms(void) {
#ifdef _WIN32
    return (uint64_t)GetTickCount64();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
#endif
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
#ifdef _WIN32
    DWORD n = (DWORD)len;
    if (GetComputerNameA(out, &n) && n > 0) {
        out[n] = 0;
        return 1;
    }
#else
    if (gethostname(out, len) == 0) {
        out[len - 1] = 0;
        return 1;
    }
#endif
    return 0;
}

static void get_user_name(char *out, size_t len) {
    out[0] = 0;
#ifdef _WIN32
    {
        DWORD n = GetEnvironmentVariableA("USERNAME", out, (DWORD)len);
        if (n == 0 || n >= len) out[0] = 0;
    }
#else
    {
        const char *u = getenv("USER");
        if (!u || !*u) u = getenv("LOGNAME");
        if (u) snprintf(out, len, "%s", u);
    }
#endif
}

/* Nom de systeme lisible : "Windows 11", "Windows 10", "Linux", "macOS". */
#ifdef _WIN32
typedef struct {
    ULONG dwOSVersionInfoSize;
    ULONG dwMajorVersion;
    ULONG dwMinorVersion;
    ULONG dwBuildNumber;
    ULONG dwPlatformId;
    WCHAR szCSDVersion[128];
} OsVersionInfoW;
typedef LONG(WINAPI *RtlGetVersionFn)(OsVersionInfoW *);
#endif

static void get_os_name(char *out, size_t outlen) {
#ifdef _WIN32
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
#elif defined(__APPLE__)
    snprintf(out, outlen, "macOS");
#else
    snprintf(out, outlen, "Linux");
#endif
}

/* Secondes depuis la derniere action souris/clavier. -1 si indisponible. */
static int get_idle_seconds(void) {
#ifdef _WIN32
    LASTINPUTINFO lii;
    lii.cbSize = sizeof lii;
    if (!GetLastInputInfo(&lii)) return -1;
    {
        DWORD diff = GetTickCount() - lii.dwTime;
        return (int)(diff / 1000);
    }
#else
    return -1;
#endif
}

/* Titre de la fenetre active, en UTF-8. Vide si indisponible. */
static void get_active_caption(char *out, size_t outlen) {
    out[0] = 0;
#ifndef _WIN32
    (void)outlen;
#endif
#ifdef _WIN32
    {
        HWND hwnd = GetForegroundWindow();
        wchar_t wtitle[128];
        int n;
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
#endif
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
/* Windows : WinHTTP                                                   */
/* ------------------------------------------------------------------ */

#ifdef _WIN32

static HINTERNET g_status_session = NULL;
static wchar_t g_whost[256];

static void to_wide(const char *src, wchar_t *dst, int dstlen) {
    if (MultiByteToWideChar(CP_UTF8, 0, src, -1, dst, dstlen) <= 0) dst[0] = 0;
}

static BOOL WINAPI on_ctrl(DWORD type) {
    if (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT || type == CTRL_CLOSE_EVENT) {
        printf("\nArret du client.\n");
        fflush(stdout);
        ExitProcess(0);
    }
    return FALSE;
}

static void run_stream(void) {
    wchar_t wpath[1024];
    HINTERNET session = NULL;
    HINTERNET conn = NULL;
    HINTERNET req = NULL;
    DWORD status = 0;
    DWORD status_size = sizeof status;
    LineReader reader;
    char buf[2048];
    DWORD n = 0;

    to_wide(g_stream_path, wpath, 1024);

    session = WinHttpOpen(L"DisViewer/1.0", WINHTTP_ACCESS_TYPE_NO_PROXY,
                          WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) {
        printf("Erreur WinHTTP (%lu)\n", (unsigned long)GetLastError());
        return;
    }
    /* Recevoir 60 s : le serveur envoie un signe de vie toutes les 20 s. */
    WinHttpSetTimeouts(session, 5000, 5000, 5000, 60000);

    conn = WinHttpConnect(session, g_whost, (INTERNET_PORT)g_port, 0);
    if (!conn) {
        printf("Impossible de joindre %s:%d (%lu)\n", g_host, g_port, (unsigned long)GetLastError());
        WinHttpCloseHandle(session);
        return;
    }

    req = WinHttpOpenRequest(conn, L"GET", wpath, NULL, WINHTTP_NO_REFERER,
                             WINHTTP_DEFAULT_ACCEPT_TYPES, 0);
    if (!req) {
        printf("Erreur WinHTTP (%lu)\n", (unsigned long)GetLastError());
        WinHttpCloseHandle(conn);
        WinHttpCloseHandle(session);
        return;
    }
    WinHttpAddRequestHeaders(req, L"Accept: text/event-stream\r\nCache-Control: no-cache",
                             (DWORD)-1, WINHTTP_ADDREQ_FLAG_ADD);

    if (!WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                            WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(req, NULL)) {
        printf("Connexion impossible a %s:%d (%lu)\n", g_host, g_port, (unsigned long)GetLastError());
        goto cleanup;
    }

    WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                        WINHTTP_HEADER_NAME_BY_INDEX, &status, &status_size,
                        WINHTTP_NO_HEADER_INDEX);
    if (status != 200) {
        printf("Le serveur a repondu HTTP %lu\n", (unsigned long)status);
        goto cleanup;
    }

    printf("Connecte au serveur. En attente d'ordres...\n");
    fflush(stdout);
    g_connected = 1;

    reader.len = 0;
    for (;;) {
        if (!WinHttpReadData(req, buf, sizeof buf, &n)) {
            printf("Connexion perdue (%lu)\n", (unsigned long)GetLastError());
            break;
        }
        if (n == 0) {
            printf("Connexion fermee par le serveur\n");
            break;
        }
        feed_lines(&reader, buf, n);
    }
    g_connected = 0;

cleanup:
    WinHttpCloseHandle(req);
    WinHttpCloseHandle(conn);
    WinHttpCloseHandle(session);
}

/* Envoie les infos du client. Rend la duree de l'aller-retour en ms,
 * ou -1 en cas d'echec. */
static int send_status(int idle, const char *caption, int ping) {
    char enc_user[256];
    char enc_caption[1536];
    char path[3072];
    wchar_t wpath[3072];
    HINTERNET conn = NULL;
    HINTERNET req = NULL;
    DWORD status = 0;
    DWORD status_size = sizeof status;
    char body[128];
    DWORD n = 0;
    uint64_t t0;
    int len;
    int rtt = -1;

    if (!g_status_session) return -1;
    url_encode(g_user, enc_user, sizeof enc_user);
    url_encode(caption, enc_caption, sizeof enc_caption);

    len = snprintf(path, sizeof path, "/api/client/status?id=%s&user=%s&idle=%d&caption=%s",
                   g_id, enc_user, idle, enc_caption);
    if (len <= 0 || (size_t)len >= sizeof path) return -1;
    if (ping >= 0 && (size_t)len + 16 < sizeof path) {
        snprintf(path + len, sizeof path - (size_t)len, "&ping=%d", ping);
    }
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
    if (WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                           WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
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

#else /* Linux / macOS : sockets BSD */

static void on_signal(int sig) {
    (void)sig;
    /* write() seulement : sur, depuis un gestionnaire de signal. */
    if (write(1, "\nArret du client.\n", 18) < 0) {
        /* rien a faire */
    }
    _exit(0);
}

static void run_stream(void) {
    struct addrinfo hints;
    struct addrinfo *res = NULL;
    struct addrinfo *ai;
    char portstr[16];
    char request[2048];
    char head[4096];
    char buf[2048];
    char statusline[128];
    size_t hlen = 0;
    size_t sep = 0;
    int fd = -1;
    int reqlen;
    LineReader reader;

    snprintf(portstr, sizeof portstr, "%d", g_port);
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(g_host, portstr, &hints, &res) != 0) {
        printf("Impossible de trouver %s\n", g_host);
        return;
    }
    for (ai = res; ai; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) continue;
        if (connect(fd, ai->ai_addr, ai->ai_addrlen) == 0) break;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    if (fd < 0) {
        printf("Connexion impossible a %s:%d\n", g_host, g_port);
        return;
    }

    reqlen = snprintf(request, sizeof request,
                      "GET %s HTTP/1.1\r\n"
                      "Host: %s:%d\r\n"
                      "Accept: text/event-stream\r\n"
                      "Cache-Control: no-cache\r\n"
                      "Connection: keep-alive\r\n\r\n",
                      g_stream_path, g_host, g_port);
    if (send(fd, request, (size_t)reqlen, 0) != reqlen) {
        close(fd);
        return;
    }

    /* Lire l'entete HTTP jusqu'a la ligne vide. */
    while (hlen + 1 < sizeof head) {
        ssize_t n = recv(fd, head + hlen, sizeof head - 1 - hlen, 0);
        char *p;
        if (n <= 0) {
            close(fd);
            printf("Connexion impossible a %s:%d\n", g_host, g_port);
            return;
        }
        hlen += (size_t)n;
        head[hlen] = 0;
        p = strstr(head, "\r\n\r\n");
        if (p) {
            sep = (size_t)(p - head) + 4;
            break;
        }
    }
    if (sep == 0) {
        close(fd);
        printf("Reponse invalide du serveur\n");
        return;
    }

    {
        size_t ll = strcspn(head, "\r\n");
        if (ll >= sizeof statusline) ll = sizeof statusline - 1;
        memcpy(statusline, head, ll);
        statusline[ll] = 0;
    }
    if (strncmp(statusline, "HTTP/1.", 7) != 0 || strstr(statusline, " 200") == NULL) {
        printf("Le serveur a repondu : %s\n", statusline);
        close(fd);
        return;
    }

    printf("Connecte au serveur. En attente d'ordres...\n");
    fflush(stdout);
    g_connected = 1;

    reader.len = 0;
    feed_lines(&reader, head + sep, hlen - sep);
    for (;;) {
        ssize_t n = recv(fd, buf, sizeof buf, 0);
        if (n <= 0) break;
        feed_lines(&reader, buf, (size_t)n);
    }
    close(fd);
    g_connected = 0;
    printf("Connexion perdue\n");
}

/* Envoie les infos du client. Rend la duree de l'aller-retour en ms,
 * ou -1 en cas d'echec. Sous Linux/macOS : inactivite et fenetre vide. */
static int send_status(int idle, const char *caption, int ping) {
    struct addrinfo hints;
    struct addrinfo *res = NULL;
    struct addrinfo *ai;
    char portstr[16];
    char enc_user[256];
    char path[3072];
    char request[4096];
    char response[256];
    int fd = -1;
    int len;
    int reqlen;
    uint64_t t0;
    ssize_t n;
    int rtt = -1;

    (void)caption;
    url_encode(g_user, enc_user, sizeof enc_user);
    len = snprintf(path, sizeof path, "/api/client/status?id=%s&user=%s&idle=%d&caption=",
                   g_id, enc_user, idle);
    if (len <= 0 || (size_t)len >= sizeof path) return -1;
    if (ping >= 0 && (size_t)len + 16 < sizeof path) {
        snprintf(path + len, sizeof path - (size_t)len, "&ping=%d", ping);
    }

    snprintf(portstr, sizeof portstr, "%d", g_port);
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(g_host, portstr, &hints, &res) != 0) return -1;

    t0 = now_ms();
    for (ai = res; ai; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) continue;
        if (connect(fd, ai->ai_addr, ai->ai_addrlen) == 0) break;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    if (fd < 0) return -1;

    reqlen = snprintf(request, sizeof request,
                      "GET %s HTTP/1.1\r\nHost: %s:%d\r\nConnection: close\r\n\r\n",
                      path, g_host, g_port);
    if (reqlen <= 0 || (size_t)reqlen >= sizeof request) {
        close(fd);
        return -1;
    }
    if (send(fd, request, (size_t)reqlen, 0) != reqlen) {
        close(fd);
        return -1;
    }
    n = recv(fd, response, sizeof response - 1, 0);
    close(fd);
    if (n <= 0) return -1;
    response[n] = 0;
    if (strncmp(response, "HTTP/1.", 7) != 0 || strstr(response, " 200") == NULL) return -1;
    rtt = (int)(now_ms() - t0);
    return rtt;
}

#endif

/* ------------------------------------------------------------------ */
/* Boucles : flux (thread) + statut (thread principal)                 */
/* ------------------------------------------------------------------ */

#ifdef _WIN32
static DWORD WINAPI stream_thread(LPVOID arg) {
    (void)arg;
#else
static void *stream_thread(void *arg) {
    (void)arg;
#endif
    for (;;) {
        run_stream();
        g_connected = 0;
        printf("Nouvelle tentative dans %d s...\n", RETRY_DELAY_SEC);
        fflush(stdout);
        sleep_seconds(RETRY_DELAY_SEC);
    }
#ifndef _WIN32
    return NULL;
#endif
}

static void status_loop(void) {
    int last_ping = -1;
    for (;;) {
        if (g_connected) {
            char caption[512];
            int idle;
            int rtt;
            idle = get_idle_seconds();
            get_active_caption(caption, sizeof caption);
            rtt = send_status(idle, caption, last_ping);
            last_ping = (rtt >= 0) ? rtt : -1;
        } else {
            last_ping = -1;
        }
        sleep_seconds(STATUS_INTERVAL_SEC);
    }
}

/* ------------------------------------------------------------------ */
/* Programme principal                                                 */
/* ------------------------------------------------------------------ */

static void usage(const char *prog) {
    printf("DisViewer - client executable\n");
    printf("Usage : %s -server http://ADRESSE:3000 [-name NOM]\n", prog);
    printf("  -server  adresse du serveur web (ou variable DISVIEWER_SERVER)\n");
    printf("  -name    nom affiche dans l'interface (defaut : nom de l'ordinateur)\n");
}

/* Lit http://hote[:port]. Refuse tout le reste. */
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

int main(int argc, char **argv) {
    const char *server = getenv("DISVIEWER_SERVER");
    const char *name_arg = NULL;
    char name[128];
    char os_name[40];
    char enc_name[512];
    char enc_os[128];
    int i;

#ifdef _WIN32
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCtrlHandler(on_ctrl, TRUE);
#else
    {
        struct sigaction sa;
        memset(&sa, 0, sizeof sa);
        sa.sa_handler = on_signal;
        sigemptyset(&sa.sa_mask);
        sigaction(SIGINT, &sa, NULL);
        sigaction(SIGTERM, &sa, NULL);
        signal(SIGPIPE, SIG_IGN);
    }
#endif

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-server") == 0 && i + 1 < argc) {
            server = argv[++i];
        } else if (strcmp(argv[i], "-name") == 0 && i + 1 < argc) {
            name_arg = argv[++i];
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            usage(argv[0]);
            return 0;
        } else {
            usage(argv[0]);
            return 1;
        }
    }
    if (!server || !*server) server = DEFAULT_SERVER;

    if (!parse_server_url(server, g_host, sizeof g_host, &g_port)) {
        printf("Adresse refusee : %s\n", server);
        printf("Utilise une adresse http://, par exemple http://192.168.1.10:3000\n");
        return 1;
    }

    if (name_arg && *name_arg) {
        snprintf(name, sizeof name, "%s", name_arg);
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

    printf("DisViewer - client \"%s\" (id %s)\n", name, g_id);
    printf("Serveur : %s\n", server);
    fflush(stdout);

#ifdef _WIN32
    to_wide(g_host, g_whost, 256);
    g_status_session = WinHttpOpen(L"DisViewer/1.0", WINHTTP_ACCESS_TYPE_NO_PROXY,
                                   WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (g_status_session) {
        WinHttpSetTimeouts(g_status_session, 2000, 2000, 2000, 4000);
    }
    CreateThread(NULL, 0, stream_thread, NULL, 0, NULL);
#else
    {
        pthread_t th;
        pthread_create(&th, NULL, stream_thread, NULL);
    }
#endif

    status_loop();
    return 0;
}
