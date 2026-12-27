Dossier du compilateur
======================

Le serveur tourne sous Windows et compile client/main.c avec le gcc
trouve dans ce dossier.

1. Telecharge w64devkit : https://github.com/skeeto/w64devkit/releases
2. Decompresse l'archive ici. Le serveur cherche :
     compiler/w64devkit/bin/gcc.exe
     compiler/bin/gcc.exe
     compiler/gcc.exe

Autre emplacement
  Definis la variable d'environnement DISVIEWER_CC avec le chemin complet
  de gcc.exe.

Ce dossier n'est pas envoye sur GitHub (voir .gitignore).
