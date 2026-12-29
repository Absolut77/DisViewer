#Requires -Version 5.1
<#
  DisViewer - desinstallation propre de l'agent.
  Arrete et supprime le service, retire le certificat du magasin Windows,
  supprime le conteneur de cle machine et les fichiers de donnees
  (%ProgramData%\DisViewer), puis le dossier d'installation.
  A executer en administrateur.
#>
[CmdletBinding()]
param(
  [string]$InstallDir = (Join-Path $env:ProgramFiles 'DisViewer')
)
$ErrorActionPreference = 'Stop'

$identity = [Security.Principal.WindowsIdentity]::GetCurrent()
$principal = New-Object Security.Principal.WindowsPrincipal($identity)
if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
  throw 'Droits administrateur requis.'
}

$exe = Join-Path $InstallDir 'disviewer-agent.exe'
if (Test-Path -LiteralPath $exe) {
  & $exe -uninstall
  if ($LASTEXITCODE -ne 0) { Write-Host "L'agent a signale une erreur (code $LASTEXITCODE)." }
} else {
  sc.exe stop DisViewerAgent | Out-Null
  sc.exe delete DisViewerAgent | Out-Null
  Write-Host 'Service supprime. Executable introuvable : retirer manuellement le certificat et le conteneur de cle si besoin.'
}

$dirs = @($InstallDir, (Join-Path $env:ProgramData 'DisViewer'))
foreach ($dir in $dirs) {
  if (Test-Path -LiteralPath $dir) {
    Remove-Item -LiteralPath $dir -Recurse -Force -ErrorAction SilentlyContinue
  }
}
sc.exe query DisViewerAgent *> $null
if ($LASTEXITCODE -eq 1060) {
  Write-Host 'Verification OK : le service DisViewerAgent n existe plus.'
} else {
  Write-Host 'Verification : le service existe encore (redemarrer le poste puis relancer la desinstallation).'
}
Write-Host 'Desinstallation terminee.'
