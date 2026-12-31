#Requires -Version 5.1
<#
.SYNOPSIS
    Build a ready-to-copy portable CampusDesk zip for other Windows PCs.

.DESCRIPTION
    Stages the C++ host binary, Python signaling server, web client, helper
    scripts, double-click .bat launchers, README and a one-click
    connect_to_hub.ps1 helper into a temp directory, then compresses it to
    host\build\CampusDesk-Portable.zip (or CampusDesk-Portable-Preconfigured.zip
    when -Preconfigure is used).

.PARAMETER DefaultHubIp
    Optional default Hub IP pre-filled in the first-run prompt of
    connect_to_hub.ps1 (no secret token is embedded unless -Preconfigure is set).

.PARAMETER Preconfigure
    Embeds a ready-to-use hub_config.json (Hub LAN IP + Tailscale fallback IP
    + saved token from logs\.campusdesk_token) into a local-only zip
    (host\build\CampusDesk-Portable-Preconfigured.zip, gitignored) so target PCs
    can connect with a single double-click on Connect_to_Hub.bat and zero typing.

.PARAMETER HubIps
    Optional explicit ordered list of Hub IPs for -Preconfigure (primary first,
    fallbacks next). When omitted, auto-detects LAN IP + Tailscale IP.

.PARAMETER HubToken
    Optional explicit Hub token for -Preconfigure. When omitted and -UseMasterToken
    is not set, logs\.campusdesk_host_token is used (auto-generated and saved when
    missing) so target PCs only receive a restricted host-only token.

.PARAMETER UseMasterToken
    With -Preconfigure, embed the master token from logs\.campusdesk_token instead
    of the restricted host-only token. The resulting zip grants full web/client
    access to the Hub and must NOT be shared publicly.

.PARAMETER HubPort
    Hub signaling port for -Preconfigure (default: 8080).

.PARAMETER HubHttps
    Set when the Hub uses HTTPS/WSS for -Preconfigure.

.PARAMETER OutputPath
    Optional custom destination zip path.

.EXAMPLE
    .\scripts\pack_portable.ps1 -DefaultHubIp 114.214.197.80

.EXAMPLE
    .\scripts\pack_portable.ps1 -Preconfigure
#>
[CmdletBinding()]
param(
    [string]$DefaultHubIp = "",
    [switch]$Preconfigure,
    [string[]]$HubIps = @(),
    [string]$HubToken = "",
    [switch]$UseMasterToken,
    [int]$HubPort = 8080,
    [switch]$HubHttps,
    [string]$OutputPath = ""
)

Set-StrictMode -Version 2.0
$ErrorActionPreference = "Stop"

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

$DefaultHubIp = $DefaultHubIp.Trim()
if (-not [string]::IsNullOrWhiteSpace($DefaultHubIp) -and $DefaultHubIp -notmatch '^[A-Za-z0-9\.\-:_\[\]\%]+$') {
    Write-Host ("[ERROR] Invalid -DefaultHubIp '{0}'." -f $DefaultHubIp) -ForegroundColor Red
    exit 1
}
if ($HubPort -lt 1 -or $HubPort -gt 65535) {
    Write-Host ("[ERROR] Invalid -HubPort {0} (expected 1..65535)." -f $HubPort) -ForegroundColor Red
    exit 1
}

