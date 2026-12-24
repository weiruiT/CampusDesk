#Requires -Version 5.1
<#
.SYNOPSIS
    Build a ready-to-copy portable campusdesk zip for other Windows PCs.

.DESCRIPTION
    Stages the C++ host binary, Python signaling server, web client, helper
    scripts, double-click .bat launchers, README and a one-command
    connect_to_hub.ps1 helper into a temp directory, then compresses it to
    host\build\CampusDesk-Portable.zip.

.PARAMETER DefaultHubIp
    Optional default Hub IP pre-filled in the first-run prompt of
    connect_to_hub.ps1 (no secret token is ever embedded).

.EXAMPLE
    .\scripts\pack_portable.ps1

.EXAMPLE
    .\scripts\pack_portable.ps1 -DefaultHubIp 114.214.197.80
#>
[CmdletBinding()]
param(
    [string]$DefaultHubIp = ""
)

Set-StrictMode -Version 2.0
$ErrorActionPreference = "Stop"

$DefaultHubIp = $DefaultHubIp.Trim()
if (-not [string]::IsNullOrWhiteSpace($DefaultHubIp) -and $DefaultHubIp -notmatch '^[A-Za-z0-9\.\-:_\[\]\%]+$') {
    Write-Host ("[ERROR] Invalid -DefaultHubIp '{0}'." -f $DefaultHubIp) -ForegroundColor Red
    exit 1
}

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

.DESCRIPTION
    First run prompts for Hub IP, Token and Display Name once, then saves them
    to hub_config.json next to this script so later double-clicks need zero
    typing. Pass -ResetConfig to reconfigure from scratch.

.EXAMPLE
    .\connect_to_hub.ps1 -ServerIp 192.168.1.20 -Token mysecret -Name "Lab PC"

.EXAMPLE
    .\connect_to_hub.ps1
#>
[CmdletBinding()]
param(
    [string]$ServerIp = "",
    [string]$Token = "",
    [string]$Name = "",
    [int]$Port = 8080,
    [switch]$Https,
    [string]$Stun = "",
    [string]$Mode = "crisp",
    [int]$Bitrate = 0,
    [switch]$ResetConfig
)

$ErrorActionPreference = "Stop"
$ConfigPath = Join-Path $PSScriptRoot "hub_config.json"
$DefaultHubIp = "__DEFAULT_HUB_IP__"

if ($Port -lt 1 -or $Port -gt 65535) {
    Write-Host ("[CampusDesk] Invalid -Port {0} (expected 1..65535)." -f $Port) -ForegroundColor Red
    exit 1
}

function Get-ConfigValue {
    param($Config, [string]$Key)
    if ($null -eq $Config) { return $null }
    $prop = $Config.PSObject.Properties[$Key]
    if ($null -eq $prop) { return $null }
    return $prop.Value
}

function Read-PromptValue {
    param([string]$Prompt, [string]$DefaultValue = "")
    if ([string]::IsNullOrWhiteSpace($DefaultValue)) {
        $entered = Read-Host $Prompt
    } else {
        $entered = Read-Host ("{0} [{1}]" -f $Prompt, $DefaultValue)
    }
    if ([string]::IsNullOrWhiteSpace($entered)) {
        return $DefaultValue.Trim()
    }
    return $entered.Trim()
}

$saved = $null
$isReset = [bool]$ResetConfig
if (-not $isReset -and ([string]::IsNullOrWhiteSpace($ServerIp) -or [string]::IsNullOrWhiteSpace($Token)) -and (Test-Path -LiteralPath $ConfigPath)) {
    try {
        $raw = [System.IO.File]::ReadAllText($ConfigPath)
        if (-not [string]::IsNullOrWhiteSpace($raw)) {
            $saved = $raw | ConvertFrom-Json
        }
    } catch {
        $saved = $null
    }
}

