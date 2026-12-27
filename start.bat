@echo off
rem Lance le serveur DisViewer sous Windows.
rem
rem Usage :
rem   start.bat            (port 3000)
rem   start.bat 8080       (autre port)
rem
rem Variable facultative :
rem   DISVIEWER_CC         chemin complet de gcc.exe pour le Builder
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
