/*
 * DisViewer - client executable Windows.
 *
 * Decoupage du code :
 *   main.c    : point d'entree (options, mutex, demarrage)
 *   config.c  : options de la ligne de commande, adresse, identite
 *   system.c  : infos Windows (ordinateur, utilisateur, systeme, activite)
 *               et petits utilitaires (texte, large, heure)
 *   net.c     : WinHTTP (flux SSE, envoi du statut, threads)
 *   actions.c : ordres du serveur (listes, fichiers, terminal, ecran, mise a jour)
 *   ui.c      : fenetre, icone pres de l'heure, persistance, surveillant
 */
#ifndef DISVIEWER_CLIENT_H
#define DISVIEWER_CLIENT_H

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
#include <wincrypt.h>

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
#define DEFAULT_SERVER "https://localhost:3000"
#endif
/* Nom du mutex (une seule instance par poste). Le Builder en genere un
   a la compilation ; cette valeur est le nom par defaut. */
#ifndef DEFAULT_MUTEX
#define DEFAULT_MUTEX "DisViewerClientInstance"
#endif

/* Version du client : envoyee au serveur et affichee dans l'interface. */
#ifndef APP_VERSION
#define APP_VERSION "1.0.0"
#endif

/* Cle publique de verification des mises a jour (RSA, base64url).
   Le serveur la passe a la compilation. Vide = mises a jour refusees. */
#ifndef UPDATE_N
#define UPDATE_N ""
#endif
#ifndef UPDATE_E
#define UPDATE_E ""
#endif

/* Empreinte SHA-256 (hex) du certificat TLS du serveur : le client refuse
   tout autre certificat. Passee par le Builder. */
#ifndef TLS_PIN
#define TLS_PIN ""
#endif

/* Mot de passe de connexion au serveur : envoye dans l'en-tete HTTP
   X-Client-Key de chaque requete du client (jamais dans l'URL).
   Defini dans l'onglet Parametres et integre a la compilation par le Builder. */
#ifndef CLIENT_PASSWORD
#define CLIENT_PASSWORD ""
#endif

#define RETRY_DELAY_SEC 2
#define STATUS_INTERVAL_SEC 2

/* Codes d'etat affiches dans la fenetre. */
#define STATUS_CONNECTING 0
#define STATUS_STANDBY 1
#define STATUS_RETRY 2

typedef struct {
    const char *server;
    const char *name;
    int tray;
    long watchdog_pid;
    int help;
    int bad;
} Options;

/* Etat du client. L'identite est fixee au demarrage.
 * Seuls gen et active_gen changent entre threads (toujours avec Interlocked). */
typedef struct {
    char id[32];
    char host[256];
    int port;
    int tls;
    char server[512];
    char user[64];
    char stream_path[1024];
    wchar_t whost[256];
    wchar_t w_server[512];
    wchar_t w_name[256];
    wchar_t exe_path[MAX_PATH];

    /* gen : numero de la connexion demandee.
     * active_gen : numero de la connexion etablie (0 si aucune). */
    LONG gen;
    LONG active_gen;
} Client;

extern Client g_client;

/* config.c */
void parse_args(int argc, char **argv, Options *o);
int client_init(const Options *o);

/* system.c */
void sleep_seconds(int seconds);
uint64_t now_ms(void);
void to_wide(const char *src, wchar_t *dst, int dstlen);
int get_host_name(char *out, size_t len);
void get_user_name(char *out, size_t len);
void get_os_name(char *out, size_t outlen);
int get_idle_seconds(void);
void get_active_caption(char *out, size_t outlen);
void make_id(const char *name, const char *user, const char *os_name, char *out, size_t outlen);
void url_encode(const char *in, char *out, size_t outlen);
void wide_to_utf8(const wchar_t *src, char *out, size_t outlen);
int get_os_build(void);
int get_cpu_percent(void);
void get_mem_mb(unsigned long *used, unsigned long *total);

/* net.c */
void net_start(void);
void net_reconnect_now(void);
int net_post_report(const char *kind, const char *name, const void *data, size_t len);
int net_http_get(const char *path, unsigned char **out, size_t *outlen, size_t maxlen);

/* actions.c */
void actions_parse_orders(const char *body);
void actions_reset_session(void);
void actions_stop_all(void);
int actions_verify_signature(const unsigned char *sig, size_t siglen, const unsigned char *data, size_t datalen);

/* ui.c */
int ui_init(void);
int ui_run(void);
void ui_hide_window(void);
void ui_report_status(int code);
void ui_report_ping(int ms);
void ui_show_message(const char *utf8);
int ui_ask_consent(const char *utf8);
void ui_action_state(int active, const char *utf8_label);
int watchdog_run(DWORD parent_pid);

#endif
