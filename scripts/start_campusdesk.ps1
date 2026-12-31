#Requires -Version 5.1
<#
.SYNOPSIS
    CampusDesk one-click launcher for Windows (PowerShell 5.1+).

.DESCRIPTION
    Starts the Python signaling/static web server (server\main.py) and, unless
    -ServerOnly is given, the C++ host (host\build\campusdesk_host.exe).
    Prints clickable campus LAN URLs (IPv4 and IPv6) for Windows browsers and
    iPad Safari. Press Ctrl+C to stop both child processes cleanly.

.PARAMETER Token
    Shared auth token. When omitted, a persistent strong token is loaded from
    logs\.campusdesk_token (auto-generated on first run).

.PARAMETER ResetToken
    Regenerate the stored strong token in logs\.campusdesk_token.

.PARAMETER MaxClients
    Maximum concurrent clients passed to the C++ host (1-16, default 2).

.PARAMETER NoQr
    Skip rendering the terminal Unicode QR code for the pairing URL.

.PARAMETER Port
    Listening port for the web + signaling server (default: 8080, HTTPS often 8443).

.PARAMETER Https
    Enable TLS. Generates server\cert.pem and server\key.pem via server\gen_cert.py
    when missing. The host then connects to wss://127.0.0.1:<Port>/ws.

.PARAMETER Fps
    Host capture/encode target FPS (default: 60).

.PARAMETER Mode
    Host quality preset: crisp (12000 kbps, default) or balanced (4000 kbps instant fallback).

.PARAMETER Bitrate
    Host target bitrate in kbps. 0 (default) picks from -Mode; explicit values override it.

.PARAMETER Monitor
    Host monitor index to capture (default: 0).

.PARAMETER Stun
    Optional comma-separated STUN/TURN URLs passed to server and host.
    When omitted, a reliable public fallback is added unless -NoPublicStun is given.

.PARAMETER StunPort
    Built-in RFC 5389 UDP STUN server port (default: 3478; 0 to disable).

.PARAMETER TurnMinPort
    First UDP port of the built-in TURN relay range (default: 50000; set both
    TurnMinPort and TurnMaxPort to 0 to disable the relay).

.PARAMETER TurnMaxPort
    Last UDP port of the built-in TURN relay range (default: 50031).

.PARAMETER NoTurn
    Disable the built-in TURN relay while keeping STUN enabled.

.PARAMETER HostToken
    Restricted host-only token for shared/lab PCs. When omitted, a persistent
    token is loaded from logs\.campusdesk_host_token (auto-generated on first run).

.PARAMETER ResetHostToken
    Regenerate the stored host-only token in logs\.campusdesk_host_token.

.PARAMETER NoPublicStun
    Do not add the default fallback public STUN server.

.PARAMETER ServerOnly
    Only start the Python signaling/web server (no C++ host).

.EXAMPLE
    .\scripts\start_campusdesk.ps1

.EXAMPLE
    .\scripts\start_campusdesk.ps1 -Token mysecret -Https -Port 8443

.EXAMPLE
    .\scripts\start_campusdesk.ps1 -ServerOnly -Stun stun:stun.l.google.com:19302
#>
[CmdletBinding()]
param(
    [string]$Token = "",
    [int]$Port = 8080,
    [switch]$Https,
    [int]$Fps = 60,
    [ValidateSet("crisp", "balanced")]
    [string]$Mode = "crisp",
    [int]$Bitrate = 0,
    [int]$Monitor = 0,
    [int]$MaxClients = 2,
    [string]$Stun = "",
    [int]$StunPort = 3478,
    [int]$TurnMinPort = 50000,
    [int]$TurnMaxPort = 50031,
    [switch]$NoTurn,
    [string]$HostToken = "",
    [switch]$ResetHostToken,
    [switch]$NoPublicStun,
    [switch]$ResetToken,
    [switch]$NoQr,
    [switch]$ServerOnly
)

Set-StrictMode -Version 2.0
$ErrorActionPreference = "Stop"

