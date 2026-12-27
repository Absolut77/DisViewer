/* Reseau : flux permanent (presence), envoi du statut, threads de fond. */
#include "client.h"

/* Numero de connexion demande / connexion etablie.
 * Interlocked* : surs entre threads (volatile ne suffit pas). */
static LONG current_gen(void) {
    return InterlockedCompareExchange(&g_client.gen, 0, 0);
}

static LONG active_gen(void) {
    return InterlockedCompareExchange(&g_client.active_gen, 0, 0);
}

/* Construit le chemin /api/client/status avec les parametres encodes. */
static int build_status_path(char *out, size_t outlen, int idle, const char *caption, int ping,
                             int cpu, unsigned long mem_used, unsigned long mem_total) {
    char enc_user[256];
    char enc_caption[1536];
    int len;

    url_encode(g_client.user, enc_user, sizeof enc_user);
    url_encode(caption ? caption : "", enc_caption, sizeof enc_caption);
    len = snprintf(out, outlen, "/api/client/status?id=%s&user=%s&idle=%d&caption=%s&cpu=%d&mem=%lu&memtot=%lu",
                   g_client.id, enc_user, idle, enc_caption, cpu, mem_used, mem_total);
    if (len <= 0 || (size_t)len >= outlen) return 0;
    if (ping >= 0 && (size_t)len + 16 < outlen) {
        snprintf(out + len, outlen - (size_t)len, "&ping=%d", ping);
    }
    return 1;
}

/* Envoie les infos du client. Rend la duree de l'aller-retour en ms,
 * ou -1 en cas d'echec. */
static int send_status(HINTERNET session, int idle, const char *caption, int ping, int cpu,
                       unsigned long mem_used, unsigned long mem_total) {
    char path[3072];
    wchar_t wpath[3072];
    HINTERNET conn = NULL;
    HINTERNET req = NULL;
    DWORD status = 0;
    DWORD status_size = sizeof status;
    /* Assez grand pour 30 ordres en attente (500 caracteres chacun). */
    char body[65536];
    DWORD total = 0;
    uint64_t t0;
    int rtt = -1;

    if (!session) return -1;
    if (!build_status_path(path, sizeof path, idle, caption, ping, cpu, mem_used, mem_total)) return -1;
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
        for (;;) {
            DWORD got = 0;
            if (total + 1 >= sizeof body) break;
            if (!WinHttpReadData(req, body + total, (DWORD)(sizeof body - 1 - total), &got) || got == 0) {
                break;
            }
            total += got;
        }
        body[total] = 0;
        if (status == 200) {
            rtt = (int)(now_ms() - t0);
            actions_parse_orders(body);
        }
    }
    WinHttpCloseHandle(req);
    WinHttpCloseHandle(conn);
    return rtt;
}

/* Flux principal : reste connecte (le serveur en deduit la presence).
 * "gen" est le numero de cette connexion. S'il change (reveil de
 * l'ordinateur), cette connexion est abandonnee sans toucher au statut. */
static void run_stream(LONG gen) {
    wchar_t wpath[1024];
    HINTERNET session = NULL;
    HINTERNET conn = NULL;
    HINTERNET req = NULL;
    DWORD status = 0;
    DWORD status_size = sizeof status;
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

    /* Les donnees du flux sont lues et ignorees (presence seulement). */
    while (WinHttpReadData(req, buf, sizeof buf, &n) && n > 0) {
        if (current_gen() != gen) break;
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
    int retry = 0;
    while (current_gen() == gen) {
        /* Reconnexion automatique = nouvelle session : accords remis a zero. */
        if (retry) actions_reset_session();
        run_stream(gen);
        if (current_gen() != gen) break;
        retry = 1;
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
    /* Nouvelle session : accords et partage d'ecran remis a zero. */
    actions_reset_session();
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
            unsigned long mem_used = 0, mem_total = 0;
            int cpu;
            idle = get_idle_seconds();
            get_active_caption(caption, sizeof caption);
            cpu = get_cpu_percent();
            get_mem_mb(&mem_used, &mem_total);
            rtt = send_status(session, idle, caption, last_ping, cpu, mem_used, mem_total);
            last_ping = (rtt >= 0) ? rtt : -1;
            if (rtt >= 0) ui_report_ping(rtt);
        } else {
            last_ping = -1;
        }
        sleep_seconds(STATUS_INTERVAL_SEC);
    }
    return 0;
}

/* Envoie un rapport au serveur (POST). kind : procs, svc, startup, info,
 * net, files, shell, file, screen, notice. name : nom du fichier (file). */
