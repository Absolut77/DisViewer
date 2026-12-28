# DisViewer

Serveur web qui affiche les clients connectés et leur statut.
Tout fonctionne sous Windows uniquement : le serveur et le client.
Le client est un exécutable minuscule en C, sans dépendance externe.
Le serveur est en Node.js, sans aucune dépendance externe.

## Lancer le serveur (Windows)

Il faut Node.js installé (https://nodejs.org).

Double-clique sur `start.bat` (ou `start.bat 8080` pour un autre port).
Sinon, dans une invite de commandes :

```bat
node server.js
```

Le serveur écoute en HTTPS sur le port 3000 (variable `PORT` pour changer).
Ouvre `https://localhost:3000` dans le navigateur : le certificat étant
auto-signé, le navigateur affiche un avertissement à accepter une fois.

Au premier démarrage, le serveur affiche dans la console un **mot de passe
de la console** (14 caractères aléatoires). Note-le : il est demandé à
l'ouverture de l'interface. Pour choisir toi-même le mot de passe, définis la
variable `DISVIEWER_PASSWORD` avant le premier démarrage (ou supprime
`data/auth.json` pour que le serveur en crée un nouveau).

## Sécurité : TLS et mots de passe

- **Chiffrement TLS** : tout le trafic passe en HTTPS. Le serveur crée au
  premier démarrage un certificat auto-signé RSA 2048
  (`data/tls-cert.pem` et `data/tls-key.pem`) et calcule son empreinte
  SHA-256, affichée dans la console.
- **Mot de passe de la console** : stocké sous forme de hash scrypt dans
  `data/auth.json` (jamais en clair). La session est un cookie `dv_session`
  (HttpOnly, SameSite=Strict, 12 heures). Après 8 mauvais essais en 5 minutes,
  l'adresse IP est bloquée quelques minutes. Un bouton « Se déconnecter »
  ferme la session.
- **Mot de passe de connexion des clients** : le serveur génère une valeur
  aléatoire (`clientKey` dans `data/auth.json`), modifiable dans le Builder
  (champ « Mot de passe de connexion des clients »). Les requêtes des clients
  (`/api/client/stream`,
  `status`, `download`, `update`, `report`) doivent la fournir (`&key=…`),
  sinon le serveur répond 401. Sans ce mot de passe, aucune autre application
  ne peut se faire passer pour un client.
- **Builder** : chaque client compilé depuis l'interface reçoit à la
  compilation l'empreinte SHA-256 du certificat (`TLS_PIN`) et le mot de
  passe de connexion (`CLIENT_PASSWORD`). Le client l'envoie tout seul à
  chaque requête. Il refuse tout certificat différent et n'accepte que
  `https://`. Le panneau Builder affiche l'empreinte épinglée et rappelle que
  le mot de passe est intégré.
- Garde `data/tls-key.pem`, `data/auth.json` et `data/update-key.pem`
  secrets. Si tu supprimes `data/auth.json`, le mot de passe de la console ET
  le mot de passe de connexion des clients sont régénérés. Si tu changes le
  Builder, les clients déjà installés sont refusés jusqu'à leur mise à jour
  ou recompilation avec le Builder.

## Dossiers

- `server.js`, `public/` : le serveur web et l'interface.
- `start.bat` : script Windows qui lance le serveur.
- `client/` : le code source du client C, en plusieurs fichiers :
  `client.h` (types et prototypes communs), `main.c` (point d'entrée),
  `config.c` (options, adresse, identité), `system.c` (infos Windows et
  utilitaires), `net.c` (WinHTTP, flux, statut, rapports), `actions.c`
  (ordres : listes, fichiers, terminal, écran, mise à jour),
  `ui.c` (fenêtre, icône, persistance, processus surveillant, accord).
- `compiler/` : le compilateur local qui sert à créer les clients
  (il faut y décompresser w64devkit, voir `compiler/README.txt`).
  Ce dossier n'est pas envoyé sur GitHub.
- `data/` (créé au premier démarrage, hors GitHub) : `notes.json` (notes
  internes), `audit.log` (journal des actions), `update-key.pem` (clé privée
  de signature des mises à jour),   `auth.json` (hash du mot de passe de la console et mot de passe de
  connexion des clients), `tls-cert.pem` et `tls-key.pem` (certificat et clé
  TLS).

## Créer un client depuis l'interface

1. Installe le compilateur une seule fois : télécharge w64devkit
   (https://github.com/skeeto/w64devkit/releases), décompresse-le dans le
   dossier `compiler/`. Le serveur cherche `compiler/w64devkit/bin/gcc.exe`
   (ou `compiler/bin/gcc.exe`). Autre emplacement possible : variable
   d'environnement `DISVIEWER_CC` avec le chemin complet de gcc.
2. Dans l'interface, onglet « Builder » : indique l'adresse du serveur
   (IP ou nom de machine) et le port. Le champ « Mutex » contient un nom
   généré (MD5 de la date et de l'heure exacte) ; le bouton « Générer » en
   crée un nouveau à chaque clic. Puis clique sur « Compiler le client ».
3. Le navigateur télécharge `disviewer-client.exe`. Ce client se connecte
   en HTTPS par défaut à l'adresse et au port indiqués. Les sources de
   `client/` ne sont pas modifiées : l'adresse, le mutex, l'empreinte TLS du
   serveur (`TLS_PIN`) et le mot de passe de connexion (`CLIENT_PASSWORD`,
   saisi dans le Builder) sont intégrés à la compilation.
   Le panneau Builder affiche l'empreinte SHA-256 épinglée et rappelle que le
   mot de passe est intégré automatiquement.
   Deux clients avec le même mutex ne peuvent pas tourner en même temps
   sur le même poste : le second lancement s'arrête tout de suite.

Si le compilateur est absent, le serveur affiche un message clair.

## Interface

L'interface reprend le style d'un panneau Windows classique : barre de
titre bleu clair, cadres gris, listes blanches quadrillées et icônes.

Une barre latérale à gauche, avec une icône par entrée, donne accès à trois onglets :

- **Dashboard** : vue d'ensemble (clients connectés, hors ligne, total,
  ping moyen) et liste des clients connectés en ce moment.
- **Clients** : tableau complet de tous les clients (statut, utilisateur,
  système, provenance, IP, ping, inactivité, fenêtre active, connexion).
  Chaque ligne a une case à cocher ; la case de l'en-tête coche ou décoche
  tous les clients connectés. La barre de sélection indique le nombre de
  clients cochés et propose « Envoyer un message » (un seul message pour
  tous les clients cochés) et « Tout décocher ».
  Un double-clic sur une ligne, ou un clic droit puis « Ouvrir le client »,
  ouvre une fenêtre flottante pour ce client, comme une fenêtre Windows. On
  peut en ouvrir plusieurs à la fois : chaque fenêtre se déplace par sa
  barre de titre (« Control : [poste / utilisateur], Socket : [id]. »),
  se redimensionne par son coin, se réduit avec « — », s'agrandit avec
  « □ » ou par un double-clic sur sa barre de titre. Chaque fenêtre a un
  menu à gauche, avec une icône par fonction (dossier pour Fichiers,
  globe pour Réseau, etc.), doublé des mêmes onglets en haut à droite.
  Une barre des tâches
  en bas de l'onglet Clients liste les fenêtres ouvertes : un clic amène la
  fenêtre au premier plan (ou la réduit), « × » la ferme, « Tout fermer »
  ferme toutes les fenêtres. Les fenêtres restent dans l'onglet Clients.
  Sous la barre de titre : « Reconnecter » (relance la connexion de
  l'agent) et « Mettre à jour » (mise à jour signée, voir plus bas).
  Chaque fenêtre a ses propres fonctions :
  - **Message** : un message à envoyer ; il s'affiche dans une boîte de
    dialogue Windows sur le poste.
  - **Système** : charge processeur et mémoire vive en direct (jauges et
    courbe des 60 derniers relevés, un point toutes les 2 s) et infos du
    poste (version de Windows, processeur, cœurs, mémoire, IP locale, MAC,
    démarré depuis, résolution, domaine, disques).
  - **Processus**, **Services**, **Démarrage**, **Réseau** : listes avec un
    bouton « Actualiser ». Réseau = connexions TCP et UDP (IPv4) avec le
    processus propriétaire (lecture seule). Processus : bouton « Terminer »
    pour arrêter un processus. Services : boutons « Démarrer » / « Arrêter ».
    Démarrage = clés Run du registre et dossiers Démarrage, avec un bouton
    « Supprimer » par entrée. Chaque modification demande l'accord de la
    personne au poste.
  - **Fichiers** : parcourir un dossier du poste, télécharger un fichier
    (bouton « Télécharger »), envoyer un fichier (max 3 Mo) dans le dossier
    affiché ou supprimer un fichier ou un dossier vide (bouton « Supprimer »).
    La liste d'un dossier, la lecture, l'écriture et la suppression
    demandent l'accord de la personne au poste.
  - **Écran** : image de l'écran du poste (800 px de large, une image par
    seconde, image seule sans contrôle souris ni clavier). La personne au
    poste doit accepter ; un bandeau et un bouton « Arrêter l'action »
    apparaissent sur son écran.
  - **Terminal** : exécuter une commande (`cmd.exe /c`) et voir la sortie
    (64 Ko et 15 s maximum). La personne au poste doit accepter ; la
    commande est visible et journalisée.
  - **Notes** : note interne sur le poste (enregistrée côté serveur).
  - **Journal** : dernières actions envoyées à ce client et réponses de la
    personne au poste.
  Pour plusieurs clients cochés, « Envoyer un message » ouvre une petite
  fenêtre séparée : message groupé et « Reconnecter » pour tous les clients
  cochés.
- **Builder** : création du client (adresse, port, mutex avec bouton
  « Générer », mot de passe de connexion des clients avec bouton « Générer »,
  rappel de la sécurité TLS/mot de passe, compilation, téléchargement de
  l'exécutable Windows). Le mot de passe saisi (4 à 64 caractères : lettres,
  chiffres, point, tiret, souligné) est enregistré sur le serveur au moment
  de la compilation, puis intégré au client compilé.

Au chargement, l'interface demande le mot de passe de la console (fenêtre
« DisViewer — Connexion »). Toutes les routes `/api/*` de la console
exigent une session, sauf `/api/login`, `/api/logout` et `/api/session`.

Pages et points d'entrée :

- `/` : interface.
- `POST /api/login` (`{"password": …}`), `POST /api/logout`,
  `GET /api/session` : connexion et session de la console.
- `GET /api/security` : état TLS et empreinte SHA-256 du certificat.
- `GET /api/settings` et `POST /api/settings` (`{"password": …}`) : lit et
  enregistre le mot de passe de connexion des clients (utilisé par le champ
  du Builder).
- `GET /api/events` : flux temps réel pour l'interface.
- `GET /api/client/stream` : flux permanent d'un client (`ver` : version de l'agent).
- `GET /api/client/status` : infos envoyées par le client toutes les 2 s.
- `GET /api/mutex` : génère un nom de mutex (MD5 de la date et de l'heure exacte).
- `POST /api/build` : compile le client
  (`{"host": ..., "port": ..., "mutex": ..., "password": ...}`). Le mot de
  passe est enregistré comme mot de passe de connexion des clients, puis
  intégré à l'exécutable compilé.
- `POST /api/client/command` : met un ordre en attente pour un ou plusieurs
  clients connectés ; réponse `{"ok": true, "sent": [...], "offline": [...]}`.
  Chaque client reçoit l'ordre dans la réponse de son prochain statut
  (toutes les 2 s). Actions :
  - `message` : `text`
  - `collect` : `kind` = `info`, `procs`, `svc`, `startup`, `net`, `files`
    (`path` pour `files`)
  - `reconnect`
  - `fileget` : `path` (lecture d'un fichier sur le poste, max 3 Mo)
  - `filedel` : `path` (supprime un fichier ou un dossier vide)
  - `kill` : `pid` (arrête un processus)
  - `svc` : `name` (nom du service), `op` = `start` ou `stop`
  - `startupdel` : `scope`, `name`, `path` (retire une entrée de démarrage)
  - `shell` : `text` (commande, 64 Ko et 15 s maximum)
  - `screen` : `state` = `start` ou `stop`
  - `update` (mise à jour signée)
- `POST /api/client/report?id=&kind=&name=&key=` : un client envoie un
  rapport (collecte, sortie de commande, fichier, image BMP, avis). Dernier
  rapport gardé par client et par type. Les routes clients exigent `&key=`
  (mot de passe de connexion des clients).
- `GET /api/client/report?id=&kind=` : récupère le dernier rapport.
- `POST /api/client/fileput?id=&dir=&name=` : envoie un fichier (corps brut,
  max 3 Mo) vers le poste ; le client le télécharge avec
  `GET /api/client/download?token=...` après accord de la personne au poste.
- `GET /api/client/note?id=` et `POST /api/client/note` : note interne.
- `GET /api/client/audit?id=` : journal des actions de ce client.
- `GET /api/client/update?id=&server=&mutex=` : compile un client pour le
  serveur et le mutex du poste, signe l'exécutable et renvoie
  `[signature RSA 256 octets][exécutable]`.
- `GET /api/clients` : liste des clients au format JSON (dont `cpuPercent`,
  `memUsedMb`, `memTotalMb`).

## Compiler le client (Windows uniquement)

Il faut le compilateur w64devkit (gcc pour Windows). Dans le dossier `client` :

```bat
gcc -Os -s -mwindows -o disviewer-client.exe main.c config.c system.c net.c actions.c ui.c -lwinhttp -lshell32 -ladvapi32 -lgdi32 -luser32 -liphlpapi -lbcrypt -lcrypt32
```

Résultat : un seul fichier d'environ 50 Ko.
L'exécutable n'utilise que des fichiers déjà présents dans Windows 10/11
(`WINHTTP.dll`, `USER32.dll`, `GDI32.dll`, `SHELL32.dll`, `ADVAPI32.dll`,
`IPHLPAPI.dll`, `BCRYPT.dll`, `CRYPT32.dll`, `KERNEL32.dll`, le runtime C
universel). Rien d'autre à installer sur l'ordinateur cible.

Les clients créés par le Builder reçoivent à la compilation l'adresse, le
mutex, l'empreinte TLS du serveur (`TLS_PIN`), le mot de passe de connexion
(`CLIENT_PASSWORD`) et la clé publique de vérification des mises à jour (les
clés privées restent sur le serveur et ne sont jamais envoyées).

Cette ligne de commande manuelle ne définit ni `TLS_PIN` ni
`CLIENT_PASSWORD` : le client ainsi compilé est refusé par le serveur
sécurisé (401). Pour un client utilisable, passe par le Builder, ou ajoute
les deux `-D` (`-DTLS_PIN=\"…\" -DCLIENT_PASSWORD=\"…\"`, valeurs lues
dans la console et dans le champ du Builder).

Le client vérifie le certificat du serveur : il accepte la poignée de main
(auto-signée) puis compare l'empreinte SHA-256 du certificat reçu avec
`TLS_PIN`. Un certificat différent est refusé (l'empreinte est vérifiée pour
chaque requête). Sans `TLS_PIN`, le client n'accepte que `http://`.

## Lancer le client (Windows)

Double-clique sur `disviewer-client.exe`, ou en ligne de commande :

```bat
disviewer-client.exe -server https://192.168.1.10:3000 -name "PC Bureau"
```

- `-server` : adresse du serveur web (ou variable `DISVIEWER_SERVER`).
- `-name` : nom affiché dans l'interface (défaut : nom de l'ordinateur).

Une petite fenêtre s'ouvre : « DisViewer — client », l'état de la connexion
(« Connecté — en attente d'ordres · 12 ms ») et deux boutons :

- **Quitter et fermer** : déconnecte le client et arrête tout. Si le mode
  persistance était actif, il est désactivé (plus de démarrage avec Windows,
  plus de redémarrage automatique).
- **Mode persistance** : active ou désactive ces trois comportements :
  - le client reste en arrière-plan, avec une icône près de l'heure
    (double-clic pour rouvrir la fenêtre, clic droit pour rouvrir ou quitter) ;
  - il démarre tout seul à l'ouverture de session Windows (valeur `DisViewer`
    dans `HKCU\Software\Microsoft\Windows\CurrentVersion\Run`) ;
  - il redémarre tout seul s'il est arrêté (un petit processus surveillant
    le relance s'il disparaît).

Une seule instance par poste : si un client avec le même mutex tourne déjà,
un second lancement s'arrête immédiatement (mutex Windows).

La croix de la fenêtre quitte le client, comme le bouton « Quitter et fermer ».

Au retour de veille de l'ordinateur, le client se reconnecte immédiatement,
sans attendre.

## Accord de la personne au poste et journal

Les actions sensibles demandent l'accord de la personne devant l'ordinateur :
liste, lecture, écriture ou suppression de fichiers, arrêt d'un processus,
démarrage ou arrêt d'un service, suppression d'une entrée de démarrage,
commandes à distance, partage d'écran et mise à jour. L'accord est demandé par une boîte de dialogue Windows au premier
plan, avec « Non » par défaut. Il est redemandé à chaque nouvelle session
(reconnexion ou redémarrage du client) et reste valable pour la session en
cours. Un refus est envoyé au journal et l'action n'est pas faite.

Pendant un partage d'écran ou une commande, la fenêtre du client s'affiche
avec la mention « Partage d'écran en cours » ou « Commande à distance en
cours » et un bouton **Arrêter l'action** : il arrête l'action en cours et
annule les accords de la session. « Quitter et fermer » arrête tout.

Chaque demande et chaque réponse sont inscrites :
- dans le journal local du poste : `%LOCALAPPDATA%\DisViewer\journal.log` ;
- dans le journal du serveur : `data/audit.log`, visible dans l'onglet
  **Journal** de la fenêtre client.

## Mise à jour signée

Le serveur génère au premier démarrage une clé RSA 2048
(`data/update-key.pem`). À la demande, il compile un client pour l'adresse du
serveur et le mutex du poste, signe l'exécutable (RSA PKCS#1 v1.5, SHA-256)
et renvoie la signature suivie de l'exécutable. Le client vérifie la
signature avec la clé publique intégrée à la compilation ; si elle est
invalide, la mise à jour est refusée. Si elle est valide et acceptée par la
personne au poste, l'ancien exécutable est renommé `.old`, le nouveau prend
sa place et le client redémarre avec les mêmes arguments.

Garde `data/update-key.pem` : sans cette clé, les clients déjà déployés ne
peuvent plus recevoir de mise à jour. Une mise à jour n'est possible que si
le Builder (gcc) est disponible sur le serveur.

## Infos affichées dans l'interface

- **Client** : nom de l'ordinateur (ou `-name`) et identifiant.
- **Statut** : En attente / Hors ligne.
- **Utilisateur** : compte Windows de la personne.
- **Système** : Windows 11, Windows 10, Windows 8.1, Windows 8, Windows 7,
  avec l'architecture (amd64, arm64…) et la version de l'agent (ex. « agent v1.0.0 »).
  Un ancien client qui n'envoie pas de version est marqué « agent inconnu ».
- **Provenance** : pays déduit de l'adresse IP, avec son drapeau.
  Les adresses locales (127.0.0.1, 192.168.x.x, 10.x.x.x…) sont marquées
  « Réseau local ». Pour les adresses publiques, le serveur interroge le
  service gratuit ip-api.com : il faut donc Internet sur la machine du serveur.
- **Adresse IP** : adresse du client vue par le serveur.
- **Ping** : temps d'aller-retour de la requête de statut, en millisecondes.
- **Inactivité** : temps depuis la dernière action souris ou clavier (Windows seulement).
- **Fenêtre active** : titre de la fenêtre au premier plan (Windows seulement).
  Affiche « Inconnu » si le programme est protégé (lancé en administrateur).
- **Connexion** : durée depuis la connexion, ou depuis la déconnexion.

## Comment ça marche

- Le client ouvre une requête HTTPS permanente vers `/api/client/stream`.
  La version de l'agent (`APP_VERSION` dans `client/client.h`) est envoyée
  dans l'adresse de ce flux, à chaque connexion.
- Chaque requête du client porte le mot de passe de connexion (`key`).
- Toutes les 2 secondes, il envoie `/api/client/status` avec le nom
  d'utilisateur, le temps d'inactivité, la fenêtre active, le ping mesuré et
  la charge processeur / mémoire (`cpu`, `mem`, `memtot` en Mo).
- Les ordres autres que le message (listes, fichiers, terminal, écran,
  mise à jour) sont exécutés par `client/actions.c`. Les résultats sont
  renvoyés par `POST /api/client/report`.
- Le serveur envoie les événements au format SSE (texte simple).
- L'interface du navigateur écoute `/api/events` et se met à jour en direct.
- Si le flux d'un client se ferme, son statut passe à « Hors ligne ».
- Les ordres sont mis en attente par le serveur, puis remis au client dans
  la réponse de `/api/client/status` (toutes les 2 s). Le client affiche le
  message dans une boîte de dialogue Windows et exécute les autres ordres.
- Les clients hors ligne depuis plus de 7 jours sont retirés de la liste.
- Les rapports d'un client sont effacés quand il se déconnecte.
- La mise hors tension / redémarrage du poste (étape 7 du plan) n'est pas
  incluse dans cette version.
- Une seule compilation du Builder tourne à la fois (sinon : réponse 429).
- `GET /api/clients` renvoie la liste au format JSON.