function ConvertTo-ArgString {
    param([string[]]$Arguments)
    $parts = @()
    foreach ($arg in $Arguments) {
        if ($null -eq $arg) { continue }
        if ($arg -eq "") {
            $parts += '""'
        } elseif ($arg -match '[\s"]') {
            $escaped = $arg -replace '(\\*)"', '$1$1\"'
            $escaped = $escaped -replace '(\\+)$', '$1$1'
            $parts += '"' + $escaped + '"'
        } else {
            $parts += $arg
        }
    }
    return ($parts -join " ")
}

function Get-ExitCodeText {
    param($Process)
    try {
        if ($Process.HasExited) { $Process.WaitForExit() }
        $Process.Refresh()
        $code = $Process.ExitCode
        if ($null -eq $code) { return "unknown" }
        return [string]$code
    } catch {
        return "unknown"
    }
}

function Get-LanAddressRecords {
    $records = New-Object System.Collections.ArrayList
    $seen = @{}
    $gotNetIp = $false

    try {
        $allV4 = Get-NetIPAddress -AddressFamily IPv4 -ErrorAction Stop |
            Where-Object {
                $_.AddressState -eq "Preferred" -and
                $_.IPAddress -notlike "127.*" -and
                $_.IPAddress -notlike "169.254.*"
            }
        foreach ($item in $allV4) {
            $key = [string]$item.IPAddress
            if (-not $seen.ContainsKey($key)) {
                $seen[$key] = $true
                [void]$records.Add([PSCustomObject]@{
                    IP      = $key
                    Version = 4
                    Alias   = [string]$item.InterfaceAlias
                })
            }
        }

        $allV6 = Get-NetIPAddress -AddressFamily IPv6 -ErrorAction Stop |
            Where-Object {
                $_.AddressState -eq "Preferred" -and
                $_.IPAddress -ne "::1" -and
                $_.IPAddress -notmatch "^(fe80|ff)"
            }
        foreach ($item in $allV6) {
            $key = [string]$item.IPAddress
            if (-not $seen.ContainsKey($key)) {
                $seen[$key] = $true
                [void]$records.Add([PSCustomObject]@{
                    IP      = $key
                    Version = 6
                    Alias   = [string]$item.InterfaceAlias
                })
            }
        }
        $gotNetIp = $true
    } catch {
        $gotNetIp = $false
    }

    if (-not $gotNetIp -or $records.Count -eq 0) {
        try {
            $hostName = [System.Net.Dns]::GetHostName()
            $addrs = [System.Net.Dns]::GetHostAddresses($hostName)
            foreach ($addr in $addrs) {
                $ip = $addr.IPAddressToString
                if ($addr.AddressFamily -eq [System.Net.Sockets.AddressFamily]::InterNetwork) {
                    if ($ip -notlike "127.*" -and $ip -notlike "169.254.*") {
                        $key = $ip
                        if (-not $seen.ContainsKey($key)) {
                            $seen[$key] = $true
                            [void]$records.Add([PSCustomObject]@{ IP = $key; Version = 4; Alias = "network" })
                        }
                    }
                } else {
                    if ($ip -ne "::1" -and $ip -notmatch "^(fe80|ff)") {
                        $key = $ip
                        if (-not $seen.ContainsKey($key)) {
                            $seen[$key] = $true
                            [void]$records.Add([PSCustomObject]@{ IP = $key; Version = 6; Alias = "network" })
                        }
                    }
                }
            }
        } catch {
            # No LAN addresses discoverable; localhost URLs are still printed.
        }
    }

    return $records
}

