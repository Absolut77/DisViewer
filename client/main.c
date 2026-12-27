/*
 * DisViewer - client executable.
 *
 * Se connecte au serveur web DisViewer et reste en attente d'ordres.
 * Aucune dependance externe :
 *   - Windows        : WinHTTP (winhttp.dll, fourni avec Windows).
 *   - Linux / macOS  : sockets BSD.
 *
 * Compilation :
 *   Windows : gcc -Os -s -o disviewer-client.exe client.c -lwinhttp
 *   Linux   : cc  -Os -s -o disviewer-client client.c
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
#include <signal.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
#endif

#ifdef _WIN32
#define OS_NAME "windows"
#elif defined(__APPLE__)
#define OS_NAME "macos"
#else
#define OS_NAME "linux"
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
#define LINE_MAX_LEN 8192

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

/* Meme identifiant entre deux lancements, pour que l'interface retrouve
 * l'entree du client. */
static void make_id(const char *name, char *out, size_t outlen) {
    static const char hexd[] = "0123456789abcdef";
    char user[128];
    char lname[256];
    char luser[128];
    uint64_t h = 14695981039346656037ULL;
    size_t i;

    if (outlen < 17) {
        if (outlen) out[0] = 0;
        return;
    }
    get_user_name(user, sizeof user);
    copy_lower(name, lname, sizeof lname);
    copy_lower(user, luser, sizeof luser);

    h = fnv1a(h, lname);
    h = fnv1a(h, "|");
    h = fnv1a(h, luser);
    h = fnv1a(h, "|");
    h = fnv1a(h, OS_NAME);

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
/* Connexion au serveur                                                */
/* ------------------------------------------------------------------ */

#ifdef _WIN32

static BOOL WINAPI on_ctrl(DWORD type) {
    if (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT || type == CTRL_CLOSE_EVENT) {
        printf("\nArret du client.\n");
        fflush(stdout);
        ExitProcess(0);
    }
    return FALSE;
}

static void to_wide(const char *src, wchar_t *dst, int dstlen) {
    if (MultiByteToWideChar(CP_UTF8, 0, src, -1, dst, dstlen) <= 0) dst[0] = 0;
}

/* Se connecte et lit le flux. Rend 1 si la connexion a ete perdue apres
 * avoir ete etablie, 0 sinon. */
static int run_stream(const char *host, int port, const char *path) {
    wchar_t whost[256];
    wchar_t wpath[1024];
    HINTERNET session = NULL;
    HINTERNET conn = NULL;
    HINTERNET req = NULL;
    DWORD status = 0;
    DWORD status_size = sizeof status;
    LineReader reader;
    char buf[2048];
    DWORD n = 0;
    int was_connected = 0;

    to_wide(host, whost, 256);
    to_wide(path, wpath, 1024);

    session = WinHttpOpen(L"DisViewer/1.0", WINHTTP_ACCESS_TYPE_NO_PROXY,
                          WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) {
        printf("Erreur WinHTTP (%lu)\n", (unsigned long)GetLastError());
        return 0;
    }
    /* Recevoir 60 s : le serveur envoie un signe de vie toutes les 20 s. */
    WinHttpSetTimeouts(session, 5000, 5000, 5000, 60000);

    conn = WinHttpConnect(session, whost, (INTERNET_PORT)port, 0);
    if (!conn) {
        printf("Impossible de joindre %s:%d (%lu)\n", host, port, (unsigned long)GetLastError());
        WinHttpCloseHandle(session);
        return 0;
    }

    req = WinHttpOpenRequest(conn, L"GET", wpath, NULL, WINHTTP_NO_REFERER,
                             WINHTTP_DEFAULT_ACCEPT_TYPES, 0);
    if (!req) {
        printf("Erreur WinHTTP (%lu)\n", (unsigned long)GetLastError());
        WinHttpCloseHandle(conn);
        WinHttpCloseHandle(session);
        return 0;
    }
    WinHttpAddRequestHeaders(req, L"Accept: text/event-stream\r\nCache-Control: no-cache",
                             (DWORD)-1, WINHTTP_ADDREQ_FLAG_ADD);

    if (!WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                            WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(req, NULL)) {
        printf("Connexion impossible a %s:%d (%lu)\n", host, port, (unsigned long)GetLastError());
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
    was_connected = 1;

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

cleanup:
    WinHttpCloseHandle(req);
    WinHttpCloseHandle(conn);
    WinHttpCloseHandle(session);
    return was_connected;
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

static int run_stream(const char *host, int port, const char *path) {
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
    int was_connected = 0;
    LineReader reader;

    snprintf(portstr, sizeof portstr, "%d", port);
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, portstr, &hints, &res) != 0) {
        printf("Impossible de trouver %s\n", host);
        return 0;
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
        printf("Connexion impossible a %s:%d\n", host, port);
        return 0;
    }

    reqlen = snprintf(request, sizeof request,
                      "GET %s HTTP/1.1\r\n"
                      "Host: %s:%d\r\n"
                      "Accept: text/event-stream\r\n"
                      "Cache-Control: no-cache\r\n"
                      "Connection: keep-alive\r\n\r\n",
                      path, host, port);
    if (send(fd, request, (size_t)reqlen, 0) != reqlen) {
        close(fd);
        return 0;
    }

    /* Lire l'entete HTTP jusqu'a la ligne vide. */
    while (hlen + 1 < sizeof head) {
        ssize_t n = recv(fd, head + hlen, sizeof head - 1 - hlen, 0);
        char *p;
        if (n <= 0) {
            close(fd);
            printf("Connexion impossible a %s:%d\n", host, port);
            return 0;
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
        return 0;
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
        return 0;
    }

    printf("Connecte au serveur. En attente d'ordres...\n");
    fflush(stdout);
    was_connected = 1;

    reader.len = 0;
    feed_lines(&reader, head + sep, hlen - sep);
    for (;;) {
        ssize_t n = recv(fd, buf, sizeof buf, 0);
        if (n <= 0) break;
        feed_lines(&reader, buf, (size_t)n);
    }
    close(fd);
    printf("Connexion perdue\n");
    return was_connected;
}

#endif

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
    char host[256];
    char name[128];
    char id[32];
    char enc_name[512];
    char path[1024];
    int port = 80;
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

    if (!parse_server_url(server, host, sizeof host, &port)) {
        printf("Adresse refusee : %s\n", server);
        printf("Utilise une adresse http://, par exemple http://192.168.1.10:3000\n");
        return 1;
    }

    if (name_arg && *name_arg) {
        snprintf(name, sizeof name, "%s", name_arg);
    } else if (!get_host_name(name, sizeof name)) {
        snprintf(name, sizeof name, "client");
    }

    make_id(name, id, sizeof id);
    url_encode(name, enc_name, sizeof enc_name);
    snprintf(path, sizeof path, "/api/client/stream?id=%s&name=%s&os=%s&arch=%s",
             id, enc_name, OS_NAME, ARCH_NAME);

    printf("DisViewer - client \"%s\" (id %s)\n", name, id);
    printf("Serveur : %s\n", server);
    fflush(stdout);

    for (;;) {
        run_stream(host, port, path);
        printf("Nouvelle tentative dans %d s...\n", RETRY_DELAY_SEC);
        fflush(stdout);
        sleep_seconds(RETRY_DELAY_SEC);
    }
}
