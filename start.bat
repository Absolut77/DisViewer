@echo off
rem Lance le serveur DisViewer sous Windows.
rem
rem Usage :
rem   start.bat            (port 443, HTTPS, acces administrateur requis pour le port 443)
rem   start.bat 8443       (autre port)
rem
rem Variables facultatives :
rem   DISVIEWER_CC         chemin complet de gcc.exe pour le Builder
rem   DISVIEWER_TLS_CERT   chemin du certificat TLS de production (PEM)
rem   DISVIEWER_TLS_KEY    chemin de la cle TLS de production (PEM)
rem   CONSOLE_ALLOW        liste d'IP autorisees pour la console (facultatif)
rem
rem Au premier demarrage, un compte admin et un secret TOTP sont affiches
rem une seule fois dans cette fenetre. Notez-les puis enrolez le TOTP.
rem
rem Le serveur reste dans cette fenetre. Ctrl+C l'arrete.

cd /d "%~dp0"

if not "%~1"=="" set "PORT=%~1"

where node >nul 2>nul
if errorlevel 1 (
  echo Node.js introuvable. Installe Node.js ^(https://nodejs.org^), puis relance ce script.
  pause
  exit /b 1
)

node server.js
if errorlevel 1 pause
