/*
 * DisViewer - client executable Windows : point d'entree.
 *
 * Se connecte au serveur web DisViewer et reste en attente d'ordres.
 * Envoie au serveur, toutes les 2 s : nom d'utilisateur, temps d'inactivite,
 * titre de la fenetre active et ping (aller-retour de la requete).
 * Aucune dependance externe : API Windows seulement (WinHTTP, USER32,
 * GDI32, SHELL32, ADVAPI32).
 *
 * Au lancement, une petite fenetre s'ouvre avec deux boutons :
 *   - "Quitter et fermer" : deconnecte et arrete tout (desactive la persistance).
 *   - "Mode persistance"  : active / desactive les trois comportements :
 *       * reste en arriere-plan avec une icone pres de l'heure,
 *       * demarre avec Windows (cle de registre HKCU ...\Run),
 *       * redemarre tout seul s'il est arrete (processus surveillant).
 *   Fermer la fenetre par la croix quitte le client.
 *
 * Compilation (Windows, w64devkit), dans le dossier client :
 *   gcc -Os -s -mwindows -o disviewer-client.exe main.c config.c system.c net.c actions.c ui.c -lwinhttp -lshell32 -ladvapi32 -lgdi32 -luser32 -liphlpapi -lbcrypt -lcrypt32
 *
 * Utilisation :
 *   disviewer-client -server https://ADRESSE:3000 [-name NOM]
 *   (ou variable d'environnement DISVIEWER_SERVER)
 */
#include "client.h"

Client g_client;

int main(int argc, char **argv) {
    Options o;
    HANDLE mutex;

    parse_args(argc, argv, &o);
    if (o.help || o.bad) {
        MessageBoxW(NULL,
                    L"Usage : disviewer-client.exe -server https://ADRESSE:3000 [-name NOM]",
                    L"DisViewer", MB_OK | MB_ICONINFORMATION);
        return o.bad ? 1 : 0;
    }
    if (!client_init(&o)) {
        wchar_t msg[600];
        wchar_t wurl[300];
        to_wide(o.server, wurl, 300);
        swprintf(msg, 600,
                 L"Adresse refusée : %ls\n\nUtilise une adresse https://, par exemple https://192.168.1.10:3000",
                 wurl);
        MessageBoxW(NULL, msg, L"DisViewer", MB_OK | MB_ICONWARNING);
        return 1;
    }

    GetModuleFileNameW(NULL, g_client.exe_path, MAX_PATH);
    {
        /* Ancien executable laisse par une mise a jour : on l'efface. */
        wchar_t wold[MAX_PATH + 8];
        swprintf(wold, MAX_PATH + 8, L"%ls.old", g_client.exe_path);
        DeleteFileW(wold);
    }

    if (o.watchdog_pid > 0) return watchdog_run((DWORD)o.watchdog_pid);

    /* Une seule instance a la fois. Le nom du mutex vient du Builder
       (DEFAULT_MUTEX). Le mutex reste ouvert jusqu'a la fin du processus. */
    {
        wchar_t mname[128] = L"Local\\";
        DWORD err;
        to_wide(DEFAULT_MUTEX, mname + 6, 128 - 6);
        mutex = CreateMutexW(NULL, TRUE, mname);
        err = GetLastError();
        if (!mutex) {
            MessageBoxW(NULL, L"Impossible de démarrer le client (mutex non créé).", L"DisViewer",
                        MB_OK | MB_ICONWARNING);
            return 1;
        }
        if (err == ERROR_ALREADY_EXISTS) {
            CloseHandle(mutex);
            return 0;
        }
    }

    if (!ui_init()) {
        MessageBoxW(NULL, L"Impossible de créer la fenêtre.", L"DisViewer", MB_OK | MB_ICONERROR);
        return 1;
    }

    net_start();
    if (o.tray) ui_hide_window();

    return ui_run();
}