function Get-DetectedHubIps {
    param([string]$PreferredPrimary = "")
    $primaryList = New-Object System.Collections.Generic.List[string]
    $tailscaleList = New-Object System.Collections.Generic.List[string]

    if (-not [string]::IsNullOrWhiteSpace($PreferredPrimary)) {
        $primaryList.Add($PreferredPrimary.Trim())
    }

    try {
        $addrs = @(Get-NetIPAddress -AddressFamily IPv4 -ErrorAction Stop)
    } catch {
        $addrs = @()
    }

    foreach ($a in $addrs) {
        $ip = [string]$a.IPAddress
        $alias = [string]$a.InterfaceAlias
        if ([string]::IsNullOrWhiteSpace($ip)) { continue }
        if ($ip -like "127.*" -or $ip -like "169.254.*" -or $ip -like "198.18.*" -or $ip -like "198.19.*") { continue }
        if ($alias -match '(?i)(vEthernet|WSL|Loopback|Mihomo|Clash|Meta|Sing-?Box|v2ray|Hyper-V|VMware|VirtualBox|Bluetooth)') {
            continue
        }
        if ($alias -match '(?i)Tailscale' -or $ip -match '^100\.(6[4-9]|[7-9][0-9]|1[0-1][0-9]|12[0-7])\.') {
            if (-not $tailscaleList.Contains($ip) -and -not $primaryList.Contains($ip)) {
                $tailscaleList.Add($ip)
            }
            continue
        }
        if (-not $primaryList.Contains($ip)) {
            $primaryList.Add($ip)
        }
    }

    $ordered = New-Object System.Collections.Generic.List[string]
    foreach ($ip in $primaryList) {
        if (-not $ordered.Contains($ip)) { $ordered.Add($ip) }
    }
    foreach ($ip in $tailscaleList) {
        if (-not $ordered.Contains($ip)) { $ordered.Add($ip) }
    }
    return @($ordered)
}

$Root = Split-Path -Parent $PSScriptRoot
$HostExe = Join-Path $Root "host\build\campusdesk_host.exe"
if (-not [string]::IsNullOrWhiteSpace($OutputPath)) {
    $ZipPath = $OutputPath
} elseif ($Preconfigure) {
    $ZipPath = Join-Path $Root "host\build\CampusDesk-Portable-Preconfigured.zip"
} else {
    $ZipPath = Join-Path $Root "host\build\CampusDesk-Portable.zip"
}

if (-not (Test-Path -LiteralPath $HostExe)) {
    Write-Host ("[ERROR] C++ host binary not found: {0}" -f $HostExe) -ForegroundColor Red
    Write-Host "Build it first: .\host\build.cmd" -ForegroundColor Yellow
    exit 1
}