# ---------------------------------------------------------------------------
# Validate parameters & required files
# ---------------------------------------------------------------------------
if ($Port -lt 1 -or $Port -gt 65535) {
    Write-Host ("[ERROR] Invalid -Port {0} (expected 1..65535)." -f $Port) -ForegroundColor Red
    exit 1
}
if ($Fps -lt 1 -or $Fps -gt 240) {
    Write-Host ("[ERROR] Invalid -Fps {0} (expected 1..240)." -f $Fps) -ForegroundColor Red
    exit 1
}
if ($Bitrate -ne 0 -and $Bitrate -lt 100) {
    Write-Host ("[ERROR] Invalid -Bitrate {0} (expected 0 for auto or >= 100 kbps)." -f $Bitrate) -ForegroundColor Red
    exit 1
}
if ($StunPort -lt 0 -or $StunPort -gt 65535) {
    Write-Host ("[ERROR] Invalid -StunPort {0} (expected 0 to disable or 1..65535)." -f $StunPort) -ForegroundColor Red
    exit 1
}
if (-not ($TurnMinPort -eq 0 -and $TurnMaxPort -eq 0)) {
    if ($TurnMinPort -lt 1024 -or $TurnMaxPort -gt 65535 -or $TurnMinPort -gt $TurnMaxPort) {
        Write-Host ("[ERROR] Invalid -TurnMinPort {0} / -TurnMaxPort {1} (set both to 0 to disable, or 1024 <= min <= max <= 65535)." -f $TurnMinPort, $TurnMaxPort) -ForegroundColor Red
        exit 1
    }
}
$EffectiveBitrate = if ($Bitrate -gt 0) {
    $Bitrate
} elseif ($Mode -eq "balanced") {
    4000
} else {
    12000
}
if ($MaxClients -lt 1 -or $MaxClients -gt 16) {
    Write-Host ("[ERROR] Invalid -MaxClients {0} (expected 1..16)." -f $MaxClients) -ForegroundColor Red
    exit 1
}

$Root = Split-Path -Parent $PSScriptRoot
$Python = Join-Path $Root ".venv\Scripts\python.exe"
$ServerScript = Join-Path $Root "server\main.py"
$GenCertScript = Join-Path $Root "server\gen_cert.py"
$HostExe = Join-Path $Root "host\build\campusdesk_host.exe"
$CertPath = Join-Path $Root "server\cert.pem"
$KeyPath = Join-Path $Root "server\key.pem"
$LogsDir = Join-Path $Root "logs"
$TokenFile = Join-Path $LogsDir ".campusdesk_token"
$HostTokenFile = Join-Path $LogsDir ".campusdesk_host_token"

function New-StrongToken {
    $rng = [System.Security.Cryptography.RandomNumberGenerator]::Create()
    try {
        $bytes = New-Object byte[] 24
        $rng.GetBytes($bytes)
    } finally {
        $rng.Dispose()
    }
    return ([Convert]::ToBase64String($bytes).Replace('+', '-').Replace('/', '_').TrimEnd('='))
}

function Resolve-AuthToken {
    param([string]$ExplicitToken, [switch]$Reset, [string]$FilePath)
    $fileName = Split-Path -Leaf $FilePath
    if (-not [string]::IsNullOrWhiteSpace($ExplicitToken)) {
        return [PSCustomObject]@{ Token = $ExplicitToken.Trim(); Source = "cli override" }
    }
    $dir = Split-Path -Parent $FilePath
    if (-not (Test-Path -LiteralPath $dir)) {
        [void][System.IO.Directory]::CreateDirectory($dir)
    }
    if (-not $Reset -and (Test-Path -LiteralPath $FilePath)) {
        try {
            $saved = ([System.IO.File]::ReadAllText($FilePath)).Trim()
        } catch {
            $saved = ""
        }
        if (-not [string]::IsNullOrWhiteSpace($saved)) {
            return [PSCustomObject]@{ Token = $saved; Source = ("saved (logs\{0})" -f $fileName) }
        }
    }
    $newToken = New-StrongToken
    $utf8NoBom = New-Object System.Text.UTF8Encoding($false)
    [System.IO.File]::WriteAllText($FilePath, $newToken, $utf8NoBom)
    return [PSCustomObject]@{ Token = $newToken; Source = ("auto-generated (saved to logs\{0})" -f $fileName) }
}

