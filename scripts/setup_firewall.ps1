#Requires -Version 5.1
<#
.SYNOPSIS
    CampusDesk optional firewall hardening (PowerShell 5.1+).

.DESCRIPTION
    Restricts inbound TCP port (default 8080) to the campus LAN and Tailscale
    subnets using an explicit INBOUND ALLOW rule. Never creates a blanket
    Block/Any rule (Windows Firewall Block overrides Allow and would lock out
    the local machine). Also warns about existing broad Python allow rules.

.PARAMETER Port
    Inbound TCP port to scope (default: 8080).

.PARAMETER StunPort
    Inbound UDP port for the built-in STUN server (default: 3478; 0 to skip).

.PARAMETER TurnMinPort
    First inbound UDP port of the built-in TURN relay range (default: 50000;
    set both TurnMinPort and TurnMaxPort to 0 to skip the TURN relay rule).

.PARAMETER TurnMaxPort
    Last inbound UDP port of the built-in TURN relay range (default: 50031).

.PARAMETER Remove
    Remove all CampusDesk-* firewall rules created by this script.

.PARAMETER AllowedSubnets
    RemoteAddress list for the inbound allow rule.

.EXAMPLE
    .\scripts\setup_firewall.ps1

.EXAMPLE
    .\scripts\setup_firewall.ps1 -Remove
#>
[CmdletBinding()]
param(
    [int]$Port = 8080,
    [int]$StunPort = 3478,
    [int]$TurnMinPort = 50000,
    [int]$TurnMaxPort = 50031,
    [switch]$Remove,
    [string[]]$AllowedSubnets = @(
        "127.0.0.1",
        "::1",
        "114.214.0.0/16",
        "210.45.0.0/16",
        "2001:da8:d800::/48",
        "100.64.0.0/10",
        "fd7a:115c:a1e0::/48",
        "LocalSubnet"
    )
)

Set-StrictMode -Version 2.0
$ErrorActionPreference = "Stop"

if ($Port -lt 1 -or $Port -gt 65535) {
    Write-Host ("[ERROR] Invalid -Port {0} (expected 1..65535)." -f $Port) -ForegroundColor Red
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

# ---------------------------------------------------------------------------
# Require Administrator
# ---------------------------------------------------------------------------
$identity = [Security.Principal.WindowsIdentity]::GetCurrent()
$principal = New-Object Security.Principal.WindowsPrincipal($identity)
$isAdmin = $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $isAdmin) {
    Write-Host "[CampusDesk] 需要管理员权限：请右键点击 Windows PowerShell，选择“以管理员身份运行”，然后重新执行本脚本。" -ForegroundColor Red
    Write-Host "[CampusDesk] Administrator required: right-click Windows PowerShell -> `"Run as Administrator`", then run:" -ForegroundColor Red
    Write-Host "    .\scripts\setup_firewall.ps1" -ForegroundColor Yellow
    exit 1
}

# ---------------------------------------------------------------------------
# Remove existing CampusDesk-* rules
# ---------------------------------------------------------------------------
$existing = @()
try {
    $existing = @(Get-NetFirewallRule -DisplayName "CampusDesk-*" -ErrorAction SilentlyContinue)
} catch {
    $existing = @()
}
foreach ($rule in $existing) {
    $ruleName = [string]$rule.DisplayName
    try {
        Remove-NetFirewallRule -Name $rule.Name -ErrorAction SilentlyContinue
        Write-Host ("[CampusDesk] Removed existing rule: {0}" -f $ruleName) -ForegroundColor DarkGray
    } catch {
        Write-Host ("[WARN] Could not remove rule {0}: {1}" -f $ruleName, $_.Exception.Message) -ForegroundColor Yellow
    }
}

if ($Remove) {
    Write-Host "[CampusDesk] All CampusDesk-* firewall rules removed." -ForegroundColor Green
    Write-Host "[CampusDesk] Windows Firewall is back to its default behaviour for this port." -ForegroundColor Green
    exit 0
}

# ---------------------------------------------------------------------------
# Create scoped inbound allow rule
# ---------------------------------------------------------------------------
$ruleName = "CampusDesk-Signaling-Allow-$Port"
$effectiveSubnets = @($AllowedSubnets)
$created = $false
$lastErr = $null
for ($attempt = 0; $attempt -lt 3; $attempt++) {
    try {
        New-NetFirewallRule -DisplayName $ruleName `
            -Description "CampusDesk: allow inbound TCP $Port from campus LAN and Tailscale only" `
            -Direction Inbound `
            -Protocol TCP `
            -LocalPort $Port `
            -Action Allow `
            -RemoteAddress $effectiveSubnets `
            -Profile Any -ErrorAction Stop | Out-Null
        $created = $true
        break
    } catch {
        $lastErr = $_
        if ($attempt -eq 0) {
            $effectiveSubnets = @($effectiveSubnets | Where-Object { $_ -ne "::1" })
        } elseif ($attempt -eq 1) {
            $effectiveSubnets = @($effectiveSubnets | Where-Object { $_ -ne "127.0.0.1" -and $_ -ne "::1" })
        } else {
            break
        }
    }
}
if (-not $created) {
    $msg = ""
    if ($null -ne $lastErr) { $msg = $lastErr.Exception.Message }
    Write-Host ("[ERROR] Failed to create firewall rule {0}: {1}" -f $ruleName, $msg) -ForegroundColor Red
    exit 1
}
if ($effectiveSubnets.Count -ne $AllowedSubnets.Count) {
    Write-Host "[CampusDesk] Note: Windows Firewall rejected IPv6 loopback (::1) as RemoteAddress on this build; it was skipped." -ForegroundColor DarkYellow
    Write-Host "            Loopback traffic is already handled locally and is not blocked by this rule." -ForegroundColor DarkYellow
}

