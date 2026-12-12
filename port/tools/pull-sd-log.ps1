<#
.SYNOPSIS
    Copies the port's log (and optionally Atmosphere crash reports) off the SD card.

.DESCRIPTION
    The NRO mirrors its console output into sdmc:/switch/TheDarkness/darkness.log,
    flushed on every write, so the file holds the log right up to a crash. This
    script pulls it back without a card reader:

      * if the SD card is mounted as a drive letter, it copies from there;
      * otherwise it goes through MTP, which is what DBI's "SD Card" responder
        exposes when the console is on USB.

    WPD folder items report an empty path and often a zero size, so the MTP path
    navigates with GetFolder only and waits for the local copy to stop growing
    instead of trusting the reported size.

    By default the script also prints the log, so the whole round trip is one
    command.

.EXAMPLE
    powershell -File port/tools/pull-sd-log.ps1

.EXAMPLE
    powershell -File port/tools/pull-sd-log.ps1 -CrashReports
#>
[CmdletBinding()]
param(
    [string]$Destination,
    [string]$LogRelativePath = 'switch/TheDarkness/darkness.log',
    [switch]$CrashReports,
    [switch]$NoPrint
)

$ErrorActionPreference = 'Stop'

# $PSScriptRoot is not reliable inside a param block on Windows PowerShell 5.1.
if (-not $Destination) {
    $Destination = Join-Path (Split-Path -Parent $PSScriptRoot) '..\build_nro\logs'
}

function Get-MountedSdCard {
    foreach ($volume in Get-Volume -ErrorAction SilentlyContinue) {
        if (-not $volume.DriveLetter -or $volume.DriveType -ne 'Removable') { continue }
        $root = "$($volume.DriveLetter):\"
        if (Test-Path (Join-Path $root 'switch')) { return $root }
    }
    return $null
}

# Returns the WPD folder for a path below the SD card, or $null. Every level is
# a GetFolder on the parent item: FolderItem.Path is empty for MTP, so the
# ParseName/Copy-Item shortcuts silently resolve against the wrong root.
function Get-MtpFolder([string[]]$PathParts) {
    $shell = New-Object -ComObject Shell.Application
    $device = @($shell.Namespace(0x11).Items() | Where-Object { $_.Name -eq 'Switch' })
    if ($device.Count -eq 0) { return $null }
    $folder = $device[0].GetFolder
    foreach ($part in $PathParts) {
        if (-not $folder) { return $null }
        $item = @($folder.Items() | Where-Object { $_.Name -eq $part })
        if ($item.Count -eq 0) { return $null }
        $folder = $item[0].GetFolder
    }
    return $folder
}

# Copies one item out of a WPD folder and waits until the local file stops
# growing, so the caller never reads a partially transferred log.
function Copy-MtpToFile($folder, [string]$name, [string]$target) {
    $item = @($folder.Items() | Where-Object { $_.Name -eq $name })
    if ($item.Count -eq 0) { return $false }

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
$logName = Split-Path -Leaf $LogRelativePath
$target = Join-Path $Destination $logName
$copied = $false
$root = Get-MountedSdCard

if ($root) {
    $source = Join-Path $root ($LogRelativePath -replace '/', '\')
    if (Test-Path $source) {
        Copy-Item $source $target -Force
        $copied = $true
        "source: $source (card reader)"
    }
}

if (-not $copied) {
    $parts = @('1: SD Card') + ($LogRelativePath -split '/')
    # The log lives in a directory; resolve that directory and copy the file.
    $directory = Get-MtpFolder ($parts[0..($parts.Count - 2)])
    if (-not $directory) {
        Write-Error "darkness.log not found: is the console in MTP mode (DBI) or the card mounted?"
    }
    if (-not (Copy-MtpToFile $directory $logName $target)) {
        Write-Error "copy of $LogRelativePath did not finish"
    }
    "source: MTP Switch / 1: SD Card / $LogRelativePath"
}

"local:  $target ($((Get-Item $target).Length) bytes)"
if (-not $NoPrint) {
    ''
    Get-Content $target
}

if ($CrashReports) {
    $crashDir = Join-Path $Destination 'crash_reports'
    New-Item -ItemType Directory -Force -Path $crashDir | Out-Null
    if ($root) {
        $source = Join-Path $root 'atmosphere\crash_reports'
        if (Test-Path $source) {
            Get-ChildItem $source -File | Sort-Object LastWriteTime -Descending |
                Select-Object -First 3 | ForEach-Object { Copy-Item $_.FullName $crashDir -Force }
        }
    } else {
        $crashFolder = Get-MtpFolder @('1: SD Card', 'atmosphere', 'crash_reports')
        if ($crashFolder) {
            $reports = @($crashFolder.Items() | Where-Object { $_.Name -like '*.log' } |
                Sort-Object Name -Descending | Select-Object -First 3)
            foreach ($report in $reports) {
                Copy-MtpToFile $crashFolder $report.Name (Join-Path $crashDir $report.Name) | Out-Null
            }
        }
    }
    Get-ChildItem $crashDir -File -ErrorAction SilentlyContinue | ForEach-Object { "crash:  $($_.FullName)" }
}
