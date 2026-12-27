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

Le serveur écoute sur le port 3000 (variable `PORT` pour changer).
Ouvre `http://localhost:3000` dans le navigateur pour voir l'interface.

## Dossiers

- `server.js`, `public/` : le serveur web et l'interface.
- `start.bat` : script Windows qui lance le serveur.
- `client/` : le code source du client C, en plusieurs fichiers :
  `client.h` (types et prototypes communs), `main.c` (point d'entrée),
  `config.c` (options, adresse, identité), `system.c` (infos Windows et
  utilitaires), `net.c` (WinHTTP, flux, statut), `ui.c` (fenêtre, icône,
  persistance, processus surveillant).
- `compiler/` : le compilateur local qui sert à créer les clients
  (il faut y décompresser w64devkit, voir `compiler/README.txt`).
  Ce dossier n'est pas envoyé sur GitHub.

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
   par défaut à l'adresse et au port indiqués. Les sources de `client/`
   ne sont pas modifiées : l'adresse et le mutex sont intégrés à la
   compilation.
   Deux clients avec le même mutex ne peuvent pas tourner en même temps
   sur le même poste : le second lancement s'arrête tout de suite.

Si le compilateur est absent, le serveur affiche un message clair.

## Interface

Une barre à gauche donne accès à trois onglets :

- **Dashboard** : vue d'ensemble (clients connectés, hors ligne, total,
  ping moyen) et liste des clients connectés en ce moment.
- **Clients** : tableau complet de tous les clients (statut, utilisateur,
  système, provenance, IP, ping, inactivité, fenêtre active, connexion).
  Chaque ligne a une case à cocher ; la case de l'en-tête coche ou décoche
  tous les clients connectés. La barre de sélection indique le nombre de
  clients cochés et propose « Envoyer un message » (un seul message pour
  tous les clients cochés) et « Tout décocher ».
  Un double-clic sur une ligne, ou un clic droit puis « Ouvrir le client »,
  affiche la fenêtre d'interactions du client (à fermer avec la croix en
  haut à droite ou le bouton « Fermer » en bas). Section **Main** : un
  message à envoyer ; il s'affiche dans une boîte de dialogue Windows sur
  chaque poste client concerné.
- **Builder** : création du client (adresse, port, mutex avec bouton
  « Générer », compilation, téléchargement de l'exécutable Windows).

Pages et points d'entrée :

- `/` : interface.
- `GET /api/events` : flux temps réel pour l'interface.
- `GET /api/client/stream` : flux permanent d'un client (`ver` : version de l'agent).
- `GET /api/client/status` : infos envoyées par le client toutes les 2 s.
- `GET /api/mutex` : génère un nom de mutex (MD5 de la date et de l'heure exacte).
- `POST /api/build` : compile le client (`{"host": ..., "port": ..., "mutex": ...}`).
- `POST /api/client/command` : met un ordre en attente pour un ou plusieurs
  clients connectés (`{"ids": [...], "action": "message", "text": ...}`, ou
  `id` seul) ; réponse `{"ok": true, "sent": [...], "offline": [...]}`. Chaque
  client reçoit l'ordre dans la réponse de son prochain statut (toutes les 2 s).
- `GET /api/clients` : liste des clients au format JSON.

## Compiler le client (Windows uniquement)

Il faut le compilateur w64devkit (gcc pour Windows). Dans le dossier `client` :

```bat
gcc -Os -s -mwindows -o disviewer-client.exe main.c config.c system.c net.c ui.c -lwinhttp -lshell32 -ladvapi32 -lgdi32 -luser32
```

Résultat : un seul fichier d'environ 26 Ko.
L'exécutable n'utilise que des fichiers déjà présents dans Windows 10/11
(`WINHTTP.dll`, `USER32.dll`, `GDI32.dll`, `SHELL32.dll`, `ADVAPI32.dll`,
`KERNEL32.dll`, le runtime C universel). Rien d'autre à installer sur
l'ordinateur cible.

Le client fonctionne en HTTP simple : utilise une adresse `http://` (pas HTTPS).

## Lancer le client (Windows)

Double-clique sur `disviewer-client.exe`, ou en ligne de commande :

```bat
disviewer-client.exe -server http://192.168.1.10:3000 -name "PC Bureau"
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

- Le client ouvre une requête HTTP permanente vers `/api/client/stream`.
  La version de l'agent (`APP_VERSION` dans `client/client.h`) est envoyée
  dans l'adresse de ce flux, à chaque connexion.
- Toutes les 2 secondes, il envoie `/api/client/status` avec le nom
  d'utilisateur, le temps d'inactivité, la fenêtre active et le ping mesuré.
- Le serveur envoie les événements au format SSE (texte simple).
- L'interface du navigateur écoute `/api/events` et se met à jour en direct.
- Si le flux d'un client se ferme, son statut passe à « Hors ligne ».
- Les ordres (message) sont mis en attente par le serveur, puis remis au
  client dans la réponse de `/api/client/status` (toutes les 2 s). Le client
  affiche le message dans une boîte de dialogue Windows.
- Les clients hors ligne depuis plus de 7 jours sont retirés de la liste.
- Une seule compilation du Builder tourne à la fois (sinon : réponse 429).
- `GET /api/clients` renvoie la liste au format JSON.
