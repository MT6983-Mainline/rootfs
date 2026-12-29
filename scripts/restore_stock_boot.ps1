<#
.SYNOPSIS
从主线调试态（ADB / 串口）或 Fastboot 一键恢复原厂 boot_a.img 并重启进入原厂 Android
#>
$ErrorActionPreference = "Stop"

$StockBoot = "e:\xiaomi\MT6983-Mainline\backups\stock_a_b\boot_a.img"
$ExpectedSha = "7a675f6e234790e4f714140673740a0fbbb317956ec8ea62848677541d5c8689"

if (-not (Test-Path $StockBoot)) { throw "Missing stock backup: $StockBoot" }
$actualSha = (Get-FileHash -Path $StockBoot -Algorithm SHA256).Hash.ToLowerInvariant()
if ($actualSha -ne $ExpectedSha) {
    throw "Stock boot_a.img SHA256 mismatch! Got $actualSha, expected $ExpectedSha"
}

function Invoke-NativeText {
    param([scriptblock]$Block)
    $prev = $ErrorActionPreference
    $ErrorActionPreference = "Continue"
    try {
        return (& $Block 2>&1 | Out-String)
    } finally {
        $ErrorActionPreference = $prev
    }
}

function Get-FastbootDevice {
    $out = Invoke-NativeText { fastboot devices }
    if ($out -match '([A-Za-z0-9]+)\s+fastboot') { return $Matches[1] }
    return $null
}

$fb = Get-FastbootDevice
if (-not $fb) {
    $adbOut = Invoke-NativeText { adb devices }
    if ($adbOut -match 'matisse-mainline\s+device') {
        Write-Host "Device in mainline ADB -> invoking fastboot..."
        Invoke-NativeText { adb -s matisse-mainline shell fastboot } | Out-Null
    } elseif ($adbOut -match '([A-Za-z0-9]+)\s+device') {
        Write-Host "Device in Android ADB -> adb reboot bootloader..."
        Invoke-NativeText { adb reboot bootloader } | Out-Null
    } else {
        $pnp = Get-CimInstance Win32_PnPEntity -ErrorAction SilentlyContinue |
            Where-Object { $_.PNPDeviceID -match 'VID_18D1&PID_4EE4|VID_0525&PID_A4A7' -and $_.Name -match '\((COM\d+)\)' } |
            Select-Object -First 1
        if ($pnp -and $pnp.Name -match '\((COM\d+)\)') {
            Write-Host "Device on USB serial $($Matches[1]) -> invoking fastboot..."
            try {
                & powershell -ExecutionPolicy Bypass -File "e:\xiaomi\MT6983-Mainline\scripts\connect_shell.ps1" -Port $Matches[1] -Cmd "fastboot" -CmdTimeoutSeconds 3 | Out-Null
            } catch {}
        } else {
            throw "No device found in fastboot, adb, or USB serial!"
        }
    }

    for ($i = 0; $i -lt 30; $i++) {
        Start-Sleep -Seconds 1
        $fb = Get-FastbootDevice
        if ($fb) { break }
    }
}

if (-not $fb) { throw "Fastboot device did not appear within 30s!" }
Write-Host "[OK] Fastboot device: $fb"
Write-Host "Restoring stock boot_a.img..."
$ErrorActionPreference = "Continue"
fastboot flash boot_a $StockBoot
if ($LASTEXITCODE -ne 0) { throw "fastboot flash boot_a (stock) failed" }
fastboot reboot
if ($LASTEXITCODE -ne 0) { throw "fastboot reboot failed" }
$ErrorActionPreference = "Stop"

Write-Host "Waiting for stock Android ADB (up to 120s)..."
for ($i = 0; $i -lt 120; $i++) {
    Start-Sleep -Seconds 1
    $adbOut = Invoke-NativeText { adb devices }
    if ($adbOut -match 'ONR44L4TJRCYSGIF\s+device') {
        $bc = (Invoke-NativeText { adb -s ONR44L4TJRCYSGIF shell getprop sys.boot_completed }).Trim()
        if ($bc -match '(?m)^1\r?$') {
            Write-Host "[OK] Stock Android booted (${i}s)."
            exit 0
        }
    }
}
throw "Stock Android did not complete boot within 120s!"
