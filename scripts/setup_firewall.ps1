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

Write-Host ""
Write-Host ("[CampusDesk] Created inbound ALLOW rule: {0}" -f $ruleName) -ForegroundColor Green
Write-Host ("            Port    : TCP {0}" -f $Port)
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
