/*
 * DisViewer - agent Windows (service).
 *
 * Modes :
 *   -enroll -server https://SERVEUR:443 -token JETON [-name NOM]
 *        Enrolement a usage unique : obtient un certificat client mTLS,
 *        stocke la cle privee dans le magasin de cles machine (Windows).
 *   -install     Installe le service DisViewerAgent (LocalSystem, demarrage
 *                automatique, redemarrage en cas d'echec) et le demarre.
 *   -uninstall   Arrete et supprime le service, le certificat et les fichiers.
 *   -service     Lance par le gestionnaire de services (ServiceMain).
 *   -console     Mode debogage au premier plan (sans service).
 *   -banner / -message / -apply-update : processus aides internes.
 *
 * Compilation (Windows, w64devkit), dans le dossier client :
 *   gcc -Os -s -mwindows -o disviewer-agent.exe main.c config.c system.c cert.c net.c actions.c ui.c -lwinhttp -lwtsapi32 -luserenv -lshell32 -ladvapi32 -lgdi32 -luser32 -liphlpapi -lbcrypt -lcrypt32
 */
#include "client.h"
#include <winsvc.h>

static Options g_opts;
static SERVICE_STATUS_HANDLE g_svc_status_handle = NULL;
static SERVICE_STATUS g_svc_status;
static HANDLE g_instance_mutex = NULL;

/* ---------------------- Divers ---------------------- */

