/*
 * Reseau de l'agent : WinHTTP en sortie seulement (port 443 par defaut).
 *
 * - TLS : le certificat du serveur est epingle (TLS_PIN, SHA-256).
 * - mTLS : toutes les requetes agents (/api/checkin, /api/result,
 *   /api/client/download, /api/client/update) presentent le certificat client.
 * - Transport : polling periodique /api/checkin avec intervalle aleatoire
 *   de 2 a 5 minutes ; 2 s pendant une action interactive (ecran, terminal)
 *   ou tant que des ordres sont en attente. Le serveur ne pousse rien.
 */
#include "client.h"
#include <bcrypt.h>

static LONG g_checkin_ok = 0;
static int g_last_ping = -1;

/* Verifie l'empreinte SHA-256 du certificat serveur (TLS_PIN). */
static int tls_ok(HINTERNET req) {
    PCCERT_CONTEXT cert = NULL;
    DWORD size = sizeof cert;
    BCRYPT_ALG_HANDLE alg = NULL;
    BCRYPT_HASH_HANDLE hash = NULL;
    unsigned char digest[32];
    char hex[65];
    int i, ok = 0;

    if (!g_client.tls) return 1;
    if (!TLS_PIN[0]) return 0;
    if (!WinHttpQueryOption(req, WINHTTP_OPTION_SERVER_CERT_CONTEXT, &cert, &size) || !cert) return 0;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, NULL, 0) == 0) {
        if (BCryptCreateHash(alg, &hash, NULL, 0, NULL, 0, 0) == 0) {
            if (BCryptHashData(hash, (PUCHAR)cert->pbCertEncoded, cert->cbCertEncoded, 0) == 0 &&
                BCryptFinishHash(hash, digest, sizeof digest, 0) == 0) {
                for (i = 0; i < 32; i++) snprintf(hex + i * 2, 3, "%02x", digest[i]);
                hex[64] = 0;
                ok = _stricmp(hex, TLS_PIN) == 0;
            }
            BCryptDestroyHash(hash);
        }
        BCryptCloseAlgorithmProvider(alg, 0);
    }
    CertFreeCertificateContext(cert);
    return ok;
}

static void tls_prepare(HINTERNET req, int with_client_cert) {
    DWORD flags = SECURITY_FLAG_IGNORE_UNKNOWN_CA | SECURITY_FLAG_IGNORE_CERT_CN_INVALID;
    if (g_client.tls) WinHttpSetOption(req, WINHTTP_OPTION_SECURITY_FLAGS, &flags, sizeof flags);
    if (with_client_cert && g_client.cert_ctx) {
        WinHttpSetOption(req, WINHTTP_OPTION_CLIENT_CERT_CONTEXT, (LPVOID)g_client.cert_ctx, sizeof(CERT_CONTEXT));
    }
}

#define HTTP_FLAGS (g_client.tls ? WINHTTP_FLAG_SECURE : 0)

/*
 * Requete HTTP(S) generique.
 * body/bodylen : corps envoye (ou NULL).
 * out/outcap : reponse texte (terminaison 0) ; peut etre NULL.
 * Rend 1 si la requete a abouti et que l'epingle TLS est bonne ; *status recu.
 */