function Get-BestLanIPv4 {
    param($Records)
    $v4 = @($Records | Where-Object { $_.Version -eq 4 })
    if ($v4.Count -eq 0) { return "localhost" }
    $scored = @()
    $idx = 0
    foreach ($rec in $v4) {
        $ip = [string]$rec.IP
        $alias = [string]$rec.Alias
        $score = 0
        if ($ip -like "198.18.*") { $score -= 100 }
        if ($ip -like "172.31.*") { $score -= 100 }
        if ($ip -like "100.*") { $score -= 100 }
        if ($alias -match "(?i)virtual|vethernet|hyper-v|vmware|virtualbox|wsl|docker|mihomo|clash|tailscale|zerotier|loopback|teredo|isatap") { $score -= 50 }
        if ($alias -match "(?i)ethernet|wi-fi|wlan|wireless") { $score += 20 }
        if ($ip -like "114.214.*" -or $ip -like "210.45.*") { $score += 10 }
        elseif ($ip -like "192.168.*" -or $ip -like "10.*") { $score += 5 }
        elseif ($ip -like "172.16.*" -or $ip -like "172.17.*" -or $ip -like "172.18.*" -or $ip -like "172.19.*" -or
                $ip -like "172.2*.*" -or $ip -like "172.30.*" -or $ip -like "172.3[2-9].*") { $score += 2 }
        $scored += [PSCustomObject]@{ IP = $ip; Score = $score; Index = $idx }
        $idx++
    }
    $best = $scored | Sort-Object -Property @{ Expression = "Score"; Descending = $true }, @{ Expression = "Index"; Descending = $false } | Select-Object -First 1
    if ($null -eq $best) { return "localhost" }
    return $best.IP
}

$tokenInfo = Resolve-AuthToken -ExplicitToken $Token -Reset:$ResetToken -FilePath $TokenFile
$Token = $tokenInfo.Token
$tokenSource = $tokenInfo.Source

$hostTokenInfo = Resolve-AuthToken -ExplicitToken $HostToken -Reset:$ResetHostToken -FilePath $HostTokenFile
$ResolvedHostToken = $hostTokenInfo.Token
$hostTokenSource = $hostTokenInfo.Source
if ($ResolvedHostToken -eq $Token) {
    $utf8NoBom = New-Object System.Text.UTF8Encoding($false)
    do {
        $ResolvedHostToken = New-StrongToken
    } while ($ResolvedHostToken -eq $Token)
    [System.IO.File]::WriteAllText($HostTokenFile, $ResolvedHostToken, $utf8NoBom)
    $hostTokenSource = "auto-generated (regenerated: must differ from master token; saved to logs\.campusdesk_host_token)"
    Write-Host "[CampusDesk] Host-only token matched the master token; generated a distinct one and saved logs\.campusdesk_host_token." -ForegroundColor Yellow
}

