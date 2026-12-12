<#
.SYNOPSIS
    Pulls darkness.log/.raw/.heartbeat off the SD card over MTP into a run folder.
.DESCRIPTION
    Same WPD navigation as pull-sd-log.ps1 but for all three channels at once.
#>
[CmdletBinding()]
param(
    [string]$Destination = (Join-Path (Split-Path -Parent (Split-Path -Parent $PSScriptRoot)) 'build_nro\logs\telem66')
)

$ErrorActionPreference = 'Stop'

function Get-MtpFolder([string[]]$PathParts) {
    $shell = New-Object -ComObject Shell.Application
    $device = @($shell.Namespace(0x11).Items() | Where-Object { $_.Name -eq 'Switch' })
    if ($device.Count -eq 0) { throw 'MTP device "Switch" not found' }
    $folder = $device[0].GetFolder
    foreach ($part in $PathParts) {
        $item = @($folder.Items() | Where-Object { $_.Name -eq $part })
        if ($item.Count -eq 0) { throw "MTP path component not found: $part" }
        $folder = $item[0].GetFolder
    }
    return $folder
}

function Copy-MtpToFile($folder, [string]$name, [string]$target) {
    $item = @($folder.Items() | Where-Object { $_.Name -eq $name })
    if ($item.Count -eq 0) { Write-Error "MTP item not found: $name"; return $false }
    $directory = Split-Path -Parent $target
    New-Item -ItemType Directory -Force -Path $directory | Out-Null
    if (Test-Path $target) { Remove-Item $target -Force }
    $shell = New-Object -ComObject Shell.Application
    $shell.Namespace($directory).CopyHere($item[0], 1556)
    $lastSize = -1
    $stable = 0
    for ($i = 0; $i -lt 240; $i++) {
        Start-Sleep -Seconds 1
        if (-not (Test-Path $target)) { continue }
        $size = (Get-Item $target).Length
        if ($size -eq $lastSize) { $stable++ } else { $stable = 0; $lastSize = $size }
        if ($stable -ge 3 -and $size -gt 0) { return $true }
    }
    return ((Test-Path $target) -and (Get-Item $target).Length -gt 0)
}

New-Item -ItemType Directory -Force -Path $Destination | Out-Null
$folder = Get-MtpFolder @('1: SD Card', 'switch', 'TheDarkness')
foreach ($name in @('darkness.log', 'darkness.raw', 'darkness.heartbeat')) {
    $target = Join-Path $Destination $name
    if (Copy-MtpToFile $folder $name $target) {
        "copied $name -> $target ($((Get-Item $target).Length) bytes)"
    } else {
        "FAILED $name"
    }
}
