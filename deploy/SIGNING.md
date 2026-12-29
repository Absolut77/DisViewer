# Signature de code (agent et installeur)

## Pourquoi signer

- **SmartScreen** : un exécutable inconnu téléchargé depuis Internet déclenche
  l'avertissement « Windows a protégé votre ordinateur ». Une signature
  Authenticode avec un certificat EV ou acquis réduit ce blocage et construit
  la réputation de l'éditeur.
- **Réputation et faux positifs antivirus** : un binaire non signé qui se
  connecte en sortie, installe un service `LocalSystem` et possède des
  fonctions d'administration est un profil typique de logiciel malveillant.
  La signature, la description de version et la cohérence de l'éditeur
  limitent les détections heuristiques. Faire aussi vérifier le fichier par
  le portail Microsoft (Microsoft Defender / VirusTotal) avant déploiement.
- **Intégrité** : la signature prouve que l'exécutable vient de l'éditeur et
  n'a pas été modifié après publication (installeur, dépôt GPO/Intune/SCCM).
- **Confiance utilisateur** : l'UAC et les journaux Windows affichent
  l'éditeur et le nom du produit.

## Identité du produit (à reproduire dans les ressources Windows)

| Champ | Valeur |
| --- | --- |
| Nom du produit | DisViewer Agent |
| Éditeur | DisViewer (remplacer par la raison sociale de l'organisation) |
| Description | Agent d'administration DisViewer (connexions sortantes, certificat client) |
| Version | 2.0.0 (macro `APP_VERSION`) |
| Icône | icône produit DisViewer (`.ico` multi-tailles 16/32/48/256), à ajouter aux ressources |
| Service Windows | `DisViewerAgent` (nom affiché `DisViewer Agent`) |
| Chemin d'installation standard | `C:\Program Files\DisViewer\disviewer-agent.exe` |
| Données locales | `C:\ProgramData\DisViewer\` (journal, configuration, certificat public) |
| Clé privée | conteneur de clés machine Windows `DisViewerAgent-<id>` + magasin `LocalMachine\MY` |

## Certificat de signature de code

1. Obtenir un certificat de signature de code (OV ou EV) auprès d'une AC
   reconnue, ou utiliser un certificat interne si le parc fait confiance à
   l'AC interne (GPO « Trusted Publishers »).
2. Conserver la clé privée dans un HSM / jeton matériel / coffre-fort, jamais
   dans le dépôt ni dans le dossier du serveur DisViewer.
3. Horodater chaque signature (RFC 3161) pour que la signature reste valable
   après l'expiration du certificat.

## Commandes (Windows SDK)

```bat
rem 1) Ajouter les ressources produit (nom, editeur, icone) au binaire compile
rem    (exemple avec windres de w64devkit)
windres disviewer-agent.rc -O coff -o disviewer-agent.res
gcc -Os -s -mwindows -o disviewer-agent.exe -include build_config.h ^
    client\main.c client\config.c client\system.c client\net.c client\cert.c ^
    client\actions.c client\ui.c disviewer-agent.res ^
    -lwinhttp -lwtsapi32 -luserenv -lshell32 -ladvapi32 -lgdi32 -luser32 -liphlpapi -lbcrypt -lcrypt32

rem 2) Signer l'agent
signtool sign /fd SHA256 /tr http://timestamp.digicert.com /td SHA256 ^
    /f cert.pfx /p MOTDEPASSE disviewer-agent.exe

rem 3) Signer l'installeur MSI (ou le script + exe distribue par GPO/Intune/SCCM)
signtool sign /fd SHA256 /tr http://timestamp.digicert.com /td SHA256 ^
    /f cert.pfx /p MOTDEPASSE disviewer-agent.msi

rem 4) Verifier
signtool verify /pa /v disviewer-agent.exe
```

Exemple de fichier de ressources `disviewer-agent.rc` :

```rc
1 ICON "disviewer.ico"
1 VERSIONINFO
FILEVERSION 2,0,0,0
PRODUCTVERSION 2,0,0,0
FILEOS 0x40004L
FILETYPE 0x1L
BEGIN
  BLOCK "StringFileInfo"
  BEGIN
    BLOCK "040C04B0"
    BEGIN
      VALUE "CompanyName", "DisViewer"
      VALUE "FileDescription", "Agent d'administration DisViewer"
      VALUE "FileVersion", "2.0.0.0"
      VALUE "InternalName", "disviewer-agent"
      VALUE "OriginalFilename", "disviewer-agent.exe"
      VALUE "ProductName", "DisViewer Agent"
      VALUE "ProductVersion", "2.0.0.0"
    END
  END
  BLOCK "VarFileInfo"
  BEGIN
    VALUE "Translation", 0x40C, 1200
  END
END
```

## Point important : signature du canal de mise à jour

La signature Authenticode est indépendante de la signature des mises à jour :

- **Authenticode** protège l'installeur et le binaire distribué par GPO,
  Intune, SCCM ou clé USB.
- **Signature applicative (RSA-2048 / SHA-256)** : chaque paquet renvoyé par
  `GET /api/client/update` est signé par `data/update-key.pem` et vérifié
  par l'agent avec la clé publique `UPDATE_N/E` intégrée à la compilation.
  Un paquet non signé, mal signé ou dont la version est inférieure à la
  version minimale imposée est refusé (voir SECURITY.md).
- Les deux sont nécessaires : Authenticode pour l'installation, signature
  applicative pour les mises à jour à distance.

## Rotation du certificat de signature

- Renouveler le certificat avant expiration (garder l'horodatage).
- Mettre à jour les binaires suivants (agent + installeur), les publier dans
  le même canal que le parc (GPO/Intune/SCCM).
- La signature de code n'a pas d'impact sur la clé de mise à jour
  (`data/update-key.pem`) : voir SECURITY.md pour sa rotation.
