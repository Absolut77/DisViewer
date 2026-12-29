# SECURITY — DisViewer 2.0

## Positionnement

DisViewer est un outil d'administration à distance **assumé**, destiné au
propriétaire ou à l'opérateur d'un parc Windows. Il n'implémente aucune
fonction furtive (pas de stealth, pas de PEB unlink, pas de BITS, pas
d'injection, pas de proxy, pas de keylogger, pas de webcam/micro, pas de
récupération de mots de passe). Chaque action est journalisée côté serveur et
côté poste.

## Modèle de menace

### Actifs protégés

- accès à la console d'administration (mot de passe, 2FA, session, rôles) ;
- certificat client de chaque poste et clé privée associée ;
- clé de signature des mises à jour et clé de la CA des agents ;
- journal d'audit (traçabilité des opérateurs) ;
- transit des commandes et des résultats ;
- disponibilité du serveur et des postes (pas de déni de service trivial).

### Adversaires considérés

| Adversaire | Objectif | Défenses |
| --- | --- | --- |
| Poste ou programme non enrôlé sur le réseau | appeler l'API agent, usurper un poste | mTLS obligatoire sur `/api/checkin`, `/api/result`, `/api/client/download`, `/api/client/update` ; certificat signé par la CA locale et mappé à un poste du registre. |
| Poste volé / disque copié | extraire le certificat client ou la clé | clé privée dans un conteneur de clés machine Windows (`CryptoAPI`, `CRYPT_MACHINE_KEYSET`), certificat public seul dans `agent.crt` ; révocation possible (`POST /api/revoke`) → refus 403 immédiat. |
| Attaquant réseau (MITM, faux serveur) | intercepter, rejouer, pousser une fausse mise à jour | HTTPS TLS 1.2+ ; empreinte SHA-256 du certificat serveur épinglée dans l'agent ; paquet de mise à jour signé RSA-2048/SHA-256 et version minimale imposée. |
| Site web malveillant / CSRF | faire exécuter une action à la console ouverte | cookie `SameSite=Strict`, `HttpOnly`, `Secure` ; contrôle `Origin` = `https://` + `Host` ; `Content-Type: application/json` obligatoire ; aucune session sans cookie. |
| Compte console limité (lecteur, opérateur) | élever ses privilèges | contrôle de rôle côté serveur (403) ; un lecteur ne peut envoyer aucune commande ; un opérateur ne peut ni gérer les utilisateurs, ni changer la politique, ni révoquer. |
| Vol de `data/users.json` | retrouver les mots de passe / secrets TOTP | mots de passe hachés `scrypt` (N=16384, r=8, p=1, sel 16 octets, 64 octets) ; secret TOTP chiffré AES-256-GCM avec une clé dérivée du mot de passe (scrypt, sel dédié). Le fichier ne contient aucun secret en clair. |
| Force brute sur le login | deviner mot de passe / TOTP | 5 échecs → blocage 60 s par IP ; comparaison à temps constant ; TOTP 6 chiffres fenêtre ±1 (90 s) ; mot de passe ≥ 10 caractères imposé à la création. |
| Opérateur malveillant | agir sans trace | audit chaîné avec acteur, rôle, IP, poste, détail, résultat ; l'identité de l'opérateur est reportée sur le poste et dans le journal local. |

### Hors périmètre (non protégé)

- **Poste déjà compromis avec droits administrateur/SYSTEM** : peut lire
  `journal.log`, arrêter le service, supprimer `health.txt` ou bloquer le
  réseau. Aucun outil d'administration ne peut s'en protéger.
- **Serveur compromis** : la clé de la CA, la clé de mise à jour et les
  sessions sont sur le serveur ; un attaquant avec les droits du compte du
  serveur peut tout faire (émettre des certificats, signer des mises à jour,
  lire/modifier `data/`). Protéger la machine et les ACL de `data/`, sauvegarder
  la clé de mise à jour hors ligne.
