<#
.SYNOPSIS
查找 Redmi K50 Pro 主线 USB NCM 网卡适配器（VID_18D1&PID_4EE4），可选配置 172.16.42.2/24、启用/关闭 Windows NetNat 共享上网，并在 ADB 在线时同步手机端默认路由与 DNS。
#>
param(
    [switch]$Configure,
    [switch]$EnableNat,
    [switch]$DisableNat
)

$ErrorActionPreference = "Stop"

$pnpNet = Get-CimInstance Win32_PnPEntity -ErrorAction SilentlyContinue |
    Where-Object { $_.PNPDeviceID -match 'VID_18D1&PID_4EE4' -and $_.PNPClass -eq 'Net' }

Write-Host "=== PnP Network Device (VID_18D1&PID_4EE4) ==="
if ($pnpNet) {
    $pnpNet | Select-Object Name, Status, Service, PNPDeviceID | Format-Table -AutoSize
} else {
    Write-Host "No PnP Net device matched VID_18D1&PID_4EE4."
}

$adapters = Get-NetAdapter -ErrorAction SilentlyContinue |
    Where-Object { $_.InterfaceDescription -match 'NCM|RNDIS|Redmi|Xiaomi|USB.*Ethernet|Gadget' -or $_.PnPDeviceID -match 'VID_18D1&PID_4EE4' }

Write-Host "=== Windows NetAdapter ==="
if ($adapters) {
    $adapters | Select-Object Name, InterfaceDescription, Status, MacAddress, LinkSpeed | Format-Table -AutoSize
} else {
    Write-Host "No matching NetAdapter found."
}

if ($Configure -or $EnableNat) {
    $target = $adapters | Select-Object -First 1
    if (-not $target) { throw "Cannot configure: no matching USB network adapter found." }
    Write-Host "Configuring IP 172.16.42.2/24 on '$($target.Name)'..."
    try {
        $existing = Get-NetIPAddress -InterfaceIndex $target.ifIndex -AddressFamily IPv4 -ErrorAction SilentlyContinue
        if ($existing) {
            Remove-NetIPAddress -InterfaceIndex $target.ifIndex -AddressFamily IPv4 -Confirm:$false -ErrorAction SilentlyContinue
        }
        New-NetIPAddress -InterfaceIndex $target.ifIndex -IPAddress "172.16.42.2" -PrefixLength 24 | Out-Null
        Test-Connection -ComputerName "172.16.42.1" -Count 2
    } catch {
        Write-Error "配置 Windows USB 网卡 IP 或 NAT 需要管理员权限：$($_.Exception.Message)`n请以管理员身份运行 PowerShell 后执行：`npowershell -ExecutionPolicy Bypass -File $PSCommandPath $(if ($EnableNat) { '-EnableNat' } else { '-Configure' })"
        exit 1
    }
}

if ($EnableNat) {
    Write-Host "=== Configuring Windows NetNat (MatisseUsbNat: 172.16.42.0/24) ==="
    try {
        $oldNat = Get-NetNat -Name "MatisseUsbNat" -ErrorAction SilentlyContinue
        if ($oldNat) {
            Remove-NetNat -Name "MatisseUsbNat" -Confirm:$false
        }
        New-NetNat -Name "MatisseUsbNat" -InternalIPInterfaceAddressPrefix "172.16.42.0/24" | Out-Null
        Write-Host "MatisseUsbNat enabled."
    } catch {
        Write-Error "启用 NetNat 失败（通常需要以管理员身份运行 PowerShell）：$($_.Exception.Message)`n请用管理员 PowerShell 运行：powershell -ExecutionPolicy Bypass -File $PSCommandPath -EnableNat"
        exit 1
    }

    $adbOnline = (adb devices 2>$null | Select-String "matisse-mainline\s+device")
    if ($adbOnline) {
        Write-Host "=== Configuring default route & DNS on phone (matisse-mainline) ==="
        adb -s matisse-mainline shell '
ip addr replace 172.16.42.1/24 dev usb0 2>/dev/null || true
ip link set usb0 up 2>/dev/null || true
ip route replace default via 172.16.42.2 dev usb0
if [ -L /etc/resolv.conf ] && [ ! -e /etc/resolv.conf ]; then
  mkdir -p /run/NetworkManager
  printf "nameserver 223.5.5.5\nnameserver 1.1.1.1\n" > /run/NetworkManager/resolv.conf
else
  printf "nameserver 223.5.5.5\nnameserver 1.1.1.1\n" > /etc/resolv.conf
fi
ping -c 2 -W 3 223.5.5.5
curl -fsSIL -m 8 https://mirrors.aliyun.com | head -n 5
'
    } else {
        Write-Host "ADB device 'matisse-mainline' offline; skipping phone-side route/DNS check."
    }
}

if ($DisableNat) {
    Write-Host "=== Disabling Windows NetNat (MatisseUsbNat) ==="
    try {
        $oldNat = Get-NetNat -Name "MatisseUsbNat" -ErrorAction SilentlyContinue
        if ($oldNat) {
            Remove-NetNat -Name "MatisseUsbNat" -Confirm:$false
            Write-Host "MatisseUsbNat removed."
        } else {
            Write-Host "MatisseUsbNat is not active."
        }
    } catch {
        Write-Warning "移除 NetNat 失败：$($_.Exception.Message)"
    }

    $adbOnline = (adb devices 2>$null | Select-String "matisse-mainline\s+device")
    if ($adbOnline) {
        adb -s matisse-mainline shell 'ip route del default via 172.16.42.2 dev usb0 2>/dev/null || true'
    }
}