$RequiredFiles = @(
    "server\main.py",
    "server\turn_server.py",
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

$PreconfigPrimaryIp = ""
$PreconfigFallbackIps = @()
$PreconfigToken = ""
$PreconfigTokenKind = ""

if ($Preconfigure) {
    $resolvedIps = New-Object System.Collections.Generic.List[string]
    if ($HubIps.Count -gt 0) {
        foreach ($rawIp in $HubIps) {
            $trimmed = ([string]$rawIp).Trim()
            if ([string]::IsNullOrWhiteSpace($trimmed)) { continue }
            if ($trimmed -notmatch '^[A-Za-z0-9\.\-:_\[\]\%]+$') {
                Write-Host ("[ERROR] Invalid IP in -HubIps: '{0}'." -f $trimmed) -ForegroundColor Red
                exit 1
            }
            if (-not $resolvedIps.Contains($trimmed)) { $resolvedIps.Add($trimmed) }
        }
    } else {
        foreach ($detected in (Get-DetectedHubIps -PreferredPrimary $DefaultHubIp)) {
            if (-not $resolvedIps.Contains($detected)) { $resolvedIps.Add($detected) }
        }
    }
    if ($resolvedIps.Count -eq 0) {
        Write-Host "[ERROR] Could not auto-detect any Hub IP. Pass -HubIps <ip>." -ForegroundColor Red
        exit 1
    }
    $PreconfigPrimaryIp = $resolvedIps[0]
    if ($resolvedIps.Count -gt 1) {
        $PreconfigFallbackIps = @($resolvedIps | Select-Object -Skip 1)
    }
    if ([string]::IsNullOrWhiteSpace($DefaultHubIp)) {
        $DefaultHubIp = $PreconfigPrimaryIp
    }

    $PreconfigToken = $HubToken.Trim()
    if (-not [string]::IsNullOrWhiteSpace($PreconfigToken)) {
        $PreconfigTokenKind = "explicit"
    } elseif ($UseMasterToken) {
        $masterTokenFile = Join-Path $Root "logs\.campusdesk_token"
        if (Test-Path -LiteralPath $masterTokenFile) {
            $PreconfigToken = ([System.IO.File]::ReadAllText($masterTokenFile)).Trim()
        }
        if ([string]::IsNullOrWhiteSpace($PreconfigToken)) {
            Write-Host "[ERROR] -Preconfigure -UseMasterToken requires logs\.campusdesk_token (or pass -HubToken)." -ForegroundColor Red
            exit 1
        }
        $PreconfigTokenKind = "master"
    } else {
        $hostTokenFile = Join-Path $Root "logs\.campusdesk_host_token"
        if (Test-Path -LiteralPath $hostTokenFile) {
            $PreconfigToken = ([System.IO.File]::ReadAllText($hostTokenFile)).Trim()
        }
        if ([string]::IsNullOrWhiteSpace($PreconfigToken)) {
            $PreconfigToken = New-StrongToken
            $hostTokenDir = Split-Path -Parent $hostTokenFile
            if (-not (Test-Path -LiteralPath $hostTokenDir)) {
                [void][System.IO.Directory]::CreateDirectory($hostTokenDir)
            }
            $utf8NoBomToken = New-Object System.Text.UTF8Encoding($false)
            [System.IO.File]::WriteAllText($hostTokenFile, $PreconfigToken, $utf8NoBomToken)
            Write-Host ("[CampusDesk] Generated host-only token and saved: {0}" -f $hostTokenFile) -ForegroundColor DarkGray
        }
        $PreconfigTokenKind = "host-only"
    }
}

$ConnectHelper = @'
#Requires -Version 5.1
<#
.SYNOPSIS
    Connect this Windows PC to an existing CampusDesk hub (no Python needed).

.DESCRIPTION
    Loads Hub IP (plus optional fallback IPs such as Tailscale), Token and Display
    Name from hub_config.json next to this script, probes /api/health to pick the
    first reachable Hub IP automatically, and launches campusdesk_host.exe.
    If hub_config.json is missing (or -ResetConfig is passed), prompts once and
    saves hub_config.json so future double-clicks need zero typing.

.EXAMPLE
    .\connect_to_hub.ps1 -ServerIp 114.214.197.80 -Token mysecret -Name "Lab PC"

.EXAMPLE
    .\connect_to_hub.ps1
#>
[CmdletBinding()]
param(
    [string]$ServerIp = "",
    [string[]]$FallbackIps = @(),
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

function Format-UrlHost {
    param([string]$Ip)
    $h = $Ip.Trim()
    if ($h -match ":" -and $h -notmatch "^\[.*\]$") {
        return "[" + $h + "]"
    }
    return $h
}

function Test-HubHealth {
    param(
        [string]$Ip,
        [int]$HubPort,
        [bool]$UseHttps,
        [int]$TimeoutMs = 1800
    )
    $httpScheme = if ($UseHttps) { "https" } else { "http" }
    $url = "{0}://{1}:{2}/api/health" -f $httpScheme, (Format-UrlHost $Ip), $HubPort
    $prevCallback = [System.Net.ServicePointManager]::ServerCertificateValidationCallback
    try {
        if ($UseHttps) {
            [System.Net.ServicePointManager]::ServerCertificateValidationCallback = { $true }
        }
        $req = [System.Net.HttpWebRequest]::Create($url)
        $req.Method = "GET"
        $req.Timeout = $TimeoutMs
        $req.ReadWriteTimeout = $TimeoutMs
        $req.Proxy = $null
        $resp = $req.GetResponse()
        try {
            $status = [int]$resp.StatusCode
            return ($status -ge 200 -and $status -lt 300)
        } finally {
            $resp.Close()
        }
    } catch {
        return $false
    } finally {
        if ($UseHttps) {
            [System.Net.ServicePointManager]::ServerCertificateValidationCallback = $prevCallback
        }
    }
}

$saved = $null
$isReset = [bool]$ResetConfig
if (-not $isReset -and (Test-Path -LiteralPath $ConfigPath)) {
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
    $savedFallbacks = Get-ConfigValue $saved "fallbackIps"
    $savedToken = [string](Get-ConfigValue $saved "token")
    $savedName = [string](Get-ConfigValue $saved "name")
    $savedPort = Get-ConfigValue $saved "port"
    $savedHttps = Get-ConfigValue $saved "https"
    $savedStun = [string](Get-ConfigValue $saved "stun")
    if ([string]::IsNullOrWhiteSpace($ServerIp) -and -not [string]::IsNullOrWhiteSpace($savedIp)) { $ServerIp = $savedIp }
    if ($FallbackIps.Count -eq 0 -and $null -ne $savedFallbacks) {
        $fb = New-Object System.Collections.Generic.List[string]
        foreach ($item in @($savedFallbacks)) {
            $t = ([string]$item).Trim()
            if (-not [string]::IsNullOrWhiteSpace($t) -and -not $fb.Contains($t)) { $fb.Add($t) }
        }
        $FallbackIps = @($fb)
    }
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
if ($isReset -or [string]::IsNullOrWhiteSpace($ServerIp) -or [string]::IsNullOrWhiteSpace($Token)) {
    Write-Host ""
    Write-Host ("=" * 64) -ForegroundColor Cyan
    Write-Host " CampusDesk — Connect to Hub (One-Time Setup)" -ForegroundColor Cyan
    Write-Host " CampusDesk — 连接中心机（首次配置，仅需一次）" -ForegroundColor DarkGray
    Write-Host ("=" * 64) -ForegroundColor Cyan
    Write-Host " Enter the Hub details below. They are saved to hub_config.json"
    Write-Host " so future launches need zero typing."
    Write-Host ""
    $curIpDefault = if (-not [string]::IsNullOrWhiteSpace($ServerIp)) { $ServerIp } elseif (-not [string]::IsNullOrWhiteSpace($DefaultHubIp)) { $DefaultHubIp } else { "" }
    if ($isReset -or [string]::IsNullOrWhiteSpace($ServerIp)) {
        $ServerIp = Read-PromptValue -Prompt " 1) Hub Server IP (e.g. 114.214.197.80)" -DefaultValue $curIpDefault
    } else {
        Write-Host (" 1) Hub Server IP : {0}" -f $ServerIp)
    }
    if ($isReset -or [string]::IsNullOrWhiteSpace($Token)) {
        Write-Host "    (find the token in Hub logs\.campusdesk_token or the pairing URL)"
        $Token = Read-PromptValue -Prompt " 2) Hub Server Token" -DefaultValue $Token
    } else {
        Write-Host " 2) Hub Server Token : (provided)"
    }
    $curNameDefault = if (-not [string]::IsNullOrWhiteSpace($Name)) { $Name } else { [string]$env:COMPUTERNAME }
    if ($isReset -or [string]::IsNullOrWhiteSpace($Name)) {
        $Name = Read-PromptValue -Prompt " 3) Display Name for this PC" -DefaultValue $curNameDefault
    } else {
        Write-Host (" 3) Display Name : {0}" -f $Name)
    }
    $prompted = $true
}

$ServerIp = ([string]$ServerIp).Trim()
$Token = ([string]$Token).Trim()
$Name = ([string]$Name).Trim()
if ([string]::IsNullOrWhiteSpace($Name)) {
    $Name = [string]$env:COMPUTERNAME
}

if ([string]::IsNullOrWhiteSpace($ServerIp) -or [string]::IsNullOrWhiteSpace($Token)) {
    Write-Host "[CampusDesk] ERROR: Hub Server IP and Token are required." -ForegroundColor Red
    Write-Host "[CampusDesk] 错误：需要中心机 IP 和 Token。"
    exit 1
}

if ($prompted -or $isReset -or -not (Test-Path -LiteralPath $ConfigPath)) {
    try {
        $configJson = [PSCustomObject]@{
            serverIp    = $ServerIp
            fallbackIps = @($FallbackIps)
            token       = $Token
            name        = $Name
            port        = $Port
            https       = [bool]$Https
            stun        = $Stun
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

# Build ordered candidate list: primary IP first, then fallback IPs (e.g. Tailscale).
$candidates = New-Object System.Collections.Generic.List[string]
$candidates.Add($ServerIp)
foreach ($fb in @($FallbackIps)) {
    $t = ([string]$fb).Trim()
    if (-not [string]::IsNullOrWhiteSpace($t) -and -not $candidates.Contains($t)) {
        $candidates.Add($t)
    }
}

$selectedIp = $ServerIp
$reachable = $false
foreach ($cand in $candidates) {
    Write-Host ("[CampusDesk] Checking Hub {0}:{1} ..." -f $cand, $Port) -ForegroundColor DarkGray
    if (Test-HubHealth -Ip $cand -HubPort $Port -UseHttps ([bool]$Https)) {
        $selectedIp = $cand
        $reachable = $true
        if ($cand -ne $ServerIp) {
            Write-Host ("[CampusDesk] Primary {0} unreachable -> auto-switched to {1} (OK)" -f $ServerIp, $cand) -ForegroundColor Green
        } else {
            Write-Host ("[CampusDesk] Hub reachable at {0}:{1} (OK)" -f $cand, $Port) -ForegroundColor Green
        }
        break
    }
}

if (-not $reachable) {
    Write-Host ""
    Write-Host ("=" * 64) -ForegroundColor Yellow
    Write-Host " [WARN] None of the Hub addresses responded to /api/health:" -ForegroundColor Yellow
    Write-Host ("        Tried: {0}" -f (($candidates | ForEach-Object { "{0}:{1}" -f $_, $Port }) -join ", ")) -ForegroundColor Yellow
    Write-Host " 1) 请确认中心机（工位机）已启动 CampusDesk（右下角有托盘图标）。" -ForegroundColor Yellow
    Write-Host " 2) 如果当前在宿舍/校外网段，请确认本机已登录 Tailscale。" -ForegroundColor Yellow
    Write-Host " 3) 如需修改中心机 IP 或 Token，请双击 Reset_Config.bat。" -ForegroundColor Yellow
    Write-Host ("=" * 64) -ForegroundColor Yellow
    Write-Host " Continuing to launch host with automatic retry..." -ForegroundColor DarkGray
    Write-Host ""
}

$hostPart = Format-UrlHost $selectedIp
$scheme = if ($Https) { "wss" } else { "ws" }
$wsUrl = "{0}://{1}:{2}/ws" -f $scheme, $hostPart, $Port

$hostArgs = @(
    "--server", $wsUrl,
    "--token", $Token,
    "--mode", $Mode,
    "--name", $Name
)
if ($Bitrate -gt 0) {
    $hostArgs += @("--bitrate", [string]$Bitrate)
}
if (-not [string]::IsNullOrWhiteSpace($Stun)) {
    $hostArgs += @("--stun", $Stun)
}
if ($Https) {
    $hostArgs += @("--insecure-tls")
}

Write-Host ("[CampusDesk] Connecting as '{0}' -> {1} ..." -f $Name, $wsUrl) -ForegroundColor Cyan
& $HostExe @hostArgs
$code = $LASTEXITCODE
if ($code -eq 2) {
    Write-Host "[CampusDesk] CampusDesk is already running on this PC (check the system tray icon)." -ForegroundColor Yellow
} elseif ($code -eq 0) {
    Write-Host "[CampusDesk] Exited cleanly." -ForegroundColor Cyan
}
exit $code
'@

$ConnectHelper = $ConnectHelper.Replace("__DEFAULT_HUB_IP__", $DefaultHubIp)

$ConnectBat = @(
    "@echo off",
    "title CampusDesk - Connect to Hub",
    "cd /d ""%~dp0""",
    "powershell -NoProfile -ExecutionPolicy Bypass -File ""%~dp0connect_to_hub.ps1"" %*",
    "if %ERRORLEVEL% EQU 2 (",
    "    echo.",
    "    pause",
    "    exit /b 0",
    ")",
    "if errorlevel 1 (",
    "    echo.",
    "    echo [CampusDesk] Exited with error code %ERRORLEVEL%.",
    "    pause",
    ")"
) -join "`r`n"
$ConnectBat = $ConnectBat + "`r`n"

$ResetBat = @(
    "@echo off",
    "title CampusDesk - Reset Hub Config",
    "cd /d ""%~dp0""",
    "powershell -NoProfile -ExecutionPolicy Bypass -File ""%~dp0connect_to_hub.ps1"" -ResetConfig %*",
    "if errorlevel 1 (",
    "    echo.",
    "    pause",
    ")"
) -join "`r`n"
$ResetBat = $ResetBat + "`r`n"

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

$QuickGuideLines = @(
    "CampusDesk 便携版 — 使用说明",
    "================================================================",
    "",
    "【最省事用法：挂到中心机（工位机）— 零依赖、无需 Python】",
    "1. 先把整个压缩包完整解压到一个普通文件夹（不要在压缩包预览里直接双击）。",
    "2. 确保中心机（工位机）已经开启 CampusDesk（右下角有托盘图标）。",
    "3. 直接双击 Connect_to_Hub.bat：",
    $(if ($Preconfigure) {
        "   - 本包已预置中心机地址 (" + $PreconfigPrimaryIp + $(if ($PreconfigFallbackIps.Count -gt 0) { "，备用 " + ($PreconfigFallbackIps -join ", ") } else { "" }) + ") 与 Token，双击即可零输入自动连接！"
    } else {
        "   - 首次运行会提示输入中心机 IP、Token 和本机显示名称，之后自动保存到 hub_config.json，以后双击零输入。"
    })
)
if ($Preconfigure) {
    if ($PreconfigTokenKind -eq "host-only") {
        $QuickGuideLines += "   - Token: 内置受限 HOST-ONLY 令牌（restricted HOST-ONLY token embedded — safe for lab/shared PCs, CANNOT log into web UI or control your Hub PC!）"
    } else {
        $QuickGuideLines += "   - Token: 内置主令牌 (master) — 可完全访问中心机，切勿公开分享此压缩包 / do NOT share publicly!"
    }
}
$QuickGuideLines += @(
    "   - 如主地址不通且已配置 Tailscale 备用地址，脚本会自动无缝切换。",
    "   - 看到 'signaling: registered as host ...' 后，回到平板/笔记本打开中心机网页，在 ONLINE HOSTS 列表里直接点这台电脑即可控制。",
    "",
    "【修改配置 / 重置 Token】",
    "- 双击 Reset_Config.bat 可重新填写中心机 IP、Token 和设备名（也可直接用记事本编辑 hub_config.json）。",
    "",
    "【独立运行（不依赖中心机，需要本机安装 Python 3.10+）】",
    "- 仅在不想开中心机时使用：先装依赖并放行防火墙，再双击 Start_Standalone.bat。"
)
$QuickGuide = ($QuickGuideLines -join "`r`n") + "`r`n"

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

    foreach ($f in @("main.py", "turn_server.py", "gen_cert.py", "requirements.txt")) {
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
    [System.IO.File]::WriteAllText((Join-Path $StageDir "Reset_Config.bat"), $ResetBat, $ascii)
    [System.IO.File]::WriteAllText((Join-Path $StageDir "Start_Standalone.bat"), $StandaloneBat, $ascii)
    [System.IO.File]::WriteAllText((Join-Path $StageDir "使用说明_README.txt"), $QuickGuide, $utf8Bom)

    if ($Preconfigure) {
        $preconfigJson = [PSCustomObject]@{
            serverIp    = $PreconfigPrimaryIp
            fallbackIps = @($PreconfigFallbackIps)
            token       = $PreconfigToken
            name        = ""
            port        = $HubPort
            https       = [bool]$HubHttps
            stun        = ""
        } | ConvertTo-Json
        [System.IO.File]::WriteAllText((Join-Path $StageDir "hub_config.json"), $preconfigJson, $utf8NoBom)
    }

    $zipParent = Split-Path -Parent $ZipPath
    if (-not [string]::IsNullOrWhiteSpace($zipParent) -and -not (Test-Path -LiteralPath $zipParent)) {
        New-Item -ItemType Directory -Path $zipParent -Force | Out-Null
    }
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
if ($Preconfigure) {
    Write-Host " CampusDesk PRECONFIGURED portable package ready (LOCAL ONLY)" -ForegroundColor Green
} else {
    Write-Host " CampusDesk portable package ready" -ForegroundColor Green
}
Write-Host (" Zip  : {0}" -f $ZipPath)
Write-Host (" Size : {0} MB" -f $sizeMb)
if ($Preconfigure) {
    Write-Host (" Hub  : {0}:{1} (https={2})" -f $PreconfigPrimaryIp, $HubPort, [bool]$HubHttps)
    if ($PreconfigFallbackIps.Count -gt 0) {
        Write-Host (" Auto-fallback: {0}" -f ($PreconfigFallbackIps -join ", "))
    }
    if ($PreconfigTokenKind -eq "host-only") {
        Write-Host " Token: <restricted HOST-ONLY token embedded — safe for lab/shared PCs, CANNOT log into web UI or control your Hub PC!>" -ForegroundColor Green
    } elseif ($PreconfigTokenKind -eq "master") {
        Write-Host " Token: <embedded MASTER token from logs\.campusdesk_token — grants full access, do NOT share publicly!>" -ForegroundColor Yellow
    } else {
        Write-Host " Token: <explicit -HubToken embedded — do NOT upload this zip publicly!>" -ForegroundColor Yellow
    }
}
Write-Host ("=" * 64) -ForegroundColor Cyan
Write-Host ""
if ($Preconfigure) {
    Write-Host " Copy this zip to Xu / dorm PC, extract, and double-click:" -ForegroundColor Green
    Write-Host "   Connect_to_Hub.bat  (ZERO typing! Auto-switches to Tailscale if LAN is unreachable)" -ForegroundColor Cyan
    Write-Host "   Reset_Config.bat    (double-click if you ever want to change IP / Token / Name)" -ForegroundColor DarkGray
} else {
    Write-Host " Extract the zip on the target Windows PC, then double-click:" -ForegroundColor Green
    Write-Host ""
    Write-Host " A) Connect_to_Hub.bat  — connect to an existing hub (no Python needed):" -ForegroundColor Cyan
    Write-Host "    First run asks once for Hub IP, Token and Display Name;"
    Write-Host "    they are saved to hub_config.json so later double-clicks need zero typing."
    Write-Host '    CLI override: powershell -ExecutionPolicy Bypass -File .\connect_to_hub.ps1 -ServerIp <hub-IP> -Token <token> -Name "My PC"'
    Write-Host '    (add -Port 8443 -Https when the hub uses TLS, or run Reset_Config.bat to reconfigure)'
    Write-Host ""
    Write-Host " B) Start_Standalone.bat  — run this PC as a standalone host (requires Python 3.10+ once):" -ForegroundColor Cyan
    Write-Host "    python -m venv .venv"
    Write-Host "    .\.venv\Scripts\python.exe -m pip install -r server\requirements.txt"
    Write-Host "    powershell -ExecutionPolicy Bypass -File .\scripts\setup_firewall.ps1"
    Write-Host "    (then double-click Start_Standalone.bat)"
}
Write-Host ""
if (-not $Preconfigure -and -not [string]::IsNullOrWhiteSpace($DefaultHubIp)) {
    Write-Host (" Pre-filled Hub IP in Connect_to_Hub.bat first-run prompt: {0}" -f $DefaultHubIp) -ForegroundColor DarkGray
    Write-Host ""
}