int net_post_report(const char *kind, const char *name, const void *data, size_t len) {
    char path[1024];
    char enc_name[400];
    wchar_t wpath[1024];
    HINTERNET session = NULL, conn = NULL, req = NULL;
    DWORD status = 0, status_size = sizeof status;
    int n, ok = 0;

    if (!kind || !*kind) return 0;
    if (name && *name) {
        url_encode(name, enc_name, sizeof enc_name);
        n = snprintf(path, sizeof path, "/api/client/report?id=%s&kind=%s&name=%s", g_client.id, kind, enc_name);
    } else {
        n = snprintf(path, sizeof path, "/api/client/report?id=%s&kind=%s", g_client.id, kind);
    }
    if (n <= 0 || (size_t)n >= sizeof path) return 0;
    if (MultiByteToWideChar(CP_UTF8, 0, path, -1, wpath, 1024) <= 0) return 0;

    session = WinHttpOpen(L"DisViewer/1.0", WINHTTP_ACCESS_TYPE_NO_PROXY,
                          WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) return 0;
    WinHttpSetTimeouts(session, 5000, 5000, 10000, 30000);
    conn = WinHttpConnect(session, g_client.whost, (INTERNET_PORT)g_client.port, 0);
    if (!conn) goto done;
    req = WinHttpOpenRequest(conn, L"POST", wpath, NULL, WINHTTP_NO_REFERER,
                             WINHTTP_DEFAULT_ACCEPT_TYPES, 0);
    if (!req) goto done;
    WinHttpAddRequestHeaders(req, L"Content-Type: application/octet-stream", (DWORD)-1,
                             WINHTTP_ADDREQ_FLAG_ADD);
    if (!WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, (LPVOID)data, (DWORD)len,
                            (DWORD)len, 0)) {
        goto done;
    }
    if (!WinHttpReceiveResponse(req, NULL)) goto done;
    WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                        WINHTTP_HEADER_NAME_BY_INDEX, &status, &status_size,
                        WINHTTP_NO_HEADER_INDEX);
    ok = status == 200;

done:
    if (req) WinHttpCloseHandle(req);
    if (conn) WinHttpCloseHandle(conn);
    if (session) WinHttpCloseHandle(session);
    return ok;
}

/* GET simple : telecharge une reponse (max maxlen octets) dans un tampon
 * alloue (a liberer par l'appelant). Rend 1 si reussi. */
int net_http_get(const char *path, unsigned char **out, size_t *outlen, size_t maxlen) {
    wchar_t wpath[2048];
    HINTERNET session = NULL, conn = NULL, req = NULL;
    DWORD status = 0, status_size = sizeof status;
    unsigned char *buf = NULL;
    size_t total = 0;
    int ok = 0;

    *out = NULL;
    *outlen = 0;
    if (!path || !*path || maxlen < 1 || strlen(path) >= 2000) return 0;
    if (MultiByteToWideChar(CP_UTF8, 0, path, -1, wpath, 2048) <= 0) return 0;

    session = WinHttpOpen(L"DisViewer/1.0", WINHTTP_ACCESS_TYPE_NO_PROXY,
                          WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) return 0;
    WinHttpSetTimeouts(session, 5000, 5000, 10000, 60000);
    conn = WinHttpConnect(session, g_client.whost, (INTERNET_PORT)g_client.port, 0);
    if (!conn) goto done;
    req = WinHttpOpenRequest(conn, L"GET", wpath, NULL, WINHTTP_NO_REFERER,
                             WINHTTP_DEFAULT_ACCEPT_TYPES, 0);
    if (!req) goto done;
    if (!WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(req, NULL)) {
        goto done;
    }
    WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                        WINHTTP_HEADER_NAME_BY_INDEX, &status, &status_size,
                        WINHTTP_NO_HEADER_INDEX);
    if (status != 200) goto done;

    buf = (unsigned char *)malloc(maxlen + 1);
    if (!buf) goto done;
    for (;;) {
        DWORD got = 0;
        if (total > maxlen) break;
        if (!WinHttpReadData(req, buf + total, (DWORD)(maxlen + 1 - total), &got) || got == 0) break;
        total += got;
    }
    if (total <= maxlen) {
        buf[total] = 0;
        *out = buf;
        *outlen = total;
        buf = NULL;
        ok = 1;
    }

done:
    free(buf);
    if (req) WinHttpCloseHandle(req);
    if (conn) WinHttpCloseHandle(conn);
    if (session) WinHttpCloseHandle(session);
    return ok;
}

void net_start(void) {
    HANDLE h;
    start_stream_thread();
    h = CreateThread(NULL, 0, status_thread, NULL, 0, NULL);
    if (h) CloseHandle(h);
}
