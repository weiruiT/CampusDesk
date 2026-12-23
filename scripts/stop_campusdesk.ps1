#Requires -Version 5.1
<#
.SYNOPSIS
    Inspect or stop running CampusDesk processes on Windows (PowerShell 5.1+).

.DESCRIPTION
    Finds the C++ host (campusdesk_host*.exe) and the Python signaling server
    (python*.exe running server\main.py) and either lists them or stops them.

.PARAMETER Status
    Only inspect and print the running CampusDesk PIDs without stopping them.

.EXAMPLE
    .\scripts\stop_campusdesk.ps1 -Status

.EXAMPLE
    .\scripts\stop_campusdesk.ps1
#>
[CmdletBinding()]
param(
    [switch]$Status
)

Set-StrictMode -Version 2.0
$ErrorActionPreference = "Stop"

function Get-CampusDeskProcesses {
    $results = @()
    try {
        $all = Get-CimInstance -ClassName Win32_Process -ErrorAction Stop
    } catch {
        $all = @()
    }
    foreach ($p in $all) {
        $name = [string]$p.Name
        $cmd = ""
        if ($null -ne $p.CommandLine) {
            $cmd = [string]$p.CommandLine
        }
        $isHost = $name -like "campusdesk_host*"
        $isServer = ($name -like "python*") -and ($cmd -like "*server\main.py*")
        if ($isHost -or $isServer) {
            $role = if ($isHost) { "Host" } else { "Signaling Server" }
            $startText = "unknown"
            try {
                $proc = Get-Process -Id $p.ProcessId -ErrorAction Stop
                if ($null -ne $proc.StartTime) {
                    $startText = $proc.StartTime.ToString("yyyy-MM-dd HH:mm:ss")
                }
            } catch {
                $startText = "unknown"
            }
            $results += [PSCustomObject]@{
                PID         = [int]$p.ProcessId
                ProcessName = $name
                StartTime   = $startText
                Role        = $role
            }
        }
    }
    return $results
}

$found = @(Get-CampusDeskProcesses)

if ($found.Count -eq 0) {
    Write-Host "CampusDesk is NOT running." -ForegroundColor Green
    exit 0
}

Write-Host ("[CampusDesk] Running processes ({0}):" -f $found.Count) -ForegroundColor Cyan
$found | Sort-Object -Property Role, PID | Format-Table -AutoSize PID, ProcessName, StartTime, Role | Out-String -Width 200 | Write-Host

if ($Status) {
    exit 0
}

foreach ($item in $found) {
    try {
        Stop-Process -Id $item.PID -Force -ErrorAction Stop
    } catch {
        Write-Host ("[CampusDesk] Could not stop PID {0} ({1}): {2}" -f $item.PID, $item.Role, $_.Exception.Message) -ForegroundColor Yellow
    }
}

Write-Host "All CampusDesk processes stopped." -ForegroundColor Green
exit 0
