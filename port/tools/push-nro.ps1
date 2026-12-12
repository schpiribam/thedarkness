<#
.SYNOPSIS
    Copies TheDarkness.nro to sdmc:/switch/TheDarkness over MTP and verifies it.

.DESCRIPTION
    DBI's MTP responder exposes the SD card without a card reader, but its shell
    folder reports every item as 0 bytes, so a size check proves nothing. This
    script copies the NRO, then copies it back and compares SHA-256. It retries
    the readback (an MTP transfer is asynchronous and the console may still be
    flushing the write) until the bytes match or the timeout expires.

.EXAMPLE
    powershell -File port/tools/push-nro.ps1
#>
[CmdletBinding()]
param(
    [string]$Source,
    [string]$RemoteName = 'TheDarkness.nro',
    [int]$TimeoutSeconds = 900
)

$ErrorActionPreference = 'Stop'

# $PSScriptRoot is not reliable inside a param block on Windows PowerShell 5.1.
if (-not $Source) {
    $Source = Join-Path (Split-Path -Parent $PSScriptRoot) '..\build_nro\TheDarkness.nro'
}

$Source = (Resolve-Path $Source).Path
$expectedSize = (Get-Item $Source).Length
$expectedHash = (Get-FileHash $Source -Algorithm SHA256).Hash.ToLower()
"source: $Source"
"        $expectedSize bytes, sha256 $expectedHash"

# WPD folder items have an empty Path, so navigation always goes through
# GetFolder on the parent item; parse names never work here.
function Get-MtpFolder([string[]]$PathParts) {
    $shell = New-Object -ComObject Shell.Application
    $device = @($shell.Namespace(0x11).Items() | Where-Object { $_.Name -eq 'Switch' })
    if ($device.Count -eq 0) {
        throw 'MTP device "Switch" not found. Start DBI MTP mode first.'
    }
    $folder = $device[0].GetFolder
    foreach ($part in $PathParts) {
        $item = @($folder.Items() | Where-Object { $_.Name -eq $part })
        if ($item.Count -eq 0) {
            throw "MTP path component not found: $part"
        }
        $folder = $item[0].GetFolder
    }
    return $folder
}

function Copy-MtpToFile($folder, [string]$name, [string]$target) {
    if (Test-Path $target) { Remove-Item $target -Force }
    $item = @($folder.Items() | Where-Object { $_.Name -eq $name })
    if ($item.Count -eq 0) { return $false }
    $shell = New-Object -ComObject Shell.Application
    $shell.Namespace((Split-Path -Parent $target)).CopyHere($item[0], 1556)
    $lastSize = -1
    $stable = 0
    for ($i = 0; $i -lt 240; $i++) {
        Start-Sleep -Seconds 2
        if (-not (Test-Path $target)) { continue }
        $size = (Get-Item $target).Length
        if ($size -eq $lastSize) { $stable++ } else { $stable = 0; $lastSize = $size }
        if ($stable -ge 3) { break }
    }
    return (Test-Path $target)
}

$remote = Get-MtpFolder @('1: SD Card', 'switch', 'TheDarkness')
$shell = New-Object -ComObject Shell.Application
$sourceDirectory = Split-Path -Parent $Source
$sourceItem = $shell.Namespace($sourceDirectory).ParseName((Split-Path -Leaf $Source))
if (-not $sourceItem) { throw "cannot open $Source" }

"copying to MTP Switch / 1: SD Card / switch / TheDarkness / $RemoteName"
$remote.CopyHere($sourceItem, 1556)

$readbackDirectory = Join-Path $env:TEMP 'darkness-nro-readback'
New-Item -ItemType Directory -Force $readbackDirectory | Out-Null
$readback = Join-Path $readbackDirectory $RemoteName

$deadline = (Get-Date).AddSeconds($TimeoutSeconds)
$attempt = 0
while ((Get-Date) -lt $deadline) {
    $attempt++
    Start-Sleep -Seconds 5
    if (-not (Copy-MtpToFile $remote $RemoteName $readback)) { continue }
    $size = (Get-Item $readback).Length
    $hash = (Get-FileHash $readback -Algorithm SHA256).Hash.ToLower()
    "readback ${attempt}: $size bytes, sha256 $hash"
    if ($size -eq $expectedSize -and $hash -eq $expectedHash) {
        "verified: $RemoteName matches the local build"
        exit 0
    }
}

throw "readback did not match within $TimeoutSeconds s ($attempt attempts)"
