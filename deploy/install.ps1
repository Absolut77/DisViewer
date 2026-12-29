#Requires -Version 5.1
<#
  DisViewer - installation de l'agent (service Windows).
  A executer en administrateur sur le poste cible.

  Deux modes d'enrolement :
   1) Jeton a usage unique genere dans la console (valable 1 heure) :
        .\install.ps1 -Server https://admin.exemple.local:443 -Token JETON
   2) Fichier de pre-provisionnement (GPO/Intune/SCCM), cree par deploy\provision.ps1 :
        .\install.ps1 -Server https://admin.exemple.local:443 -ProvisionFile .\PC-01.json

  Le script copie disviewer-agent.exe dans C:\Program Files\DisViewer, enrole le
  poste (certificat client mTLS), puis installe le service DisViewerAgent
  (compte LocalSystem, demarrage automatique, redemarrage en cas d'echec).
#>
[CmdletBinding()]
param(
  [Parameter(Mandatory = $true)][string]$Server,
  [string]$Token,
  [string]$ProvisionFile,
  [string]$Name,
  [string]$Source = (Join-Path $PSScriptRoot 'disviewer-agent.exe'),
  [string]$InstallDir = (Join-Path $env:ProgramFiles 'DisViewer')
)
$ErrorActionPreference = 'Stop'

function Assert-Admin {
  $identity = [Security.Principal.WindowsIdentity]::GetCurrent()
  $principal = New-Object Security.Principal.WindowsPrincipal($identity)
  if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    throw 'Droits administrateur requis.'
  }
}

Assert-Admin
if (-not $Token -and -not $ProvisionFile) {
  throw 'Indique -Token JETON ou -ProvisionFile fichier.json.'
}
if (-not (Test-Path -LiteralPath $Source)) {
  throw "Executable introuvable : $Source"
}

New-Item -ItemType Directory -Force -Path $InstallDir | Out-Null
$exe = Join-Path $InstallDir 'disviewer-agent.exe'
Copy-Item -LiteralPath $Source -Destination $exe -Force

$extra = @()
if ($Name) { $extra += @('-name', $Name) }

if ($Token) {
  & $exe -enroll -server $Server -token $Token @extra
} else {
  # Copie locale : l'agent supprime le fichier apres import (cle privee effacee).
  $tmp = Join-Path $env:TEMP ("disviewer-prov-" + [guid]::NewGuid().ToString('N') + ".json")
  Copy-Item -LiteralPath $ProvisionFile -Destination $tmp -Force
  & $exe -import $tmp -server $Server @extra
  Remove-Item -LiteralPath $tmp -Force -ErrorAction SilentlyContinue
}
if ($LASTEXITCODE -ne 0) {
  throw "Enrolement impossible (code $LASTEXITCODE). Verifie le jeton, l'adresse et la connectivite sortante vers $Server."
}

& $exe -install
if ($LASTEXITCODE -ne 0) {
  throw "Installation du service impossible (code $LASTEXITCODE)."
}

Start-Sleep -Seconds 2
sc.exe query DisViewerAgent | Out-Host
Write-Host 'Installation terminee : service DisViewerAgent (LocalSystem, demarrage automatique, redemarrage sur echec).'
