# DisViewer

Serveur web qui affiche les clients connectés et leur statut.
Le client est un exécutable autonome (Go, bibliothèque standard seule).
Le serveur est en Node.js, sans aucune dépendance externe.

## Lancer le serveur

```bash
node server.js        # ou : npm start
```

Le serveur écoute sur le port 3000 (variable `PORT` pour changer).
Ouvre `http://localhost:3000` dans le navigateur pour voir l'interface.

## Compiler le client

Il faut Go (1.21 ou plus récent).

```bash
cd client
CGO_ENABLED=0 go build -o disviewer-client .       # Linux / macOS
CGO_ENABLED=0 go build -o disviewer-client.exe .   # Windows
```

Depuis Linux ou macOS, pour produire un exécutable Windows :

```bash
CGO_ENABLED=0 GOOS=windows GOARCH=amd64 go build -o disviewer-client.exe .
```

`CGO_ENABLED=0` donne un exécutable entièrement statique : il n'a besoin
d'aucune bibliothèque ni d'aucun logiciel installé sur l'ordinateur cible.
Pour un Mac avec puce Apple : `GOOS=darwin GOARCH=arm64`.
Le résultat est un seul fichier exécutable (environ 10 Mo).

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
