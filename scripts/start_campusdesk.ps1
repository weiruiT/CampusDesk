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
    Shared auth token (default: campusdesk).

.PARAMETER Port
    Listening port for the web + signaling server (default: 8080, HTTPS often 8443).

.PARAMETER Https
    Enable TLS. Generates server\cert.pem and server\key.pem via server\gen_cert.py
    when missing. The host then connects to wss://127.0.0.1:<Port>/ws.

.PARAMETER Fps
    Host capture/encode target FPS (default: 60).

.PARAMETER Bitrate
    Host target bitrate in kbps (default: 10000).

.PARAMETER Monitor
    Host monitor index to capture (default: 0).

.PARAMETER Stun
    Optional comma-separated STUN/TURN URLs passed to server and host.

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
    [string]$Token = "campusdesk",
    [int]$Port = 8080,
    [switch]$Https,
    [int]$Fps = 60,
    [int]$Bitrate = 10000,
    [int]$Monitor = 0,
    [string]$Stun = "",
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
if ($Bitrate -lt 100) {
    Write-Host ("[ERROR] Invalid -Bitrate {0} (expected >= 100 kbps)." -f $Bitrate) -ForegroundColor Red
    exit 1
}

$Root = Split-Path -Parent $PSScriptRoot
$Python = Join-Path $Root ".venv\Scripts\python.exe"
$ServerScript = Join-Path $Root "server\main.py"
$GenCertScript = Join-Path $Root "server\gen_cert.py"
$HostExe = Join-Path $Root "host\build\campusdesk_host.exe"
$CertPath = Join-Path $Root "server\cert.pem"
$KeyPath = Join-Path $Root "server\key.pem"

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
$hasStun = -not [string]::IsNullOrWhiteSpace($Stun)

$serverArgs = @(
    $ServerScript,
    "--host", "0.0.0.0",
    "--port", [string]$Port,
    "--token", $Token
)
if ($hasStun) {
    $serverArgs += @("--stun", $Stun)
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
        "--bitrate", [string]$Bitrate,
        "--monitor", [string]$Monitor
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
# Banner
# ---------------------------------------------------------------------------
$line = "=" * 64
Write-Host $line -ForegroundColor Cyan
Write-Host " CampusDesk Launcher" -ForegroundColor Cyan
Write-Host $line -ForegroundColor Cyan
Write-Host (" Root        : {0}" -f $Root)
Write-Host (" Token       : {0}" -f $Token)
Write-Host (" Listen port : {0}  ({1})" -f $Port, $webScheme.ToUpper())
Write-Host (" Web scheme  : {0}" -f $webScheme)
if ($Https) {
    Write-Host (" TLS cert    : {0}" -f $CertPath)
    Write-Host (" TLS key     : {0}" -f $KeyPath)
}
if (-not $ServerOnly) {
    Write-Host (" Host        : {0}" -f $HostExe)
    Write-Host (" Host WS URL : {0}" -f $wsUrl)
    Write-Host (" Host config : fps={0}, bitrate={1} kbps, monitor={2}" -f $Fps, $Bitrate, $Monitor)
}
if ($hasStun) {
    Write-Host (" STUN/TURN   : {0}" -f $Stun)
} else {
    Write-Host " STUN/TURN   : none (direct LAN host candidates)"
}
Write-Host (" Server-only : {0}" -f [bool]$ServerOnly)
Write-Host (" Local URL   : {0}://127.0.0.1:{1}/" -f $webScheme, $Port)
Write-Host (" Host WS     : {0}" -f $wsUrl)
Write-Host ("-" * 64) -ForegroundColor DarkGray
Write-Host " Open on Windows browser / iPad Safari (same campus LAN):" -ForegroundColor Green
Write-Host ("   Local  : {0}://localhost:{1}/" -f $webScheme, $Port)
$lanRecords = Get-LanAddressRecords
if ($lanRecords.Count -eq 0) {
    Write-Host "   (no LAN IPv4/IPv6 address detected; check network adapters)" -ForegroundColor Yellow
}
foreach ($rec in $lanRecords) {
    if ($rec.Version -eq 4) {
        Write-Host ("   IPv4   : {0}://{1}:{2}/   [{3}]" -f $webScheme, $rec.IP, $Port, $rec.Alias)
    } else {
        Write-Host ("   IPv6   : {0}://[{1}]:{2}/   [{3}]" -f $webScheme, $rec.IP, $Port, $rec.Alias)
    }
}
if ($Https) {
    Write-Host "   iPads need to trust server\cert.pem once (see README.md)." -ForegroundColor DarkYellow
}
Write-Host $line -ForegroundColor Cyan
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
        }
    }

    if (-not $failed) {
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
                Write-Host ("[CampusDesk] Host exited with code {0}." -f (Get-ExitCodeText $hostProc)) -ForegroundColor Yellow
                $exitCode = 1
                break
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
