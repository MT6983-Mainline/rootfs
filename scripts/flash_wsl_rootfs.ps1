<#
.SYNOPSIS
将 WSL 中的单份主线 ext4 rootfs 临时转换为 Android sparse (.simg) 并刷入手机 linux 分区，完成后立即删除 Windows 临时文件
#>
param(
    [string]$WslExt4Path = "/home/cjh/workspace/MT6983-Mainline/work/rootfs_matisse_pmos.ext4",
    [int]$WaitSeconds = 75
)

$ErrorActionPreference = "Stop"

$OutDir = "e:\xiaomi\MT6983-Mainline\out"
$TmpSimgWin = Join-Path $OutDir "_tmp_flash_rootfs.simg"
$TmpSimgWsl = "/mnt/e/xiaomi/MT6983-Mainline/out/_tmp_flash_rootfs.simg"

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

try {
    if (-not (Test-Path $OutDir)) {
        New-Item -ItemType Directory -Path $OutDir | Out-Null
    }
    Remove-Item -Force -ErrorAction SilentlyContinue $TmpSimgWin

    Write-Host "=== [1/4] 检查 WSL rootfs 镜像并临时转换 sparse 镜像 ==="
    $ErrorActionPreference = "Continue"
    wsl -u root bash -lc "test -f '$WslExt4Path' && ls -lh '$WslExt4Path' && img2simg '$WslExt4Path' '$TmpSimgWsl'"
    if ($LASTEXITCODE -ne 0) { throw "img2simg failed in WSL for $WslExt4Path" }
    $ErrorActionPreference = "Stop"
    if (-not (Test-Path $TmpSimgWin)) { throw "Missing generated sparse image: $TmpSimgWin" }
    $simgSize = (Get-Item $TmpSimgWin).Length
    Write-Host ("[OK] Temporary sparse image ready: {0} ({1:N2} GiB)" -f $TmpSimgWin, ($simgSize / 1GB))

    Write-Host "=== [2/4] 切换设备到 Fastboot 模式 ==="
    $fb = Get-FastbootDevice
    if (-not $fb) {
        $adbOut = Invoke-NativeText { adb devices }
        if ($adbOut -match 'matisse-mainline\s+device') {
            Write-Host "Device in mainline ADB -> invoking fastboot..."
            Invoke-NativeText { adb -s matisse-mainline shell fastboot } | Out-Null
        } elseif ($adbOut -match 'ONR44L4TJRCYSGIF\s+device|([A-Za-z0-9]+)\s+device') {
            Write-Host "Device in ADB -> rebooting to bootloader..."
            Invoke-NativeText { adb reboot bootloader } | Out-Null
        } else {
            throw "No device found in fastboot or adb! adb output:`n$adbOut"
        }
        for ($i = 0; $i -lt 30; $i++) {
            Start-Sleep -Seconds 1
            $fb = Get-FastbootDevice
            if ($fb) { break }
        }
    }
    if (-not $fb) { throw "Fastboot device did not appear within 30s!" }
    Write-Host "[OK] Fastboot ready: $fb"

    Write-Host "=== [3/4] 刷写 linux 分区 (仅刷 linux, 不触碰 userdata) ==="
    $ErrorActionPreference = "Continue"
    fastboot flash linux $TmpSimgWin
    if ($LASTEXITCODE -ne 0) { throw "fastboot flash linux failed" }
    fastboot reboot
    if ($LASTEXITCODE -ne 0) { throw "fastboot reboot failed" }
    $ErrorActionPreference = "Stop"
}
finally {
    if (Test-Path $TmpSimgWin) {
        Write-Host "=== [清理] 删除 Windows 临时 sparse 镜像 $TmpSimgWin ==="
        Remove-Item -Force -ErrorAction SilentlyContinue $TmpSimgWin
    }
}

Write-Host "=== [4/4] 等待主线 ADB (matisse-mainline) 上线 (最多 ${WaitSeconds}s) ==="
$adbReady = $false
$deadline = (Get-Date).AddSeconds($WaitSeconds)
while ((Get-Date) -lt $deadline) {
    $adbOut = Invoke-NativeText { adb devices }
    if ($adbOut -match 'matisse-mainline\s+device') {
        $adbReady = $true
        break
    }
    Start-Sleep -Seconds 1
}

if (-not $adbReady) {
    throw "matisse-mainline ADB did not come online within ${WaitSeconds}s!"
}
Write-Host "[OK] matisse-mainline ADB online!"
Invoke-NativeText { adb -s matisse-mainline shell "cat /etc/os-release 2>/dev/null | head -n 5; cat /etc/matisse-rootfs 2>/dev/null; df -h /" }
