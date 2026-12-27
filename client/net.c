/* Reseau : flux SSE permanent, envoi du statut, threads de fond. */
#include "client.h"

typedef struct {
    char buf[LINE_MAX_LEN];
    size_t len;
} LineReader;

/* Extrait une chaine d'un petit objet JSON plat (guillemets et \uXXXX). */
static int json_get_string(const char *json, const char *key, char *out, size_t outlen) {
    char pattern[64];
    const char *p;
    size_t o = 0;

    if (!json || !key || outlen == 0) return 0;
    snprintf(pattern, sizeof pattern, "\"%s\":", key);
    p = strstr(json, pattern);
    if (!p) return 0;
    p += strlen(pattern);
    while (*p == ' ') p++;
    if (*p != '"') return 0;
    p++;
    while (*p && *p != '"') {
        if (*p == '\\' && p[1]) {
            p++;
            switch (*p) {
                case 'n': if (o + 1 < outlen) out[o++] = '\n'; break;
                case 't': if (o + 1 < outlen) out[o++] = '\t'; break;
                case 'r': if (o + 1 < outlen) out[o++] = '\r'; break;
                case 'b': if (o + 1 < outlen) out[o++] = '\b'; break;
                case 'f': if (o + 1 < outlen) out[o++] = '\f'; break;
                case 'u':
                    /* \uXXXX : ASCII simple ; le reste devient '?'. */
                    if (p[1] && p[2] && p[3] && p[4]) {
                        unsigned cp = 0;
                        int k;
                        int ok = 1;
                        for (k = 1; k <= 4; k++) {
                            char c = p[k];
                            cp <<= 4;
                            if (c >= '0' && c <= '9') cp |= (unsigned)(c - '0');
                            else if (c >= 'a' && c <= 'f') cp |= (unsigned)(c - 'a' + 10);
                            else if (c >= 'A' && c <= 'F') cp |= (unsigned)(c - 'A' + 10);
                            else { ok = 0; break; }
                        }
                        if (ok) {
                            if (o + 1 < outlen) out[o++] = cp < 0x80 ? (char)cp : '?';
                            p += 4;
                        }
                    }
                    break;
                default: if (o + 1 < outlen) out[o++] = *p; break;
            }
            p++;
        } else {
            if (o + 1 < outlen) out[o++] = *p;
            p++;
        }
    }
    out[o] = 0;
    return 1;
}

/* Evenements du serveur (lignes "data: {...}"). */
static void handle_event(const char *line) {
    const char *json;
    char action[32];
    char text[512];

    if (strncmp(line, "data:", 5) != 0) return;
    json = line + 5;
    while (*json == ' ') json++;

    if (!strstr(json, "\"type\":\"order\"")) return;
    if (!json_get_string(json, "action", action, sizeof action)) return;
    if (strcmp(action, "message") != 0) return;
    if (!json_get_string(json, "text", text, sizeof text)) return;
    ui_show_message(text);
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
            handle_event(r->buf);
            r->len = 0;
        } else if (r->len + 1 < sizeof r->buf) {
            r->buf[r->len++] = c;
        }
    }
}

/* Numero de connexion demande / connexion etablie.
 * Interlocked* : surs entre threads (volatile ne suffit pas). */
static LONG current_gen(void) {
    return InterlockedCompareExchange(&g_client.gen, 0, 0);
}

static LONG active_gen(void) {
    return InterlockedCompareExchange(&g_client.active_gen, 0, 0);
}

/* Construit le chemin /api/client/status avec les parametres encodes. */
static int build_status_path(char *out, size_t outlen, int idle, const char *caption, int ping) {
    char enc_user[256];
    char enc_caption[1536];
    int len;

    url_encode(g_client.user, enc_user, sizeof enc_user);
    url_encode(caption ? caption : "", enc_caption, sizeof enc_caption);
    len = snprintf(out, outlen, "/api/client/status?id=%s&user=%s&idle=%d&caption=%s",
                   g_client.id, enc_user, idle, enc_caption);
    if (len <= 0 || (size_t)len >= outlen) return 0;
    if (ping >= 0 && (size_t)len + 16 < outlen) {
        snprintf(out + len, outlen - (size_t)len, "&ping=%d", ping);
    }
    return 1;
}

/* Envoie les infos du client. Rend la duree de l'aller-retour en ms,
 * ou -1 en cas d'echec. */
