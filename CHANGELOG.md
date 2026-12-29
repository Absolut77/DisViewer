# CHANGELOG

Toutes les dates sont en UTC. Format inspiré de Keep a Changelog.

## 2.0.0 — 2026-12-28

Version durcie : l'agent devient un service Windows, l'authentification des
postes passe en mTLS avec enrôlement et révocation, la console exige mot de
passe + 2FA + rôles, le transport agent passe en polling, l'audit devient
chaîné et nominatif, les mises à jour sont signées avec version minimale et
rollback. **Changement incompatible** : le mot de passe partagé des clients
(`CLIENT_PASSWORD`, `X-Client-Key`, `&key=`) et les routes
`/api/client/stream`, `/api/client/status`, `/api/client/command` sont
supprimés.

### 1. Agent en service Windows

- `client/main.c` : `ServiceMain` / `ServiceCtrlHandlerExW` (contrôle STOP et
  SHUTDOWN), service `DisViewerAgent`, compte `LocalSystem`, démarrage
  automatique (`SERVICE_AUTO_START`).
- `-install` configure le service et les actions de reprise
  (`SC_ACTION_RESTART` à 5 s, 15 s, 60 s, reset 24 h).
- Suppression de la fenêtre principale, de l'icône de notification et du
  watchdog ; mode `-console` conservé pour le débogage.
- `-uninstall` arrête et supprime le service, le certificat, le conteneur de
  clé machine et les fichiers `%ProgramData%\DisViewer`.
- `client/ui.c` réduit au bandeau « Arrêter l'action » et aux messages,
  affichés dans la session utilisateur active par un processus aide.

### 2. Aucun port entrant + mTLS

- Suppression de la clé partagée `X-Client-Key` et du mot de passe client.
- CA locale (`data/ca-key.pem`, `data/ca-cert.pem`), certificat client par
  poste (RSA 2048, `clientAuth`, 1 an, série aléatoire).
- Vérification mTLS du certificat (signature CA, validité, empreinte →
  registre, révocation) sur `/api/checkin`, `/api/result`,
  `/api/client/download`, `/api/client/update`.
- `POST /api/revoke { id }` (admin) : refus immédiat `403`, audit.
- Agent 100 % sortant, port HTTPS 443 par défaut, empreinte serveur épinglée
  (`TLS_PIN`) + support `DISVIEWER_TLS_CERT`/`DISVIEWER_TLS_KEY`.

### 3. Enrôlement

- `POST /api/enroll-token` (operator+) : jeton 192 bits, usage unique,
  valable 1 heure, en mémoire.
- `POST /api/enroll { token, hostname, os, arch }` → `{ id, cert, ca, serial,
  key }` ; jeton consommé au premier appel, réutilisation refusée (`401`).
- Stockage protégé : clé privée dans un conteneur de clés machine CryptoAPI
  (`PROV_RSA_AES`, `CRYPT_MACHINE_KEYSET`), certificat dans
  `LocalMachine\MY` et `%ProgramData%\DisViewer\agent.crt`.
- Alternative GPO/Intune/SCCM : `POST /api/enroll/preprovision` (admin) +
  `disviewer-agent.exe -import fichier.json -server URL` (le fichier est
  supprimé après import).

### 4. Transport : polling avec jitter

- Remplacement du flux SSE agent par `POST /api/checkin` (mTLS) et
  `POST /api/result` (mTLS).
- Intervalle aléatoire de 2 à 5 minutes (`120 + BCryptGenRandom() % 181` s) ;
  2 s pendant une action interactive ou des ordres en attente.
- Le serveur ne pousse rien vers les postes. Commandes groupées conservées
  (`POST /api/command { ids, action }`), un `cmdId` par poste.
- Statut « en ligne » = dernier check-in < 7 minutes.

### 5. Fonctions minimales + audit

- Fonctions conservées : shell, fichiers (lire/écrire/supprimer), écran,
  processus, services, démarrage, redémarrage, inventaire matériel/logiciel,
  réseau, notes, journal, mise à jour.
- Audit serveur : acteur (opérateur), rôle, IP, action, poste, détail,
  résultat ; le résultat renvoyé par le poste est rattaché à l'opérateur via
  `cmdId`.
- Journal local : `%ProgramData%\DisViewer\journal.log` (service et mode
  console).

### 6. Consentement par politique

- Politique serveur `consentMode` : `visible` (défaut) ou `silent`
  (`POST /api/settings` exige `confirmSilent: true`, audité).
- Mode visible : bandeau « DisViewer — administration à distance » + bouton
  « Arrêter l'action » dans la session de l'utilisateur connecté ; le bouton
  arrête le partage d'écran et la commande en cours.
- Mode silencieux : aucun bandeau ni arrêt local ; actions journalisées.
  Implications documentées dans `SECURITY.md`.