static void write_health(void) {
    wchar_t file[MAX_PATH];
    HANDLE h;
    char buf[200];
    int n;
    DWORD wrote = 0;

    if (!g_client.data_dir[0]) return;
    swprintf(file, MAX_PATH, L"%ls\\health.txt", g_client.data_dir);
    n = snprintf(buf, sizeof buf, "version=%s\npid=%lu\n", APP_VERSION, (unsigned long)GetCurrentProcessId());
    if (n <= 0) return;
    h = CreateFileW(file, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return;
    WriteFile(h, buf, (DWORD)n, &wrote, NULL);
    CloseHandle(h);
}

static int acquire_instance_mutex(int console) {
    wchar_t mname[200], wmutex[100];
    DWORD err;

    to_wide(g_client.mutex[0] ? g_client.mutex : DEFAULT_MUTEX, wmutex, 100);
    swprintf(mname, 200, L"%ls\\%ls", console ? L"Local" : L"Global", wmutex);
    g_instance_mutex = CreateMutexW(NULL, TRUE, mname);
    err = GetLastError();
    if (!g_instance_mutex) {
        journal_write("Mutex non cree : demarrage annule.");
        return 0;
    }
    if (err == ERROR_ALREADY_EXISTS) {
        journal_write("Une autre instance de l'agent est deja active : demarrage annule.");
        CloseHandle(g_instance_mutex);
        g_instance_mutex = NULL;
        return 0;
    }
    return 1;
}

static void show_usage(int from_double_click) {
    static const wchar_t *msg =
        L"DisViewer Agent\n\n"
        L"Enrolement :\n"
        L"  disviewer-agent.exe -enroll -server https://SERVEUR:443 -token JETON [-name NOM]\n"
        L"  disviewer-agent.exe -import fichier.json -server https://SERVEUR:443\n\n"
        L"Installation du service (administrateur) :\n"
        L"  disviewer-agent.exe -install\n\n"
        L"Desinstallation :\n"
        L"  disviewer-agent.exe -uninstall\n\n"
        L"Debogage : disviewer-agent.exe -console\n"
        L"Version : disviewer-agent.exe -version";
    print_cli("DisViewer Agent %s - modes : -enroll, -install, -uninstall, -console, -version", APP_VERSION);
    if (from_double_click) MessageBoxW(NULL, msg, L"DisViewer Agent", MB_OK | MB_ICONINFORMATION);
}

/* ---------------------- Service Windows ---------------------- */

static void svc_set_state(DWORD state, DWORD exit_code, DWORD wait_hint) {
    static DWORD checkpoint = 1;
    g_svc_status.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    g_svc_status.dwCurrentState = state;
    g_svc_status.dwWin32ExitCode = exit_code ? ERROR_SERVICE_SPECIFIC_ERROR : 0;
    g_svc_status.dwServiceSpecificExitCode = exit_code;
    g_svc_status.dwCheckPoint = (state == SERVICE_START_PENDING || state == SERVICE_STOP_PENDING) ? checkpoint++ : 0;
    g_svc_status.dwWaitHint = wait_hint;
    g_svc_status.dwControlsAccepted =
        state == SERVICE_RUNNING ? (SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN) : 0;
    if (g_svc_status_handle) SetServiceStatus(g_svc_status_handle, &g_svc_status);
}

static DWORD WINAPI svc_ctrl_handler(DWORD ctrl, DWORD event_type, LPVOID event_data, LPVOID ctx) {
    (void)event_type;
    (void)event_data;
    (void)ctx;
    switch (ctrl) {
        case SERVICE_CONTROL_STOP:
        case SERVICE_CONTROL_SHUTDOWN:
            svc_set_state(SERVICE_STOP_PENDING, 0, 10000);
            if (g_stop_event) SetEvent(g_stop_event);
            return NO_ERROR;
        case SERVICE_CONTROL_INTERROGATE:
            return NO_ERROR;
        default:
            return ERROR_CALL_NOT_IMPLEMENTED;
    }
}

static void WINAPI service_main(DWORD argc, LPWSTR *argv) {
    (void)argc;
    (void)argv;
    g_svc_status_handle = RegisterServiceCtrlHandlerExW(SERVICE_NAME, svc_ctrl_handler, NULL);
    if (!g_svc_status_handle) return;
    memset(&g_svc_status, 0, sizeof g_svc_status);
    svc_set_state(SERVICE_START_PENDING, 0, 10000);

    g_client.console_mode = 0;
    client_paths_init();
    g_stop_event = CreateEventW(NULL, TRUE, FALSE, NULL);
    g_wake_event = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!g_stop_event || !g_wake_event) {
        journal_write("Service : evenements non crees.");
        svc_set_state(SERVICE_STOPPED, 1, 0);
        return;
    }
    if (!client_load_config()) {
        journal_write("Service : configuration absente. Enrolez le poste (-enroll) puis relancez le service.");
        svc_set_state(SERVICE_STOPPED, 2, 0);
        return;
    }
    if (!cert_load()) {
        journal_write("Service : certificat client absent ou cle inaccessible. Enrolez le poste.");
        svc_set_state(SERVICE_STOPPED, 3, 0);
        return;
    }
    if (!acquire_instance_mutex(0)) {
        cert_unload();
        svc_set_state(SERVICE_STOPPED, 4, 0);
        return;
    }

    write_health();
    svc_set_state(SERVICE_RUNNING, 0, 0);
    journal_write("Service demarre (version %s, id %s).", APP_VERSION, g_client.id);
    ui_start_helper();
    net_start();
    WaitForSingleObject(g_stop_event, INFINITE);
    journal_write("Service : arret demande.");
    net_stop();
    actions_stop_all();
    ui_stop_helper();
    cert_unload();
    if (g_instance_mutex) CloseHandle(g_instance_mutex);
    svc_set_state(SERVICE_STOPPED, 0, 0);
}

static int service_dispatch(void) {
    SERVICE_TABLE_ENTRYW table[] = {{(LPWSTR)SERVICE_NAME, service_main}, {NULL, NULL}};
    if (!StartServiceCtrlDispatcherW(table)) {
        return 1;
    }
    return 0;
}

/* ---------------------- Mode console (debogage) ---------------------- */

static BOOL WINAPI console_ctrl(DWORD type) {
    if (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT || type == CTRL_CLOSE_EVENT) {
        if (g_stop_event) SetEvent(g_stop_event);
        return TRUE;
    }
    return FALSE;
}

static int run_console(void) {
    g_client.console_mode = 1;
    client_paths_init();
    g_stop_event = CreateEventW(NULL, TRUE, FALSE, NULL);
    g_wake_event = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!client_load_config()) {
        print_cli("Configuration absente (%ls). Lancez -enroll ...", g_client.cfg_path);
        return 1;
    }
    if (!cert_load()) {
        print_cli("Certificat client absent ou cle inaccessible. Lancez -enroll ...");
        return 1;
    }
    if (!acquire_instance_mutex(1)) {
        print_cli("Une autre instance de l'agent est deja active.");
        cert_unload();
        return 1;
    }
    SetConsoleCtrlHandler(console_ctrl, TRUE);
    ui_start_helper();
    net_start();
    print_cli("Agent DisViewer %s en mode console (id %s, serveur %s). Ctrl+C pour arreter.", APP_VERSION,
              g_client.id, g_client.server);
    WaitForSingleObject(g_stop_event, INFINITE);
    net_stop();
    actions_stop_all();
    ui_stop_helper();
    cert_unload();
    if (g_instance_mutex) CloseHandle(g_instance_mutex);
    return 0;
}

