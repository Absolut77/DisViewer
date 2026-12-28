/* Options de la ligne de commande, adresse du serveur et identite du client. */
#include "client.h"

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
static int parse_server_url(const char *url, char *host, size_t hostlen, int *port, int *tls) {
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
        *port = 80;
    }
    if (hl == 0 || hl >= hostlen) return 0;
    memcpy(host, p, hl);
    host[hl] = 0;
    return 1;
}

void parse_args(int argc, char **argv, Options *o) {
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

/* Les guillemets casseraient les arguments de relance et la valeur du registre. */
static void sanitize_quotes(wchar_t *s) {
    for (; *s; s++) {
        if (*s == L'"') *s = L'\'';
    }
}

/* Prepare l'adresse, le nom, le systeme, l'identifiant et le chemin du flux.
 * Rend 0 si l'adresse du serveur est refusee. */
int client_init(const Options *o) {
    char name[128];
    char os_name[40];
    char enc_name[512];
    char enc_os[128];
    char enc_ver[32];

    if (!parse_server_url(o->server, g_client.host, sizeof g_client.host, &g_client.port, &g_client.tls))
        return 0;
    /* Client compile par le Builder (empreinte TLS integree) : HTTPS obligatoire. */
    if (TLS_PIN[0] && !g_client.tls) return 0;
    to_wide(g_client.host, g_client.whost, 256);
    to_wide(o->server, g_client.w_server, 512);
    snprintf(g_client.server, sizeof g_client.server, "%s", o->server);

    if (o->name && *o->name) {
        snprintf(name, sizeof name, "%s", o->name);
    } else if (!get_host_name(name, sizeof name)) {
        snprintf(name, sizeof name, "client");
    }

    get_user_name(g_client.user, sizeof g_client.user);
    get_os_name(os_name, sizeof os_name);
    make_id(name, g_client.user, os_name, g_client.id, sizeof g_client.id);
    url_encode(name, enc_name, sizeof enc_name);
    url_encode(os_name, enc_os, sizeof enc_os);
    url_encode(APP_VERSION, enc_ver, sizeof enc_ver);
    snprintf(g_client.stream_path, sizeof g_client.stream_path,
             "/api/client/stream?id=%s&name=%s&os=%s&arch=%s&ver=%s&key=%s",
             g_client.id, enc_name, enc_os, ARCH_NAME, enc_ver, CLIENT_PASSWORD);

    g_client.w_name[0] = 0;
    if (o->name && *o->name) {
        to_wide(o->name, g_client.w_name, 256);
        sanitize_quotes(g_client.w_name);
    }
    return 1;
}