- **Perte physique du serveur** : pas de HSM, pas de chiffrement au repos des
  clés privées (fichiers PEM `0600`, à protéger par ACL Windows/EFS/BitLocker).
- **Disponibilité** : pas de réplication, pas de bascule ; les sessions et
  les ordres en attente sont en mémoire et perdus au redémarrage.
- **Anonymat de l'opérateur** : l'audit est nominatif ; si `data/audit.log`
  est modifié par quelqu'un ayant accès au serveur, la chaîne de hachage le
  détecte mais ne l'empêche pas (pas de stockage WORM/append-only ni d'ancre
  externe). Exporter régulièrement le journal vers un SIEM ou un stockage
  immuable.

## Ce qui est protégé, concrètement

### Console

- Mot de passe : `crypto.scryptSync` (N=16384, r=8, p=1), sel aléatoire
  16 octets, comparaison `timingSafeEqual`.
- 2FA TOTP : HMAC-SHA1 + base32, 6 chiffres, période 30 s, fenêtre ±1,
  implémentation sans dépendance. Obligatoire à chaque connexion.
- Le secret TOTP n'est jamais stocké en clair : `AES-256-GCM` avec clé
  dérivée du mot de passe (`scrypt(pwd, sel_totp, 32)`). Conséquence : un
  administrateur qui réinitialise un mot de passe sans l'ancien régénère un
  secret TOTP (affiché une seule fois).
- Session : jeton aléatoire 32 octets, stocké haché (SHA-256) en mémoire,
  cookie `dv_session; Path=/; HttpOnly; Secure; SameSite=Strict; Max-Age=43200`.
  Expiration 12 h, suppression au logout, invalidation des sessions d'un
  compte supprimé.
- Rôles : `admin`, `operator`, `reader`. Le contrôle est fait côté serveur
  avant chaque route ; l'interface masque les actions interdites mais n'est
  pas la barrière de sécurité.