/* ---------------------- Installation / desinstallation ---------------------- */

static int do_install(void) {
    wchar_t cmd[MAX_PATH + 32];
    SC_HANDLE scm, svc;
    SERVICE_DESCRIPTIONW desc;
    SC_ACTION acts[3];
    SERVICE_FAILURE_ACTIONSW fa;
    SERVICE_STATUS st;

    client_paths_init();
    if (!client_load_config()) {
        print_cli("Installation : poste non enrole. Lancez d'abord -enroll -server URL -token JETON.");
        return 1;
    }
    swprintf(cmd, MAX_PATH + 32, L"\"%ls\" -service", g_client.exe_path);
    scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT | SC_MANAGER_CREATE_SERVICE);
    if (!scm) {
        print_cli("Installation : droits administrateur requis (code %lu).", GetLastError());
        return 1;
    }
    svc = OpenServiceW(scm, SERVICE_NAME, SERVICE_CHANGE_CONFIG | SERVICE_START | SERVICE_QUERY_STATUS);
    if (svc) {
        if (!ChangeServiceConfigW(svc, SERVICE_WIN32_OWN_PROCESS, SERVICE_AUTO_START, SERVICE_ERROR_NORMAL, cmd, NULL,
                                  NULL, NULL, L"LocalSystem", NULL, SERVICE_DISPLAY)) {
            print_cli("Mise a jour du service impossible (code %lu).", GetLastError());
            CloseServiceHandle(svc);
            CloseServiceHandle(scm);
            return 1;
        }
    } else {
        svc = CreateServiceW(scm, SERVICE_NAME, SERVICE_DISPLAY, SERVICE_ALL_ACCESS, SERVICE_WIN32_OWN_PROCESS,
                             SERVICE_AUTO_START, SERVICE_ERROR_NORMAL, cmd, NULL, NULL, NULL, L"LocalSystem", NULL);
        if (!svc) {
            print_cli("Creation du service impossible (code %lu).", GetLastError());
            CloseServiceHandle(scm);
            return 1;
        }
    }
    desc.lpDescription = (LPWSTR)SERVICE_DESCRIPTION;
    ChangeServiceConfig2W(svc, SERVICE_CONFIG_DESCRIPTION, &desc);
    memset(acts, 0, sizeof acts);
    acts[0].Type = SC_ACTION_RESTART;
    acts[0].Delay = 5000;
    acts[1].Type = SC_ACTION_RESTART;
    acts[1].Delay = 15000;
    acts[2].Type = SC_ACTION_RESTART;
    acts[2].Delay = 60000;
    memset(&fa, 0, sizeof fa);
    fa.dwResetPeriod = 86400;
    fa.cActions = 3;
    fa.lpsaActions = acts;
    ChangeServiceConfig2W(svc, SERVICE_CONFIG_FAILURE_ACTIONS, &fa);

    if (!StartServiceW(svc, 0, NULL)) {
        DWORD e = GetLastError();
        if (e == ERROR_SERVICE_ALREADY_RUNNING) {
            print_cli("Service DisViewerAgent deja demarre.");
        } else {
            print_cli("Service installe, mais demarrage impossible (code %lu).", e);
        }
    } else {
        print_cli("Service DisViewerAgent installe et demarre (LocalSystem, demarrage automatique, redemarrage sur echec).");
    }
    QueryServiceStatus(svc, &st);
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return 0;
}

static void delete_data_files(void) {
    wchar_t pattern[MAX_PATH];
    WIN32_FIND_DATAW fd;
    HANDLE find;

    swprintf(pattern, MAX_PATH, L"%ls\\*", g_client.data_dir);
    find = FindFirstFileW(pattern, &fd);
    if (find != INVALID_HANDLE_VALUE) {
        do {
            wchar_t path[MAX_PATH];
            if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
            swprintf(path, MAX_PATH, L"%ls\\%ls", g_client.data_dir, fd.cFileName);
            DeleteFileW(path);
        } while (FindNextFileW(find, &fd));
        FindClose(find);
    }
}