if (-not (Test-Path -LiteralPath $Python)) {
    Write-Host ("[ERROR] Python virtual environment not found: {0}" -f $Python) -ForegroundColor Red
    Write-Host "Run these commands from the repository root first:"
    Write-Host "  python -m venv .venv"
    Write-Host "  .\.venv\Scripts\python.exe -m pip install -r server\requirements.txt"
    exit 1
}
if (-not (Test-Path -LiteralPath $ServerScript)) {
    Write-Host ("[ERROR] Server script not found: {0}" -f $ServerScript) -ForegroundColor Red
    exit 1
}
if (-not $ServerOnly -and -not (Test-Path -LiteralPath $HostExe)) {
    Write-Host ("[ERROR] C++ host binary not found: {0}" -f $HostExe) -ForegroundColor Red
    Write-Host "Build it first (requires Visual Studio 2022 with the C++ workload):"
    Write-Host ("  cd `"{0}`"" -f $Root)
    Write-Host "  .\host\build.cmd"
    exit 1
}

# ---------------------------------------------------------------------------
# HTTPS certificate (auto-generate when missing)
# ---------------------------------------------------------------------------
if ($Https) {
    if (-not (Test-Path -LiteralPath $CertPath) -or -not (Test-Path -LiteralPath $KeyPath)) {
        Write-Host "[CampusDesk] Generating self-signed TLS certificate ..." -ForegroundColor Cyan
        & $Python $GenCertScript
        if ($LASTEXITCODE -ne 0 -or -not (Test-Path -LiteralPath $CertPath) -or -not (Test-Path -LiteralPath $KeyPath)) {
            Write-Host "[ERROR] Failed to generate TLS certificate (server\gen_cert.py)." -ForegroundColor Red
            exit 1
        }
    }
}

# ---------------------------------------------------------------------------
# Build argument lists
# ---------------------------------------------------------------------------
$lanRecords = Get-LanAddressRecords
$bestLanIp = Get-BestLanIPv4 -Records $lanRecords

$hasStun = -not [string]::IsNullOrWhiteSpace($Stun)
$publicStunFallback = "stun:stun.chat.bilibili.com:3478"
$effectiveStun = $Stun
if (-not $hasStun -and -not $NoPublicStun) {
    $effectiveStun = $publicStunFallback
}
$builtInStunEnabled = ($StunPort -gt 0 -and -not [string]::IsNullOrWhiteSpace($bestLanIp) -and $bestLanIp -ne "localhost")

$serverArgs = @(
    $ServerScript,
    "--host", "0.0.0.0",
    "--port", [string]$Port,
    "--token", $Token,
    "--host-token", $ResolvedHostToken,
    "--stun-port", [string]$StunPort
)
if ($builtInStunEnabled) {
    $serverArgs += @("--stun-host", $bestLanIp)
}
if ($StunPort -gt 0) {
    if ($NoTurn) {
        $serverArgs += @("--no-turn")
    } else {
        $serverArgs += @("--turn-min-port", [string]$TurnMinPort, "--turn-max-port", [string]$TurnMaxPort)
        if (-not [string]::IsNullOrWhiteSpace($bestLanIp) -and $bestLanIp -ne "localhost") {
            $serverArgs += @("--turn-host", $bestLanIp)
        }
    }
}
if (-not [string]::IsNullOrWhiteSpace($effectiveStun)) {
    $serverArgs += @("--stun", $effectiveStun)
}
if ($Https) {
    $serverArgs += @("--ssl-cert", $CertPath, "--ssl-key", $KeyPath)
}

# With TLS enabled the server serves /ws over TLS, so the host must use wss://.
$wsScheme = "ws"
$webScheme = "http"
if ($Https) {
    $wsScheme = "wss"
    $webScheme = "https"
}
$wsUrl = "{0}://127.0.0.1:{1}/ws" -f $wsScheme, $Port

$hostArgs = @()
if (-not $ServerOnly) {
    $hostArgs = @(
        "--server", $wsUrl,
        "--token", $Token,
        "--fps", [string]$Fps,
        "--mode", $Mode,
        "--bitrate", [string]$EffectiveBitrate,
        "--monitor", [string]$Monitor,
        "--max-clients", [string]$MaxClients
    )
    if ($hasStun) {
        $hostArgs += @("--stun", $Stun)
    }
    if ($Https) {
        # Self-signed cert with IP SANs: skip CA verification on MbedTLS.
        $hostArgs += @("--insecure-tls")
    }
}

# ---------------------------------------------------------------------------
# One-tap pairing URL + terminal QR code (printed after startup at the bottom)
# ---------------------------------------------------------------------------
function Show-PairingBlock {
    param(
        [string]$WebScheme,
        [int]$Port,
        [string]$BestLanIp,
        [string]$PairingUrl,
        $LanRecords,
        [switch]$SkipQr,
        [switch]$Https,
        [string]$PythonExe
    )
    Write-Host ("-" * 64) -ForegroundColor DarkGray
    Write-Host " Open on Windows browser / iPad Safari (same campus LAN):" -ForegroundColor Green
    Write-Host ("   Local  : {0}://localhost:{1}/" -f $WebScheme, $Port)
    Write-Host " One-tap pairing URL (auto-saves token & clears URL bar):" -ForegroundColor Green
    Write-Host ("   {0}" -f $PairingUrl) -ForegroundColor Green
    if ($LanRecords.Count -eq 0) {
        Write-Host "   (no LAN IPv4/IPv6 address detected; check network adapters)" -ForegroundColor Yellow
    }
    foreach ($rec in $LanRecords) {
        if ($rec.Version -eq 4) {
            Write-Host ("   IPv4   : {0}://{1}:{2}/   [{3}]" -f $WebScheme, $rec.IP, $Port, $rec.Alias)
        } else {
            Write-Host ("   IPv6   : {0}://[{1}]:{2}/   [{3}]" -f $WebScheme, $rec.IP, $Port, $rec.Alias)
        }
    }
    if ($Https) {
        Write-Host "   iPads need to trust server\cert.pem once (see README.md)." -ForegroundColor DarkYellow
    }
    if (-not $SkipQr) {
        Write-Host ""
        Write-Host (" Pairing QR ({0}):" -f $BestLanIp) -ForegroundColor Green
        $qrCode = "import sys`ntry:`n    import segno`n    segno.make(sys.argv[1]).terminal(compact=True)`nexcept Exception as e:`n    print('[CampusDesk] QR unavailable (%s). Install segno: pip install segno' % e)"
        $prevQrIo = $env:PYTHONIOENCODING
        try {
            $prevConsoleOut = [Console]::OutputEncoding
        } catch {
            $prevConsoleOut = $null
        }
        try {
            try { [Console]::OutputEncoding = New-Object System.Text.UTF8Encoding($false) } catch { }
            $env:PYTHONIOENCODING = "utf-8"
            & $PythonExe -c $qrCode $PairingUrl
            if ($LASTEXITCODE -ne 0) {
                Write-Host "[CampusDesk] QR unavailable (segno not installed?). Install it: .\.venv\Scripts\python.exe -m pip install segno" -ForegroundColor DarkYellow
            }
        } catch {
            Write-Host "[CampusDesk] QR unavailable (segno not installed?). Install it: .\.venv\Scripts\python.exe -m pip install segno" -ForegroundColor DarkYellow
        } finally {
            if ($null -eq $prevQrIo) {
                Remove-Item Env:PYTHONIOENCODING -ErrorAction SilentlyContinue
            } else {
                $env:PYTHONIOENCODING = $prevQrIo
            }
            if ($null -ne $prevConsoleOut) {
                try { [Console]::OutputEncoding = $prevConsoleOut } catch { }
            }
        }
    }
    Write-Host ("=" * 64) -ForegroundColor Cyan
}

