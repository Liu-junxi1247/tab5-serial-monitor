# Tab5 full-image flash helper.
#
# By default the NVS partition (Wi-Fi credentials, offset 0x9000, size 0x6000)
# is backed up before the merged image is written and restored afterwards.
# Use -FactoryReset to deliberately erase NVS.
#
# Usage:
#   .\flash.ps1 -Port COM5
#   .\flash.ps1 -Port COM5 -FactoryReset
param(
    [Parameter(Mandatory = $true)]
    [string]$Port,
    [switch]$FactoryReset
)

$ErrorActionPreference = "Stop"
$image = Join-Path $PSScriptRoot "tab5_serial_monitor_full.bin"
if (-not (Test-Path -LiteralPath $image)) {
    throw "Missing $image"
}

function Invoke-Esptool {
    param(
        [Parameter(Mandatory = $true)]
        [string[]]$Arguments
    )
    & python -m esptool --chip esp32p4 -p $Port -b 460800 @Arguments
    if ($LASTEXITCODE -ne 0) {
        throw "esptool failed with exit code $LASTEXITCODE"
    }
}

$nvsOffset = "0x9000"
$nvsSize = "0x6000"
$nvsBackup = $null
if (-not $FactoryReset) {
    $nvsBackup = Join-Path $env:TEMP ("tab5_nvs_" + [Guid]::NewGuid().ToString("N") + ".bin")
    Write-Host "Backing up NVS (Wi-Fi credentials)..."
    Invoke-Esptool @(
        "--before", "default_reset", "--after", "hard_reset",
        "read_flash", $nvsOffset, $nvsSize, $nvsBackup
    )
}

try {
    Write-Host "Writing full image to 0x0..."
    Invoke-Esptool @(
        "--before", "default_reset", "--after", "hard_reset",
        "write_flash", "--flash_mode", "dio", "--flash_freq", "80m", "--flash_size", "16MB",
        "0x0", $image
    )

    if ($nvsBackup -ne $null) {
        Write-Host "Restoring NVS (Wi-Fi credentials)..."
        Invoke-Esptool @(
            "--before", "default_reset", "--after", "hard_reset",
            "write_flash", "--flash_mode", "dio", "--flash_freq", "80m", "--flash_size", "16MB",
            $nvsOffset, $nvsBackup
        )
    }
} finally {
    if ($nvsBackup -ne $null -and (Test-Path -LiteralPath $nvsBackup)) {
        Remove-Item -LiteralPath $nvsBackup -Force
    }
}
