# Déploiement : GPO, Intune, SCCM

Objectif : installer `disviewer-agent.exe` en service, enrôlé (certificat
client mTLS), sans copier-coller manuel dans `%TEMP%`.

## 1. Préparer les fichiers

Sur le serveur DisViewer (ou un poste d'administration) :

1. Compiler l'agent depuis l'onglet **Builder** de la console (ou
   `POST /api/build`). Récupérer `disviewer-agent.exe`.
2. Signer l'exécutable (voir `deploy/SIGNING.md`).
3. Rassembler dans un partage de déploiement en lecture seule :
   - `disviewer-agent.exe` (signé) ;
   - `deploy/install.ps1` ;
   - `deploy/uninstall.ps1` ;
   - les fichiers de pré-provisionnement `PC-XXXX.json` (si cette méthode est
     retenue, voir plus bas).

## 2. Enrôlement des postes : deux méthodes

### A. Jeton à usage unique (recommandé pour les petits parcs / scripts)

1. Dans la console → **Paramètres** → **Enrôlement des postes** → générer un
   jeton (usage unique, valable 1 heure).
2. Sur chaque poste (en administrateur) :
   ```powershell
   .\install.ps1 -Server https://admin.exemple.local:443 -Token JETON
   ```
   Le script copie l'agent dans `C:\Program Files\DisViewer`, appelle
   `disviewer-agent.exe -enroll ...` (HTTPS épinglé, jeton consommé), puis
   `disviewer-agent.exe -install` (service `DisViewerAgent`, compte
   `LocalSystem`, démarrage automatique, redémarrage sur échec).

Un jeton ne sert qu'une fois : pour N postes, générer N jetons (l'API
`POST /api/enroll-token` peut être appelée par script avec une session admin).

### B. Pré-provisionnement par fichier (adapté GPO/Intune/SCCM)

1. Avec un compte administrateur de la console :
   ```powershell
   .\deploy\provision.ps1 -Server https://admin.exemple.local:443 -Username admin `
       -Hostname PC-COMPTA-01 -OutFile .\PC-COMPTA-01.json
   ```
   Le script se connecte (mot de passe + TOTP), appelle
   `POST /api/enroll/preprovision` et écrit un fichier JSON contenant
   l'identifiant, le certificat et la clé privée du poste. La clé privée est
   ensuite stockée uniquement dans le conteneur de clés machine Windows
   (`CryptoAPI`, `PROV_RSA_AES`), le fichier JSON est supprimé par l'agent
   après import.
2. Traiter ces fichiers comme des secrets (partage chiffré, coffre) et les
   supprimer après déploiement.
3. Sur le poste :
   ```powershell
   .\install.ps1 -Server https://admin.exemple.local:443 -ProvisionFile .\PC-COMPTA-01.json
   ```

## 3. GPO (domaine Active Directory)

1. Placer `disviewer-agent.exe`, `install.ps1` et les fichiers JSON dans un
   partage `\\SYSVOL\...` ou `\\serveur\deploy$\DisViewer` lisible par
   `Ordinateurs du domaine` (lecture seule).
2. Créer un GPO sur l'OU des postes :
   - **Configuration ordinateur → Paramètres Windows → Scripts (démarrage)** :
     ajouter un script PowerShell :
     `powershell.exe -NoProfile -ExecutionPolicy Bypass -File "\\serveur\deploy$\DisViewer\install.ps1" -Server https://admin.exemple.local:443 -ProvisionFile "\\serveur\deploy$\DisViewer\PC-%COMPUTERNAME%.json"` ;
   - ou **Configuration ordinateur → Préférences → Tâches planifiées
     immédiates** (au démarrage, compte `SYSTEM`).
3. Le script est idempotent côté service (`-install` met à jour la
   configuration du service existant) ; `-enroll` échoue si le poste est déjà
   enrôlé (le certificat existant est conservé). Pour ré-enrôler, exécuter
   `uninstall.ps1` puis `install.ps1`.
4. Alternative : distribuer le certificat par GPO/Intune (magasin
   `LocalMachine\MY`) via une autorité interne, puis adapter `cert.c` pour
   charger le certificat par empreinte. La méthode prise en charge ici est le
   pré-provisionnement ci-dessus.

## 4. Microsoft Intune

- **Application Win32 (.intunewin)** : empaqueter `disviewer-agent.exe`,
  `install.ps1` et le fichier de pré-provisionnement du poste (ou prévoir un
  jeton par poste via un script de pré-installation).
  - Commande d'installation :
    `powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\install.ps1 -Server https://admin.exemple.local:443 -ProvisionFile .\PC-XXXX.json`
  - Commande de désinstallation :
    `powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\uninstall.ps1`
  - Détection : clé de registre `HKLM\SYSTEM\CurrentControlSet\Services\DisViewerAgent` présente, ou fichier `C:\Program Files\DisViewer\disviewer-agent.exe`.
- **Scripts de plateforme (Windows)** : pousser `install.ps1` + l'exécutable
  et un jeton en paramètre (à usage unique, valable 1 h : générer les jetons
  au moment du déploiement).
- **Certificats** : Intune peut aussi déployer le certificat client (PKCS#12)
  dans `LocalMachine\MY` ; dans ce cas, prévoir un identifiant de poste
  enregistré côté serveur (`POST /api/enroll/preprovision`) et un chargement
  par empreinte dans l'agent (non implémenté ici).

## 5. Microsoft Configuration Manager (SCCM)

1. Créer une **application** (type « Script d'installation manuel » ou MSI
   si vous compilez `deploy\disviewer-agent.wxs`).
2. Programme d'installation :
   `powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\install.ps1 -Server https://admin.exemple.local:443 -ProvisionFile .\PC-XXXX.json`
   avec `PC-XXXX.json` livré par un package de pré-provisionnement ou par
   variable de collection.
3. Programme de désinstallation : `uninstall.ps1`.
4. Méthode de détection : fichier
   `C:\Program Files\DisViewer\disviewer-agent.exe`, version `2.0.0.0`.
5. Déployer sur les collections de postes, en `SYSTEM` (l'installation du
   service et l'import de clé machine exigent les droits administrateur).

## 6. Pare-feu et réseau

- Aucun port entrant n'est ouvert sur les postes.
- Les postes doivent pouvoir joindre le serveur en sortie sur le port HTTPS
  configuré (443 par défaut).
- La console et les agents utilisent le même port HTTPS (API console et API
  agents). Si la console doit être isolée, placer un reverse proxy TLS mTLS
  devant `/api/checkin`, `/api/result`, `/api/client/download`,
  `/api/client/update`, `/api/enroll` et interdire ces routes depuis le
  réseau d'administration ; le serveur reste la source d'autorisation.

## 7. Vérifications après déploiement

```powershell
sc.exe query DisViewerAgent
Get-Content C:\ProgramData\DisViewer\journal.log -Tail 20
Get-Content C:\ProgramData\DisViewer\health.txt
```

Dans la console : le poste apparaît avec le statut « En attente » après son
premier check-in (immédiat au démarrage, puis toutes les 2 à 5 minutes).
