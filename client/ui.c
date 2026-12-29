/*
 * Interface locale reduite : bandeau « Arreter l'action » (politique visible)
 * et messages du serveur. Aucune fenetre principale, aucune icone de
 * notification, aucun watchdog : l'agent tourne en service Windows.
 *
 * Le bandeau est affiche dans la session de l'utilisateur connecte par un
 * petit processus aide (ce meme executable, option -banner) lance avec le
 * jeton de la session active. Le bouton « Arreter l'action » (ou la croix)
 * signale un evenement nomme que l'agent surveille : ecran et commande en
 * cours sont arretes immediatement.
 */
#include "client.h"
#include <wtsapi32.h>
#include <sddl.h>
#include <userenv.h>

#define IDC_STOP_BTN 101
#define BANNER_TIMER 1
#define BANNER_MIN_MS 2500

static HANDLE g_banner_stop_evt = NULL;
static HANDLE g_banner_done_evt = NULL;
static int g_banner_active = 0;
static DWORD g_banner_started = 0;
static volatile LONG g_banner_stop_seen = 0;
static HANDLE g_helper_thread = NULL;
static volatile LONG g_helper_run = 0;

/* ---------------------- Processus aide (bandeau) ---------------------- */

static HWND g_banner_hwnd = NULL;
static HANDLE g_banner_wait_done = NULL;
static HANDLE g_banner_wait_stop = NULL;

static LRESULT CALLBACK banner_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    (void)lp;
    switch (msg) {
        case WM_CREATE: {
            HFONT font = (HFONT)GetStockObject(DEFAULT_GUI_FONT);
            HWND text = CreateWindowW(L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_LEFT, 16, 12, 420, 62, hwnd, NULL,
                                      NULL, NULL);
            HWND btn = CreateWindowW(L"BUTTON", L"Arrêter l'action", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
                                     150, 86, 160, 30, hwnd, (HMENU)(INT_PTR)IDC_STOP_BTN, NULL, NULL);
            if (text) SendMessageW(text, WM_SETFONT, (WPARAM)font, TRUE);
            if (btn) SendMessageW(btn, WM_SETFONT, (WPARAM)font, TRUE);
            SetTimer(hwnd, BANNER_TIMER, 250, NULL);
            return 0;
        }
        case WM_TIMER:
            if (wp == BANNER_TIMER && g_banner_wait_done &&
                WaitForSingleObject(g_banner_wait_done, 0) == WAIT_OBJECT_0) {
                DestroyWindow(hwnd);
            }
            return 0;
        case WM_COMMAND:
            if (LOWORD(wp) == IDC_STOP_BTN) {
                if (g_banner_wait_stop) SetEvent(g_banner_wait_stop);
                DestroyWindow(hwnd);
            }
            return 0;
        case WM_CLOSE:
            if (g_banner_wait_stop) SetEvent(g_banner_wait_stop);
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            KillTimer(hwnd, BANNER_TIMER);
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

int ui_banner_main(const wchar_t *label, const wchar_t *stop_event, const wchar_t *done_event) {
    WNDCLASSW wc;
    RECT work;
    int x, y;
    MSG msg;
    wchar_t text[512];

    if (stop_event && stop_event[0]) {
        g_banner_wait_stop = OpenEventW(SYNCHRONIZE | EVENT_MODIFY_STATE, FALSE, stop_event);
    }
    if (done_event && done_event[0]) {
        g_banner_wait_done = OpenEventW(SYNCHRONIZE, FALSE, done_event);
    }
    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = banner_wnd_proc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.lpszClassName = L"DisViewerBanner";
    RegisterClassW(&wc);

    swprintf(text, 512, L"DisViewer — administration à distance\n%ls", label ? label : L"");
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    x = work.right - 470 - 16;
    y = work.bottom - 165 - 16;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    g_banner_hwnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, L"DisViewerBanner", L"DisViewer",
                                    WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_VISIBLE, x, y, 470, 165, NULL, NULL,
                                    wc.hInstance, NULL);
    if (!g_banner_hwnd) {
        if (g_banner_wait_stop) CloseHandle(g_banner_wait_stop);
        if (g_banner_wait_done) CloseHandle(g_banner_wait_done);
        return 1;
    }
    {
        HWND text_hwnd = FindWindowExW(g_banner_hwnd, NULL, L"STATIC", NULL);
        if (text_hwnd) SetWindowTextW(text_hwnd, text);
    }
    ShowWindow(g_banner_hwnd, SW_SHOWNOACTIVATE);
    UpdateWindow(g_banner_hwnd);
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (g_banner_wait_stop) CloseHandle(g_banner_wait_stop);
    if (g_banner_wait_done) CloseHandle(g_banner_wait_done);
    return 0;
}

