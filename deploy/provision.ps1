#Requires -Version 5.1
<#
  DisViewer - pre-provisionnement d'un poste (alternative GPO/Intune/SCCM).
  Se connecte a la console (mot de passe + TOTP) et cree un fichier JSON
  contenant l'identite et le certificat client du poste. Ce fichier est
  ensuite deploye avec l'agent, puis importe par deploy\install.ps1
  (-ProvisionFile) : l'agent installe la cle dans le magasin Windows et
  supprime le fichier.

  Exemple :
    .\provision.ps1 -Server https://admin.exemple.local:443 -Username admin `
                    -Hostname PC-COMPTA-01 -OutFile .\PC-COMPTA-01.json

  ATTENTION : le fichier contient une cle privee. A stocker et transporter
  de facon chiffree (partage restreint, coffre Intune/SCCM), et a supprimer
  apres import.
#>
[CmdletBinding()]
param(
  [Parameter(Mandatory = $true)][string]$Server,
  [Parameter(Mandatory = $true)][string]$Username,
  [Parameter(Mandatory = $true)][string]$Hostname,
  [string]$Os = 'Windows 11',
  [string]$Arch = 'amd64',
  [string]$OutFile = ".\$Hostname.json"
)
$ErrorActionPreference = 'Stop'

# Certificat serveur auto-signe (labo) : accepter le certificat epingle par l'agent.
# En production avec un certificat d'AC reconnue, retirer cette ligne.
[System.Net.ServicePointManager]::ServerCertificateValidationCallback = { $true }
[System.Net.ServicePointManager]::SecurityProtocol = [System.Net.SecurityProtocolType]::Tls12

$secure = Read-Host "Mot de passe du compte $Username" -AsSecureString
$bstr = [Runtime.InteropServices.Marshal]::SecureStringToBSTR($secure)
$password = [Runtime.InteropServices.Marshal]::PtrToStringAuto($bstr)
[Runtime.InteropServices.Marshal]::ZeroFreeBSTR($bstr)
$totp = Read-Host 'Code TOTP (6 chiffres)'

$session = New-Object Microsoft.PowerShell.Commands.WebRequestSession
$loginBody = @{ username = $Username; password = $password; totp = $totp } | ConvertTo-Json
$login = Invoke-RestMethod -Method Post -Uri "$Server/api/login" -ContentType 'application/json' `
  -Body $loginBody -WebSession $session
if (-not $login.ok) { throw 'Connexion refusee.' }

$body = @{ hostname = $Hostname; os = $Os; arch = $Arch } | ConvertTo-Json
$prov = Invoke-RestMethod -Method Post -Uri "$Server/api/enroll/preprovision" -ContentType 'application/json' `
  -Body $body -WebSession $session
if (-not $prov.ok) { throw 'Pre-provisionnement refuse.' }

$prov | ConvertTo-Json -Depth 5 | Set-Content -LiteralPath $OutFile -Encoding UTF8
Write-Host "Fichier cree : $OutFile (id $($prov.id)). A proteger : il contient la cle privee du poste."
