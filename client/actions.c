/*
 * Actions demandees par le serveur.
 *
 * Lecture seule : processus, services, demarrage, infos systeme, reseau,
 * listes de fichiers. Reconnexion.
 * Actions sensibles (politique de consentement du serveur, journalisees) :
 * lecture / ecriture de fichiers, commandes a distance, partage d'ecran,
 * mise a jour signee.
 *
 * Politique "visible" (defaut) : un bandeau s'affiche dans la session de
 * l'utilisateur avec un bouton « Arreter l'action » qui arrete le partage
 * d'ecran et la commande en cours.
 * Politique "silent" (explicite cote serveur) : aucun bandeau, aucune
 * possibilite d'arret local ; chaque action reste journalisee.
 */
#include <winsock2.h>
#include <ws2tcpip.h>
#include "client.h"
#include <stdarg.h>
#include <tlhelp32.h>
#include <iphlpapi.h>
#include <winsvc.h>
#include <bcrypt.h>

#define REPORT_MAX 500000
#define FILE_MAX (3 * 1024 * 1024)
#define SHELL_TIMEOUT_MS 15000
#define SHELL_MAX 64 * 1024

static LONG g_screen_on = 0;
static LONG g_shell_on = 0;
static LONG g_shell_stop = 0;
static HANDLE g_shell_proc = NULL;

/* -------------------------- Tampon texte ------------------------- */

typedef struct {
    char *data;
    size_t len;
    size_t cap;
} Buf;

static int buf_reserve(Buf *b, size_t extra) {
    size_t need = b->len + extra + 1;
    size_t nc;
    char *nd;
    if (need <= b->cap) return 1;
    nc = b->cap ? b->cap * 2 : 1024;
    while (nc < need) nc *= 2;
    nd = (char *)realloc(b->data, nc);
    if (!nd) return 0;
    b->data = nd;
    b->cap = nc;
    return 1;
}

static void buf_add(Buf *b, const char *s, size_t n) {
    if (!s || b->len >= REPORT_MAX) return;
    if (n > REPORT_MAX - b->len) n = REPORT_MAX - b->len;
    if (n == 0) n = 0;
    if (!buf_reserve(b, n)) return;
    memcpy(b->data + b->len, s, n);
    b->len += n;
    b->data[b->len] = 0;
}

static void buf_adds(Buf *b, const char *s) {
    buf_add(b, s, s ? strlen(s) : 0);
}

static void buf_addf(Buf *b, const char *fmt, ...) {
    char tmp[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    tmp[sizeof tmp - 1] = 0;
    buf_adds(b, tmp);
}

/* --------------------- Journal et avis serveur -------------------- */

static void journal(const char *fmt, ...) {
    char text[1300];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof text, fmt, ap);
    va_end(ap);
    text[sizeof text - 1] = 0;
    journal_write("%s", text);
}

/* Enregistre dans le journal local et previent le serveur (journal serveur). */
static void notify(const char *fmt, ...) {
    char text[600];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof text, fmt, ap);
    va_end(ap);
    text[sizeof text - 1] = 0;
    journal_write("%s", text);
    net_post_report("notice", NULL, text, strlen(text), g_client.active_cmd[0] ? g_client.active_cmd : "0");
}

/* --------------------- Etat visible (bouton Stop) ------------------ */

static void refresh_active(void) {
    /* Le bandeau est ferme automatiquement par ui_tick quand l'action finit. */
}

static void stop_screen_video(void) {
    InterlockedExchange(&g_screen_on, 0);
}

static void stop_shell_process(void) {
    HANDLE proc;
    if (!InterlockedCompareExchange(&g_shell_on, 0, 0)) return;
    InterlockedExchange(&g_shell_stop, 1);
    proc = (HANDLE)InterlockedCompareExchangePointer((PVOID volatile *)&g_shell_proc, NULL, NULL);
    if (proc) TerminateProcess(proc, 1);
}

/* Bouton « Arreter l'action » et arret du service : tout arreter. */
void actions_stop_all(void) {
    LONG was_screen = InterlockedExchange(&g_screen_on, 0);
    LONG was_shell = InterlockedCompareExchange(&g_shell_on, 0, 0);
    stop_shell_process();
    if (was_screen || was_shell) notify("Action arrêtée par la personne au poste.");
    refresh_active();
}

int actions_busy(void) {
    return InterlockedCompareExchange(&g_screen_on, 0, 0) || InterlockedCompareExchange(&g_shell_on, 0, 0);
}

/* Politique recue au check-in : consentement et version minimale imposee. */
void actions_set_policy(const char *consent_mode, const char *min_version) {
    if (consent_mode && (strcmp(consent_mode, "visible") == 0 || strcmp(consent_mode, "silent") == 0)) {
        snprintf(g_client.consent_mode, sizeof g_client.consent_mode, "%s", consent_mode);
    }
    if (min_version && *min_version) {
        snprintf(g_client.min_version, sizeof g_client.min_version, "%s", min_version);
    }
}

/* --------------------- Utilitaires systeme ----------------------- */

static void trim_inplace(char *s) {
    char *p = s;
    size_t n;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (p != s) memmove(s, p, strlen(p) + 1);
    n = strlen(s);
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n')) s[--n] = 0;
}

static int reg_get_sz(HKEY root, const wchar_t *subkey, const wchar_t *value, REGSAM flags, char *out,
                      size_t outlen) {
    HKEY key;
    DWORD type = 0;
    wchar_t data[1024];
    DWORD size = sizeof data;

    out[0] = 0;
    if (RegOpenKeyExW(root, subkey, 0, KEY_QUERY_VALUE | flags, &key) != ERROR_SUCCESS) return 0;
    if (RegQueryValueExW(key, value, NULL, &type, (BYTE *)data, &size) != ERROR_SUCCESS ||
        (type != REG_SZ && type != REG_EXPAND_SZ)) {
        RegCloseKey(key);
        return 0;
    }
    RegCloseKey(key);
    data[1023] = 0;
    wide_to_utf8(data, out, outlen);
    trim_inplace(out);
    return out[0] != 0;
}

static int start_thread(LPTHREAD_START_ROUTINE fn, LPVOID arg) {
    HANDLE h = CreateThread(NULL, 0, fn, arg, 0, NULL);
    if (!h) return 0;
    CloseHandle(h);
    return 1;
}

/* ------------------------ Lecture seule --------------------------- */

static void append_run_key(Buf *b, const char *scope, HKEY root, const wchar_t *subkey, REGSAM flags) {
    HKEY key;
    DWORD idx = 0;

    if (RegOpenKeyExW(root, subkey, 0, KEY_READ | flags, &key) != ERROR_SUCCESS) return;
    for (;;) {
        wchar_t name[256];
        wchar_t data[1024];
        DWORD nlen = 256, dlen = sizeof data, type = 0;
        LONG r = RegEnumValueW(key, idx++, name, &nlen, NULL, &type, (BYTE *)data, &dlen);
        char cname[600], cdata[1100];
        if (r != ERROR_SUCCESS) break;
        if (type != REG_SZ && type != REG_EXPAND_SZ) continue;
        name[255] = 0;
        data[1023] = 0;
        wide_to_utf8(name, cname, sizeof cname);
        wide_to_utf8(data, cdata, sizeof cdata);
        buf_addf(b, "%s\t%s\t%s\n", scope, cname, cdata);
    }
    RegCloseKey(key);
}