function Get-HealthHostCount {
    param([string]$Scheme, [int]$Port)
    $url = "{0}://127.0.0.1:{1}/api/health" -f $Scheme, $Port
    $prevCallback = $null
    try {
        if ($Scheme -eq "https") {
            $prevCallback = [System.Net.ServicePointManager]::ServerCertificateValidationCallback
            [System.Net.ServicePointManager]::ServerCertificateValidationCallback = { $true }
        }
        $resp = Invoke-RestMethod -Uri $url -TimeoutSec 2 -ErrorAction Stop
        if ($null -ne $resp -and $null -ne $resp.hosts) {
            return [int]$resp.hosts
        }
    } catch {
        return -1
    } finally {
        if ($Scheme -eq "https") {
            [System.Net.ServicePointManager]::ServerCertificateValidationCallback = $prevCallback
        }
    }
    return -1
}

# ---------------------------------------------------------------------------
# Banner
# ---------------------------------------------------------------------------
$line = "=" * 64
Write-Host $line -ForegroundColor Cyan
Write-Host " CampusDesk Launcher" -ForegroundColor Cyan
Write-Host $line -ForegroundColor Cyan
Write-Host (" Root        : {0}" -f $Root)
Write-Host (" Master Token : {0}  [{1}] (full web/client access)" -f $Token, $tokenSource)
Write-Host (" Host-Only    : {0}  [{1} — safe for lab/shared PCs]" -f $ResolvedHostToken, $hostTokenSource)
Write-Host (" Max clients : {0}" -f $MaxClients)
Write-Host (" Listen port : {0}  ({1})" -f $Port, $webScheme.ToUpper())
Write-Host (" Web scheme  : {0}" -f $webScheme)
if ($Https) {
    Write-Host (" TLS cert    : {0}" -f $CertPath)
    Write-Host (" TLS key     : {0}" -f $KeyPath)
}
if (-not $ServerOnly) {
    Write-Host (" Host        : {0}" -f $HostExe)
    Write-Host (" Host WS URL : {0}" -f $wsUrl)
    Write-Host (" Host config : mode={0}, fps={1}, bitrate={2} kbps, monitor={3}" -f $Mode, $Fps, $EffectiveBitrate, $Monitor)
    if ($Mode -eq "crisp") {
        Write-Host "               (switch back via -Mode balanced if Wi-Fi stalls)" -ForegroundColor DarkGray
    } else {
        Write-Host "               (use -Mode crisp for full 12000 kbps quality)" -ForegroundColor DarkGray
    }
}
if ($StunPort -gt 0) {
    if ($NoTurn) {
        Write-Host (" Built-in STUN/TURN: udp/{0} (STUN-only; TURN relay disabled by -NoTurn)" -f $StunPort)
    } else {
        Write-Host (" Built-in STUN/TURN: udp/{0} + relay udp/{1}-{2} (zero-SSRF signaling whitelist)" -f $StunPort, $TurnMinPort, $TurnMaxPort)
    }
    if ($builtInStunEnabled) {
        Write-Host ("               advertised host {0}" -f $bestLanIp) -ForegroundColor DarkGray
    } else {
        Write-Host "               (no LAN IPv4 detected; host auto)" -ForegroundColor DarkGray
    }
} else {
    Write-Host " Built-in STUN/TURN: disabled"
}
if ($hasStun) {
    Write-Host (" STUN/TURN   : {0}" -f $Stun)
} elseif (-not $NoPublicStun) {
    Write-Host (" STUN/TURN   : {0} (public fallback; -NoPublicStun to disable)" -f $publicStunFallback)
} else {
    Write-Host " STUN/TURN   : none (direct LAN host candidates)"
}
Write-Host (" Server-only : {0}" -f [bool]$ServerOnly)
Write-Host (" Local URL   : {0}://127.0.0.1:{1}/" -f $webScheme, $Port)
Write-Host (" Host WS     : {0}" -f $wsUrl)
Write-Host ("-" * 64) -ForegroundColor DarkGray

