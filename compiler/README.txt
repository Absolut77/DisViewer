Dossier du compilateur
======================

Le serveur compile client/main.c avec le gcc trouve dans ce dossier.

Windows (recommande)
  1. Telecharge w64devkit : https://github.com/skeeto/w64devkit/releases
  2. Decompresse l'archive ici. Le serveur cherche :
       compiler/w64devkit/bin/gcc.exe
       compiler/bin/gcc.exe
       compiler/gcc.exe

Linux (option, produit aussi des .exe Windows)
  Decompresse llvm-mingw ici : compiler/bin/x86_64-w64-mingw32-gcc

Autre emplacement
  Definis la variable d'environnement DISVIEWER_CC avec le chemin complet de gcc.

Ce dossier n'est pas envoye sur GitHub (voir .gitignore).