static void append_startup_folder(Buf *b, const char *scope, const wchar_t *envname, const wchar_t *rel) {
    wchar_t env[MAX_PATH], path[1024], full[1200];
    WIN32_FIND_DATAW fd;
    HANDLE h;
    DWORD n = GetEnvironmentVariableW(envname, env, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return;
    swprintf(path, 1024, L"%ls%ls", env, rel);
    swprintf(full, 1200, L"%ls\\*", path);
    h = FindFirstFileW(full, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        char cname[600], cpath[1200];
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        swprintf(full, 1200, L"%ls\\%ls", path, fd.cFileName);
        wide_to_utf8(fd.cFileName, cname, sizeof cname);
        wide_to_utf8(full, cpath, sizeof cpath);
        buf_addf(b, "%s\t%s\t%s\n", scope, cname, cpath);
    } while (FindNextFileW(h, &fd));
    CloseHandle(h);
}

static void collect_startup(Buf *b) {
    append_run_key(b, "HKCU", HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run",
                   KEY_WOW64_64KEY);
    append_run_key(b, "HKLM", HKEY_LOCAL_MACHINE, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run",
                   KEY_WOW64_64KEY);
    append_run_key(b, "HKLM 32 bits", HKEY_LOCAL_MACHINE,
                   L"Software\\WOW6432Node\\Microsoft\\Windows\\CurrentVersion\\Run", 0);
    append_startup_folder(b, "Dossier utilisateur", L"APPDATA",
                          L"\\Microsoft\\Windows\\Start Menu\\Programs\\Startup");
    append_startup_folder(b, "Dossier commun", L"ProgramData",
                          L"\\Microsoft\\Windows\\Start Menu\\Programs\\Startup");
}

static void collect_procs(Buf *b) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    PROCESSENTRY32W pe;
    if (snap == INVALID_HANDLE_VALUE) return;
    pe.dwSize = sizeof pe;
    if (Process32FirstW(snap, &pe)) {
        do {
            char name[320];
            wide_to_utf8(pe.szExeFile, name, sizeof name);
            buf_addf(b, "%lu\t%s\n", (unsigned long)pe.th32ProcessID, name);
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
}

static const char *service_state_label(DWORD state) {
    switch (state) {
        case SERVICE_RUNNING: return "En cours";
        case SERVICE_STOPPED: return "Arrêté";
        case SERVICE_START_PENDING: return "Démarrage";
        case SERVICE_STOP_PENDING: return "Arrêt";
        case SERVICE_PAUSED: return "En pause";
        case SERVICE_CONTINUE_PENDING: return "Reprise";
        case SERVICE_PAUSE_PENDING: return "Pause";
        default: return "?";
    }
}

static void collect_services(Buf *b) {
    SC_HANDLE scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_ENUMERATE_SERVICE);
    DWORD size = 256 * 1024, needed = 0, count = 0, resume = 0;
    BYTE *buf = NULL;
    int attempt;

    if (!scm) return;
    for (attempt = 0; attempt < 4; attempt++) {
        buf = (BYTE *)malloc(size);
        if (!buf) break;
        resume = 0;
        if (EnumServicesStatusExW(scm, SC_ENUM_PROCESS_INFO, SERVICE_WIN32, SERVICE_STATE_ALL, buf, size,
                                  &needed, &count, &resume, NULL)) {
            break;
        }
        free(buf);
        buf = NULL;
        if (GetLastError() != ERROR_MORE_DATA) break;
        size = needed + 8192;
    }
    if (buf) {
        ENUM_SERVICE_STATUS_PROCESSW *svc = (ENUM_SERVICE_STATUS_PROCESSW *)buf;
        DWORD i;
        for (i = 0; i < count; i++) {
            char display[600], sname[300];
            wide_to_utf8(svc[i].lpDisplayName, display, sizeof display);
            wide_to_utf8(svc[i].lpServiceName, sname, sizeof sname);
            buf_addf(b, "%s\t%s\t%s\n", service_state_label(svc[i].ServiceStatusProcess.dwCurrentState),
                     display, sname);
        }
        free(buf);
    }
    CloseServiceHandle(scm);
}

static void append_network_info(Buf *b) {
    ULONG size = 32 * 1024;
    IP_ADAPTER_ADDRESSES *aa = NULL;
    int attempt;

    for (attempt = 0; attempt < 3; attempt++) {
        ULONG r;
        aa = (IP_ADAPTER_ADDRESSES *)malloc(size);
        if (!aa) return;
        r = GetAdaptersAddresses(AF_INET,
                                 GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
                                 NULL, aa, &size);
        if (r == NO_ERROR) break;
        free(aa);
        aa = NULL;
        if (r != ERROR_BUFFER_OVERFLOW) break;
    }
    if (!aa) return;

    {
        IP_ADAPTER_ADDRESSES *a;
        for (a = aa; a; a = a->Next) {
            IP_ADAPTER_UNICAST_ADDRESS *u;
            const unsigned char *addr = NULL;
            if (a->OperStatus != IfOperStatusUp || a->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
            for (u = a->FirstUnicastAddress; u; u = u->Next) {
                if (u->Address.lpSockaddr && u->Address.lpSockaddr->sa_family == AF_INET) {
                    addr = (const unsigned char *)u->Address.lpSockaddr->sa_data + 2;
                    break;
                }
            }
            if (!addr) continue;
            buf_addf(b, "ip\t%u.%u.%u.%u\n", addr[0], addr[1], addr[2], addr[3]);
            if (a->PhysicalAddressLength >= 6) {
                char mac[40];
                unsigned i;
                mac[0] = 0;
                for (i = 0; i < 6; i++) {
                    snprintf(mac + i * 3, sizeof mac - i * 3, "%s%02X", i ? "-" : "",
                             a->PhysicalAddress[i]);
                }
                buf_addf(b, "mac\t%s\n", mac);
            }
            break;
        }
    }
    free(aa);
}

static void collect_info(Buf *b) {
    char val[512];
    unsigned long used = 0, total = 0;
    SYSTEM_INFO si;
    wchar_t wdom[256];
    DWORD wlen = 256;

    buf_addf(b, "build\t%d\n", get_os_build());
    if (reg_get_sz(HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0",
                   L"ProcessorNameString", KEY_WOW64_64KEY, val, sizeof val)) {
        buf_addf(b, "cpu\t%s\n", val);
    }
    GetNativeSystemInfo(&si);
    buf_addf(b, "cores\t%lu\n", (unsigned long)si.dwNumberOfProcessors);
    get_mem_mb(&used, &total);
    buf_addf(b, "memtot\t%lu\n", total);
    append_network_info(b);
    buf_addf(b, "uptime\t%llu\n", (unsigned long long)(GetTickCount64() / 1000));
    buf_addf(b, "screen\t%d × %d\n", (int)GetSystemMetrics(SM_CXSCREEN),
             (int)GetSystemMetrics(SM_CYSCREEN));
    wdom[0] = 0;
    if (!GetComputerNameExW(ComputerNameDnsDomain, wdom, &wlen) || !wdom[0]) {
        wlen = 256;
        if (!GetComputerNameExW(ComputerNamePhysicalDnsDomain, wdom, &wlen)) wdom[0] = 0;
    }
    if (wdom[0]) {
        wide_to_utf8(wdom, val, sizeof val);
        buf_addf(b, "domain\t%s\n", val);
    }
    {
        wchar_t root[4] = L"A:\\";
        wchar_t c;
        for (c = L'A'; c <= L'Z'; c++) {
            ULARGE_INTEGER totalb, freeb, avail;
            root[0] = c;
            if (GetDriveTypeW(root) != DRIVE_FIXED) continue;
            if (!GetDiskFreeSpaceExW(root, &avail, &totalb, &freeb)) continue;
            buf_addf(b, "disk\t%c: %llu Go libres sur %llu Go\n", (char)c,
                     (unsigned long long)(freeb.QuadPart / (1024ULL * 1024ULL * 1024ULL)),
                     (unsigned long long)(totalb.QuadPart / (1024ULL * 1024ULL * 1024ULL)));
        }
    }
}


typedef struct {
    DWORD pid;
    char name[80];
} ProcName;

static ProcName *load_proc_names(size_t *count) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    PROCESSENTRY32W pe;
    ProcName *list = NULL;
    size_t n = 0, cap = 0;
    *count = 0;
    if (snap == INVALID_HANDLE_VALUE) return NULL;
    pe.dwSize = sizeof pe;
    if (Process32FirstW(snap, &pe)) {
        do {
            if (n == cap) {
                size_t nc = cap ? cap * 2 : 128;
                ProcName *nl = (ProcName *)realloc(list, nc * sizeof *nl);
                if (!nl) break;
                list = nl;
                cap = nc;
            }
            list[n].pid = pe.th32ProcessID;
            wide_to_utf8(pe.szExeFile, list[n].name, sizeof list[n].name);
            n++;
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    *count = n;
    return list;
}

static const char *proc_name(ProcName *list, size_t count, DWORD pid) {
    size_t i;
    for (i = 0; i < count; i++) {
        if (list[i].pid == pid) return list[i].name;
    }
    return "?";
}

static void fmt_ip4(DWORD addr, unsigned port, char *out, size_t outn) {
    const unsigned char *p = (const unsigned char *)&addr;
    if (port) {
        unsigned p16 = port & 0xFFFF;
        unsigned host = ((p16 & 0xFF) << 8) | ((p16 >> 8) & 0xFF);
        snprintf(out, outn, "%u.%u.%u.%u:%u", p[0], p[1], p[2], p[3], host);
    } else {
        snprintf(out, outn, "%u.%u.%u.%u:*", p[0], p[1], p[2], p[3]);
    }
}

static const char *tcp_state_label(DWORD s) {
    switch (s) {
        case 1: return "Fermé";
        case 2: return "Écoute";
        case 3: return "SYN envoyé";
        case 4: return "SYN reçu";
        case 5: return "Établi";
        case 6: return "FIN wait 1";
        case 7: return "FIN wait 2";
        case 8: return "Close wait";
        case 9: return "Fermeture";
        case 10: return "Last ack";
        case 11: return "Time wait";
        case 12: return "Supprimé";
        default: return "?";
    }
}

/* Connexions TCP et UDP (IPv4) avec le processus proprietaire. Lecture seule. */
static void collect_net(Buf *b) {
    size_t pcount = 0;
    ProcName *procs = load_proc_names(&pcount);
    DWORD size;
    void *table;
    int attempt;

    size = 32 * 1024;
    table = NULL;
    for (attempt = 0; attempt < 3; attempt++) {
        DWORD r;
        table = malloc(size);
        if (!table) break;
        r = GetExtendedTcpTable(table, &size, TRUE, AF_INET, TCP_TABLE_OWNER_PID_ALL, 0);
        if (r == NO_ERROR) break;
        free(table);
        table = NULL;
        if (r != ERROR_INSUFFICIENT_BUFFER) break;
    }
    if (table) {
        MIB_TCPTABLE_OWNER_PID *t = (MIB_TCPTABLE_OWNER_PID *)table;
        DWORD i;
        for (i = 0; i < t->dwNumEntries; i++) {
            MIB_TCPROW_OWNER_PID *row = &t->table[i];
            char local[64], remote[64];
            fmt_ip4(row->dwLocalAddr, (unsigned)row->dwLocalPort, local, sizeof local);
            fmt_ip4(row->dwRemoteAddr, (unsigned)row->dwRemotePort, remote, sizeof remote);
            buf_addf(b, "TCP\t%s\t%s\t%s\t%lu\t%s\n", local, remote, tcp_state_label(row->dwState),
                     (unsigned long)row->dwOwningPid, proc_name(procs, pcount, row->dwOwningPid));
        }
        free(table);
    }

    size = 16 * 1024;
    table = NULL;
    for (attempt = 0; attempt < 3; attempt++) {
        DWORD r;
        table = malloc(size);
        if (!table) break;
        r = GetExtendedUdpTable(table, &size, TRUE, AF_INET, UDP_TABLE_OWNER_PID, 0);
        if (r == NO_ERROR) break;
        free(table);
        table = NULL;
        if (r != ERROR_INSUFFICIENT_BUFFER) break;
    }
    if (table) {
        MIB_UDPTABLE_OWNER_PID *t = (MIB_UDPTABLE_OWNER_PID *)table;
        DWORD i;
        for (i = 0; i < t->dwNumEntries; i++) {
            MIB_UDPROW_OWNER_PID *row = &t->table[i];
            char local[64];
            fmt_ip4(row->dwLocalAddr, (unsigned)row->dwLocalPort, local, sizeof local);
            buf_addf(b, "UDP\t%s\t*\t*\t%lu\t%s\n", local, (unsigned long)row->dwOwningPid,
                     proc_name(procs, pcount, row->dwOwningPid));
        }
        free(table);
    }
    free(procs);
}

/* ------------------------- Fichiers ------------------------------ */

static void collect_files(Buf *b, const char *path_in) {
    char clean[512];
    wchar_t wpath[1024], pattern[1100];
    WIN32_FIND_DATAW fd;
    HANDLE h;
    size_t l;

    snprintf(clean, sizeof clean, "%s", (path_in && *path_in) ? path_in : "C:\\");
    to_wide(clean, wpath, 1024);
    l = wcslen(wpath);
    if (l == 0) {
        swprintf(wpath, 1024, L"C:\\");
        l = 3;
    }
    if (l == 2 && wpath[1] == L':') {
        swprintf(pattern, 1100, L"%ls\\*", wpath);
    } else if (wpath[l - 1] == L'\\' || wpath[l - 1] == L'/') {
        swprintf(pattern, 1100, L"%ls*", wpath);
    } else {
        swprintf(pattern, 1100, L"%ls\\*", wpath);
    }
    h = FindFirstFileW(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) {
        buf_adds(b, "E\tImpossible d'ouvrir ce dossier.\n");
        return;
    }
    do {
        char name[600];
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
        wide_to_utf8(fd.cFileName, name, sizeof name);
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            buf_addf(b, "D\t%s\n", name);
        } else {
            ULONGLONG sz = ((ULONGLONG)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
            SYSTEMTIME st;
            char date[32] = "";
            if (FileTimeToSystemTime(&fd.ftLastWriteTime, &st)) {
                snprintf(date, sizeof date, "%04d-%02d-%02d %02d:%02d", st.wYear, st.wMonth, st.wDay,
                         st.wHour, st.wMinute);
            }
            buf_addf(b, "F\t%s\t%llu\t%s\n", name, (unsigned long long)sz, date);
        }
    } while (FindNextFileW(h, &fd));
    CloseHandle(h);
}

static const wchar_t *path_basename(const wchar_t *wpath, wchar_t *out, size_t outn) {
    const wchar_t *p = wcsrchr(wpath, L'\\');
    const wchar_t *q = wcsrchr(wpath, L'/');
    const wchar_t *b = p > q ? p : q;
    b = b ? b + 1 : wpath;
    wcsncpy(out, b, outn - 1);
    out[outn - 1] = 0;
    return out;
}

/* Politique de consentement (serveur) : "visible" = bandeau + bouton
 * « Arreter l'action » ; "silent" = aucun bandeau (politique explicite,
 * journalisee). L'action continue : le bandeau informe et permet l'arret. */
static int consent_begin(const char *label) {
    ui_banner_start(label);
    journal("Action sensible (politique %s) : %s", g_client.consent_mode, label);
    return 1;
}

static void handle_fileget(const char *path) {
    wchar_t wpath[1024], wbase[300];
    char base[400];
    HANDLE h;
    LARGE_INTEGER size;
    unsigned char *data;
    DWORD got = 0;

    if (!path || !*path) return;
    if (!consent_begin("Lecture de fichiers")) return;
    to_wide(path, wpath, 1024);
    h = CreateFileW(wpath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        notify("Fichier illisible : %s", path);
        return;
    }
    if (!GetFileSizeEx(h, &size) || size.QuadPart < 0 || size.QuadPart > FILE_MAX) {
        CloseHandle(h);
        notify("Fichier trop grand (max 3 Mo) ou illisible : %s", path);
        return;
    }
    data = (unsigned char *)malloc((size_t)size.QuadPart + 1);
    if (!data || (size.QuadPart > 0 && !ReadFile(h, data, (DWORD)size.QuadPart, &got, NULL))) {
        CloseHandle(h);
        free(data);
        notify("Lecture impossible : %s", path);
        return;
    }
    CloseHandle(h);
    path_basename(wpath, wbase, 300);
    wide_to_utf8(wbase, base, sizeof base);
    journal("Fichier lu : %s", path);
    if (!net_post_report("file", base, data, got, g_client.active_cmd))
        notify("Envoi du fichier impossible : %s", path);
    free(data);
}

static void handle_fileput(const char *path, const char *token) {
    char label[600];
    char url[200];
    wchar_t wpath[1024];
    unsigned char *data = NULL;
    size_t len = 0;
    HANDLE h;
    DWORD wrote = 0;

    if (!path || !*path || !token || !*token) return;
    snprintf(label, sizeof label, "Écriture de fichier : %s", path);
    if (!consent_begin(label)) return;
    journal("Écriture de fichier : %s", path);
    snprintf(url, sizeof url, "/api/client/download?token=%s", token);
    if (!net_http_get(url, &data, &len, FILE_MAX)) {
        notify("Téléchargement du fichier impossible : %s", path);
        return;
    }
    to_wide(path, wpath, 1024);
    h = CreateFileW(wpath, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        free(data);
        notify("Écriture impossible : %s", path);
        return;
    }
    if (len == 0 || WriteFile(h, data, (DWORD)len, &wrote, NULL)) {
        if (len == 0) wrote = 0;
    } else {
        wrote = 0;
    }
    CloseHandle(h);
    free(data);
    if (wrote == len) notify("Fichier écrit : %s (%lu octets)", path, (unsigned long)len);
    else notify("Écriture incomplète : %s", path);
}

/* --------------------- Gestion du poste -------------------------- */

/* Bandeau commun pour les actions de gestion (processus, service, fichier,
 * demarrage). */
static int consent_manage(void) {
    return consent_begin("Gestion du poste");
}

static void handle_kill(unsigned long pid) {
    HANDLE h;

    if (pid == 0) return;
    if (!consent_manage()) return;
    h = OpenProcess(PROCESS_TERMINATE, FALSE, (DWORD)pid);
    if (!h) {
        notify("Processus impossible à terminer : PID %lu (accès refusé).", pid);
        return;
    }
    if (TerminateProcess(h, 1)) {
        journal("Processus terminé : PID %lu", pid);
        notify("Processus terminé : PID %lu.", pid);
    } else {
        notify("Processus impossible à terminer : PID %lu.", pid);
    }
    CloseHandle(h);
}

static void handle_service(const char *name, const char *op) {
    SC_HANDLE scm, svc;
    wchar_t wname[256];
    int start;

    if (!name || !*name || !op || !*op) return;
    start = strcmp(op, "start") == 0;
    if (!start && strcmp(op, "stop") != 0) return;
    if (!consent_manage()) return;
    to_wide(name, wname, 256);
    scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT);
    if (!scm) {
        notify("Service impossible à modifier : accès refusé au gestionnaire de services.");
        return;
    }
    svc = OpenServiceW(scm, wname, start ? SERVICE_START : SERVICE_STOP);
    if (!svc) {
        notify("Service introuvable ou accès refusé : %s", name);
        CloseServiceHandle(scm);
        return;
    }
    if (start) {
        if (StartServiceW(svc, 0, NULL)) {
            journal("Service démarré : %s", name);
            notify("Service démarré : %s.", name);
        } else if (GetLastError() == ERROR_SERVICE_ALREADY_RUNNING) {
            notify("Service déjà démarré : %s.", name);
        } else {
            notify("Service impossible à démarrer : %s (accès refusé ?).", name);
        }
    } else {
        SERVICE_STATUS st;
        if (ControlService(svc, SERVICE_CONTROL_STOP, &st)) {
            journal("Service stoppé : %s", name);
            notify("Service stoppé : %s.", name);
        } else if (GetLastError() == ERROR_SERVICE_NOT_ACTIVE) {
            notify("Service déjà stoppé : %s.", name);
        } else {
            notify("Service impossible à arrêter : %s (accès refusé ?).", name);
        }
    }
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
}

/* Dossiers systeme proteges : leur suppression est toujours refusee.
 * Rend 1 si path (UTF-8) est un de ces dossiers ou se trouve dedans. */
static int is_protected_path(const char *path) {
    static const wchar_t *const roots[] = {
        L"\\Windows", L"\\Program Files", L"\\Program Files (x86)", L"\\Users", L"\\ProgramData",
    };
    wchar_t wpath[1024];
    wchar_t full[1024];
    DWORD n;
    size_t i, wlen, rlen;
    const char *p = path;

    /* Prefixe \\?\ (chemin long) : on l'enleve avant normalisation. */
    if (p[0] == '\\' && p[1] == '\\' && p[2] == '?' && p[3] == '\\') p += 4;
    to_wide(p, wpath, 1024);
    n = GetFullPathNameW(wpath, 1024, full, NULL);
    if (n == 0 || n >= 1024) return 1; /* chemin illisible : on refuse par prudence */
    wlen = wcslen(full);
    while (wlen > 0 && (full[wlen - 1] == L'\\' || full[wlen - 1] == L'/')) full[--wlen] = 0;
    /* Lettre de lecteur + ":" + "\" */
    if (wlen < 3 || full[1] != L':' || full[2] != L'\\') return 0;
    wlen -= 2;
    for (i = 0; i < sizeof roots / sizeof roots[0]; i++) {
        rlen = wcslen(roots[i]);
        if (wlen >= rlen && _wcsnicmp(full + 2, roots[i], rlen) == 0 &&
            (wlen == rlen || full[2 + rlen] == L'\\')) {
            return 1;
        }
    }
    return 0;
}

static void handle_filedel(const char *path) {
    wchar_t wpath[1024];
    DWORD attr;
    size_t len;

    if (!path || !*path) return;
    len = strlen(path);
    /* Pas de racine de disque, pas de joker. */
    if (len < 4 || strchr(path, '*') || strchr(path, '?')) {
        notify("Suppression refusée : chemin invalide.");
        return;
    }
    if (is_protected_path(path)) {
        notify("Suppression refusée : dossier système.");
        return;
    }
    if (!consent_manage()) return;
    to_wide(path, wpath, 1024);
    attr = GetFileAttributesW(wpath);
    if (attr == INVALID_FILE_ATTRIBUTES) {
        notify("Suppression impossible : introuvable (%s).", path);
        return;
    }
    if (attr & FILE_ATTRIBUTE_DIRECTORY) {
        if (RemoveDirectoryW(wpath)) {
            journal("Dossier supprimé : %s", path);
            notify("Dossier supprimé : %s.", path);
        } else {
            notify("Suppression impossible : dossier non vide ou accès refusé (%s).", path);
        }
    } else {
        if (DeleteFileW(wpath)) {
            journal("Fichier supprimé : %s", path);
            notify("Fichier supprimé : %s.", path);
        } else {
            notify("Suppression impossible : accès refusé (%s).", path);
        }
    }
}

static void handle_startupdel(const char *scope, const char *name, const char *path) {
    if (!scope || !*scope || !name || !*name) return;
    if (!consent_manage()) return;
    if (strcmp(scope, "HKCU") == 0 || strcmp(scope, "HKLM") == 0 || strcmp(scope, "HKLM 32 bits") == 0) {
        HKEY root = strcmp(scope, "HKCU") == 0 ? HKEY_CURRENT_USER : HKEY_LOCAL_MACHINE;
        REGSAM flags = strcmp(scope, "HKLM 32 bits") == 0 ? 0 : KEY_WOW64_64KEY;
        HKEY key;
        wchar_t wname[512];

        to_wide(name, wname, 512);
        if (RegOpenKeyExW(root, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", 0,
                          KEY_SET_VALUE | flags, &key) != ERROR_SUCCESS) {
            notify("Démarrage : accès refusé à la base de registre.");
            return;
        }
        if (RegDeleteValueW(key, wname) == ERROR_SUCCESS) {
            journal("Entrée de démarrage supprimée : %s (%s)", scope, name);
            notify("Entrée de démarrage supprimée : %s.", name);
        } else {
            notify("Démarrage : suppression impossible ou entrée introuvable (%s).", name);
        }
        RegCloseKey(key);
        return;
    }
    if (strcmp(scope, "Dossier utilisateur") == 0 || strcmp(scope, "Dossier commun") == 0) {
        wchar_t wpath[1024];
        if (!path || !*path) {
            notify("Démarrage : chemin manquant.");
            return;
        }
        to_wide(path, wpath, 1024);
        if (DeleteFileW(wpath)) {
            journal("Entrée de démarrage supprimée : %s (%s)", scope, path);
            notify("Entrée de démarrage supprimée : %s.", name);
        } else {
            notify("Démarrage : suppression impossible ou fichier introuvable (%s).", name);
        }
        return;
    }
    notify("Démarrage : portée inconnue.");
}

/* -------------------------- Terminal ----------------------------- */

typedef struct {
    char cmd[512];
    char cmdId[40];
} ShellJob;

static DWORD WINAPI shell_thread(LPVOID arg) {
    ShellJob *job = (ShellJob *)arg;
    char cmd_id[40];
    wchar_t wcmd[1024], cmdline[1300];
    SECURITY_ATTRIBUTES sa;
    HANDLE rd = NULL, wr = NULL;
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    char *out = NULL;
    size_t cap = SHELL_MAX, len = 0;
    DWORD code = 0;
    int started = 0, stopped = 0;
    ULONGLONG start;

    memset(&pi, 0, sizeof pi);
    memset(&si, 0, sizeof si);
    memset(&sa, 0, sizeof sa);

    snprintf(cmd_id, sizeof cmd_id, "%s", job->cmdId);
    to_wide(job->cmd, wcmd, 1024);
    swprintf(cmdline, 1300, L"cmd.exe /c %ls", wcmd);
    free(job);
    snprintf(g_client.active_cmd, sizeof g_client.active_cmd, "%s", cmd_id);

    out = (char *)malloc(cap + 1);
    if (!out) {
        notify("Commande impossible : mémoire insuffisante.");
        goto done;
    }
    sa.nLength = sizeof sa;
    sa.bInheritHandle = TRUE;
    if (!CreatePipe(&rd, &wr, &sa, 0)) {
        notify("Commande impossible : tuyau non créé.");
        goto done;
    }
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdOutput = wr;
    si.hStdError = wr;
    si.hStdInput = NULL;
    if (!CreateProcessW(NULL, cmdline, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
        notify("Commande impossible : cmd.exe non lancé.");
        goto done;
    }
    started = 1;
    InterlockedExchangePointer((PVOID volatile *)&g_shell_proc, pi.hProcess);
    CloseHandle(wr);
    wr = NULL;

    start = GetTickCount64();
    for (;;) {
        DWORD avail = 0;
        if (!PeekNamedPipe(rd, NULL, 0, NULL, &avail, NULL)) break;
        if (avail > 0) {
            DWORD want = (DWORD)(cap - len);
            DWORD got = 0;
            if (want > avail) want = avail;
            if (want > 4096) want = 4096;
            if (want == 0) {
                TerminateProcess(pi.hProcess, 1);
                break;
            }
            if (!ReadFile(rd, out + len, want, &got, NULL) || got == 0) break;
            len += got;
        } else {
            if (WaitForSingleObject(pi.hProcess, 0) == WAIT_OBJECT_0) break;
            if (InterlockedCompareExchange(&g_shell_stop, 0, 0)) {
                TerminateProcess(pi.hProcess, 1);
                stopped = 1;
                break;
            }
            if (GetTickCount64() - start > SHELL_TIMEOUT_MS) {
                TerminateProcess(pi.hProcess, 1);
                stopped = 2;
                break;
            }
            Sleep(30);
        }
    }
    WaitForSingleObject(pi.hProcess, 2000);
    GetExitCodeProcess(pi.hProcess, &code);
    InterlockedExchangePointer((PVOID volatile *)&g_shell_proc, NULL);

    out[len] = 0;
    {
        /* Sortie de cmd.exe : page OEM vers UTF-8. */
        size_t need = len * 3 + 128;
        wchar_t *wbuf = (wchar_t *)malloc((len + 2) * sizeof(wchar_t));
        char *utf8 = (char *)malloc(need);
        if (utf8 && wbuf) {
            int wn = len > 0 ? MultiByteToWideChar(CP_OEMCP, 0, out, (int)len, wbuf, (int)(len + 1)) : 0;
            int un = 0;
            size_t tail;
            if (wn < 0) wn = 0;
            wbuf[wn] = 0;
            if (wn > 0) {
                un = WideCharToMultiByte(CP_UTF8, 0, wbuf, wn, utf8, (int)need - 1, NULL, NULL);
                if (un < 0) un = 0;
            }
            utf8[un] = 0;
            tail = (size_t)un;
            if (stopped == 1) {
                snprintf(utf8 + tail, need - tail, "\n\n[commande arrêtée par la personne au poste]");
            } else if (stopped == 2) {
                snprintf(utf8 + tail, need - tail, "\n\n[commande interrompue après %d s]",
                         SHELL_TIMEOUT_MS / 1000);
            } else if (len == 0) {
                snprintf(utf8 + tail, need - tail, "(aucune sortie)\n\n[code de sortie : %lu]",
                         (unsigned long)code);
            } else {
                snprintf(utf8 + tail, need - tail, "\n[code de sortie : %lu]", (unsigned long)code);
            }
            net_post_report("shell", NULL, utf8, strlen(utf8), cmd_id);
        }
        free(wbuf);
        free(utf8);
    }

done:
    if (started) {
        CloseHandle(pi.hProcess);
        if (pi.hThread) CloseHandle(pi.hThread);
    }
    if (rd) CloseHandle(rd);
    if (wr) CloseHandle(wr);
    free(out);
    InterlockedExchange(&g_shell_on, 0);
    InterlockedExchange(&g_shell_stop, 0);
    refresh_active();
    return 0;
}

static void handle_shell(const char *cmd) {
    ShellJob *job;
    if (!cmd || !*cmd) return;
    if (InterlockedCompareExchange(&g_shell_on, 0, 0)) {
        notify("Commande refusée : une commande est déjà en cours.");
        return;
    }
    if (!consent_begin("Commandes à distance")) return;
    job = (ShellJob *)calloc(1, sizeof *job);
    if (!job) return;
    snprintf(job->cmd, sizeof job->cmd, "%s", cmd);
    snprintf(job->cmdId, sizeof job->cmdId, "%s", g_client.active_cmd);
    InterlockedExchange(&g_shell_stop, 0);
    InterlockedExchange(&g_shell_on, 1);
    refresh_active();
    journal("Commande demandée : %s", cmd);
    if (!start_thread(shell_thread, job)) {
        free(job);
        InterlockedExchange(&g_shell_on, 0);
        refresh_active();
        notify("Commande impossible : thread non créé.");
    }
}

/* ---------------------- Partage d'ecran -------------------------- */

typedef struct {
    char cmdId[40];
} ScreenJob;

static DWORD WINAPI screen_thread(LPVOID arg) {
    ScreenJob *job = (ScreenJob *)arg;
    char cmd_id[40];
    HDC screen;
    int sw, sh, tw, th, stride;
    HDC mem = NULL;
    BITMAPINFO bmi;
    void *bits = NULL;
    HBITMAP bmp = NULL;
    HGDIOBJ old = NULL;
    size_t pixel_bytes, total;
    unsigned char *frame = NULL;

    snprintf(cmd_id, sizeof cmd_id, "%s", job ? job->cmdId : "0");
    free(job);
    snprintf(g_client.active_cmd, sizeof g_client.active_cmd, "%s", cmd_id);

    screen = GetDC(NULL);
    if (!screen) {
        InterlockedExchange(&g_screen_on, 0);
        refresh_active();
        return 0;
    }
    sw = GetSystemMetrics(SM_CXSCREEN);
    sh = GetSystemMetrics(SM_CYSCREEN);
    if (sw < 1 || sh < 1) {
        ReleaseDC(NULL, screen);
        InterlockedExchange(&g_screen_on, 0);
        refresh_active();
        return 0;
    }
    tw = sw > 800 ? 800 : sw;
    th = sh * tw / sw;
    if (th < 1) th = 1;
    mem = CreateCompatibleDC(screen);
    memset(&bmi, 0, sizeof bmi);
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = tw;
    bmi.bmiHeader.biHeight = th;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 24;
    bmi.bmiHeader.biCompression = BI_RGB;
    if (mem) {
        bmp = CreateDIBSection(mem, &bmi, DIB_RGB_COLORS, &bits, NULL, 0);
        if (bmp) old = SelectObject(mem, bmp);
    }
    stride = (tw * 3 + 3) & ~3;
    pixel_bytes = (size_t)stride * (size_t)th;
    total = 54 + pixel_bytes;
    frame = (unsigned char *)malloc(total);
    if (mem && bmp && bits && frame) {
        while (InterlockedCompareExchange(&g_screen_on, 0, 0)) {
            BITMAPFILEHEADER *fh = (BITMAPFILEHEADER *)frame;
            BITMAPINFOHEADER *ih = (BITMAPINFOHEADER *)(frame + 14);
            int i;

            SetStretchBltMode(mem, HALFTONE);
            StretchBlt(mem, 0, 0, tw, th, screen, 0, 0, sw, sh, SRCCOPY);
            memset(frame, 0, 54);
            fh->bfType = 0x4D42;
            fh->bfOffBits = 54;
            fh->bfSize = (DWORD)total;
            ih->biSize = sizeof(BITMAPINFOHEADER);
            ih->biWidth = tw;
            ih->biHeight = th;
            ih->biPlanes = 1;
            ih->biBitCount = 24;
            ih->biSizeImage = (DWORD)pixel_bytes;
            memcpy(frame + 54, bits, pixel_bytes);
            net_post_report("screen", NULL, frame, total, cmd_id);
            for (i = 0; i < 10; i++) {
                if (!InterlockedCompareExchange(&g_screen_on, 0, 0)) break;
                Sleep(100);
            }
        }
    }
    free(frame);
    if (mem && old) SelectObject(mem, old);
    if (bmp) DeleteObject(bmp);
    if (mem) DeleteDC(mem);
    ReleaseDC(NULL, screen);
    refresh_active();
    return 0;
}

static void handle_screen(const char *state) {
    ScreenJob *job;
    if (state && strcmp(state, "stop") == 0) {
        if (InterlockedExchange(&g_screen_on, 0)) {
            journal("Partage d'écran arrêté par l'administrateur.");
            refresh_active();
        }
        return;
    }
    if (InterlockedCompareExchange(&g_screen_on, 0, 0)) return;
    stop_screen_video();
    if (!consent_begin("Partage d'écran")) return;
    job = (ScreenJob *)calloc(1, sizeof *job);
    if (!job) return;
    snprintf(job->cmdId, sizeof job->cmdId, "%s", g_client.active_cmd);
    InterlockedExchange(&g_screen_on, 1);
    refresh_active();
    if (!start_thread(screen_thread, job)) {
        free(job);
        InterlockedExchange(&g_screen_on, 0);
        refresh_active();
        notify("Partage d'écran impossible : thread non créé.");
    }
}

/* -------------------- Mise a jour signee ------------------------- */

/* Verifie la signature RSA PKCS#1 v1.5 SHA-256 (cle publique UPDATE_N/E). */
int actions_verify_signature(const unsigned char *sig, size_t siglen, const unsigned char *data,
                             size_t datalen) {
    unsigned char mod[512], exp[64];
    unsigned char blob[sizeof(BCRYPT_RSAKEY_BLOB) + 512 + 64];
    BCRYPT_RSAKEY_BLOB *hdr = (BCRYPT_RSAKEY_BLOB *)blob;
    BCRYPT_ALG_HANDLE alg = NULL, hash_alg = NULL;
    BCRYPT_KEY_HANDLE key = NULL;
    BCRYPT_HASH_HANDLE hash = NULL;
    PUCHAR hash_obj = NULL;
    DWORD objlen = 0, got = 0;
    unsigned char digest[32];
    BCRYPT_PKCS1_PADDING_INFO pad;
    int modlen, explen, ok = 0;

    if (!UPDATE_N[0] || !UPDATE_E[0] || siglen != 256) return 0;
    modlen = base64url_decode(UPDATE_N, mod, sizeof mod);
    explen = base64url_decode(UPDATE_E, exp, sizeof exp);
    if (modlen <= 0 || explen <= 0) return 0;

    memset(blob, 0, sizeof blob);
    hdr->Magic = BCRYPT_RSAPUBLIC_MAGIC;
    hdr->BitLength = (ULONG)(modlen * 8);
    hdr->cbPublicExp = (ULONG)explen;
    hdr->cbModulus = (ULONG)modlen;
    memcpy(blob + sizeof(BCRYPT_RSAKEY_BLOB), exp, (size_t)explen);
    memcpy(blob + sizeof(BCRYPT_RSAKEY_BLOB) + explen, mod, (size_t)modlen);

    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_RSA_ALGORITHM, NULL, 0) != 0) goto done;
    if (BCryptImportKeyPair(alg, NULL, BCRYPT_RSAPUBLIC_BLOB, &key, blob,
                            (ULONG)(sizeof(BCRYPT_RSAKEY_BLOB) + explen + modlen), 0) != 0) {
        goto done;
    }
    if (BCryptOpenAlgorithmProvider(&hash_alg, BCRYPT_SHA256_ALGORITHM, NULL, 0) != 0) goto done;
    if (BCryptGetProperty(hash_alg, BCRYPT_OBJECT_LENGTH, (PUCHAR)&objlen, sizeof objlen, &got, 0) != 0) {
        goto done;
    }
    hash_obj = (PUCHAR)malloc(objlen);
    if (!hash_obj) goto done;
    if (BCryptCreateHash(hash_alg, &hash, hash_obj, objlen, NULL, 0, 0) != 0) goto done;
    if (BCryptHashData(hash, (PUCHAR)data, (ULONG)datalen, 0) != 0) goto done;
    if (BCryptFinishHash(hash, digest, sizeof digest, 0) != 0) goto done;

    memset(&pad, 0, sizeof pad);
    pad.pszAlgId = BCRYPT_SHA256_ALGORITHM;
    ok = BCryptVerifySignature(key, &pad, digest, sizeof digest, (PUCHAR)sig, (ULONG)siglen,
                               BCRYPT_PAD_PKCS1) == 0;

done:
    free(hash_obj);
    if (hash) BCryptDestroyHash(hash);
    if (key) BCryptDestroyKey(key);
    if (hash_alg) BCryptCloseAlgorithmProvider(hash_alg, 0);
    if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    return ok;
}

static int semver_cmp(const char *a, const char *b) {
    int pa[3] = {0, 0, 0}, pb[3] = {0, 0, 0};
    int i;
    sscanf(a ? a : "", "%d.%d.%d", &pa[0], &pa[1], &pa[2]);
    sscanf(b ? b : "", "%d.%d.%d", &pb[0], &pb[1], &pb[2]);
    for (i = 0; i < 3; i++) {
        if (pa[i] != pb[i]) return pa[i] < pb[i] ? -1 : 1;
    }
    return 0;
}

/* Paquet signe : [signature RSA 256]["DVUP1"][u16 len version][version]
 * [u16 len minVersion][minVersion][executable]. */
static void handle_update(void) {
    unsigned char *pkg = NULL;
    size_t pkglen = 0;
    const size_t siglen = 256;
    const unsigned char *payload;
    size_t paylen, off;
    unsigned int vlen, mlen;
    char version[32], minver[32];
    wchar_t wnew[MAX_PATH + 16], wold[MAX_PATH + 16], wargs[4096], wver[64];
    HANDLE h;
    DWORD wrote = 0;
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;

    if (!consent_begin("Mise à jour de l'agent")) return;
    if (!net_http_get("/api/client/update", &pkg, &pkglen, 8 * 1024 * 1024) || pkglen < siglen + 16) {
        notify("Mise à jour indisponible : téléchargement impossible.");
        free(pkg);
        return;
    }
    payload = pkg + siglen;
    paylen = pkglen - siglen;
    if (!actions_verify_signature(pkg, siglen, payload, paylen)) {
        notify("Mise à jour refusée : signature invalide.");
        journal("Mise à jour refusée : signature RSA invalide.");
        free(pkg);
        return;
    }
    if (paylen < 9 || memcmp(payload, "DVUP1", 5) != 0) {
        notify("Mise à jour refusée : format inconnu.");
        free(pkg);
        return;
    }
    off = 5;
    vlen = (unsigned int)payload[off] | ((unsigned int)payload[off + 1] << 8);
    off += 2;
    if (off + vlen + 2 > paylen || vlen >= sizeof version) {
        notify("Mise à jour refusée : en-tête invalide.");
        free(pkg);
        return;
    }
    memcpy(version, payload + off, vlen);
    version[vlen] = 0;
    off += vlen;
    mlen = (unsigned int)payload[off] | ((unsigned int)payload[off + 1] << 8);
    off += 2;
    if (off + mlen > paylen || mlen >= sizeof minver) {
        notify("Mise à jour refusée : en-tête invalide.");
        free(pkg);
        return;
    }
    memcpy(minver, payload + off, mlen);
    minver[mlen] = 0;
    off += mlen;
    if (paylen - off < 1024) {
        notify("Mise à jour refusée : exécutable absent.");
        free(pkg);
        return;
    }
    /* Version minimale imposee : en-tete signe + politique recue au check-in. */
    if (semver_cmp(version, minver) < 0 || semver_cmp(version, g_client.min_version) < 0) {
        notify("Mise à jour refusée : version %s inférieure au minimum imposé.", version);
        journal("Mise à jour refusée : version %s < minimum (%s / %s).", version, minver, g_client.min_version);
        free(pkg);
        return;
    }
    swprintf(wnew, MAX_PATH + 16, L"%ls.new", g_client.exe_path);
    swprintf(wold, MAX_PATH + 16, L"%ls.old", g_client.exe_path);
    h = CreateFileW(wnew, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        notify("Mise à jour impossible : écriture refusée.");
        free(pkg);
        return;
    }
    if (!WriteFile(h, payload + off, (DWORD)(paylen - off), &wrote, NULL) || wrote != paylen - off) {
        CloseHandle(h);
        DeleteFileW(wnew);
        free(pkg);
        notify("Mise à jour impossible : écriture incomplète.");
        return;
    }
    CloseHandle(h);
    free(pkg);
    journal("Mise à jour %s vérifiée (signature RSA valide, version >= %s).", version, g_client.min_version);
    notify("Mise à jour %s vérifiée, application en cours.", version);
    /* Processus aide : arrête le service, remplace l'exécutable, redémarre,
       et revient à l'ancienne version si le nouveau service ne démarre pas. */
    to_wide(version, wver, 64);
    swprintf(wargs, 4096, L"-apply-update \"%ls\" \"%ls\" \"%ls\"", wnew, wold, wver);
    memset(&si, 0, sizeof si);
    memset(&pi, 0, sizeof pi);
    si.cb = sizeof si;
    if (CreateProcessW(g_client.exe_path, wargs, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
        if (pi.hProcess) CloseHandle(pi.hProcess);
        if (pi.hThread) CloseHandle(pi.hThread);
    } else {
        DeleteFileW(wnew);
        notify("Mise à jour impossible : processus de remplacement non lancé.");
    }
}

/* ------------------------ Ordres recus --------------------------- */

static void handle_order(const char *start, const char *end) {
    char action[32], kind[32], path[520], text[520], name[300], state[16], op[16], scope[48], cmd_id[40];
    long pid;

    cmd_id[0] = 0;
    json_get(start, end, "cmdId", cmd_id, sizeof cmd_id);
    snprintf(g_client.active_cmd, sizeof g_client.active_cmd, "%s", cmd_id[0] ? cmd_id : "0");
    if (!json_get(start, end, "action", action, sizeof action)) return;
    kind[0] = path[0] = text[0] = name[0] = state[0] = op[0] = scope[0] = 0;
    json_get(start, end, "kind", kind, sizeof kind);
    json_get(start, end, "path", path, sizeof path);
    json_get(start, end, "text", text, sizeof text);
    json_get(start, end, "name", name, sizeof name);
    json_get(start, end, "state", state, sizeof state);
    json_get(start, end, "op", op, sizeof op);
    json_get(start, end, "scope", scope, sizeof scope);
    pid = json_get_int(start, end, "pid", -1);
    journal("Ordre reçu : %s (cmdId %s)", action, g_client.active_cmd);

    if (strcmp(action, "message") == 0) {
        if (text[0]) {
            ui_show_message(text);
            notify("Message affiché : %s", text);
        }
    } else if (strcmp(action, "collect") == 0) {
        Buf b;
        memset(&b, 0, sizeof b);
        if (strcmp(kind, "info") == 0) collect_info(&b);
        else if (strcmp(kind, "procs") == 0) collect_procs(&b);
        else if (strcmp(kind, "svc") == 0) collect_services(&b);
        else if (strcmp(kind, "startup") == 0) collect_startup(&b);
        else if (strcmp(kind, "net") == 0) collect_net(&b);
        else if (strcmp(kind, "files") == 0) {
            if (!consent_begin("Lecture de fichiers")) return;
            journal("Dossier lu : %s", path[0] ? path : "C:\\");
            collect_files(&b, path);
        } else {
            return;
        }
        if (!b.data) buf_adds(&b, "");
        if (!net_post_report(kind, NULL, b.data ? b.data : "", b.len, g_client.active_cmd)) {
            notify("Envoi du résultat impossible (%s).", kind);
        }
        journal("Collecte %s envoyée (%lu octets).", kind, (unsigned long)b.len);
        free(b.data);
    } else if (strcmp(action, "reconnect") == 0) {
        journal("Reconnexion demandée par l'administrateur.");
        notify("Reconnexion demandée par l'administrateur.");
        net_reconnect_now();
    } else if (strcmp(action, "kill") == 0) {
        if (pid > 0) handle_kill((unsigned long)pid);
    } else if (strcmp(action, "svc") == 0) {
        handle_service(name, op);
    } else if (strcmp(action, "filedel") == 0) {
        handle_filedel(path);
    } else if (strcmp(action, "startupdel") == 0) {
        handle_startupdel(scope, name, path);
    } else if (strcmp(action, "fileget") == 0) {
        handle_fileget(path);
    } else if (strcmp(action, "fileput") == 0) {
        handle_fileput(path, name);
    } else if (strcmp(action, "shell") == 0) {
        handle_shell(text);
    } else if (strcmp(action, "screen") == 0) {
        handle_screen(state);
    } else if (strcmp(action, "update") == 0) {
        handle_update();
    }
}

/* Point d'entree : objet JSON de l'ordre recu dans "command" du check-in. */
void actions_handle_command(const char *start, const char *end) {
    handle_order(start, end);
}