$pairingUrl = "{0}://{1}:{2}/#token={3}" -f $webScheme, $bestLanIp, $Port, $Token
Write-Host ""

# ---------------------------------------------------------------------------
# Start processes and wait until Ctrl+C (finally stops children)
# ---------------------------------------------------------------------------
$serverProc = $null
$hostProc = $null
$failed = $false
$exitCode = 0

try {
    Write-Host "[CampusDesk] Starting signaling server ..." -ForegroundColor Cyan
    $serverProc = Start-Process -FilePath $Python `
        -ArgumentList (ConvertTo-ArgString $serverArgs) `
        -PassThru -NoNewWindow

    # Wait until the TCP port accepts connections (HTTP or HTTPS).
    $ready = $false
    for ($i = 0; $i -lt 60; $i++) {
        if ($serverProc.HasExited) { break }
        $tcp = New-Object System.Net.Sockets.TcpClient
        try {
            $async = $tcp.BeginConnect("127.0.0.1", $Port, $null, $null)
            if ($async.AsyncWaitHandle.WaitOne(150, $false)) {
                $tcp.EndConnect($async)
                $ready = $true
            }
        } catch {
            $ready = $false
        } finally {
            $tcp.Close()
        }
        if ($ready) { break }
        Start-Sleep -Milliseconds 200
    }

    if (-not $ready) {
        Write-Host ("[ERROR] Signaling server did not start listening on port {0}." -f $Port) -ForegroundColor Red
        if ($serverProc.HasExited) {
            Write-Host ("        Server process exited with code {0}." -f (Get-ExitCodeText $serverProc)) -ForegroundColor Red
        } else {
            Write-Host "        Is another process already using this port? Try -Port with a free port." -ForegroundColor Yellow
        }
        $failed = $true
    }

    if (-not $failed -and -not $ServerOnly) {
        Write-Host "[CampusDesk] Starting C++ host ..." -ForegroundColor Cyan
        $hostProc = Start-Process -FilePath $HostExe `
            -ArgumentList (ConvertTo-ArgString $hostArgs) `
            -PassThru -NoNewWindow
        Start-Sleep -Milliseconds 400
        if ($hostProc.HasExited) {
            Write-Host ("[ERROR] Host exited immediately with code {0}." -f (Get-ExitCodeText $hostProc)) -ForegroundColor Red
            Write-Host "        Run .\host\build\campusdesk_host.exe --self-test for diagnostics." -ForegroundColor Yellow
            $failed = $true
        } else {
            # Give uvicorn + host startup logs time to finish, then wait until
            # /api/health reports the host registered (up to ~3s).
            Start-Sleep -Milliseconds 1200
            for ($h = 0; $h -lt 10; $h++) {
                if ($hostProc.HasExited -or $serverProc.HasExited) { break }
                $healthHosts = Get-HealthHostCount -Scheme $webScheme -Port $Port
                if ($healthHosts -ge 1) { break }
                Start-Sleep -Milliseconds 300
            }
        }
    }

    if (-not $failed) {
        Show-PairingBlock -WebScheme $webScheme -Port $Port -BestLanIp $bestLanIp `
            -PairingUrl $pairingUrl -LanRecords $lanRecords -SkipQr:$NoQr `
            -Https:$Https -PythonExe $Python
        Write-Host "[CampusDesk] Running. Press Ctrl+C to stop." -ForegroundColor Green
        Write-Host ""
        while ($true) {
            Start-Sleep -Milliseconds 400
            if ($serverProc.HasExited) {
                Write-Host ("[CampusDesk] Signaling server exited with code {0}." -f (Get-ExitCodeText $serverProc)) -ForegroundColor Yellow
                $exitCode = 1
                break
            }
            if ($hostProc -and $hostProc.HasExited) {
                $hostExitCode = $null
                try {
                    $hostProc.WaitForExit()
                    $hostExitCode = $hostProc.ExitCode
                } catch {
                    $hostExitCode = $null
                }
                if ($hostExitCode -eq 0) {
                    Write-Host "[CampusDesk] Host exited cleanly (e.g. from system tray) — stopping signaling server ..." -ForegroundColor Cyan
                    $exitCode = 0
                    break
                } elseif ($hostExitCode -eq 2) {
                    Write-Host "[CampusDesk] Another CampusDesk Host is already running (check the system tray icon, or run .\scripts\stop_campusdesk.ps1)." -ForegroundColor Yellow
                    $exitCode = 0
                    break
                } elseif ($null -eq $hostExitCode) {
                    Write-Host "[CampusDesk] Host exited with code unknown (could not read exit code)." -ForegroundColor Red
                    $exitCode = 1
                    break
                } else {
                    Write-Host ("[CampusDesk] Host exited with code {0} (0x{1:X8})." -f $hostExitCode, $hostExitCode) -ForegroundColor Red
                    $exitCode = 1
                    break
                }
            }
        }
    } else {
        $exitCode = 1
    }
} finally {
    Write-Host ""
    Write-Host "[CampusDesk] Stopping child processes ..." -ForegroundColor Yellow
    if ($hostProc) {
        if (-not $hostProc.HasExited) {
            Stop-Process -Id $hostProc.Id -Force -ErrorAction SilentlyContinue
        }
    }
    if ($serverProc) {
        if (-not $serverProc.HasExited) {
            Stop-Process -Id $serverProc.Id -Force -ErrorAction SilentlyContinue
        }
    }
    Write-Host "[CampusDesk] Stopped." -ForegroundColor Yellow
}

exit $exitCode
