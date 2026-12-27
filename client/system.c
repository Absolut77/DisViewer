/* Infos Windows (ordinateur, utilisateur, systeme, activite, fenetre active)
 * et petits utilitaires : conversion large, encodage URL, identifiant, heure. */
#include "client.h"

void sleep_seconds(int seconds) {
    Sleep((DWORD)seconds * 1000);
}

uint64_t now_ms(void) {
    return (uint64_t)GetTickCount64();
}

void to_wide(const char *src, wchar_t *dst, int dstlen) {
    if (MultiByteToWideChar(CP_UTF8, 0, src, -1, dst, dstlen) <= 0) dst[0] = 0;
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

int get_host_name(char *out, size_t len) {
    DWORD n = (DWORD)len;
    if (GetComputerNameA(out, &n) && n > 0) {
        out[n] = 0;
        return 1;
    }
    return 0;
}

void get_user_name(char *out, size_t len) {
    DWORD n;
    out[0] = 0;
    n = GetEnvironmentVariableA("USERNAME", out, (DWORD)len);
    if (n == 0 || n >= len) out[0] = 0;
}

/* Nom de systeme lisible : "Windows 11", "Windows 10", "Windows 8.1"... */
typedef struct {
    ULONG dwOSVersionInfoSize;
    ULONG dwMajorVersion;
    ULONG dwMinorVersion;
    ULONG dwBuildNumber;
    ULONG dwPlatformId;
    WCHAR szCSDVersion[128];
} OsVersionInfoW;
typedef LONG(WINAPI *RtlGetVersionFn)(OsVersionInfoW *);

void get_os_name(char *out, size_t outlen) {
    HMODULE ntdll = GetModuleHandleA("ntdll.dll");
    OsVersionInfoW info;
    memset(&info, 0, sizeof info);
    info.dwOSVersionInfoSize = sizeof info;
    if (ntdll) {
        RtlGetVersionFn fn = (RtlGetVersionFn)(void *)GetProcAddress(ntdll, "RtlGetVersion");
        if (fn && fn(&info) == 0) {
            const char *name = "Windows";
            if (info.dwMajorVersion == 10 && info.dwBuildNumber >= 22000) name = "Windows 11";
            else if (info.dwMajorVersion == 10) name = "Windows 10";
            else if (info.dwMajorVersion == 6 && info.dwMinorVersion == 3) name = "Windows 8.1";
            else if (info.dwMajorVersion == 6 && info.dwMinorVersion == 2) name = "Windows 8";
            else if (info.dwMajorVersion == 6 && info.dwMinorVersion == 1) name = "Windows 7";
            snprintf(out, outlen, "%s", name);
            return;
        }
    }
    snprintf(out, outlen, "Windows");
}

/* Secondes depuis la derniere action souris/clavier. -1 si indisponible. */
int get_idle_seconds(void) {
    LASTINPUTINFO lii;
    lii.cbSize = sizeof lii;
    if (!GetLastInputInfo(&lii)) return -1;
    return (int)((GetTickCount() - lii.dwTime) / 1000);
}

/* Titre de la fenetre active, en UTF-8. Vide si indisponible. */
void get_active_caption(char *out, size_t outlen) {
    HWND hwnd = GetForegroundWindow();
    wchar_t wtitle[128];
    int n;
    out[0] = 0;
    if (!hwnd || outlen < 2) return;
    n = GetWindowTextW(hwnd, wtitle, 128);
    if (n <= 0) return;
    if (WideCharToMultiByte(CP_UTF8, 0, wtitle, -1, out, (int)outlen, NULL, NULL) <= 0) {
        out[0] = 0;
        return;
    }
    {
        char *p;
        for (p = out; *p; p++) {
            if ((unsigned char)*p < 0x20) *p = ' ';
        }
    }
}

/* Meme identifiant entre deux lancements, pour que l'interface retrouve
 * l'entree du client. */
void make_id(const char *name, const char *user, const char *os_name, char *out, size_t outlen) {
    static const char hexd[] = "0123456789abcdef";
    char lname[256];
    char luser[128];
    char los[64];
    uint64_t h = 14695981039346656037ULL;
    size_t i;

    if (outlen < 17) {
        if (outlen) out[0] = 0;
        return;
    }
    copy_lower(name, lname, sizeof lname);
    copy_lower(user, luser, sizeof luser);
    copy_lower(os_name, los, sizeof los);

    h = fnv1a(h, lname);
    h = fnv1a(h, "|");
    h = fnv1a(h, luser);
    h = fnv1a(h, "|");
    h = fnv1a(h, los);

    for (i = 0; i < 16; i++) {
        out[15 - i] = hexd[(h >> (i * 4)) & 0xF];
    }
    out[16] = 0;
}

void url_encode(const char *in, char *out, size_t outlen) {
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
