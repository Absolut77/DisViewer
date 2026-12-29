# DisViewer 2.0 — administration de parc Windows durcie

DisViewer est un outil d'administration à distance **assumé** pour un parc
Windows dont vous êtes propriétaire ou opérateur : console web en français,
serveur Node.js **sans aucune dépendance npm**, agent C **sans bibliothèque
externe** (API Windows seulement), installé en **service Windows**.

Principes :

- **admin uniquement, consentement par politique** : consentement local
  visible par défaut (bandeau + bouton « Arrêter l'action ») ; le mode
  silencieux n'est possible que par politique explicite et documentée
  (voir SECURITY.md).
- **aucun port entrant sur les postes** : l'agent ne fait que des connexions
  sortantes vers le serveur (443 par défaut), en HTTPS épinglé + **mTLS**.
- **aucun mot de passe partagé entre postes** : enrôlement par jeton à usage
  unique (1 heure) ou pré-provisionnement, certificat client par poste,
  révocable.
- **pas de fonctionnalité furtive** : pas de stealth, pas de PEB unlink, pas
  de BITS, pas d'injection, pas de proxy SOCKS5, pas de keylogger, pas de
  webcam/micro, pas d'exfiltration de mots de passe.
- **audit** : chaque action est journalisée côté serveur (identité de
  l'opérateur, chaîne de hachage SHA-256) et côté poste
  (`%ProgramData%\DisViewer\journal.log`).

## Sommaire

1. [Nouveautés 2.0](#nouveautés-20)
2. [Architecture](#architecture)
3. [Démarrer le serveur](#démarrer-le-serveur)
4. [Console : connexion, rôles, 2FA](#console--connexion-rôles-2fa)
5. [Créer et enrôler un agent](#créer-et-enrôler-un-agent)
6. [Service Windows et modes de l'agent](#service-windows-et-modes-de-lagent)
7. [Transport : polling avec jitter](#transport--polling-avec-jitter)
8. [Fonctions et consentement](#fonctions-et-consentement)
9. [Mises à jour signées](#mises-à-jour-signées)
10. [Référence API](#référence-api)
11. [Déploiement, désinstallation, signature](#déploiement-désinstallation-signature)
12. [Sécurité, audit, rotation](#sécurité-audit-rotation)
13. [Tests et dépannage](#tests-et-dépannage)
14. [Arborescence](#arborescence)

## Nouveautés 2.0

| # | Exigence | Implémentation |
| --- | --- | --- |
| 1 | Agent en service Windows | `ServiceMain` / `ServiceCtrlHandlerExW`, compte `LocalSystem`, `SERVICE_AUTO_START`, `SC_ACTION_RESTART` (3 paliers) configurés par `-install`, plus de fenêtre/tray/watchdog. Mode `-console` pour le débogage. |
| 2 | Aucun port entrant + mTLS | agent 100 % sortant, port 443 par défaut, certificat client émis par la CA locale (`data/ca-*.pem`), vérifié à chaque requête et révocable ; `X-Client-Key` supprimée. |
| 3 | Enrôlement | jeton à usage unique (1 h) généré par la console, consommé au premier appel `POST /api/enroll` ; alternative GPO/Intune par pré-provisionnement (`-import`) ; clé privée dans un conteneur de clés machine CryptoAPI (`PROV_RSA_AES`), certificat dans `LocalMachine\MY`. |
| 4 | Polling avec jitter | plus de flux SSE entre l'agent et le serveur ; `POST /api/checkin` toutes les 2 à 5 minutes (aléatoire `BCryptGenRandom`), 2 s pendant une action interactive ou des ordres en attente ; commandes groupées conservées. |
| 5 | Fonctions minimales + audit | shell, fichiers (lecture/écriture/suppression), écran, processus, services, démarrage, redémarrage, inventaire matériel/logiciel conservés ; audit serveur avec acteur + audit local. |
| 6 | Consentement par politique | `visible` par défaut (bandeau dans la session utilisateur + bouton « Arrêter l'action »), `silent` seulement avec confirmation explicite (`confirmSilent: true`) et journalisation ; implications dans SECURITY.md. |
| 7 | Mise à jour durcie | paquet signé RSA-2048/SHA-256 `DVUP1` (version + version minimale + exécutable), refus des signatures invalides et des versions < minimum, remplacement par processus aide + rollback si le nouveau service ne démarre pas. |
| 8 | Console : RBAC, 2FA, audit immuable | mot de passe `scrypt`, TOTP HMAC-SHA1 sans dépendance, session cookie `HttpOnly; Secure; SameSite=Strict`, rôles admin / operator / reader, audit chaîné SHA-256 avec rotation sans suppression. |
| 9 | Déploiement | `deploy/install.ps1`, `deploy/uninstall.ps1`, `deploy/provision.ps1`, source MSI WiX `deploy/disviewer-agent.wxs`, guide GPO/Intune/SCCM `deploy/GPO-Intune-SCCM.md`. |
| 10 | Signature de code | `deploy/SIGNING.md` : certificat de signature, `signtool`, ressources produit (nom, éditeur, version, icône), chemin standard, SmartScreen et faux positifs. |

Rupture volontaire par rapport à la 1.x : le mot de passe partagé des clients
et le flux SSE sont supprimés. Voir [CHANGELOG.md](CHANGELOG.md).

## Architecture

```
[Console web HTTPS]  <--- session (mot de passe + TOTP) --->  [Serveur Node.js]
        |                                                          ^  ^
        | fichiers statiques, API console                          |  | mTLS (/api/checkin,
        v                                                          |  | /api/result, ...)
  public/ (HTML/CSS/JS)                            [Agent Windows service]
                                                   (sortant uniquement, certificat client)
```

- **Serveur** : `server.js`, modules natifs uniquement (`https`, `crypto`,
  `fs`, ...). HTTPS TLS 1.2+. État en mémoire (sessions, ordres, rapports) +
  fichiers de données dans `data/` (ignoré par git).
- **Agent** : `client/*.c`, compilé avec w64devkit (`gcc`). Le serveur peut le
  compiler lui-même (onglet Builder) ou l'API de mise à jour.
- **Console** : `public/index.html`, `public/app.js`, `public/style.css`,
  vanilla JS, servie par le serveur.

## Démarrer le serveur

Prérequis : Node.js récent (testé avec Node 24). Aucun `npm install`.

```bash
node server.js
```

- Écoute sur `https://0.0.0.0:443` par défaut (`PORT=8443` pour un autre port).
- Au premier démarrage, le serveur crée dans `data/` :
  - `ca-key.pem` / `ca-cert.pem` : autorité de certification des agents
    (RSA 2048, 10 ans) ;
  - `tls-key.pem` / `tls-cert.pem` : certificat TLS auto-signé **de labo**
    (empreinte épinglée dans l'agent compilé) ;
  - `update-key.pem` : clé de signature des mises à jour (RSA 2048) ;
  - `settings.json` : politique (`consentMode`, `minVersion`, `agentVersion`) ;
  - `users.json` : comptes de la console (mot de passe scrypt, secret TOTP
    chiffré AES-256-GCM avec une clé dérivée du mot de passe) ;
  - `audit.log` : journal chaîné.
- **Compte admin initial** : créé au premier démarrage.
  - mot de passe : variable `DISVIEWER_ADMIN_PASSWORD` si elle est définie,
    sinon un mot de passe aléatoire est **affiché une seule fois** au
    démarrage ;
  - secret TOTP : variable `DISVIEWER_TOTP_SECRET` (base32) si définie,
    sinon généré et **affiché une seule fois** avec l'URI `otpauth://`.
  Enrôlez immédiatement le secret TOTP dans une application
  d'authentification. Le mot de passe se change dans **Paramètres →
  Utilisateurs**.

Variables d'environnement utiles :

| Variable | Rôle |
| --- | --- |
| `PORT` | port HTTPS d'écoute (défaut `443`). |
| `DISVIEWER_TLS_CERT` / `DISVIEWER_TLS_KEY` | certificat TLS de production (chaîne PEM + clé PEM). Prioritaire sur le certificat auto-signé. L'agent épingle l'empreinte SHA-256 du certificat servi ; recompiler/déployer l'agent si le certificat change. |
| `DISVIEWER_ADMIN_PASSWORD` | mot de passe du compte `admin` créé au tout premier démarrage uniquement. |
| `DISVIEWER_TOTP_SECRET` | secret TOTP (base32) du compte `admin` créé au tout premier démarrage uniquement. |
| `CONSOLE_ALLOW` | (facultatif) liste d'IP autorisées pour la console, ex. `127.0.0.1,10.0.0.5`. Vide = toutes les IP (la session reste obligatoire). Les routes agents ne sont jamais concernées. |
| `DISVIEWER_GEO=1` | active la géolocalisation des IP publiques via `ip-api.com` (désactivée par défaut, aucune requête tierce sinon). |
| `DISVIEWER_CC` | chemin de `gcc.exe` pour le Builder et les mises à jour. |

**Production** : fournissez un certificat TLS d'AC reconnue
(`DISVIEWER_TLS_CERT` / `DISVIEWER_TLS_KEY`), restreignez les permissions de
`data/` au compte du serveur, sauvegardez `data/` (CA, clé de mise à jour,
utilisateurs, audit) et ne versionnez jamais `data/`.
Sous Windows, `start.bat` lance le serveur (port 443 par défaut, ou
`start.bat 8443`).

## Console : connexion, rôles, 2FA

- Page de connexion : identifiant (facultatif si le mot de passe est unique),
  mot de passe, code TOTP à 6 chiffres (fenêtre ±30 s).
- Session : cookie `dv_session` (`HttpOnly`, `Secure`, `SameSite=Strict`,
  12 h, stockée hachée en mémoire ; perdue au redémarrage du serveur).
- Anti-CSRF : `SameSite=Strict`, contrôle `Origin` = `https://` + `Host`,
  `Content-Type: application/json` obligatoire pour les POST (sauf envoi de
  fichier binaire), 5 échecs de connexion → blocage 60 s par IP.
- Verrouillage des rôles :

| Rôle | Droits |
| --- | --- |
| `admin` | tout, dont utilisateurs, révocation, politique, vérification d'audit. |
| `operator` | actions (commandes, fichiers, notes, Builder, jetons d'enrôlement), lecture ; pas de gestion des utilisateurs ni de la politique. |
| `reader` | lecture seule (clients, rapports, notes, journal, réglages). |

Les routes sont contrôlées **côté serveur** (un lecteur qui appelle
`POST /api/command` reçoit `403`) ; l'interface masque aussi les actions non
autorisées.

Créer un compte : **Paramètres → Utilisateurs et rôles**. À la création, le
secret TOTP est affiché **une seule fois**. Changer un mot de passe
re-chiffre le secret TOTP avec le nouveau mot de passe. Le dernier compte
admin ne peut pas être supprimé ou rétrogradé.

## Créer et enrôler un agent

1. **Builder** (console) : adresse + port du serveur, mutex, clic sur
   « Compiler le client ». Le serveur compile `client/*.c` avec `gcc`
   (w64devkit dans `compiler/bin/`, ou `DISVIEWER_CC`) et renvoie
   `disviewer-agent.exe`. Le binaire embarque : l'adresse par défaut,
   l'empreinte TLS du serveur (`TLS_PIN`), la clé publique de mise à jour
   (`UPDATE_N/E`), `APP_VERSION` et `MIN_VERSION`. **Aucun mot de passe
   partagé** n'est intégré.
2. **Enrôlement** : dans **Paramètres → Enrôlement des postes**, générer un
   jeton (usage unique, 1 h), puis sur le poste (administrateur) :
   ```powershell
   .\disviewer-agent.exe -enroll -server https://SERVEUR:443 -token JETON
   .\disviewer-agent.exe -install
   ```
   Ou `deploy\install.ps1 -Server https://SERVEUR:443 -Token JETON`, qui
   copie l'agent dans `C:\Program Files\DisViewer`, enrôle, installe et
   démarre le service.
3. **Alternative GPO/Intune/SCCM** : `deploy\provision.ps1` crée un fichier
   JSON de pré-provisionnement (certificat + clé du poste) ; l'agent l'importe
   avec `-import fichier.json -server https://SERVEUR:443`, installe la clé
   dans le magasin Windows et supprime le fichier. Voir
   `deploy/GPO-Intune-SCCM.md`.

Stockage protégé : la clé privée RSA du client est importée dans un
conteneur de clés machine Windows (`CryptoAPI`, `PROV_RSA_AES`,
`CRYPT_MACHINE_KEYSET`) ; seul le certificat public est écrit dans
`%ProgramData%\DisViewer\agent.crt`. Rien n'est stocké en clair.

DPAPI : le conteneur de clés machine est protégé par Windows (DPAPI machine
pour les clés utilisateur du compte service). Aucun fichier de clé privée en
clair n'est conservé.

Révocation : dans la fenêtre d'un poste (admin), **Révoquer le poste** ou
`POST /api/revoke { id }`. Le certificat est refusé immédiatement (`403`) à
la requête suivante ; l'événement est audité.

## Service Windows et modes de l'agent

- Installation : `disviewer-agent.exe -install` (droits administrateur) →
  service `DisViewerAgent`, nom affiché `DisViewer Agent`, compte
  `LocalSystem`, démarrage automatique, redémarrage automatique sur échec
  (`5 s`, `15 s`, `60 s`, remise à zéro après 24 h), description en français.
  L'agent est enregistré avec l'argument `-service` (utilisé par le
  gestionnaire de services).
- Plus de fenêtre principale, plus d'icône de notification, plus de watchdog
  séparé (le redémarrage est assuré par le gestionnaire de services).
- Modes en ligne de commande :

| Commande | Rôle |
| --- | --- |
| `-enroll -server URL -token JETON [-name NOM]` | enrôlement à usage unique. |
| `-import fichier.json -server URL [-name NOM]` | import d'un pré-provisionnement GPO/Intune. |
| `-install` | installe le service et le démarre. |
| `-uninstall` | arrête et supprime le service, le certificat, le conteneur de clé et les fichiers de données. |
| `-service` | mode service (appelé par le SCM). |
| `-console` | mode débogage au premier plan (même boucle, sans service). |
| `-version` | affiche la version. |
| `-banner`, `-message`, `-apply-update` | processus aides internes (ne pas lancer à la main). |

- Données locales : `%ProgramData%\DisViewer\` (`agent.ini`, `agent.crt`,
  `journal.log`, `health.txt`).
- **Mise à jour** : l'ordre `update` télécharge un paquet signé, vérifie
  signature + version minimale, écrit `disviewer-agent.exe.new`, puis lance
  le processus aide `-apply-update` qui arrête le service, remplace
  l'exécutable, redémarre et vérifie `health.txt` (version + service
  `RUNNING`) ; en cas d'échec, il restaure l'ancienne version et redémarre.

## Transport : polling avec jitter

- L'agent **demande** ; le serveur ne pousse rien vers les postes. Aucune
  connexion entrante, aucun flux SSE côté agent.
- `POST /api/checkin` (mTLS) : fréquence de base **aléatoire entre 2 et
  5 minutes** (`120 + random_u32() % 181` secondes, générateur système
  `BCryptGenRandom`).
- Pendant une action interactive (partage d'écran, terminal) ou tant que des
  ordres sont en attente / viennent d'être exécutés : re-check-in toutes les
  **2 secondes** (pour récupérer « stop » et écouler la file), puis retour à
  l'intervalle aléatoire.
- Le serveur considère un poste en ligne si son dernier check-in a moins de
  7 minutes.
- Commandes groupées conservées : `POST /api/command { ids: [...], action }`
  dépose un ordre par poste (chacun avec son `cmdId`), exécuté au prochain
  check-in.

## Fonctions et consentement

Fonctions conservées : message, inventaire système/logiciel, processus,
services, démarrage, réseau, fichiers (liste, lecture, écriture,
suppression), terminal (64 Ko / 15 s), écran (1 image/s, sans contrôle),
connexion/reconnexion, notes internes, journal, mise à jour.

**Politique de consentement** (`Paramètres → Politique et sécurité`) :

- `visible` (défaut) : avant chaque action sensible (fichiers, terminal,
  écran, gestion du poste, mise à jour), l'agent affiche dans la session de
  l'utilisateur connecté un **bandeau** « DisViewer — administration à
  distance » avec un bouton **« Arrêter l'action »**. Le bouton arrête le
  partage d'écran et la commande en cours. Le bandeau est lancé par un
  processus aide dans la session active (`WTSQueryUserToken` +
  `CreateProcessAsUserW`) ; sans session utilisateur active, l'action est
  journalisée « bandeau impossible » et continue.
- `silent` : **uniquement si la politique le dit explicitement** (case de
  confirmation + `confirmSilent: true` côté API, événement d'audit). Aucun
  bandeau, aucun bouton d'arrêt local ; les actions restent journalisées sur
  le serveur et sur le poste. Voir SECURITY.md pour ce que cela implique.

Chaque action est journalisée :
- serveur : `data/audit.log` (acteur = opérateur, rôle, IP, action, poste,
  détail, résultat, `prev`/`hash`), ex. `lecteur (reader)` ne peut rien
  envoyer ; `Le journal d'un poste` (`GET /api/client/audit?id=`) est
  consultable dans la fenêtre du client (onglet Journal) ;
- poste : `%ProgramData%\DisViewer\journal.log` (ordres reçus, actions,
  résultats, refus, arrêts demandés).

## Mises à jour signées

1. La console envoie l'ordre `update` (ou le poste est mis à jour après
   changement de `agentVersion`).
2. L'agent appelle `GET /api/client/update` (mTLS). Le serveur compile
   l'agent avec `APP_VERSION = agentVersion` et
   `MIN_VERSION = minVersion` de la politique, puis signe le paquet avec
   `data/update-key.pem` (RSA-2048, PKCS#1 v1.5, SHA-256).
3. Format du paquet : `[signature 256 octets]["DVUP1"][longueur version u16
   LE][version][longueur minVersion u16 LE][minVersion][exécutable]`.
4. Contrôles côté agent : signature RSA valide avec `UPDATE_N/E` (refus si
   clé absente ou signature invalide), magie `DVUP1`, version ≥ version
   minimale de l'en-tête **et** ≥ version minimale reçue au check-in
   (`MIN_VERSION` compilée en repli). La version proposée par le serveur doit
   aussi être ≥ `minVersion` (sinon `409`).
5. Remplacement + rollback : voir plus haut. Un échec de démarrage du nouveau
   service restaure l'ancienne version.

## Référence API

Toutes les routes sont en HTTPS. `JSON` = `Content-Type: application/json`.

| Méthode | Route | Auth | Rôle | Description |
| --- | --- | --- | --- | --- |
| POST | `/api/login` | aucune | — | `{ password, totp, username? }` → cookie de session `{ ok, authenticated, role }`. |
| POST | `/api/logout` | session | tous | Déconnexion, efface le cookie. |
| GET | `/api/session` | cookie | — | `{ authenticated, role, username }`. |
| POST | `/api/enroll` | jeton | — | `{ token, hostname, os, arch }` → `{ id, cert, ca, serial, key }` (jeton à usage unique, 1 h). |
| POST | `/api/enroll-token` | session | operator+ | Crée un jeton d'enrôlement à usage unique (`{ expiresInSec? }`). |
| POST | `/api/enroll/preprovision` | session | admin | `{ hostname, os, arch, name? }` → même réponse que `/api/enroll` (GPO/Intune). |
| POST | `/api/checkin` | mTLS | agent | `{ id, name, version, ... }` → `{ command \| null, consentMode, minVersion }`. |
| POST | `/api/result` | mTLS | agent | `{ id, cmdId, kind, name?, output, encoding? }` → `{ ok }`. |
| GET | `/api/client/download?token=` | mTLS | agent | Télécharge un fichier déposé par la console. |
| GET | `/api/client/update` | mTLS | agent | Paquet de mise à jour signé. |
| GET | `/api/clients` | session | tous (lecture) | Liste des postes (statut en ligne, version, révocation, ...). |
| GET | `/api/events` | session | tous | Flux SSE **pour les navigateurs** (pas les agents). |
| POST | `/api/command` | session | operator+ | `{ ids: [...], action, ... }` → `{ ok, sent, offline }` (400 si aucun id, 403 pour un lecteur). |
| POST | `/api/client/fileput?id=&dir=&name=` | session | operator+ | Dépose un fichier (max 3 Mo, corps binaire brut) à écrire sur un poste. |
| GET | `/api/client/report?id=&kind=` | session | tous | Dernier rapport (`screen`, `file`, `shell`, `info`, ...). |
| GET/POST | `/api/client/note?id=` | session | tous / operator+ | Note interne (GET `?id=`, POST `{ id, text }`). |
| GET | `/api/client/audit?id=` | session | tous | 60 dernières entrées d'audit du poste (avec acteur). |
| GET | `/api/audit/verify` | session | admin | Vérifie la chaîne d'audit (`{ ok, valid, entries, lastHash }`). |
| GET/POST | `/api/settings` | session | tous / admin | Politique : `{ consentMode, minVersion, agentVersion }` ; `silent` exige `confirmSilent: true`. |
| GET | `/api/users` | session | admin | Liste des comptes. |
| POST | `/api/users` | session | admin | Crée / modifie un compte (`{ username, password, role }` ; secret TOTP renvoyé à la création). |
| POST | `/api/users/delete` | session | admin | `{ username }` (dernier admin protégé). |
| POST | `/api/revoke` | session | admin | `{ id }` → révoque le certificat du poste. |
| POST | `/api/build` | session | operator+ | `{ host, port, mutex }` → exécutable agent compilé. |
| GET | `/api/mutex` | session | tous | Nom de mutex aléatoire. |
| GET | `/api/security` | session | tous | `{ ok, tls, fingerprint, agentVersion }`. |

Actions acceptées par `/api/command` : `message`, `collect` (`info`,
`procs`, `svc`, `startup`, `net`, `files`), `kill`, `svc` (`start`/`stop`),
`filedel`, `startupdel`, `fileget`, `fileput` (via l'API fichier), `shell`,
`screen` (`start`/`stop`), `update`, `reconnect`.

Les routes `/api/client/stream`, `/api/client/status`,
`/api/client/command` et le paramètre `&key=` de la 1.x sont **supprimés**
(401 sans session, 404 ou 405 avec session). `GET /api/events` est un flux SSE réservé aux **navigateurs**
(session requise), jamais utilisé par les agents.

## Déploiement, désinstallation, signature

Tout est dans `deploy/` :

- `install.ps1` : copie dans `C:\Program Files\DisViewer`, enrôlement (jeton
  ou fichier de pré-provisionnement), installation + démarrage du service.
- `uninstall.ps1` : arrêt/suppression du service, suppression du certificat
  (magasin `LocalMachine\MY`), du conteneur de clé machine, des fichiers
  `%ProgramData%\DisViewer` et du dossier d'installation.
- `provision.ps1` : pré-provisionnement d'un poste (GPO/Intune/SCCM).
- `disviewer-agent.wxs` : source MSI WiX v3 (optionnelle ; le service est
  installé avec `-service`).
- `GPO-Intune-SCCM.md` : procédures GPO, Intune et SCCM, pare-feu, contrôles.
- `SIGNING.md` : signature Authenticode de l'agent et de l'installeur,
  ressources produit (nom, éditeur, version, icône), chemin standard,
  SmartScreen, réputation, faux positifs, rotation du certificat.

## Sécurité, audit, rotation

Voir [SECURITY.md](SECURITY.md) : modèle de menace, ce qui est protégé, ce qui
ne l'est pas, implications du mode silencieux, rotation des clés, certificats
et secrets.

Points clés :

- audit chaîné SHA-256 (`prev`, `seq`, `hash`), rotation par fichiers
  (`audit.log.1`, `audit.log.2`, ...) **sans suppression** ; vérification via
  `GET /api/audit/verify` (bouton dans Paramètres) ;
- secrets : aucun mot de passe ni secret TOTP en clair dans `data/` ; clés
  privées PEM avec permissions `0600` (à restreindre par ACL Windows) ;
  clé privée client uniquement dans le conteneur machine Windows ;
- aucune donnée n'est envoyée à un tiers (géolocalisation désactivée par
  défaut) ;
- certificat TLS : auto-signé épinglé en labo, certificat d'AC en production
  (`DISVIEWER_TLS_CERT`/`KEY`).

## Tests et dépannage

```bash
node --check server.js && node --check public/app.js
# Compilation de l'agent (Linux avec llvm-mingw ou Windows avec w64devkit) :
x86_64-w64-mingw32-gcc -Os -s -mwindows -include build_config.h -Wall -Wextra ^
  -o disviewer-agent.exe client/main.c client/config.c client/system.c client/net.c ^
  client/cert.c client/actions.c client/ui.c ^
  -lwinhttp -lwtsapi32 -luserenv -lshell32 -ladvapi32 -lgdi32 -luser32 -liphlpapi -lbcrypt -lcrypt32
```

Le Builder du serveur génère `build_config.h` et utilise exactement ces
options (zéro avertissement avec `-Wall -Wextra`).

Vérifications rapides (serveur de test sur `PORT=3455`) :

```bash
# 1) Session sans cookie refusée
curl -sk -o /dev/null -w '%{http_code}\n' https://127.0.0.1:3455/api/clients   # 401
# 2) Connexion (mot de passe + TOTP)
CODE=$(node -e '/* TOTP base32 du compte */')
curl -sk -c jar -X POST -H 'Content-Type: application/json' \
  -d "{\"username\":\"admin\",\"password\":\"...\",\"totp\":\"$CODE\"}" \
  https://127.0.0.1:3455/api/login                                               # 200 + Set-Cookie
# 3) Poste sans certificat refusé
curl -sk -o /dev/null -w '%{http_code}\n' -X POST -H 'Content-Type: application/json' \
  -d '{"id":"x","name":"x","version":"2.0.0"}' https://127.0.0.1:3455/api/checkin  # 401
# 4) Jeton d'enrôlement, enrôlement, mTLS (curl --cert client.pem --key client.key)
#    puis révocation : /api/checkin -> 403 « Certificat révoqué. »
# 5) Lecteur : POST /api/command -> 403 ; GET /api/clients -> 200
# 6) Audit : GET /api/audit/verify -> {"ok":true,"valid":true,...}
```

Sur Windows :

```powershell
sc.exe query DisViewerAgent
Get-Content C:\ProgramData\DisViewer\journal.log -Tail 30
Get-Content C:\ProgramData\DisViewer\health.txt
```

Dépannage :

- **Le bandeau ne s'affiche pas** : aucune session utilisateur active
  (verrouillage, service sans utilisateur connecté) → journal local
  « Bandeau impossible ». La politique silencieuse n'affiche jamais de
  bandeau.
- **Enrôlement refusé** : jeton expiré (1 h), déjà utilisé, ou adresse/port
  inaccessible en sortie. Vérifier le pare-feu et l'empreinte TLS (recompiler
  l'agent si le certificat serveur a changé).
- **Check-in 401** : certificat absent/expiré ou poste non enrôlé ; relancer
  `-enroll` ou `-import`.
- **Check-in 403** : poste révoqué → ré-enrôler après révocation.
- **Port 443 déjà pris** : utiliser `PORT=8443` et compiler l'agent avec ce
  port.
- **Géolocalisation** : désactivée par défaut ; `DISVIEWER_GEO=1` pour
  l'activer.

## Arborescence

```
server.js                 Serveur HTTPS, auth console, mTLS, audit, API
public/                   Console web (index.html, app.js, style.css)
client/
  main.c                  Modes, service Windows, installation, update/rollback
  config.c                Arguments, agent.ini, journal local
  system.c                Infos Windows, JSON, base64, aléa
  cert.c                  Enrôlement, clé machine CryptoAPI, certificat store
  net.c                   WinHTTP mTLS, polling /api/checkin, résultats
  actions.c               Ordres (fichiers, shell, écran, services, mise à jour)
  ui.c                    Bandeau « Arrêter l'action », messages
deploy/                   Scripts PowerShell, source MSI WiX, guides GPO/signature
compiler/                 w64devkit (gcc) pour le Builder (non versionné)
data/                     Données locales du serveur (non versionné)
SECURITY.md               Modèle de menace, limites, rotation
CHANGELOG.md              Historique des versions
```

Le zip `disviewer.zip` (gitignoré) contient le nécessaire (serveur, interface,
client, déploiement, documentation, hors `data/`, `client/*.exe`, `compiler/*`).
