/*
 * Actions demandees par le serveur.
 *
 * Lecture seule : processus, services, demarrage, infos systeme, reseau,
 * listes de fichiers. Reconnexion.
 * Actions sensibles (accord de la personne au poste, journalisees) :
 * lecture / ecriture de fichiers, commandes a distance, partage d'ecran,
 * mise a jour signee.
 *
 * L'accord est demande par une boite de dialogue Windows au premier plan,
 * une fois par session (une nouvelle session = nouvelle demande).
 * Un bouton « Arreter l'action » dans la fenetre du client arrete le
 * partage d'ecran et la commande en cours, et annule les accords.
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

/* Accords par session (remis a zero a chaque nouvelle session). */
static LONG g_consent_files = 0;
static LONG g_consent_shell = 0;
static LONG g_consent_screen = 0;
static LONG g_consent_manage = 0;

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
    wchar_t env[MAX_PATH];
    wchar_t dir[MAX_PATH], file[MAX_PATH];
    DWORD n;
    SYSTEMTIME st;
    HANDLE h;
    char line[1200];
    int len;
    va_list ap;

    n = GetEnvironmentVariableW(L"LOCALAPPDATA", env, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return;
    swprintf(dir, MAX_PATH, L"%ls\\DisViewer", env);
    CreateDirectoryW(dir, NULL);
    swprintf(file, MAX_PATH, L"%ls\\journal.log", dir);
    h = CreateFileW(file, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_ALWAYS,
                    FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return;

    GetLocalTime(&st);
    len = snprintf(line, sizeof line, "%04d-%02d-%02d %02d:%02d:%02d | %u-%u-%u | ", st.wYear, st.wMonth,
                   st.wDay, st.wHour, st.wMinute, st.wSecond, (unsigned)GetCurrentProcessId(),
                   (unsigned)GetCurrentThreadId(), (unsigned)(GetTickCount() % 1000));
    if (len < 0) len = 0;
    if ((size_t)len < sizeof line) {
        va_start(ap, fmt);
        vsnprintf(line + len, sizeof line - (size_t)len, fmt, ap);
        va_end(ap);
    }
    line[sizeof line - 2] = 0;
    strcat(line, "\r\n");
    {
        DWORD wrote = 0;
        WriteFile(h, line, (DWORD)strlen(line), &wrote, NULL);
    }
    CloseHandle(h);
}

/* Enregistre dans le journal local et previent le serveur (journal serveur). */
static void notify(const char *fmt, ...) {
    char text[600];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof text, fmt, ap);
    va_end(ap);
    text[sizeof text - 1] = 0;
    journal("%s", text);
    net_post_report("notice", NULL, text, strlen(text));
}

/* --------------------- Etat visible (bouton Stop) ------------------ */