if ($null -ne $saved) {
    $savedIp = [string](Get-ConfigValue $saved "serverIp")
    $savedToken = [string](Get-ConfigValue $saved "token")
    $savedName = [string](Get-ConfigValue $saved "name")
    $savedPort = Get-ConfigValue $saved "port"
    $savedHttps = Get-ConfigValue $saved "https"
    $savedStun = [string](Get-ConfigValue $saved "stun")
    if ([string]::IsNullOrWhiteSpace($ServerIp) -and -not [string]::IsNullOrWhiteSpace($savedIp)) { $ServerIp = $savedIp }
    if ([string]::IsNullOrWhiteSpace($Token) -and -not [string]::IsNullOrWhiteSpace($savedToken)) { $Token = $savedToken }
    if (-not $PSBoundParameters.ContainsKey("Name") -and -not [string]::IsNullOrWhiteSpace($savedName)) { $Name = $savedName }
    if (-not $PSBoundParameters.ContainsKey("Port") -and $null -ne $savedPort) {
        $parsedPort = 0
        if ([int]::TryParse([string]$savedPort, [ref]$parsedPort) -and $parsedPort -ge 1 -and $parsedPort -le 65535) { $Port = $parsedPort }
    }
    if (-not $PSBoundParameters.ContainsKey("Https") -and $null -ne $savedHttps) {
        $Https = [bool]$savedHttps
    }
    if (-not $PSBoundParameters.ContainsKey("Stun") -and -not [string]::IsNullOrWhiteSpace($savedStun)) { $Stun = $savedStun }
}

$prompted = $false
if ([string]::IsNullOrWhiteSpace($ServerIp) -or [string]::IsNullOrWhiteSpace($Token)) {
    Write-Host ""
    Write-Host ("=" * 64) -ForegroundColor Cyan
    Write-Host " CampusDesk — Connect to Hub (One-Time Setup)" -ForegroundColor Cyan
    Write-Host " CampusDesk — 连接中心机（首次配置，仅需一次）" -ForegroundColor DarkGray
    Write-Host ("=" * 64) -ForegroundColor Cyan
    Write-Host " Enter the Hub details below. They are saved to hub_config.json"
    Write-Host " so future launches need zero typing."
    Write-Host ""
    if ([string]::IsNullOrWhiteSpace($ServerIp)) {
        $defaultIp = if (-not [string]::IsNullOrWhiteSpace($DefaultHubIp)) { $DefaultHubIp } else { "" }
        $ServerIp = Read-PromptValue -Prompt " 1) Hub Server IP (e.g. 114.214.197.80)" -DefaultValue $defaultIp
    } else {
        Write-Host (" 1) Hub Server IP : {0}" -f $ServerIp)
    }
    if ([string]::IsNullOrWhiteSpace($Token)) {
        Write-Host "    (find the token in Hub logs\.campusdesk_token or the pairing URL)"
        $Token = Read-PromptValue -Prompt " 2) Hub Server Token" -DefaultValue ""
    } else {
        Write-Host " 2) Hub Server Token : (provided)"
    }
    if ([string]::IsNullOrWhiteSpace($Name)) {
        $defaultName = [string]$env:COMPUTERNAME
        $Name = Read-PromptValue -Prompt " 3) Display Name for this PC" -DefaultValue $defaultName
    } else {
        Write-Host (" 3) Display Name : {0}" -f $Name)
    }
    $prompted = $true
}

$ServerIp = ([string]$ServerIp).Trim()
$Token = ([string]$Token).Trim()
if ([string]::IsNullOrWhiteSpace($ServerIp) -or [string]::IsNullOrWhiteSpace($Token)) {
    Write-Host "[CampusDesk] ERROR: Hub Server IP and Token are required." -ForegroundColor Red
    Write-Host "[CampusDesk] 错误：需要中心机 IP 和 Token。"
    exit 1
}