- Anti-CSRF : `Origin` (s'il est présent) doit valoir exactement
  `https://` + en-tête `Host` ; les POST de la console exigent
  `Content-Type: application/json` (sauf `fileput` qui accepte aussi
  `application/octet-stream`) ; cookie `SameSite=Strict`. `CONSOLE_ALLOW`
  (facultatif) ajoute une liste blanche d'IP pour la console.
- 5 échecs de connexion par IP → blocage 60 s.

### Agents (mTLS, enrôlement, révocation)

- Autorité de certification locale : RSA 2048, certificat CA
  `CN=DisViewer Agent CA` (10 ans, `basicConstraints CA:TRUE, pathlen:0`,
  `keyCertSign`, `cRLSign`) dans `data/ca-key.pem` / `data/ca-cert.pem`.
- Certificat client : RSA 2048 généré à l'enrôlement, `CN=DisViewer Agent
  <id>`, EKU `clientAuth`, usage `digitalSignature`, validité 1 an, numéro
  de série aléatoire 128 bits. Le serveur mappe l'empreinte SHA-256 du
  certificat à l'identifiant du poste dans `data/agents.json`.
- Vérification à chaque requête agent (`/api/checkin`, `/api/result`,
  `/api/client/download`, `/api/client/update`) : présence du certificat
  client, signature vérifiée avec la clé publique de la CA
  (`X509Certificate.verify` + `checkIssued`), dates de validité, présence
  dans le registre, absence de révocation. Sinon `401` ou `403` (révocation
  auditée).
- Révocation : liste persistée (`revoked`, `revokedAt`, `revokedBy` dans
  `data/agents.json`), vérifiée à chaque requête. Il n'y a pas de CRL X.509
  ni d'OCSP : la révocation est appliquée par le serveur, pas par le poste.
  Un poste révoqué continue de tenter ses check-ins (refusés).
- Enrôlement : jeton aléatoire 192 bits (base64url), à usage unique, valable
  1 heure, en mémoire (perdu au redémarrage : en régénérer un). Toute
  utilisation invalide est auditée. Le premier appel consomme le jeton. Le
  trafic d'enrôlement est protégé par TLS + épinglage du certificat serveur.
- Pré-provisionnement GPO/Intune : `POST /api/enroll/preprovision` (session
  admin) émet le certificat ; le fichier JSON contient la clé privée en clair
  **le temps du transport** — le protéger, l'importer via `-import` (l'agent
  le supprime) et ne jamais le laisser sur un partage lisible.
- Stockage côté poste : clé privée importée dans un conteneur de clés
  machine (`CryptAcquireContextW(..., MS_ENH_RSA_AES_PROV_W, PROV_RSA_AES,
  CRYPT_MACHINE_KEYSET)`), associée au certificat dans le magasin
  `LocalMachine\MY` ; `%ProgramData%\DisViewer\agent.crt` ne contient que le
  certificat public. Le conteneur est protégé par Windows (clés machine,
  ACL système). `-uninstall` supprime certificat, conteneur et fichiers.
- Plus aucun secret partagé entre postes : `CLIENT_PASSWORD` et
  `X-Client-Key` sont supprimés du serveur et de l'agent.

### Transport

- L'agent n'ouvre aucun port ; il se connecte en sortie vers le serveur
  (port 443 par défaut).
- TLS 1.2 minimum côté serveur ; certificat serveur épinglé par empreinte
  SHA-256 dans l'agent (`TLS_PIN`). En production, fournir un certificat
  d'AC (`DISVIEWER_TLS_CERT`/`DISVIEWER_TLS_KEY`) et recompiler l'agent pour
  la nouvelle empreinte.
- Polling `/api/checkin` : intervalle aléatoire de 2 à 5 minutes
  (`120 + BCryptGenRandom() % 181` secondes) ; 2 secondes pendant une action
  interactive ou des ordres en attente. Le serveur ne pousse rien vers les
  postes. Commandes groupées : un ordre par poste avec `cmdId` unique.
- Corps JSON limités (check-in 16 Ko, résultats 8 Mo, rapports par type),
  noms nettoyés, champs tronqués.

### Audit

- Chaque entrée : `seq`, `time`, `actor` (opérateur ou `agent`,
  `enrôlement`, `système`), `role`, `ip`, `action`, `id` (poste), `detail`,
  `result`, `prev` (hash de l'entrée précédente), `hash` =
  SHA-256(JSON canonique des champs précédents).
- Le chaînage couvre les rotations : les fichiers `audit.log.<n>` ne sont
  jamais supprimés automatiquement (au-delà de 200 fichiers, l'écriture
  continue dans `audit.log`). La vérification
  (`GET /api/audit/verify`, admin) contrôle `prev`, `seq` et `hash` de bout
  en bout.
- L'identité de l'opérateur est reportée sur chaque ordre, y compris les
  résultats renvoyés par le poste (via `cmdId` → métadonnées de l'ordre).
- Journal local du poste : `%ProgramData%\DisViewer\journal.log` (ordres
  reçus, actions, résultats, refus, arrêt demandé).
- **Limite** : un administrateur du serveur peut réécrire ou supprimer les
  fichiers ; la chaîne détecte une altération non recalculée, pas une
  réécriture complète. Exporter le journal (SIEM/WORM) pour une garantie
  d'immuabilité forte.

### Politique de consentement

- `visible` (défaut) : bandeau dans la session de l'utilisateur connecté
  (`WTSQueryUserToken` + `CreateProcessAsUserW`, processus aide `-banner`)
  avec le libellé de l'action et un bouton **« Arrêter l'action »** (ou la
  croix) qui arrête le partage d'écran et la commande en cours. Le bandeau
  reste affiché au moins 2,5 s pour les actions rapides. Sans session
  utilisateur active, le bandeau ne peut pas s'afficher : l'événement est
  journalisé et l'action continue.
- `silent` : uniquement sur politique explicite (`POST /api/settings` avec
  `confirmSilent: true`, case cochée dans l'interface) ; l'activation est
  auditée.

**Ce que « silencieux » implique** :

- aucun bandeau, aucun bouton « Arrêter l'action », aucune possibilité pour
  la personne au poste de refuser ou d'interrompre une action en cours ;
- les actions sensibles (fichiers, terminal, écran, gestion du poste, mise à
  jour) s'exécutent sans information locale visible ; leur effet peut rester
  visible (fenêtre de commande masquée, fichiers modifiés, écran partagé
  sans indicateur local) ;
- la traçabilité reste complète : audit serveur avec l'opérateur et journal
  local sur le poste ;
- le mode silencieux ne désactive pas les protections techniques (RBAC,
  mTLS, signature, audit) ;
- il doit être réservé à des postes et des cas où l'organisation y est
  autorisée (conformité, information des salariés, accord préalable). Le
  mode par défaut reste `visible`.

### Mises à jour

- Signature RSA-2048 PKCS#1 v1.5 SHA-256, clé privée
  `data/update-key.pem` (0600), clé publique compilée dans l'agent
  (`UPDATE_N/E`). Absence de clé publique ou signature invalide → refus.
- En-tête signé : magie `DVUP1`, version, version minimale, puis exécutable.
  L'agent refuse si `version < minVersion` (en-tête) ou `version < version
  minimale reçue au check-in` ; le serveur refuse aussi de produire une
  version inférieure à la politique (`409`).
- Rollback : processus aide `-apply-update` (arrêt du service, remplacement
  de l'exécutable, démarrage, attente de `health.txt` avec la nouvelle
  version et service `RUNNING` ; sinon arrêt, restauration de l'ancienne
  version et redémarrage). Le nouveau service est lancé par le SCM avec les
  mêmes privilèges.
- Le paquet est servi en mTLS (seul un poste enrôlé peut le demander).
- **Limite** : si le nouveau binaire démarre puis plante après avoir écrit
  `health.txt`, le rollback n'est pas déclenché ; le SCM redémarre alors le
  service (mécanisme de reprise). La clé de mise à jour sur le serveur doit
  être protégée comme une clé de signature de code.

### Fichiers de données

| Fichier | Contenu | Protection |
| --- | --- | --- |
| `data/ca-key.pem` | clé privée CA agents | PEM `0600` (restreindre l'ACL Windows au compte du service) |
| `data/ca-cert.pem` | certificat CA | public |
| `data/tls-key.pem` | clé TLS auto-signée (labo) | PEM `0600` ; préférer `DISVIEWER_TLS_KEY` en production |
| `data/tls-cert.pem` | certificat TLS auto-signé | public |
| `data/update-key.pem` | clé privée de signature des MAJ | PEM `0600` — à sauvegarder hors ligne |
| `data/users.json` | comptes : sel + hash scrypt, TOTP chiffré AES-256-GCM | `0600` ; aucun secret en clair |
| `data/agents.json` | registre des postes (id, empreinte, série, révocation, version) | `0600` ; données non secrètes |
| `data/settings.json` | politique (consentement, versions) | `0600` |
| `data/audit.log*` | journal chaîné | `0600` ; ne pas supprimer |
| `data/notes.json` | notes internes | `0600` |
| `%ProgramData%\DisViewer\agent.ini` | serveur, id, mutex, conteneur | non secret |
| `%ProgramData%\DisViewer\agent.crt` | certificat public du poste | non secret |
| `%ProgramData%\DisViewer\journal.log` | journal local | accessible admin/SYSTEM |
| conteneur de clés machine | clé privée du poste | protégé par Windows |

Aucun secret n'est écrit en clair dans `data/` (à l'exception des clés
privées PEM, aux permissions restreintes, comme prévu).

## Rotation des clés, certificats et secrets

| Élément | Durée / déclencheur | Procédure |
| --- | --- | --- |
| CA des agents (`ca-key.pem`, `ca-cert.pem`) | 10 ans, ou compromission | Sauvegarder les fichiers actuels puis les remplacer par une nouvelle CA (supprimer `ca-*.pem` et redémarrer). **Tous les postes doivent être ré-enrôlés** (leur ancien certificat n'est plus reconnu) : révoquer les anciennes entrées, générer de nouveaux jetons/fichiers de pré-provisionnement, réinstaller. Pendant la transition, les anciens postes sont refusés (401) mais continuent de tenter. |
| Certificat client d'un poste | 1 an | Avant expiration (ou en cas de doute) : révoquer le poste, exécuter `uninstall.ps1` puis ré-enrôler (`install.ps1` avec un nouveau jeton ou `-import`). Un poste expiré est refusé (`401 Certificat client expiré`). |
| Certificat TLS serveur | 10 ans (auto-signé) ou durée du certificat d'AC | Remplacer `DISVIEWER_TLS_CERT`/`KEY` (ou les fichiers `data/tls-*.pem`), redémarrer le serveur. L'empreinte change : **recompiler l'agent dans le Builder** et le déployer (ordre `update` depuis l'ancien serveur ou GPO/Intune). Sans mise à jour de l'agent, tous les check-ins échouent (épinglage). |
| Clé de signature des mises à jour (`update-key.pem`) | compromission ou politique interne | Générer une nouvelle paire, remplacer `data/update-key.pem`, redémarrer le serveur ; **recompiler un agent** (le Builder embarque la nouvelle `UPDATE_N/E`) et le déployer par GPO/Intune/SCCM (une mise à jour à distance signée par l'ancienne clé est encore acceptée par les anciens agents, mais l'inverse non). Conserver l'ancienne clé uniquement le temps de la transition. |
| Mots de passe console | politique de l'organisation | **Paramètres → Utilisateurs** (ou `POST /api/users`) : le secret TOTP est re-chiffré avec le nouveau mot de passe. En cas d'oubli complet, supprimer `data/users.json` (serveur arrêté) : un nouveau compte `admin` est créé au démarrage (mot de passe/secret affichés une seule fois). |
| Secrets TOTP | à la création du compte ou réinitialisation | Affichés une seule fois ; réinitialiser via `POST /api/users` sans `oldPassword` (régénère un secret affiché une seule fois) ou supprimer/recréer le compte. |
| Jeton d'enrôlement | 1 heure, usage unique, en mémoire | En générer un nouveau dans la console ; ils disparaissent au redémarrage du serveur. |
| Sessions console | 12 h | Se déconnecter (logout) ou redémarrer le serveur ; supprimer un compte invalide ses sessions. |
| Audit | rotation à 1 Mo | Les fichiers `audit.log.<n>` s'accumulent sans suppression ; archiver/exporter périodiquement, vérifier avec `GET /api/audit/verify`. |

## Bonnes pratiques de déploiement

- Certificat TLS d'AC en production ; restreindre l'accès réseau à la console
  (VPN, bastion, `CONSOLE_ALLOW`).
- ACL Windows sur `data/` : seuls le compte du service et les administrateurs
  de sauvegarde y accèdent.
- Sauvegarde chiffrée de `data/` (surtout `ca-key.pem`, `update-key.pem`,
  `users.json`, `audit.log`).
- Signer l'agent et l'installeur (Authenticode, `deploy/SIGNING.md`).
- Laisser la politique de consentement sur `visible` par défaut ; n'activer
  `silent` qu'après validation (information des utilisateurs, conformité).
- Consulter régulièrement l'audit et exporter les journaux vers un SIEM.
- Tester la restauration du serveur et la révocation d'un poste.