static void refresh_active(void) {
    if (InterlockedCompareExchange(&g_screen_on, 0, 0)) {
        ui_action_state(1, "Partage d'écran en cours");
    } else if (InterlockedCompareExchange(&g_shell_on, 0, 0)) {
        ui_action_state(1, "Commande à distance en cours");
    } else {
        ui_action_state(0, NULL);
    }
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

/* Bouton « Arreter l'action » : tout arreter et annuler les accords. */
void actions_stop_all(void) {
    LONG was_screen = InterlockedExchange(&g_screen_on, 0);
    LONG was_shell = InterlockedCompareExchange(&g_shell_on, 0, 0);
    stop_shell_process();
    InterlockedExchange(&g_consent_files, 0);
    InterlockedExchange(&g_consent_shell, 0);
    InterlockedExchange(&g_consent_screen, 0);
    InterlockedExchange(&g_consent_manage, 0);
    if (was_screen || was_shell) notify("Action arrêtée par la personne au poste.");
    refresh_active();
}

/* Nouvelle session (reconnexion ou reveil) : accords remis a zero. */
void actions_reset_session(void) {
    LONG was_screen = InterlockedExchange(&g_screen_on, 0);
    stop_shell_process();
    InterlockedExchange(&g_consent_files, 0);
    InterlockedExchange(&g_consent_shell, 0);
    InterlockedExchange(&g_consent_screen, 0);
    InterlockedExchange(&g_consent_manage, 0);
    if (was_screen) notify("Partage d'écran arrêté : nouvelle session.");
    refresh_active();
}

/* -------------------------- Outils JSON -------------------------- */

/* Extrait un entier de l'objet JSON [start, end]. */
static long json_get_int(const char *start, const char *end, const char *key, long fallback) {
    char pattern[64];
    size_t plen;
    const char *p;
    long v = 0;
    int any = 0;

    if (!start || !end || end <= start) return fallback;
    snprintf(pattern, sizeof pattern, "\"%s\":", key);
    plen = strlen(pattern);
    p = strstr(start, pattern);
    if (!p || p + plen > end) return fallback;
    p += plen;
    while (p < end && *p == ' ') p++;
    while (p < end && *p >= '0' && *p <= '9') {
        if (v < 100000000L) v = v * 10 + (*p - '0');
        any = 1;
        p++;
    }
    return any ? v : fallback;
}

/* Extrait une chaine de l'objet JSON [start, end]. */
static int json_get(const char *start, const char *end, const char *key, char *out, size_t outlen) {
    char pattern[64];
    size_t plen;
    const char *p;
    size_t o = 0;

    if (outlen == 0) return 0;
    out[0] = 0;
    if (!start || !end || end <= start) return 0;
    snprintf(pattern, sizeof pattern, "\"%s\":", key);
    plen = strlen(pattern);
    p = start;
    for (;;) {
        const char *hit = strstr(p, pattern);
        if (!hit || hit + plen > end) return 0;
        p = hit + plen;
        break;
    }
    while (p < end && *p == ' ') p++;
    if (p >= end || *p != '"') return 0;
    p++;
    while (p < end && *p && *p != '"') {
        if (*p == '\\' && p + 1 < end && p[1]) {
            p++;
            switch (*p) {
                case 'n': if (o + 1 < outlen) out[o++] = '\n'; break;
                case 't': if (o + 1 < outlen) out[o++] = '\t'; break;
                case 'r': if (o + 1 < outlen) out[o++] = '\r'; break;
                case 'b': if (o + 1 < outlen) out[o++] = '\b'; break;
                case 'f': if (o + 1 < outlen) out[o++] = '\f'; break;
                case 'u':
                    if (p + 4 < end) {
                        unsigned cp = 0;
                        int k, ok = 1;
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

static int base64url_decode(const char *in, unsigned char *out, size_t outcap) {
    unsigned long val = 0;
    int bits = 0;
    size_t o = 0;

    for (; *in; in++) {
        unsigned char c = (unsigned char)*in;
        int d;
        if (c >= 'A' && c <= 'Z') d = c - 'A';
        else if (c >= 'a' && c <= 'z') d = c - 'a' + 26;
        else if (c >= '0' && c <= '9') d = c - '0' + 52;
        else if (c == '-' || c == '+') d = 62;
        else if (c == '_' || c == '/') d = 63;
        else if (c == '=') break;
        else continue;
        val = (val << 6) | (unsigned long)d;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (o >= outcap) return -1;
            out[o++] = (unsigned char)((val >> bits) & 0xFF);
        }
    }
    return (int)o;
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

/* Accord par session, atomique : 0 = jamais demande, 1 = demande en cours,
 * 2 = accepte. Un seul dialogue a la fois par type d'action. */
static int consent_for(LONG *flag, const char *label, const char *question) {
    LONG state;
    for (;;) {
        state = InterlockedCompareExchange(flag, 1, 0);
        if (state == 0) break;       /* 0 -> 1 : ce thread pose la question */
        if (state == 2) return 1;    /* deja accepte pour la session */
        Sleep(25);                   /* demande en cours : on attend la reponse */
    }
    if (!ui_ask_consent(question)) {
        InterlockedExchange(flag, 0);
        notify("Demande refusée par la personne au poste : %s.", label);
        return 0;
    }
    InterlockedExchange(flag, 2);
    notify("Demande acceptée par la personne au poste : %s.", label);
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
    if (!consent_for(&g_consent_files, "Lecture de fichiers",
                     "DisViewer demande l'autorisation de lire des fichiers sur cet ordinateur.\n\n"
                     "Accepter pour cette session ?\n\n"
                     "Chaque lecture est enregistrée dans le journal. Vous pouvez tout arrêter avec le "
                     "bouton « Arrêter l'action » ou « Quitter et fermer ».")) {
        return;
    }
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
    if (!net_post_report("file", base, data, got)) notify("Envoi du fichier impossible : %s", path);
    free(data);
}

static void handle_fileput(const char *path, const char *token) {
    char question[900];
    char url[200];
    wchar_t wpath[1024];
    unsigned char *data = NULL;
    size_t len = 0;
    HANDLE h;
    DWORD wrote = 0;

    if (!path || !*path || !token || !*token) return;
    snprintf(question, sizeof question,
             "DisViewer demande l'autorisation d'écrire un fichier sur cet ordinateur :\n\n%s\n\n"
             "Accepter ?",
             path);
    if (!ui_ask_consent(question)) {
        notify("Écriture de fichier refusée par la personne au poste : %s", path);
        return;
    }
    journal("Écriture de fichier acceptée : %s", path);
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

/* Accord commun pour les actions de gestion (processus, service, fichier,
 * demarrage). Visible, journalise, redemande a chaque session. */
static int consent_manage(void) {
    return consent_for(&g_consent_manage, "Gestion du poste",
                       "DisViewer demande l'autorisation de gérer cet ordinateur : arrêter un processus, "
                       "démarrer ou arrêter un service, supprimer un fichier ou une entrée de démarrage.\n\n"
                       "Accepter pour cette session ?\n\n"
                       "Chaque action est enregistrée dans le journal. Vous pouvez tout arrêter avec le "
                       "bouton « Arrêter l'action » ou « Quitter et fermer ».");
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
} ShellJob;

static DWORD WINAPI shell_thread(LPVOID arg) {
    ShellJob *job = (ShellJob *)arg;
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

    to_wide(job->cmd, wcmd, 1024);
    swprintf(cmdline, 1300, L"cmd.exe /c %ls", wcmd);
    free(job);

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
            net_post_report("shell", NULL, utf8, strlen(utf8));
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
    if (!consent_for(&g_consent_shell, "Commandes à distance",
                     "DisViewer demande l'autorisation d'exécuter des commandes à distance sur cet "
                     "ordinateur.\n\nAccepter pour cette session ?\n\n"
                     "Chaque commande est enregistrée dans le journal. Vous pouvez l'arrêter avec le "
                     "bouton « Arrêter l'action » ou « Quitter et fermer ».")) {
        return;
    }
    job = (ShellJob *)calloc(1, sizeof *job);
    if (!job) return;
    snprintf(job->cmd, sizeof job->cmd, "%s", cmd);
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

static DWORD WINAPI screen_thread(LPVOID arg) {
    HDC screen;
    int sw, sh, tw, th, stride;
    HDC mem = NULL;
    BITMAPINFO bmi;
    void *bits = NULL;
    HBITMAP bmp = NULL;
    HGDIOBJ old = NULL;
    size_t pixel_bytes, total;
    unsigned char *frame = NULL;
    (void)arg;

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
            net_post_report("screen", NULL, frame, total);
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
    if (state && strcmp(state, "stop") == 0) {
        if (InterlockedExchange(&g_screen_on, 0)) {
            journal("Partage d'écran arrêté par l'administrateur.");
            refresh_active();
        }
        return;
    }
    if (InterlockedCompareExchange(&g_screen_on, 0, 0)) return;
    stop_screen_video();
    if (!consent_for(&g_consent_screen, "Partage d'écran",
                     "DisViewer demande l'autorisation de partager l'écran de cet ordinateur avec "
                     "l'administrateur.\n\nAccepter pour cette session ?\n\n"
                     "La fenêtre du client s'affiche avec un bouton « Arrêter l'action ». Chaque "
                     "partage est enregistré dans le journal.")) {
        return;
    }
    InterlockedExchange(&g_screen_on, 1);
    refresh_active();
    if (!start_thread(screen_thread, NULL)) {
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

static void handle_update(void) {
    char path[1200], enc_server[700], enc_mutex[200];
    unsigned char *pkg = NULL;
    size_t pkglen = 0;
    const size_t siglen = 256;
    wchar_t wnew[MAX_PATH + 16], wold[MAX_PATH + 16], wcmd[4096];
    HANDLE h;
    DWORD wrote = 0;
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    const wchar_t *cl, *tail;

    if (!ui_ask_consent("DisViewer demande l'autorisation de mettre à jour le client sur cet "
                        "ordinateur.\n\nLa signature de la mise à jour est vérifiée avant "
                        "l'installation. Accepter ?")) {
        notify("Mise à jour refusée par la personne au poste.");
        return;
    }
    journal("Mise à jour acceptée par la personne au poste.");
    url_encode(g_client.server, enc_server, sizeof enc_server);
    url_encode(DEFAULT_MUTEX, enc_mutex, sizeof enc_mutex);
    snprintf(path, sizeof path, "/api/client/update?id=%s&server=%s&mutex=%s", g_client.id, enc_server,
             enc_mutex);
    if (!net_http_get(path, &pkg, &pkglen, 1024 * 1024) || pkglen < siglen + 1024) {
        notify("Mise à jour indisponible : téléchargement impossible.");
        free(pkg);
        return;
    }
    if (!actions_verify_signature(pkg, siglen, pkg + siglen, pkglen - siglen)) {
        notify("Mise à jour refusée : signature invalide.");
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
    if (!WriteFile(h, pkg + siglen, (DWORD)(pkglen - siglen), &wrote, NULL) ||
        wrote != pkglen - siglen) {
        CloseHandle(h);
        DeleteFileW(wnew);
        free(pkg);
        notify("Mise à jour impossible : écriture incomplète.");
        return;
    }
    CloseHandle(h);
    free(pkg);
    if (!MoveFileExW(g_client.exe_path, wold, MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileW(wnew);
        notify("Mise à jour impossible : exécutable verrouillé.");
        return;
    }
    if (!MoveFileExW(wnew, g_client.exe_path, MOVEFILE_REPLACE_EXISTING)) {
        MoveFileExW(wold, g_client.exe_path, MOVEFILE_REPLACE_EXISTING);
        DeleteFileW(wnew);
        notify("Mise à jour impossible : remplacement refusé.");
        return;
    }
    {
        static const char done_msg[] = "Mise à jour installée, redémarrage du client.";
        journal("%s", done_msg);
        net_post_report("notice", NULL, done_msg, strlen(done_msg));
    }

    /* Relance avec les memes arguments. */
    cl = GetCommandLineW();
    tail = cl;
    if (*tail == L'"') {
        tail++;
        while (*tail && *tail != L'"') tail++;
        if (*tail == L'"') tail++;
    } else {
        while (*tail && *tail != L' ' && *tail != L'\t') tail++;
    }
    memset(&si, 0, sizeof si);
    memset(&pi, 0, sizeof pi);
    si.cb = sizeof si;
    if (swprintf(wcmd, 4096, L"\"%ls\"%ls", g_client.exe_path, tail) > 0 &&
        CreateProcessW(g_client.exe_path, wcmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
        if (pi.hProcess) CloseHandle(pi.hProcess);
        if (pi.hThread) CloseHandle(pi.hThread);
        ExitProcess(0);
    }
    notify("Mise à jour installée mais redémarrage impossible : relance le client.");
}

/* ------------------------ Ordres recus --------------------------- */

static void handle_order(const char *start, const char *end) {
    char action[32], kind[32], path[520], text[520], name[300], state[16], op[16], scope[48];
    long pid;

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

    if (strcmp(action, "message") == 0) {
        if (text[0]) ui_show_message(text);
    } else if (strcmp(action, "collect") == 0) {
        Buf b;
        memset(&b, 0, sizeof b);
        if (strcmp(kind, "info") == 0) collect_info(&b);
        else if (strcmp(kind, "procs") == 0) collect_procs(&b);
        else if (strcmp(kind, "svc") == 0) collect_services(&b);
        else if (strcmp(kind, "startup") == 0) collect_startup(&b);
        else if (strcmp(kind, "net") == 0) collect_net(&b);
        else if (strcmp(kind, "files") == 0) {
            /* La liste d'un dossier est une lecture de fichiers : accord requis. */
            if (!consent_for(&g_consent_files, "Lecture de fichiers",
                             "DisViewer demande l'autorisation de lire des fichiers sur cet ordinateur.\n\n"
                             "Accepter pour cette session ?\n\n"
                             "Chaque lecture est enregistrée dans le journal. Vous pouvez tout arrêter avec le "
                             "bouton « Arrêter l'action » ou « Quitter et fermer ».")) {
                return;
            }
            journal("Dossier lu : %s", path[0] ? path : "C:\\");
            collect_files(&b, path);
        }
        else return;
        if (!b.data) buf_adds(&b, "");
        net_post_report(kind, NULL, b.data ? b.data : "", b.len);
        free(b.data);
    } else if (strcmp(action, "reconnect") == 0) {
        journal("Reconnexion demandée par l'administrateur.");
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

/* Point d'entree : ordres remis dans la reponse de statut :
 * {"ok":true,"orders":[{"action":"...", ...}]} */
void actions_parse_orders(const char *body) {
    const char *orders, *p;

    if (!body) return;
    orders = strstr(body, "\"orders\"");
    if (!orders) return;
    orders = strchr(orders, '[');
    if (!orders) return;
    p = orders + 1;
    for (;;) {
        const char *obj = strchr(p, '{');
        const char *bracket = strchr(p, ']');
        const char *q;
        int depth = 1, in_str = 0;

        if (!obj) break;
        if (bracket && bracket < obj) break;
        q = obj + 1;
        while (*q) {
            if (in_str) {
                if (*q == '\\' && q[1]) q += 2;
                else {
                    if (*q == '"') in_str = 0;
                    q++;
                }
            } else if (*q == '"') {
                in_str = 1;
                q++;
            } else if (*q == '{') {
                depth++;
                q++;
            } else if (*q == '}') {
                depth--;
                if (depth == 0) break;
                q++;
            } else {
                q++;
            }
        }
        if (depth != 0) break;
        handle_order(obj, q);
        p = q + 1;
    }
}
