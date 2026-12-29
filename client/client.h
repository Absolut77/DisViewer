/*
 * DisViewer - agent Windows (service).
 *
 * Decoupage du code :
 *   main.c    : point d'entree (modes), service Windows, installation,
 *               enrolement, mise a jour (aide au remplacement + rollback)
 *   config.c  : arguments, adresse du serveur, configuration locale (agent.ini)
 *   system.c  : infos Windows et utilitaires (texte, JSON, base64, heure)
 *   cert.c    : certificat client mTLS (enrolement, magasin Windows, cle machine)
 *   net.c     : WinHTTP (mTLS, polling /api/checkin, /api/result, mises a jour)
 *   actions.c : ordres du serveur (listes, fichiers, terminal, ecran, mise a jour)
 *   ui.c      : bandeau local « Arreter l'action » et message (session utilisateur)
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
#define DEFAULT_SERVER "https://localhost:443"
#endif
/* Nom du mutex (une seule instance par poste). Le Builder en genere un
   a la compilation ; cette valeur est le nom par defaut. */
#ifndef DEFAULT_MUTEX
#define DEFAULT_MUTEX "DisViewerAgent"
#endif

/* Version du client : envoyee au serveur et affichee dans l'interface. */
#ifndef APP_VERSION
#define APP_VERSION "2.0.0"
#endif

/* Version minimale exigee par la politique serveur (valeur de repli). */
#ifndef MIN_VERSION
#define MIN_VERSION "2.0.0"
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

#define SERVICE_NAME L"DisViewerAgent"
#define SERVICE_DISPLAY L"DisViewer Agent"
#define SERVICE_DESCRIPTION L"Agent d'administration DisViewer (connexions sortantes, certificat client)."

#define POLL_MIN_SEC 120
#define POLL_MAX_SEC 300
#define BUSY_POLL_SEC 2
#define RETRY_DELAY_SEC 5

typedef enum {
    MODE_NONE = 0,
    MODE_SERVICE,
    MODE_CONSOLE,
    MODE_ENROLL,
    MODE_INSTALL,
    MODE_UNINSTALL,
    MODE_BANNER,
    MODE_MESSAGE,
    MODE_APPLY_UPDATE,
    MODE_IMPORT,
    MODE_VERSION,
    MODE_HELP
} RunMode;

typedef struct {
    RunMode mode;
    wchar_t server[512];
    wchar_t token[256];
    wchar_t name[128];
    wchar_t arg1[2048];
    wchar_t arg2[512];
    wchar_t arg3[512];
    wchar_t arg4[64];
    int bad;
} Options;

/* Etat de l'agent. Rempli au demarrage (config + certificat). */
typedef struct {
    char id[32];
    char host[256];
    int port;
    int tls;
    char server[512];
    char name[128];
    char mutex[80];
    char user[64];
    char consent_mode[16];
    char min_version[24];
    char active_cmd[40];
    wchar_t whost[256];
    wchar_t w_server[512];
    wchar_t w_name[256];
    wchar_t exe_path[MAX_PATH];
    wchar_t data_dir[MAX_PATH];
    wchar_t cfg_path[MAX_PATH];
    wchar_t cert_path[MAX_PATH];
    wchar_t cert_container[80];
    int console_mode;
    PCCERT_CONTEXT cert_ctx;
} Client;

extern Client g_client;
extern HANDLE g_stop_event;
extern HANDLE g_wake_event;

/* config.c */
void parse_args(Options *o);
int client_paths_init(void);
int client_load_config(void);
int client_save_config(void);
int parse_server_url(const char *url, char *host, size_t hostlen, int *port, int *tls);
void print_cli(const char *fmt, ...);
void journal_write(const char *fmt, ...);

/* system.c */
void sleep_seconds(int seconds);
uint64_t now_ms(void);
void to_wide(const char *src, wchar_t *dst, int dstlen);
void wide_to_utf8(const wchar_t *src, char *out, size_t outlen);
int get_host_name(char *out, size_t len);
void get_user_name(char *out, size_t len);
void get_os_name(char *out, size_t outlen);
int get_idle_seconds(void);
void get_active_caption(char *out, size_t outlen);
void make_id(const char *name, const char *user, const char *os_name, char *out, size_t outlen);
void url_encode(const char *in, char *out, size_t outlen);
int get_os_build(void);
int get_cpu_percent(void);
void get_mem_mb(unsigned long *used, unsigned long *total);
long json_get_int(const char *start, const char *end, const char *key, long fallback);
int json_get(const char *start, const char *end, const char *key, char *out, size_t outlen);
size_t json_escape(const char *in, char *out, size_t outcap);
int base64url_decode(const char *in, unsigned char *out, size_t outcap);
int base64_decode(const char *in, unsigned char *out, size_t outcap);
char *base64_encode(const unsigned char *in, size_t len);
unsigned int random_u32(void);

/* cert.c */
int cert_enroll(const wchar_t *server, const wchar_t *token, const wchar_t *name);
int cert_import_file(const wchar_t *path, const char *server_utf8, const char *name_utf8);
int cert_load(void);
void cert_unload(void);
void cert_uninstall(void);
PCCERT_CONTEXT cert_context(void);

/* net.c */
void net_start(void);
void net_stop(void);
void net_reconnect_now(void);
int net_post_json(const char *path, const char *json, int with_client_cert, char *out, size_t outcap);
int net_http_get(const char *path, unsigned char **out, size_t *outlen, size_t maxlen);
int net_post_report(const char *kind, const char *name, const void *data, size_t len, const char *cmd_id);

/* actions.c */
void actions_handle_command(const char *start, const char *end);
void actions_set_policy(const char *consent_mode, const char *min_version);
void actions_stop_all(void);
int actions_busy(void);
int actions_verify_signature(const unsigned char *sig, size_t siglen, const unsigned char *data, size_t datalen);
void actions_spawn_update(const char *new_exe, const char *new_version);

/* ui.c */
int ui_banner_main(const wchar_t *label, const wchar_t *stop_event, const wchar_t *done_event);
int ui_message_main(const wchar_t *text);
void ui_start_helper(void);
void ui_stop_helper(void);
void ui_banner_start(const char *label);
void ui_banner_stop(void);
void ui_show_message(const char *utf8);
void ui_tick(void);

/* main.c */
int apply_update_main(void);

#endif