static int do_uninstall(void) {
    SC_HANDLE scm, svc;
    wchar_t cfg[MAX_PATH], crt[MAX_PATH], dir[MAX_PATH];

    client_paths_init();
    swprintf(cfg, MAX_PATH, L"%ls", g_client.cfg_path);
    swprintf(crt, MAX_PATH, L"%ls", g_client.cert_path);
    swprintf(dir, MAX_PATH, L"%ls", g_client.data_dir);
    client_load_config(); /* au mieux : nom du conteneur de cle */

    scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT);
    if (scm) {
        svc = OpenServiceW(scm, SERVICE_NAME, SERVICE_STOP | DELETE | SERVICE_QUERY_STATUS);
        if (svc) {
            SERVICE_STATUS st;
            DWORD waited = 0;
            if (ControlService(svc, SERVICE_STOP, &st)) {
                while (waited < 20000 && QueryServiceStatus(svc, &st) &&
                       st.dwCurrentState != SERVICE_STOPPED) {
                    Sleep(250);
                    waited += 250;
                }
            }
            DeleteService(svc);
            CloseServiceHandle(svc);
        }
        CloseServiceHandle(scm);
    }
    cert_uninstall();
    delete_data_files();
    DeleteFileW(cfg);
    DeleteFileW(crt);
    RemoveDirectoryW(dir);
    print_cli("Desinstallation terminee : service, certificat et fichiers supprimes.");
    return 0;
}

/* ---------------------- Enrolement ---------------------- */

static int do_enroll(void) {
    client_paths_init();
    g_client.console_mode = 0;
    if (!g_opts.token[0]) {
        print_cli("Jeton d'enrolement manquant : -token JETON.");
        return 1;
    }
    return cert_enroll(g_opts.server, g_opts.token, g_opts.name) ? 0 : 1;
}

/* Pre-provisionnement GPO/Intune : importe un fichier JSON fourni par la console. */
static int do_import(void) {
    char server_utf8[512], name_utf8[200];
    client_paths_init();
    g_client.console_mode = 0;
    wide_to_utf8(g_opts.server, server_utf8, sizeof server_utf8);
    wide_to_utf8(g_opts.name, name_utf8, sizeof name_utf8);
    return cert_import_file(g_opts.arg1, server_utf8, g_opts.name[0] ? name_utf8 : "") ? 0 : 1;
}

/* ---------------------- Mise a jour : remplacement + rollback ---------------------- */

static int service_state(SC_HANDLE svc, DWORD *state) {
    SERVICE_STATUS_PROCESS ssp;
    DWORD needed = 0;
    if (!QueryServiceStatusEx(svc, SC_STATUS_PROCESS_INFO, (LPBYTE)&ssp, sizeof ssp, &needed)) return 0;
    *state = ssp.dwCurrentState;
    return 1;
}

static int wait_service_state(SC_HANDLE svc, DWORD want, DWORD timeout_ms) {
    DWORD waited = 0, state = 0;
    while (waited < timeout_ms) {
        if (service_state(svc, &state) && state == want) return 1;
        Sleep(250);
        waited += 250;
    }
    return 0;
}

static int file_contains(const wchar_t *path, const char *needle) {
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, NULL);
    char buf[512];
    DWORD got = 0;
    if (h == INVALID_HANDLE_VALUE) return 0;
    if (!ReadFile(h, buf, sizeof buf - 1, &got, NULL)) {
        CloseHandle(h);
        return 0;
    }
    CloseHandle(h);
    buf[got] = 0;
    return strstr(buf, needle) != NULL;
}

