/* Fenetre, icone pres de l'heure, persistance et processus surveillant. */
#include "client.h"

#define WM_TRAY_MSG (WM_APP + 1)
#define WM_STATUS_MSG (WM_APP + 2)
#define WM_PING_MSG (WM_APP + 3)
#define WM_ORDER_MSG (WM_APP + 4)
#define WM_ACTION_MSG (WM_APP + 5)
#define WM_CONSENT_MSG (WM_APP + 6)

#define ID_BTN_QUIT 101
#define ID_BTN_PERSIST 102
#define ID_BTN_STOP 103
#define ID_TRAY_OPEN 201
#define ID_TRAY_QUIT 202

static const wchar_t *RUN_KEY = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
static const wchar_t *RUN_VALUE = L"DisViewer";

static HINSTANCE g_hinst = NULL;
static HWND g_hwnd = NULL;
static HWND g_status_label = NULL;
static HWND g_action_label = NULL;
static HWND g_btn_persist = NULL;
static HWND g_btn_stop = NULL;
static HFONT g_font = NULL;
static HFONT g_font_bold = NULL;
static NOTIFYICONDATAW g_nid;
static int g_tray_added = 0;
static int g_conn_state = STATUS_CONNECTING;
static int g_last_ping = -1;
static int g_persist_enabled = 0;
static int g_action_active = 0;
static wchar_t g_action_text[128];
static HANDLE g_watchdog = NULL;

/* ---- Arguments a repasser au client pour le relancer. ---- */
static void build_launch_args(int with_tray, wchar_t *out, size_t outn) {
    size_t len;
    swprintf(out, outn, L"-server \"%ls\"", g_client.w_server);
    len = wcslen(out);
    if (g_client.w_name[0] && len + wcslen(g_client.w_name) + 16 < outn) {
        swprintf(out + len, outn - len, L" -name \"%ls\"", g_client.w_name);
        len = wcslen(out);
    }
    if (with_tray && len + 8 < outn) {
        swprintf(out + len, outn - len, L" -tray");
    }
}

/* ---- Registre : demarrage automatique avec Windows. ---- */
static int reg_persist_present(void) {
    HKEY key;
    LONG r;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, RUN_KEY, 0, KEY_QUERY_VALUE, &key) != ERROR_SUCCESS) return 0;
    r = RegQueryValueExW(key, RUN_VALUE, NULL, NULL, NULL, NULL);
    RegCloseKey(key);
    return r == ERROR_SUCCESS;
}

static int reg_persist_enable(void) {
    HKEY key;
    wchar_t args[2048];
    wchar_t data[2400];
    LONG r;

    if (RegCreateKeyExW(HKEY_CURRENT_USER, RUN_KEY, 0, NULL, 0, KEY_SET_VALUE, NULL, &key, NULL) !=
        ERROR_SUCCESS) {
        return 0;
    }
    build_launch_args(1, args, 2048);
    swprintf(data, 2400, L"\"%ls\" %ls", g_client.exe_path, args);
    r = RegSetValueExW(key, RUN_VALUE, 0, REG_SZ, (const BYTE *)data,
                       (DWORD)((wcslen(data) + 1) * sizeof(wchar_t)));
    RegCloseKey(key);
    return r == ERROR_SUCCESS;
}

static void reg_persist_disable(void) {
    HKEY key;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, RUN_KEY, 0, KEY_SET_VALUE, &key) == ERROR_SUCCESS) {
        RegDeleteValueW(key, RUN_VALUE);
        RegCloseKey(key);
    }
}

/* ---- Processus surveillant : relance le client s'il est arrete. ---- */
static void watchdog_start(void) {
    wchar_t args[2048];
    wchar_t cmd[2600];
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;

    if (g_watchdog) return;
    build_launch_args(0, args, 2048);
    swprintf(cmd, 2600, L"\"%ls\" -watchdog %lu %ls", g_client.exe_path,
             (unsigned long)GetCurrentProcessId(), args);
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    memset(&pi, 0, sizeof pi);
    if (CreateProcessW(g_client.exe_path, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si,
                       &pi)) {
        g_watchdog = pi.hProcess;
        if (pi.hThread) CloseHandle(pi.hThread);
    }
}

