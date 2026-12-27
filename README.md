# DisViewer

Serveur web qui affiche les clients connectés et leur statut.
Le client est un exécutable minuscule en C, sans dépendance externe.
Le serveur est en Node.js, sans aucune dépendance externe.

## Lancer le serveur

```bash
node server.js        # ou : npm start
```

Le serveur écoute sur le port 3000 (variable `PORT` pour changer).
Ouvre `http://localhost:3000` dans le navigateur pour voir l'interface.

## Compiler le client

Il faut un compilateur C.

Windows (MinGW-w64 : MSYS2, ou w64devkit), dans le dossier `client` :

```bash
gcc -Os -s -o disviewer-client.exe main.c -lwinhttp
```

Linux / macOS :

```bash
cc -Os -s -o disviewer-client main.c
```

Résultat : un seul fichier d'environ 15 Ko sur Windows, 18 Ko sur Linux.
L'exécutable Windows n'utilise que des fichiers déjà présents dans Windows 10/11
(`WINHTTP.dll`, `KERNEL32.dll`, le runtime C universel). Rien d'autre à
installer sur l'ordinateur cible.

Le client utilise WinHTTP sous Windows, et les sockets sous Linux/macOS.
Il fonctionne en HTTP simple : utilise une adresse `http://` (pas HTTPS).

## Lancer le client

```bash
./disviewer-client -server http://192.168.1.10:3000
```

- `-server` : adresse du serveur web (ou variable `DISVIEWER_SERVER`).
- `-name` : nom affiché dans l'interface (défaut : nom de l'ordinateur).

Le client se connecte, passe en statut « En attente » et reste connecté.
Si la connexion tombe, il réessaie toutes les 2 secondes.
`Ctrl+C` arrête le client.

## Comment ça marche

- Le client ouvre une requête HTTP permanente vers `/api/client/stream`.
- Le serveur envoie les événements au format SSE (texte simple).
- L'interface du navigateur écoute `/api/events` et se met à jour en direct.
- Si le flux d'un client se ferme, son statut passe à « Hors ligne ».
- `GET /api/clients` renvoie la liste au format JSON.