static int http_request(const wchar_t *method, const char *path, const char *ctype, const void *body,
                        size_t bodylen, int with_client_cert, char *out, size_t outcap, DWORD *status_out) {
    wchar_t wpath[2048];
    HINTERNET session = NULL, conn = NULL, req = NULL;
    DWORD status = 0, status_size = sizeof status;
    int ok = 0;
    size_t total = 0;

    if (status_out) *status_out = 0;
    if (out && outcap) out[0] = 0;
    if (!path || !path[0] || strlen(path) >= sizeof wpath) return 0;
    if (MultiByteToWideChar(CP_UTF8, 0, path, -1, wpath, 2048) <= 0) return 0;

    session = WinHttpOpen(L"DisViewerAgent/2.0", WINHTTP_ACCESS_TYPE_NO_PROXY, WINHTTP_NO_PROXY_NAME,
                          WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) return 0;
    WinHttpSetTimeouts(session, 5000, 5000, 15000, 130000);
    conn = WinHttpConnect(session, g_client.whost, (INTERNET_PORT)g_client.port, 0);
    if (!conn) goto done;
    req = WinHttpOpenRequest(conn, method, wpath, NULL, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, HTTP_FLAGS);
    if (!req) goto done;
    tls_prepare(req, with_client_cert);
    if (ctype) {
        wchar_t hdr[128];
        wchar_t wctype[80];
        MultiByteToWideChar(CP_UTF8, 0, ctype, -1, wctype, 80);
        swprintf(hdr, 128, L"Content-Type: %ls", wctype);
        WinHttpAddRequestHeaders(req, hdr, (DWORD)-1, WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);
    }
    if (!WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, body ? (LPVOID)body : WINHTTP_NO_REQUEST_DATA,
                            (DWORD)bodylen, (DWORD)bodylen, 0)) {
        goto done;
    }
    if (!WinHttpReceiveResponse(req, NULL) || !tls_ok(req)) goto done;
    WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                        &status, &status_size, WINHTTP_NO_HEADER_INDEX);
    if (out && outcap > 1) {
        for (;;) {
            DWORD got = 0;
            if (total + 1 >= outcap) break;
            if (!WinHttpReadData(req, out + total, (DWORD)(outcap - 1 - total), &got) || got == 0) break;
            total += got;
        }
        out[total] = 0;
    }
    if (status_out) *status_out = status;
    ok = 1;

done:
    if (req) WinHttpCloseHandle(req);
    if (conn) WinHttpCloseHandle(conn);
    if (session) WinHttpCloseHandle(session);
    return ok;
}

int net_post_json(const char *path, const char *json, int with_client_cert, char *out, size_t outcap) {
    DWORD status = 0;
    const char *body = json ? json : "";
    if (!http_request(L"POST", path, "application/json", body, strlen(body), with_client_cert, out, outcap,
                      &status)) {
        if (out && outcap) out[0] = 0;
        return -1;
    }
    return (int)status;
}