static void watchdog_stop(void) {
    if (!g_watchdog) return;
    TerminateProcess(g_watchdog, 0);
    CloseHandle(g_watchdog);
    g_watchdog = NULL;
}

/* Tourne dans le processus surveillant : attend la fin du client,
 * puis le relance en arriere-plan. */
int watchdog_run(DWORD parent_pid) {
    HANDLE parent = OpenProcess(SYNCHRONIZE, FALSE, parent_pid);
    wchar_t args[2048];
    wchar_t cmd[2600];
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;

    if (parent) {
        WaitForSingleObject(parent, INFINITE);
        CloseHandle(parent);
    }
    build_launch_args(1, args, 2048);
    swprintf(cmd, 2600, L"\"%ls\" %ls", g_client.exe_path, args);
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    memset(&pi, 0, sizeof pi);
    if (CreateProcessW(g_client.exe_path, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
        if (pi.hProcess) CloseHandle(pi.hProcess);
        if (pi.hThread) CloseHandle(pi.hThread);
    }
    return 0;
}

/* ---- Icone pres de l'heure. ---- */
static void tray_add(void) {
    if (g_tray_added || !g_hwnd) return;
    memset(&g_nid, 0, sizeof g_nid);
    g_nid.cbSize = sizeof g_nid;
    g_nid.hWnd = g_hwnd;
    g_nid.uID = 1;
    g_nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    g_nid.uCallbackMessage = WM_TRAY_MSG;
    g_nid.hIcon = LoadIconW(NULL, IDI_APPLICATION);
    swprintf(g_nid.szTip, 128, L"DisViewer — en attente");
    if (Shell_NotifyIconW(NIM_ADD, &g_nid)) g_tray_added = 1;
}

static void tray_remove(void) {
    if (!g_tray_added) return;
    Shell_NotifyIconW(NIM_DELETE, &g_nid);
    g_tray_added = 0;
}

static void tray_set_tip(const wchar_t *tip) {
    if (!g_tray_added) return;
    g_nid.uFlags = NIF_TIP;
    swprintf(g_nid.szTip, 128, L"DisViewer — %ls", tip);
    Shell_NotifyIconW(NIM_MODIFY, &g_nid);
}

static void tray_balloon(const wchar_t *text) {
    if (!g_tray_added) return;
    g_nid.uFlags = NIF_INFO;
    swprintf(g_nid.szInfoTitle, 64, L"DisViewer");
    swprintf(g_nid.szInfo, 256, L"%ls", text);
    g_nid.dwInfoFlags = NIIF_INFO;
    Shell_NotifyIconW(NIM_MODIFY, &g_nid);
}

/* ---- Textes de la fenetre. ---- */
static void update_status_label(void) {
    wchar_t buf[256];
    switch (g_conn_state) {
        case STATUS_STANDBY:
            if (g_last_ping >= 0) {
                swprintf(buf, 256, L"Connecté — en attente d'ordres · %d ms", g_last_ping);
            } else {
                swprintf(buf, 256, L"Connecté — en attente d'ordres");
            }
            break;
        case STATUS_RETRY:
            swprintf(buf, 256, L"Déconnecté — nouvelle tentative dans %d s…", RETRY_DELAY_SEC);
            break;
        default:
            swprintf(buf, 256, L"Connexion au serveur…");
            break;
    }
    if (g_status_label) SetWindowTextW(g_status_label, buf);
    if (g_conn_state == STATUS_STANDBY) tray_set_tip(L"en attente");
    else if (g_conn_state == STATUS_CONNECTING) tray_set_tip(L"connexion…");
    else tray_set_tip(L"déconnecté");
}

static void update_persist_button(void) {
    if (g_btn_persist) {
        SetWindowTextW(g_btn_persist,
                       g_persist_enabled ? L"Désactiver la persistance" : L"Mode persistance");
    }
}

/* Appele depuis les threads de fond : previent la fenetre. */
void ui_report_status(int code) {
    if (g_hwnd) PostMessageW(g_hwnd, WM_STATUS_MSG, (WPARAM)code, 0);
}

void ui_report_ping(int ms) {
    if (g_hwnd) PostMessageW(g_hwnd, WM_PING_MSG, (WPARAM)ms, 0);
}

/* Affiche un message du serveur. Le texte est copie sur le tas : il est
 * libere par la fenetre apres la boite de dialogue. */
void ui_show_message(const char *utf8) {
    wchar_t *copy;
    size_t len;

    if (!g_hwnd || !utf8 || !*utf8) return;
    len = strlen(utf8) + 1;
    copy = (wchar_t *)HeapAlloc(GetProcessHeap(), 0, len * sizeof(wchar_t));
    if (!copy) return;
    if (MultiByteToWideChar(CP_UTF8, 0, utf8, -1, copy, (int)len) <= 0) {
        HeapFree(GetProcessHeap(), 0, copy);
        return;
    }
    if (!PostMessageW(g_hwnd, WM_ORDER_MSG, 0, (LPARAM)copy)) {
        HeapFree(GetProcessHeap(), 0, copy);
    }
}

/* Demande l'accord de la personne au poste (appelable depuis un autre thread).
 * Rend 1 si la personne accepte, 0 sinon (ou si la fenetre est absente). */
int ui_ask_consent(const char *utf8) {
    wchar_t *copy;
    size_t len;
    LRESULT r;

    if (!g_hwnd || !utf8 || !*utf8) return 0;
    len = strlen(utf8) + 1;
    copy = (wchar_t *)HeapAlloc(GetProcessHeap(), 0, len * sizeof(wchar_t));
    if (!copy) return 0;
    if (MultiByteToWideChar(CP_UTF8, 0, utf8, -1, copy, (int)len) <= 0) {
        HeapFree(GetProcessHeap(), 0, copy);
        return 0;
    }
    r = SendMessageW(g_hwnd, WM_CONSENT_MSG, 0, (LPARAM)copy);
    HeapFree(GetProcessHeap(), 0, copy);
    return r == IDYES;
}

/* Affiche ou masque le bandeau et le bouton « Arreter l'action ». */
void ui_action_state(int active, const char *utf8_label) {
    wchar_t *label = NULL;

    if (!g_hwnd) return;
    if (active && utf8_label && *utf8_label) {
        size_t n = strlen(utf8_label) + 1;
        label = (wchar_t *)HeapAlloc(GetProcessHeap(), 0, n * sizeof(wchar_t));
        if (label && MultiByteToWideChar(CP_UTF8, 0, utf8_label, -1, label, (int)n) <= 0) {
            HeapFree(GetProcessHeap(), 0, label);
            label = NULL;
        }
    }
    if (!PostMessageW(g_hwnd, WM_ACTION_MSG, (WPARAM)(active ? 1 : 0), (LPARAM)label)) {
        if (label) HeapFree(GetProcessHeap(), 0, label);
    }
}

static void show_main_window(void) {
    ShowWindow(g_hwnd, SW_RESTORE);
    SetForegroundWindow(g_hwnd);
}

/* Quitter et fermer : tout arreter, y compris la persistance. */
static void do_quit(void) {
    tray_remove();
    if (g_persist_enabled) {
        watchdog_stop();
        reg_persist_disable();
        g_persist_enabled = 0;
    }
    ExitProcess(0);
}

static void toggle_persistence(void) {
    if (!g_persist_enabled) {
        if (!reg_persist_enable()) {
            MessageBoxW(g_hwnd, L"Impossible d'écrire dans le registre Windows.", L"DisViewer",
                        MB_OK | MB_ICONWARNING);
            return;
        }
        g_persist_enabled = 1;
        watchdog_start();
        update_persist_button();
        tray_balloon(L"Le client continue en arrière-plan. Double-cliquez sur l'icône près de l'heure pour rouvrir la fenêtre.");
        ShowWindow(g_hwnd, SW_HIDE);
    } else {
        reg_persist_disable();
        watchdog_stop();
        g_persist_enabled = 0;
        update_persist_button();
        show_main_window();
    }
}

static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_COMMAND:
            switch (LOWORD(wp)) {
                case ID_BTN_QUIT:
                    do_quit();
                    return 0;
                case ID_BTN_PERSIST:
                    toggle_persistence();
                    return 0;
                case ID_BTN_STOP:
                    actions_stop_all();
                    return 0;
                case ID_TRAY_OPEN:
                    show_main_window();
                    return 0;
                case ID_TRAY_QUIT:
                    do_quit();
                    return 0;
            }
            return 0;
        case WM_CLOSE:
            do_quit();
            return 0;
        case WM_TRAY_MSG:
            if (lp == WM_LBUTTONDBLCLK) {
                show_main_window();
            } else if (lp == WM_RBUTTONUP) {
                HMENU menu = CreatePopupMenu();
                POINT pt;
                AppendMenuW(menu, MF_STRING, ID_TRAY_OPEN, L"Ouvrir la fenêtre");
                AppendMenuW(menu, MF_STRING, ID_TRAY_QUIT, L"Quitter et fermer");
                GetCursorPos(&pt);
                SetForegroundWindow(hwnd);
                TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, pt.x, pt.y, 0, hwnd, NULL);
                DestroyMenu(menu);
                PostMessageW(hwnd, WM_NULL, 0, 0);
            }
            return 0;
        case WM_STATUS_MSG:
            g_conn_state = (int)wp;
            if (g_conn_state != STATUS_STANDBY) g_last_ping = -1;
            update_status_label();
            return 0;
        case WM_PING_MSG:
            g_last_ping = (int)wp;
            update_status_label();
            return 0;
        case WM_ORDER_MSG: {
            wchar_t *text = (wchar_t *)lp;
            if (text) {
                /* Fenetre cachee (icone pres de l'heure) : boite au premier plan. */
                HWND owner = IsWindowVisible(hwnd) ? hwnd : NULL;
                MessageBoxW(owner, text, L"DisViewer",
                            (UINT)(MB_OK | MB_ICONINFORMATION | (owner ? 0 : MB_TOPMOST)));
                HeapFree(GetProcessHeap(), 0, text);
            }
            return 0;
        }
        case WM_ACTION_MSG: {
            wchar_t *label = (wchar_t *)lp;
            g_action_active = (int)wp;
            g_action_text[0] = 0;
            if (label) {
                wcsncpy(g_action_text, label, 127);
                g_action_text[127] = 0;
                HeapFree(GetProcessHeap(), 0, label);
            }
            if (g_btn_stop) {
                ShowWindow(g_btn_stop, g_action_active ? SW_SHOW : SW_HIDE);
                EnableWindow(g_btn_stop, g_action_active);
            }
            if (g_action_label) {
                wchar_t text[160];
                swprintf(text, 160, L"● %ls", g_action_text);
                SetWindowTextW(g_action_label, g_action_active ? text : L"");
                ShowWindow(g_action_label, g_action_active ? SW_SHOW : SW_HIDE);
            }
            if (g_action_active && g_action_text[0]) {
                /* L'action doit rester visible : on montre la fenetre et une bulle. */
                show_main_window();
                tray_balloon(g_action_text);
            }
            return 0;
        }
        case WM_CONSENT_MSG: {
            wchar_t *text = (wchar_t *)lp;
            LRESULT answer = IDNO;
            if (text) {
                HWND owner = IsWindowVisible(hwnd) ? hwnd : NULL;
                SetForegroundWindow(hwnd);
                answer = MessageBoxW(owner, text, L"DisViewer — autorisation",
                                     (UINT)(MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2 | MB_SETFOREGROUND |
                                            (owner ? 0 : MB_TOPMOST)));
            }
            return answer;
        }
        case WM_POWERBROADCAST:
            /* Retour de veille : on se reconnecte tout de suite. */
            if (wp == PBT_APMRESUMEAUTOMATIC || wp == PBT_APMRESUMESUSPEND ||
                wp == PBT_APMRESUMECRITICAL) {
                net_reconnect_now();
                return TRUE;
            }
            break;
        case WM_DESTROY:
            tray_remove();
            if (g_font) {
                DeleteObject(g_font);
                g_font = NULL;
            }
            if (g_font_bold) {
                DeleteObject(g_font_bold);
                g_font_bold = NULL;
            }
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