- Remplacement des anciennes boîtes de dialogue d'accord par session
  (`ui_ask_consent`, `consent_for`).

### 7. Mise à jour durcie

- Paquet signé RSA-2048/SHA-256 : `[signature][DVUP1][version][minVersion]
  [exécutable]`.
- Refus si signature invalide, clé publique absente, format inconnu, version
  inférieure à la version minimale signée ou à la politique reçue au
  check-in ; le serveur refuse aussi une version proposée < `minVersion`
  (`409`).
- Processus aide `-apply-update` : arrêt du service, remplacement,
  redémarrage, contrôle `health.txt` (`version=…`, service `RUNNING`) ; en
  cas d'échec, rollback vers `.old` et redémarrage de l'ancienne version.

### 8. Serveur : RBAC, 2FA, audit immuable

- Console : mot de passe `scrypt` (+ sel), TOTP HMAC-SHA1/base32 sans
  dépendance, secret TOTP chiffré AES-256-GCM (clé dérivée du mot de passe).
- `POST /api/login` → cookie `dv_session` (`HttpOnly`, `Secure`,
  `SameSite=Strict`, 12 h) ; `POST /api/logout` ; `GET /api/session`.
- Rôles `admin`, `operator`, `reader` contrôlés côté serveur ; gestion des
  comptes `GET/POST /api/users`, `POST /api/users/delete`.
- Anti-CSRF : `Origin`/`Host` + JSON obligatoire ; 5 échecs → blocage 60 s ;
  `CONSOLE_ALLOW` facultatif.
- Audit chaîné : `prev`/`seq`/`hash` SHA-256, rotation sans suppression
  (`audit.log.<n>`), `GET /api/audit/verify`.
- Données : `data/users.json`, `data/agents.json`, `data/settings.json`,
  `data/ca-*.pem`, permissions `0600` ; plus de `data/auth.json` avec mot de
  passe client.
- Console : page de connexion, déconnexion, masquage des actions selon le
  rôle, révocation d'un poste depuis la fenêtre client, gestion de la
  politique, des jetons d'enrôlement, des utilisateurs et vérification de
  l'audit.

### 9. Déploiement

- `deploy/install.ps1`, `deploy/uninstall.ps1`, `deploy/provision.ps1`.
- Source MSI WiX v3 `deploy/disviewer-agent.wxs` (service `-service`).
- Guide `deploy/GPO-Intune-SCCM.md` (GPO, Intune, SCCM, pare-feu,
  vérifications).

### 10. Signature de code

- `deploy/SIGNING.md` : certificat Authenticode, commandes `signtool`,
  ressources produit (`disviewer-agent.rc` : nom, éditeur, description,
  version, icône), chemin standard, Smartphone/SmartScreen, réputation et
  faux positifs, rotation, distinction avec la signature applicative des
  mises à jour.

### Documentation

- `README.md` réécrit pour la 2.0 (architecture, API, déploiement, tests).
- `SECURITY.md` : modèle de menace, protections, limites, implications du
  mode silencieux, rotation des clés/certificats/secrets.
- `package.json` : version 2.0.0.

### Tests effectués

- `node --check server.js` et `node --check public/app.js` : OK.
- Agent compilé avec `x86_64-w64-mingw32-gcc -Os -s -mwindows -Wall -Wextra` :
  0 avertissement (72 192 octets) ; compilation via `POST /api/build` : PE
  Windows 71 680 octets.
- Connexion console : session sans cookie `401`, mauvais TOTP `401`, bon
  mot de passe + TOTP `200` + cookie `HttpOnly; Secure; SameSite=Strict`.
- Enrôlement : jeton réutilisé `401`, check-in sans certificat `401`,
  check-in avec certificat `200`, poste révoqué `403`.
- Rôles : lecteur `POST /api/command` → `403`, `GET /api/clients` → `200` ;
  opérateur commande `200`, `GET /api/users` → `403`, `POST /api/settings` →
  `403`.
- Anti-CSRF : `Origin` étranger → `403`, `Content-Type: text/plain` → `415`.
- Audit : `GET /api/audit/verify` → `{"ok":true,"valid":true}` ; entrées
  avec acteur `admin` / `operateur` et action ; audit par poste.
- Mise à jour : paquet `DVUP1` servi, signature RSA vérifiée, version et
  minimum conformes, exécutable PE (`MZ`).
- Non vérifié ici : exécution réelle du service et du bandeau Windows (pas de
  poste Windows disponible), clients navigateur réels.

## 1.x

Historique précédent : console web Windows classique, clients C avec mot de
passe partagé, flux SSE, consentement par boîte de dialogue, mises à jour
signées RSA, persistance HKCU + watchdog (commits antérieurs au 2.0.0).