static int send_status(HINTERNET session, int idle, const char *caption, int ping) {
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

    if (!session) return -1;
    if (!build_status_path(path, sizeof path, idle, caption, ping)) return -1;
    if (MultiByteToWideChar(CP_UTF8, 0, path, -1, wpath, 3072) <= 0) return -1;

    t0 = now_ms();
    conn = WinHttpConnect(session, g_client.whost, (INTERNET_PORT)g_client.port, 0);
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

/* Flux principal : reste connecte et lit les evenements.
 * "gen" est le numero de cette connexion. S'il change (reveil de
 * l'ordinateur), cette connexion est abandonnee sans toucher au statut. */
static void run_stream(LONG gen) {
    wchar_t wpath[1024];
    HINTERNET session = NULL;
    HINTERNET conn = NULL;
    HINTERNET req = NULL;
    DWORD status = 0;
    DWORD status_size = sizeof status;
    LineReader reader;
    char buf[2048];
    DWORD n = 0;

    if (current_gen() != gen) return;
    to_wide(g_client.stream_path, wpath, 1024);

    session = WinHttpOpen(L"DisViewer/1.0", WINHTTP_ACCESS_TYPE_NO_PROXY,
                          WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) goto done;
    /* Recevoir 60 s : le serveur envoie un signe de vie toutes les 20 s. */
    WinHttpSetTimeouts(session, 5000, 5000, 5000, 60000);

    conn = WinHttpConnect(session, g_client.whost, (INTERNET_PORT)g_client.port, 0);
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
    if (status != 200 || current_gen() != gen) goto done;

    InterlockedExchange(&g_client.active_gen, gen);
    ui_report_status(STATUS_STANDBY);

    reader.len = 0;
    while (WinHttpReadData(req, buf, sizeof buf, &n) && n > 0) {
        if (current_gen() != gen) break;
        feed_lines(&reader, buf, n);
    }

    /* Fin de connexion ou echec : meme chemin pour tous les cas. */
done:
    if (req) WinHttpCloseHandle(req);
    if (conn) WinHttpCloseHandle(conn);
    if (session) WinHttpCloseHandle(session);
    if (current_gen() == gen) {
        InterlockedCompareExchange(&g_client.active_gen, 0, gen);
        ui_report_status(STATUS_RETRY);
    }
}

static DWORD WINAPI stream_thread(LPVOID arg) {
    LONG gen = (LONG)(intptr_t)arg;
    while (current_gen() == gen) {
        run_stream(gen);
        if (current_gen() != gen) break;
        sleep_seconds(RETRY_DELAY_SEC);
    }
    return 0;
}

/* Ouvre une nouvelle connexion tout de suite, sans attendre.
 * Utilise au demarrage et au reveil de l'ordinateur. */
static void start_stream_thread(void) {
    LONG gen = InterlockedIncrement(&g_client.gen);
    HANDLE h;
    InterlockedExchange(&g_client.active_gen, 0);
    ui_report_status(STATUS_CONNECTING);
    h = CreateThread(NULL, 0, stream_thread, (LPVOID)(intptr_t)gen, 0, NULL);
    if (h) CloseHandle(h);
}

void net_reconnect_now(void) {
    start_stream_thread();
}

static DWORD WINAPI status_thread(LPVOID arg) {
    int last_ping = -1;
    HINTERNET session = NULL;
    (void)arg;

    for (;;) {
        LONG gen = current_gen();
        if (gen > 0 && active_gen() == gen) {
            char caption[512];
            int idle;
            int rtt;

            if (!session) {
                session = WinHttpOpen(L"DisViewer/1.0", WINHTTP_ACCESS_TYPE_NO_PROXY,
                                      WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
                if (session) WinHttpSetTimeouts(session, 2000, 2000, 2000, 4000);
            }
            idle = get_idle_seconds();
            get_active_caption(caption, sizeof caption);
            rtt = send_status(session, idle, caption, last_ping);
            last_ping = (rtt >= 0) ? rtt : -1;
            if (rtt >= 0) ui_report_ping(rtt);
        } else {
            last_ping = -1;
        }
        sleep_seconds(STATUS_INTERVAL_SEC);
    }
    return 0;
}

void net_start(void) {
    HANDLE h;
    start_stream_thread();
    h = CreateThread(NULL, 0, status_thread, NULL, 0, NULL);
    if (h) CloseHandle(h);
}