# ---------------------------------------------------------------------------
# Create scoped inbound UDP allow rule for built-in STUN
# ---------------------------------------------------------------------------
$stunRuleName = "CampusDesk-Stun-Allow-$StunPort"
$stunRuleCreated = $false
if ($StunPort -gt 0) {
    $udpSubnets = @($effectiveSubnets)
    $udpLastErr = $null
    for ($attempt = 0; $attempt -lt 3; $attempt++) {
        try {
            New-NetFirewallRule -DisplayName $stunRuleName `
                -Description "CampusDesk: allow inbound UDP $StunPort (STUN/TURN) from campus LAN and Tailscale only" `
                -Direction Inbound `
                -Protocol UDP `
                -LocalPort $StunPort `
                -Action Allow `
                -RemoteAddress $udpSubnets `
                -Profile Any -ErrorAction Stop | Out-Null
            $stunRuleCreated = $true
            break
        } catch {
            $udpLastErr = $_
            if ($attempt -eq 0) {
                $udpSubnets = @($udpSubnets | Where-Object { $_ -ne "::1" })
            } elseif ($attempt -eq 1) {
                $udpSubnets = @($udpSubnets | Where-Object { $_ -ne "127.0.0.1" -and $_ -ne "::1" })
            } else {
                break
            }
        }
    }
    if (-not $stunRuleCreated) {
        $msg = ""
        if ($null -ne $udpLastErr) { $msg = $udpLastErr.Exception.Message }
        Write-Host ("[ERROR] Failed to create firewall rule {0}: {1}" -f $stunRuleName, $msg) -ForegroundColor Red
        exit 1
    }
}

# ---------------------------------------------------------------------------
# Create scoped inbound UDP allow rule for built-in TURN relay range
# ---------------------------------------------------------------------------
$turnRuleName = "CampusDesk-Turn-Relay-Allow-$TurnMinPort-$TurnMaxPort"
$turnRuleCreated = $false
if ($StunPort -gt 0 -and $TurnMinPort -gt 0) {
    $turnSubnets = @($effectiveSubnets)
    $turnLastErr = $null
    $turnPortRange = "{0}-{1}" -f $TurnMinPort, $TurnMaxPort
    for ($attempt = 0; $attempt -lt 3; $attempt++) {
        try {
            New-NetFirewallRule -DisplayName $turnRuleName `
                -Description "CampusDesk: allow inbound UDP $turnPortRange (TURN relay) from campus LAN and Tailscale only" `
                -Direction Inbound `
                -Protocol UDP `
                -LocalPort $turnPortRange `
                -Action Allow `
                -RemoteAddress $turnSubnets `
                -Profile Any -ErrorAction Stop | Out-Null
            $turnRuleCreated = $true
            break
        } catch {
            $turnLastErr = $_
            if ($attempt -eq 0) {
                $turnSubnets = @($turnSubnets | Where-Object { $_ -ne "::1" })
            } elseif ($attempt -eq 1) {
                $turnSubnets = @($turnSubnets | Where-Object { $_ -ne "127.0.0.1" -and $_ -ne "::1" })
            } else {
                break
            }
        }
    }
    if (-not $turnRuleCreated) {
        $msg = ""
        if ($null -ne $turnLastErr) { $msg = $turnLastErr.Exception.Message }
        Write-Host ("[ERROR] Failed to create firewall rule {0}: {1}" -f $turnRuleName, $msg) -ForegroundColor Red
        exit 1
    }
}