int ui_message_main(const wchar_t *text) {
    MessageBoxW(NULL, text && text[0] ? text : L"(message vide)", L"DisViewer",
                MB_OK | MB_ICONINFORMATION | MB_TOPMOST | MB_SETFOREGROUND);
    return 0;
}

/* ---------------------- Lancement dans la session active ---------------------- */

static int spawn_in_user_session(const wchar_t *args) {
    wchar_t cmd[4096];
    DWORD sid;
    HANDLE tok = NULL;
    int ok = 0;

    swprintf(cmd, 4096, L"\"%ls\" %ls", g_client.exe_path, args);
    sid = WTSGetActiveConsoleSessionId();
    if (sid != 0xFFFFFFFF && WTSQueryUserToken(sid, &tok)) {
        HANDLE dup = NULL;
        if (DuplicateTokenEx(tok, MAXIMUM_ALLOWED, NULL, SecurityIdentification, TokenPrimary, &dup)) {
            LPVOID env = NULL;
            STARTUPINFOW si;
            PROCESS_INFORMATION pi;
            memset(&si, 0, sizeof si);
            memset(&pi, 0, sizeof pi);
            si.cb = sizeof si;
            si.lpDesktop = (LPWSTR)L"winsta0\\default";
            CreateEnvironmentBlock(&env, dup, FALSE);
            if (CreateProcessAsUserW(dup, g_client.exe_path, cmd, NULL, NULL, FALSE, CREATE_UNICODE_ENVIRONMENT, env,
                                     NULL, &si, &pi)) {
                CloseHandle(pi.hProcess);
                CloseHandle(pi.hThread);
                ok = 1;
            }
            if (env) DestroyEnvironmentBlock(env);
            CloseHandle(dup);
        }
        CloseHandle(tok);
    }
    if (!ok) {
        /* Repli (mode console ou session unique) : lancement direct. */
        STARTUPINFOW si;
        PROCESS_INFORMATION pi;
        memset(&si, 0, sizeof si);
        memset(&pi, 0, sizeof pi);
        si.cb = sizeof si;
        if (CreateProcessW(g_client.exe_path, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
            CloseHandle(pi.hProcess);
            CloseHandle(pi.hThread);
            ok = 1;
        }
    }
    return ok;
}

static HANDLE create_shared_event(const wchar_t *name) {
    PSECURITY_DESCRIPTOR sd = NULL;
    SECURITY_ATTRIBUTES sa;
    HANDLE h;

    memset(&sa, 0, sizeof sa);
    if (ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:(A;;GA;;;WD)", SDDL_REVISION_1, &sd, NULL)) {
        sa.nLength = sizeof sa;
        sa.lpSecurityDescriptor = sd;
        sa.bInheritHandle = FALSE;
        h = CreateEventW(&sa, FALSE, FALSE, name);
        LocalFree(sd);
        return h;
    }
    return CreateEventW(NULL, FALSE, FALSE, name);
}

/* ---------------------- Cote agent : bandeau ---------------------- */

void ui_banner_start(const char *label) {
    static unsigned int counter = 0;
    wchar_t wlabel[400], wstop[160], wdone[160], wargs[4096];
    char clean[280];
    unsigned int n = ++counter;

    ui_banner_stop();
    if (!label) label = "";
    if (strcmp(g_client.consent_mode, "silent") == 0) {
        journal_write("Action sensible (politique silencieuse, sans bandeau ni bouton stop) : %s", label);
        return;
    }
    snprintf(clean, sizeof clean, "%s", label);
    to_wide(clean, wlabel, 400);
    {
        wchar_t *p;
        for (p = wlabel; *p; p++) {
            if (*p == L'"') *p = L'\'';
            if (*p == L'\r' || *p == L'\n') *p = L' ';
        }
    }
    swprintf(wstop, 160, L"Global\\DisViewerBanner%lu_%u_stop", (unsigned long)GetCurrentProcessId(), n);
    swprintf(wdone, 160, L"Global\\DisViewerBanner%lu_%u_done", (unsigned long)GetCurrentProcessId(), n);
    g_banner_stop_evt = create_shared_event(wstop);
    g_banner_done_evt = create_shared_event(wdone);
    if (!g_banner_stop_evt || !g_banner_done_evt) {
        journal_write("Bandeau impossible (evenements non crees) : %s", label);
        ui_banner_stop();
        return;
    }
    swprintf(wargs, 4096, L"-banner \"%ls\" \"%ls\" \"%ls\"", wlabel, wstop, wdone);
    if (spawn_in_user_session(wargs)) {
        g_banner_active = 1;
        g_banner_started = GetTickCount();
        InterlockedExchange(&g_banner_stop_seen, 0);
        journal_write("Bandeau visible (bouton Arreter l'action) : %s", label);
    } else {
        journal_write("Bandeau impossible (aucune session utilisateur active) : %s", label);
        ui_banner_stop();
    }
}

void ui_banner_stop(void) {
    if (!g_banner_active) {
        if (g_banner_stop_evt) {
            CloseHandle(g_banner_stop_evt);
            g_banner_stop_evt = NULL;
        }
        if (g_banner_done_evt) {
            CloseHandle(g_banner_done_evt);
            g_banner_done_evt = NULL;
        }
        return;
    }
    if (g_banner_done_evt) SetEvent(g_banner_done_evt);
    if (g_banner_stop_evt) CloseHandle(g_banner_stop_evt);
    if (g_banner_done_evt) CloseHandle(g_banner_done_evt);
    g_banner_stop_evt = NULL;
    g_banner_done_evt = NULL;
    g_banner_active = 0;
}

void ui_show_message(const char *utf8) {
    wchar_t wtext[1600], wargs[4096];
    char clean[1024];

    if (!utf8 || !*utf8) return;
    snprintf(clean, sizeof clean, "%s", utf8);
    to_wide(clean, wtext, 1600);
    {
        wchar_t *p;
        for (p = wtext; *p; p++) {
            if (*p == L'"') *p = L'\'';
            if (*p == L'\r' || *p == L'\n') *p = L' ';
        }
    }
    swprintf(wargs, 4096, L"-message \"%ls\"", wtext);
    if (!spawn_in_user_session(wargs)) journal_write("Message non affiche (aucune session utilisateur) : %s", utf8);
}

void ui_tick(void) {
    if (!g_banner_active) return;
    if (g_banner_stop_evt && WaitForSingleObject(g_banner_stop_evt, 0) == WAIT_OBJECT_0) {
        if (InterlockedExchange(&g_banner_stop_seen, 1) == 0) {
            journal_write("Arret demande par la personne au poste (bouton Arreter l'action).");
            actions_stop_all();
        }
    }
    if (!actions_busy() && GetTickCount() - g_banner_started >= BANNER_MIN_MS) {
        ui_banner_stop();
    }
}

static DWORD WINAPI helper_thread(LPVOID arg) {
    (void)arg;
    while (InterlockedCompareExchange(&g_helper_run, 0, 0)) {
        ui_tick();
        Sleep(200);
    }
    return 0;
}

void ui_start_helper(void) {
    if (g_helper_thread) return;
    InterlockedExchange(&g_helper_run, 1);
    g_helper_thread = CreateThread(NULL, 0, helper_thread, NULL, 0, NULL);
}

void ui_stop_helper(void) {
    InterlockedExchange(&g_helper_run, 0);
    ui_banner_stop();
    if (g_helper_thread) {
        WaitForSingleObject(g_helper_thread, 2000);
        CloseHandle(g_helper_thread);
        g_helper_thread = NULL;
    }
}