int apply_update_main(void) {
    SC_HANDLE scm, svc;
    const wchar_t *new_exe = g_opts.arg1;
    const wchar_t *old_exe = g_opts.arg2;
    char new_version[64];
    wchar_t health[MAX_PATH];
    char needle[96];
    int ok = 0;
    DWORD waited = 0, state = 0;

    g_client.console_mode = 0;
    client_paths_init();
    wide_to_utf8(g_opts.arg3, new_version, sizeof new_version);
    swprintf(health, MAX_PATH, L"%ls\\health.txt", g_client.data_dir);
    journal_write("Mise a jour : remplacement de l'executable vers la version %s.", new_version);
    snprintf(needle, sizeof needle, "version=%s\n", new_version);

    scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT);
    if (!scm) {
        journal_write("Mise a jour annulee : gestionnaire de services inaccessible.");
        return 1;
    }
    svc = OpenServiceW(scm, SERVICE_NAME, SERVICE_QUERY_STATUS | SERVICE_STOP | SERVICE_START);
    if (!svc) {
        journal_write("Mise a jour annulee : service DisViewerAgent introuvable (mise a jour en mode service uniquement).");
        DeleteFileW(new_exe);
        CloseServiceHandle(scm);
        return 1;
    }

    DeleteFileW(health);
    if (service_state(svc, &state) && state != SERVICE_STOPPED) {
        SERVICE_STATUS st;
        ControlService(svc, SERVICE_STOP, &st);
        wait_service_state(svc, SERVICE_STOPPED, 30000);
    }
    DeleteFileW(old_exe);
    if (!MoveFileExW(g_client.exe_path, old_exe, MOVEFILE_REPLACE_EXISTING)) {
        journal_write("Mise a jour annulee : executable courant non deplacable (code %lu).", GetLastError());
        StartServiceW(svc, 0, NULL);
        goto done;
    }
    if (!MoveFileExW(new_exe, g_client.exe_path, MOVEFILE_REPLACE_EXISTING)) {
        MoveFileExW(old_exe, g_client.exe_path, MOVEFILE_REPLACE_EXISTING);
        journal_write("Mise a jour annulee : nouvel executable non installable (code %lu).", GetLastError());
        StartServiceW(svc, 0, NULL);
        goto done;
    }
    if (!StartServiceW(svc, 0, NULL)) {
        journal_write("Mise a jour : demarrage du nouveau service impossible (code %lu).", GetLastError());
    } else {
        for (waited = 0; waited < 90000; waited += 500) {
            if (file_contains(health, needle) && service_state(svc, &state) && state == SERVICE_RUNNING) {
                ok = 1;
                break;
            }
            Sleep(500);
        }
    }
    if (ok) {
        DeleteFileW(old_exe);
        journal_write("Mise a jour appliquee : version %s en service.", new_version);
    } else {
        SERVICE_STATUS st;
        DWORD waited2 = 0;
        journal_write("Mise a jour : le nouveau service n'a pas demarre, retour a la version precedente.");
        if (service_state(svc, &state) && state != SERVICE_STOPPED) {
            ControlService(svc, SERVICE_STOP, &st);
            wait_service_state(svc, SERVICE_STOPPED, 20000);
        }
        DeleteFileW(g_client.exe_path);
        if (MoveFileExW(old_exe, g_client.exe_path, MOVEFILE_REPLACE_EXISTING)) {
            if (StartServiceW(svc, 0, NULL)) {
                while (waited2 < 30000) {
                    if (service_state(svc, &state) && state == SERVICE_RUNNING) break;
                    Sleep(250);
                    waited2 += 250;
                }
            }
            journal_write("Rollback termine : ancienne version restauree.");
        } else {
            journal_write("Rollback impossible : executable precedent introuvable.");
        }
        DeleteFileW(new_exe);
    }

done:
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return ok ? 0 : 1;
}

/* ---------------------- Point d'entree ---------------------- */

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;
    parse_args(&g_opts);
    if (g_opts.bad) {
        show_usage(0);
        return 1;
    }
    switch (g_opts.mode) {
        case MODE_BANNER:
            return ui_banner_main(g_opts.arg1, g_opts.arg2, g_opts.arg3);
        case MODE_MESSAGE:
            return ui_message_main(g_opts.arg1);
        case MODE_VERSION:
            print_cli("DisViewer Agent %s", APP_VERSION);
            return 0;
        case MODE_ENROLL:
            return do_enroll();
        case MODE_IMPORT:
            return do_import();
        case MODE_INSTALL:
            return do_install();
        case MODE_UNINSTALL:
            return do_uninstall();
        case MODE_APPLY_UPDATE:
            return apply_update_main();
        case MODE_SERVICE:
            return service_dispatch();
        case MODE_CONSOLE:
            return run_console();
        case MODE_HELP:
            show_usage(0);
            return 0;
        case MODE_NONE:
        default:
            show_usage(1);
            return 0;
    }
}