Write-Host ""
Write-Host ("[CampusDesk] Created inbound ALLOW rule: {0}" -f $ruleName) -ForegroundColor Green
if ($stunRuleCreated) {
    Write-Host ("[CampusDesk] Created inbound ALLOW rule: {0}" -f $stunRuleName) -ForegroundColor Green
}
if ($turnRuleCreated) {
    Write-Host ("[CampusDesk] Created inbound ALLOW rule: {0}" -f $turnRuleName) -ForegroundColor Green
}
$portTexts = @("TCP {0}" -f $Port)
if ($StunPort -gt 0) {
    $portTexts += "UDP {0} (STUN/TURN)" -f $StunPort
}
if ($turnRuleCreated) {
    $portTexts += "UDP {0}-{1} (TURN Relay)" -f $TurnMinPort, $TurnMaxPort
}
Write-Host ("            Ports   : {0}" -f ($portTexts -join ", "))
Write-Host ("            Profile : Any")
Write-Host "            Allowed remote addresses:"
foreach ($subnet in $effectiveSubnets) {
    Write-Host ("              - {0}" -f $subnet)
}
Write-Host ""

# ---------------------------------------------------------------------------
# Warn about broad existing Python allow rules
# ---------------------------------------------------------------------------
$broadPython = @()
try {
    $inboundAllow = @(Get-NetFirewallRule -Direction Inbound -Action Allow -Enabled True -ErrorAction SilentlyContinue)
    foreach ($rule in $inboundAllow) {
        $appFilter = $rule | Get-NetFirewallApplicationFilter -ErrorAction SilentlyContinue
        if ($null -eq $appFilter) { continue }
        $program = [string]$appFilter.Program
        if ($program -notmatch "(?i)(python|uvicorn)") { continue }
        $addrFilter = $rule | Get-NetFirewallAddressFilter -ErrorAction SilentlyContinue
        if ($null -eq $addrFilter) { continue }
        $isAny = $false
        foreach ($addr in @($addrFilter.RemoteAddress)) {
            if ([string]$addr -match "(?i)^any$") { $isAny = $true }
        }
        if ($isAny) {
            $broadPython += [PSCustomObject]@{
                DisplayName = [string]$rule.DisplayName
                Program     = $program
            }
        }
    }
} catch {
    # Best-effort inspection only.
}

if ($broadPython.Count -gt 0) {
    Write-Host "[WARN] Found existing enabled inbound ALLOW rules for Python with RemoteAddress = Any." -ForegroundColor Yellow
    Write-Host "       These rules can still let external IPs reach port $Port regardless of the CampusDesk rule." -ForegroundColor Yellow
    foreach ($item in $broadPython) {
        Write-Host ("  Rule     : {0}" -f $item.DisplayName) -ForegroundColor Yellow
        Write-Host ("  Program  : {0}" -f $item.Program) -ForegroundColor DarkYellow
        Write-Host ("  Scope it : Set-NetFirewallRule -DisplayName '{0}' -RemoteAddress LocalSubnet" -f $item.DisplayName) -ForegroundColor DarkYellow
        Write-Host ("  Or disable: Disable-NetFirewallRule -DisplayName '{0}'" -f $item.DisplayName) -ForegroundColor DarkYellow
    }
    Write-Host "       Review these rules before exposing the port on untrusted networks." -ForegroundColor Yellow
    Write-Host ""
} else {
    Write-Host "[CampusDesk] No broad Python/uvicorn RemoteAddress=Any allow rules detected." -ForegroundColor Green
    Write-Host ""
}

# ---------------------------------------------------------------------------
# Summary / verify / undo
# ---------------------------------------------------------------------------
Write-Host "Verify rules :" -ForegroundColor Cyan
Write-Host "  Get-NetFirewallRule -DisplayName 'CampusDesk-*'"
Write-Host "  Get-NetFirewallRule -DisplayName 'CampusDesk-*' | Get-NetFirewallAddressFilter"
Write-Host "Undo / remove:" -ForegroundColor Cyan
Write-Host "  .\scripts\setup_firewall.ps1 -Remove"
Write-Host ""
Write-Host "[CampusDesk] Done." -ForegroundColor Green
exit 0
