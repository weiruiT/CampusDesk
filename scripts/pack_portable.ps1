#Requires -Version 5.1
<#
.SYNOPSIS
    Build a ready-to-copy portable campusdesk zip for other Windows PCs.

.DESCRIPTION
    Stages the C++ host binary, Python signaling server, web client, helper
    scripts, README and a one-command connect_to_hub.ps1 helper into a temp
    directory, then compresses it to host\build\CampusDesk-Portable.zip.

.EXAMPLE
    .\scripts\pack_portable.ps1
#>
[CmdletBinding()]
param()

Set-StrictMode -Version 2.0
$ErrorActionPreference = "Stop"

$Root = Split-Path -Parent $PSScriptRoot
$HostExe = Join-Path $Root "host\build\campusdesk_host.exe"
$ZipPath = Join-Path $Root "host\build\CampusDesk-Portable.zip"

if (-not (Test-Path -LiteralPath $HostExe)) {
    Write-Host ("[ERROR] C++ host binary not found: {0}" -f $HostExe) -ForegroundColor Red
    Write-Host "Build it first: .\host\build.cmd" -ForegroundColor Yellow
    exit 1
}

$RequiredFiles = @(
    "server\main.py",
    "server\gen_cert.py",
    "server\requirements.txt",
    "scripts\start_campusdesk.ps1",
    "scripts\stop_campusdesk.ps1",
    "scripts\setup_firewall.ps1",
    "README.md"
)
foreach ($rel in $RequiredFiles) {
    $full = Join-Path $Root $rel
    if (-not (Test-Path -LiteralPath $full)) {
        Write-Host ("[ERROR] Required file not found: {0}" -f $full) -ForegroundColor Red
        exit 1
    }
}

$WebDir = Join-Path $Root "web"
if (-not (Test-Path -LiteralPath $WebDir)) {
    Write-Host ("[ERROR] Web directory not found: {0}" -f $WebDir) -ForegroundColor Red
    exit 1
}

$ConnectHelper = @'
#Requires -Version 5.1
<#
.SYNOPSIS
    Connect this Windows PC to an existing CampusDesk hub (no Python needed).

.EXAMPLE
    .\connect_to_hub.ps1 -ServerIp 192.168.1.20 -Token mysecret -Name "Lab PC"
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)][string]$ServerIp,
    [Parameter(Mandatory = $true)][string]$Token,
    [string]$Name = "",
    [int]$Port = 8080,
    [switch]$Https
)

$ErrorActionPreference = "Stop"
$HostExe = Join-Path $PSScriptRoot "host\build\campusdesk_host.exe"
if (-not (Test-Path -LiteralPath $HostExe)) {
    Write-Host ("[CampusDesk] Host binary not found: {0}" -f $HostExe) -ForegroundColor Red
    exit 1
}

$hostPart = $ServerIp.Trim()
if ($hostPart -match ":" -and $hostPart -notmatch "^\[.*\]$") {
    $hostPart = "[" + $hostPart + "]"
}
$scheme = "ws"
if ($Https) { $scheme = "wss" }
$wsUrl = "{0}://{1}:{2}/ws" -f $scheme, $hostPart, $Port

$hostArgs = @(
    "--server", $wsUrl,
    "--token", $Token
)
if (-not [string]::IsNullOrWhiteSpace($Name)) {
    $hostArgs += @("--name", $Name)
}
if ($Https) {
    $hostArgs += @("--insecure-tls")
}

Write-Host ("[CampusDesk] Connecting to {0} ..." -f $wsUrl) -ForegroundColor Cyan
& $HostExe @hostArgs
exit $LASTEXITCODE
'@

$TempBase = [System.IO.Path]::GetTempPath()
$StageRoot = Join-Path $TempBase ("campusdesk_pack_" + [Guid]::NewGuid().ToString("N"))
$StageDir = Join-Path $StageRoot "CampusDesk-Portable"

try {
    $dirs = @(
        $StageDir,
        (Join-Path $StageDir "host\build"),
        (Join-Path $StageDir "server"),
        (Join-Path $StageDir "web"),
        (Join-Path $StageDir "scripts")
    )
    foreach ($d in $dirs) {
        New-Item -ItemType Directory -Path $d -Force | Out-Null
    }

    Copy-Item -LiteralPath $HostExe -Destination (Join-Path $StageDir "host\build\campusdesk_host.exe") -Force

    foreach ($f in @("main.py", "gen_cert.py", "requirements.txt")) {
        Copy-Item -LiteralPath (Join-Path $Root ("server\" + $f)) -Destination (Join-Path $StageDir ("server\" + $f)) -Force
    }

    Copy-Item -Path (Join-Path $WebDir "*") -Destination (Join-Path $StageDir "web") -Recurse -Force

    foreach ($f in @("start_campusdesk.ps1", "stop_campusdesk.ps1", "setup_firewall.ps1")) {
        Copy-Item -LiteralPath (Join-Path $Root ("scripts\" + $f)) -Destination (Join-Path $StageDir ("scripts\" + $f)) -Force
    }

    Copy-Item -LiteralPath (Join-Path $Root "README.md") -Destination (Join-Path $StageDir "README.md") -Force

    $utf8NoBom = New-Object System.Text.UTF8Encoding($false)
    [System.IO.File]::WriteAllText((Join-Path $StageDir "connect_to_hub.ps1"), $ConnectHelper, $utf8NoBom)

    if (Test-Path -LiteralPath $ZipPath) {
        Remove-Item -LiteralPath $ZipPath -Force
    }
    Compress-Archive -Path $StageDir -DestinationPath $ZipPath -Force
} finally {
    if (Test-Path -LiteralPath $StageRoot) {
        Remove-Item -LiteralPath $StageRoot -Recurse -Force -ErrorAction SilentlyContinue
    }
}

if (-not (Test-Path -LiteralPath $ZipPath)) {
    Write-Host ("[ERROR] Failed to create portable zip: {0}" -f $ZipPath) -ForegroundColor Red
    exit 1
}

$zipItem = Get-Item -LiteralPath $ZipPath
$sizeMb = [math]::Round($zipItem.Length / 1MB, 2)

Write-Host ""
Write-Host ("=" * 64) -ForegroundColor Cyan
Write-Host " CampusDesk portable package ready" -ForegroundColor Green
Write-Host (" Zip  : {0}" -f $ZipPath)
Write-Host (" Size : {0} MB" -f $sizeMb)
Write-Host ("=" * 64) -ForegroundColor Cyan
Write-Host ""
Write-Host " Extract the zip on the target Windows PC, then:" -ForegroundColor Green
Write-Host ""
Write-Host " A) Connect to an existing hub (no Python needed):" -ForegroundColor Cyan
Write-Host '    powershell -ExecutionPolicy Bypass -File .\connect_to_hub.ps1 -ServerIp <hub-LAN-IP> -Token <token> -Name "My PC"'
Write-Host '    (add -Port 8443 -Https when the hub uses TLS)'
Write-Host ""
Write-Host " B) Run this PC as a standalone host (requires Python 3.10+ once):" -ForegroundColor Cyan
Write-Host "    python -m venv .venv"
Write-Host "    .\.venv\Scripts\python.exe -m pip install -r server\requirements.txt"
Write-Host "    powershell -ExecutionPolicy Bypass -File .\scripts\setup_firewall.ps1"
Write-Host "    powershell -ExecutionPolicy Bypass -File .\scripts\start_campusdesk.ps1"
Write-Host ""