int net_http_get(const char *path, unsigned char **out, size_t *outlen, size_t maxlen) {
    wchar_t wpath[2048];
    HINTERNET session = NULL, conn = NULL, req = NULL;
    DWORD status = 0, status_size = sizeof status;
    DWORD got = 0, offset = 0;
    unsigned char *buf = NULL;
    int ok = 0;

    *out = NULL;
    *outlen = 0;
    if (!path || !path[0] || maxlen < 1) return 0;
    if (MultiByteToWideChar(CP_UTF8, 0, path, -1, wpath, 2048) <= 0) return 0;

    session = WinHttpOpen(L"DisViewerAgent/2.0", WINHTTP_ACCESS_TYPE_NO_PROXY, WINHTTP_NO_PROXY_NAME,
                          WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) return 0;
    WinHttpSetTimeouts(session, 5000, 5000, 15000, 130000);
    conn = WinHttpConnect(session, g_client.whost, (INTERNET_PORT)g_client.port, 0);
    if (!conn) goto done;
    req = WinHttpOpenRequest(conn, L"GET", wpath, NULL, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, HTTP_FLAGS);
    if (!req) goto done;
    tls_prepare(req, 1);
    if (!WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(req, NULL) || !tls_ok(req)) {
        goto done;
    }
    WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                        &status, &status_size, WINHTTP_NO_HEADER_INDEX);
    if (status != 200) goto done;
    buf = (unsigned char *)malloc(maxlen + 1);
    if (!buf) goto done;
    for (;;) {
        DWORD want = (DWORD)(maxlen - offset);
        if (offset > maxlen) break;
        got = 0;
        if (!WinHttpReadData(req, buf + offset, want, &got) || got == 0) break;
        offset += got;
        if (offset > maxlen) break;
    }
    if (offset <= maxlen) {
        buf[offset] = 0;
        *out = buf;
        *outlen = offset;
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

/* ------------------- Resultats (POST /api/result) ------------------- */

int net_post_report(const char *kind, const char *name, const void *data, size_t len, const char *cmd_id) {
    char *body = NULL;
    char resp[1024];
    int binary = kind && (strcmp(kind, "screen") == 0 || strcmp(kind, "file") == 0);
    char ename[400];
    int status;

    if (!kind || !*kind) return 0;
    json_escape(name ? name : "", ename, sizeof ename);
    if (binary) {
        char *b64 = base64_encode((const unsigned char *)data, len);
        size_t need;
        if (!b64) return 0;
        need = strlen(b64) + strlen(ename) + 512 + strlen(cmd_id ? cmd_id : "0") + strlen(g_client.id);
        body = (char *)malloc(need);
        if (!body) {
            free(b64);
            return 0;
        }
        snprintf(body, need,
                 "{\"id\":\"%s\",\"cmdId\":\"%s\",\"kind\":\"%s\",\"name\":\"%s\",\"encoding\":\"base64\","
                 "\"output\":\"%s\"}",
                 g_client.id, cmd_id && cmd_id[0] ? cmd_id : "0", kind, ename, b64);
        free(b64);
    } else {
        size_t need = len * 3 + strlen(ename) + 1024 + strlen(cmd_id ? cmd_id : "0") + strlen(g_client.id);
        char *escaped;
        body = (char *)malloc(need);
        if (!body) return 0;
        escaped = (char *)malloc(len * 6 + 16);
        if (!escaped) {
            free(body);
            return 0;
        }
        json_escape((const char *)data, escaped, len * 6 + 16);
        snprintf(body, need, "{\"id\":\"%s\",\"cmdId\":\"%s\",\"kind\":\"%s\",\"name\":\"%s\",\"output\":\"%s\"}",
                 g_client.id, cmd_id && cmd_id[0] ? cmd_id : "0", kind, ename, escaped);
        free(escaped);
    }
    status = net_post_json("/api/result", body, 1, resp, sizeof resp);
    free(body);
    return status == 200;
}

/* ------------------- Polling /api/checkin ------------------- */

static void build_checkin_body(char *body, size_t cap, int *ping) {
    char caption[512], ename[400], ecaption[1536], euser[200];
    int idle, cpu;
    unsigned long mem_used = 0, mem_total = 0;
    char hostname[128], os_name[64];

    idle = get_idle_seconds();
    get_active_caption(caption, sizeof caption);
    cpu = get_cpu_percent();
    get_mem_mb(&mem_used, &mem_total);
    get_user_name(g_client.user, sizeof g_client.user);
    if (!get_host_name(hostname, sizeof hostname)) snprintf(hostname, sizeof hostname, "poste");
    get_os_name(os_name, sizeof os_name);
    json_escape(g_client.name, ename, sizeof ename);
    json_escape(caption, ecaption, sizeof ecaption);
    json_escape(g_client.user, euser, sizeof euser);
    snprintf(body, cap,
             "{\"id\":\"%s\",\"name\":\"%s\",\"version\":\"%s\",\"hostname\":\"%s\",\"os\":\"%s\",\"arch\":\"%s\","
             "\"user\":\"%s\",\"idle\":%d,\"caption\":\"%s\",\"cpu\":%d,\"mem\":%lu,\"memtot\":%lu,\"ping\":%d,"
             "\"server\":\"%s\",\"mutex\":\"%s\"}",
             g_client.id, ename, APP_VERSION, hostname, os_name, ARCH_NAME, euser, idle, ecaption, cpu, mem_used,
             mem_total, *ping, g_client.server, g_client.mutex);
}

static const char *find_json_object_end(const char *start) {
    int depth = 0, in_str = 0;
    const char *p = start;
    if (!start || *start != '{') return NULL;
    for (; *p; p++) {
        if (in_str) {
            if (*p == '\\' && p[1]) p++;
            else if (*p == '"') in_str = 0;
        } else if (*p == '"') {
            in_str = 1;
        } else if (*p == '{') {
            depth++;
        } else if (*p == '}') {
            depth--;
            if (depth == 0) return p + 1;
        }
    }
    return NULL;
}

/* Un cycle de polling. Rend 1 si un ordre a ete recu. */
static int checkin_once(void) {
    char body[4096], resp[32768];
    DWORD status = 0;
    uint64_t t0;
    int had_command = 0;
    char mode[16], minver[24];

    build_checkin_body(body, sizeof body, &g_last_ping);
    t0 = now_ms();
    if (!http_request(L"POST", "/api/checkin", "application/json", body, strlen(body), 1, resp, sizeof resp, &status)) {
        if (InterlockedExchange(&g_checkin_ok, 0) == 1) journal_write("Serveur injoignable (check-in).");
        return 0;
    }
    g_last_ping = (int)(now_ms() - t0);
    if (status != 200) {
        if (InterlockedExchange(&g_checkin_ok, 0) == 1 || status == 401 || status == 403) {
            journal_write("Check-in refuse (HTTP %u) : %s", (unsigned)status,
                          status == 401 || status == 403 ? "certificat absent, expire ou revoque" : "erreur serveur");
        }
        return 0;
    }
    if (InterlockedExchange(&g_checkin_ok, 1) == 0) journal_write("Connecte au serveur (check-in OK).");

    if (json_get(resp, resp + strlen(resp), "consentMode", mode, sizeof mode) &&
        (strcmp(mode, "visible") == 0 || strcmp(mode, "silent") == 0)) {
        snprintf(g_client.consent_mode, sizeof g_client.consent_mode, "%s", mode);
    }
    if (json_get(resp, resp + strlen(resp), "minVersion", minver, sizeof minver) && minver[0]) {
        snprintf(g_client.min_version, sizeof g_client.min_version, "%s", minver);
    }

    {
        const char *cmd = strstr(resp, "\"command\":");
        if (cmd) {
            const char *p = cmd + strlen("\"command\":");
            while (*p == ' ') p++;
            if (*p == '{') {
                const char *end = find_json_object_end(p);
                if (end) {
                    actions_handle_command(p, end);
                    had_command = 1;
                }
            }
        }
    }
    return had_command;
}

static DWORD WINAPI agent_thread(LPVOID arg) {
    (void)arg;
    for (;;) {
        DWORD wait_ms;
        DWORD start;
        int had;

        if (g_stop_event && WaitForSingleObject(g_stop_event, 0) == WAIT_OBJECT_0) break;
        had = checkin_once();
        if (had || actions_busy()) {
            wait_ms = BUSY_POLL_SEC * 1000;
        } else if (InterlockedCompareExchange(&g_checkin_ok, 0, 0) == 0) {
            wait_ms = 15 * 1000;
        } else {
            /* Intervalle aleatoire de 2 a 5 minutes. */
            unsigned int span = (POLL_MAX_SEC - POLL_MIN_SEC + 1);
            wait_ms = (DWORD)((POLL_MIN_SEC + (random_u32() % span)) * 1000);
        }

        start = GetTickCount();
        for (;;) {
            DWORD elapsed = GetTickCount() - start;
            DWORD w;
            HANDLE hs[2];
            if (elapsed >= wait_ms) break;
            if (!g_stop_event && !g_wake_event) {
                Sleep(500);
                continue;
            }
            hs[0] = g_stop_event ? g_stop_event : g_wake_event;
            hs[1] = g_wake_event ? g_wake_event : g_stop_event;
            w = WaitForMultipleObjects(2, hs, FALSE, 500);
            if (w == WAIT_OBJECT_0 && g_stop_event && WaitForSingleObject(g_stop_event, 0) == WAIT_OBJECT_0) return 0;
            if (w == WAIT_OBJECT_0 + 1 && g_wake_event) {
                ResetEvent(g_wake_event);
                break;
            }
        }
    }
    return 0;
}

void net_start(void) {
    HANDLE h = CreateThread(NULL, 0, agent_thread, NULL, 0, NULL);
    if (h) CloseHandle(h);
}

void net_stop(void) {
    if (g_stop_event) SetEvent(g_stop_event);
}

void net_reconnect_now(void) {
    if (g_wake_event) SetEvent(g_wake_event);
}
