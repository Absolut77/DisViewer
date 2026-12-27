/*
 * DisViewer - client executable Windows.
 *
 * Decoupage du code :
 *   main.c    : point d'entree (options, mutex, demarrage)
 *   config.c  : options de la ligne de commande, adresse, identite
 *   system.c  : infos Windows (ordinateur, utilisateur, systeme, activite)
 *               et petits utilitaires (texte, large, heure)
 *   net.c     : WinHTTP (flux SSE, envoi du statut, threads)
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

/* Version du client : envoyee au serveur et affichee dans l'interface. */
#ifndef APP_VERSION
#define APP_VERSION "1.0.0"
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

/* net.c */
void net_start(void);
void net_reconnect_now(void);

/* ui.c */
int ui_init(void);
int ui_run(void);
void ui_hide_window(void);
void ui_report_status(int code);
void ui_report_ping(int ms);
void ui_show_message(const char *utf8);
int watchdog_run(DWORD parent_pid);

#endif