int ui_init(void) {
    WNDCLASSW wc;
    HWND title;
    HWND btn_quit;
    int w = 400;
    int h = 250;
    int sx;
    int sy;

    g_hinst = GetModuleHandleW(NULL);
    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = g_hinst;
    wc.lpszClassName = L"DisViewerClient";
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.hIcon = LoadIconW(NULL, IDI_APPLICATION);
    if (!RegisterClassW(&wc)) return 0;

    sx = (GetSystemMetrics(SM_CXSCREEN) - w) / 2;
    sy = (GetSystemMetrics(SM_CYSCREEN) - h) / 2;
    g_hwnd = CreateWindowExW(0, L"DisViewerClient", L"DisViewer",
                             WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX, sx, sy, w, h,
                             NULL, NULL, g_hinst, NULL);
    if (!g_hwnd) return 0;

    g_font = CreateFontW(-15, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                         OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                         DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
    g_font_bold = CreateFontW(-18, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                              OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                              DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");

    title = CreateWindowExW(0, L"STATIC", L"DisViewer — client", WS_CHILD | WS_VISIBLE, 20, 16, 340,
                            26, g_hwnd, NULL, g_hinst, NULL);
    SendMessageW(title, WM_SETFONT, (WPARAM)g_font_bold, TRUE);

    g_status_label = CreateWindowExW(0, L"STATIC", L"Connexion au serveur…", WS_CHILD | WS_VISIBLE,
                                     20, 52, 360, 24, g_hwnd, NULL, g_hinst, NULL);
    SendMessageW(g_status_label, WM_SETFONT, (WPARAM)g_font, TRUE);

    g_action_label = CreateWindowExW(0, L"STATIC", L"", WS_CHILD, 20, 82, 360, 22, g_hwnd, NULL,
                                     g_hinst, NULL);
    SendMessageW(g_action_label, WM_SETFONT, (WPARAM)g_font, TRUE);

    btn_quit = CreateWindowExW(0, L"BUTTON", L"Quitter et fermer",
                               WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON, 20, 118, 150, 34,
                               g_hwnd, (HMENU)(INT_PTR)ID_BTN_QUIT, g_hinst, NULL);
    SendMessageW(btn_quit, WM_SETFONT, (WPARAM)g_font, TRUE);

    g_btn_persist = CreateWindowExW(0, L"BUTTON", L"Mode persistance",
                                    WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON, 185, 118,
                                    195, 34, g_hwnd, (HMENU)(INT_PTR)ID_BTN_PERSIST, g_hinst, NULL);
    SendMessageW(g_btn_persist, WM_SETFONT, (WPARAM)g_font, TRUE);

    g_btn_stop = CreateWindowExW(0, L"BUTTON", L"Arrêter l'action",
                                 WS_CHILD | WS_TABSTOP | BS_PUSHBUTTON, 20, 160, 360, 34, g_hwnd,
                                 (HMENU)(INT_PTR)ID_BTN_STOP, g_hinst, NULL);
    SendMessageW(g_btn_stop, WM_SETFONT, (WPARAM)g_font_bold, TRUE);
    ShowWindow(g_btn_stop, SW_HIDE);

    g_persist_enabled = reg_persist_present();
    update_persist_button();
    tray_add();
    update_status_label();
    if (g_persist_enabled) watchdog_start();
    return 1;
}

int ui_run(void) {
    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return (int)msg.wParam;
}

void ui_hide_window(void) {
    if (g_hwnd) ShowWindow(g_hwnd, SW_HIDE);
}