if ($prompted -or $isReset -or -not (Test-Path -LiteralPath $ConfigPath)) {
    try {
        $configJson = [PSCustomObject]@{
            serverIp = $ServerIp
            token    = $Token
            name     = $Name
            port     = $Port
            https    = [bool]$Https
            stun     = $Stun
        } | ConvertTo-Json
        $utf8NoBom = New-Object System.Text.UTF8Encoding($false)
        [System.IO.File]::WriteAllText($ConfigPath, $configJson, $utf8NoBom)
        Write-Host ("[CampusDesk] Saved config: {0}" -f $ConfigPath) -ForegroundColor DarkGray
    } catch {
        Write-Host ("[CampusDesk] Warning: could not save hub_config.json: {0}" -f $_.Exception.Message) -ForegroundColor Yellow
    }
}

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
    "--token", $Token,
    "--mode", $Mode
)
if (-not [string]::IsNullOrWhiteSpace($Name)) {
    $hostArgs += @("--name", $Name)
}
if ($Bitrate -gt 0) {
    $hostArgs += @("--bitrate", [string]$Bitrate)
}
if (-not [string]::IsNullOrWhiteSpace($Stun)) {
    $hostArgs += @("--stun", $Stun)
}
if ($Https) {
    $hostArgs += @("--insecure-tls")
}

Write-Host ("[CampusDesk] Connecting to {0} ..." -f $wsUrl) -ForegroundColor Cyan
& $HostExe @hostArgs
exit $LASTEXITCODE
'@

$ConnectHelper = $ConnectHelper.Replace("__DEFAULT_HUB_IP__", $DefaultHubIp)

$ConnectBat = @(
    "@echo off",
    "title CampusDesk - Connect to Hub",
    "cd /d ""%~dp0""",
    "powershell -NoProfile -ExecutionPolicy Bypass -File ""%~dp0connect_to_hub.ps1"" %*",
    "if errorlevel 1 (",
    "    echo.",
    "    echo [CampusDesk] Exited with error code %ERRORLEVEL%.",
    "    pause",
    ")"
) -join "`r`n"
$ConnectBat = $ConnectBat + "`r`n"

$StandaloneBat = @(
    "@echo off",
    "title CampusDesk - Standalone Host",
    "cd /d ""%~dp0""",
    "powershell -NoProfile -ExecutionPolicy Bypass -File ""%~dp0scripts\start_campusdesk.ps1"" %*",
    "if errorlevel 1 (",
    "    echo.",
    "    echo [CampusDesk] Exited with error code %ERRORLEVEL%.",
    "    pause",
    ")"
) -join "`r`n"
$StandaloneBat = $StandaloneBat + "`r`n"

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
    $utf8Bom = New-Object System.Text.UTF8Encoding($true)
    [System.IO.File]::WriteAllText((Join-Path $StageDir "connect_to_hub.ps1"), $ConnectHelper, $utf8Bom)
    $ascii = [System.Text.Encoding]::ASCII
    [System.IO.File]::WriteAllText((Join-Path $StageDir "Connect_to_Hub.bat"), $ConnectBat, $ascii)
    [System.IO.File]::WriteAllText((Join-Path $StageDir "Start_Standalone.bat"), $StandaloneBat, $ascii)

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
Write-Host " Extract the zip on the target Windows PC, then double-click:" -ForegroundColor Green
Write-Host ""
Write-Host " A) Connect_to_Hub.bat  — connect to an existing hub (no Python needed):" -ForegroundColor Cyan
Write-Host "    First run asks once for Hub IP, Token and Display Name;"
Write-Host "    they are saved to hub_config.json so later double-clicks need zero typing."
Write-Host '    CLI override: powershell -ExecutionPolicy Bypass -File .\connect_to_hub.ps1 -ServerIp <hub-IP> -Token <token> -Name "My PC"'
Write-Host '    (add -Port 8443 -Https when the hub uses TLS, or -ResetConfig to reconfigure)'
Write-Host ""
Write-Host " B) Start_Standalone.bat  — run this PC as a standalone host (requires Python 3.10+ once):" -ForegroundColor Cyan
Write-Host "    python -m venv .venv"
Write-Host "    .\.venv\Scripts\python.exe -m pip install -r server\requirements.txt"
Write-Host "    powershell -ExecutionPolicy Bypass -File .\scripts\setup_firewall.ps1"
Write-Host "    (then double-click Start_Standalone.bat)"
Write-Host ""
if (-not [string]::IsNullOrWhiteSpace($DefaultHubIp)) {
    Write-Host (" Pre-filled Hub IP in Connect_to_Hub.bat first-run prompt: {0}" -f $DefaultHubIp) -ForegroundColor DarkGray
    Write-Host ""
}
