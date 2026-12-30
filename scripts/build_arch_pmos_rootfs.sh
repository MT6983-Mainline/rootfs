#!/usr/bin/env bash
# Redmi K50 Pro (matisse / MT6983) Phase 5C:
# 构建 Arch Linux ARM + Plasma Mobile (Wayland) 硬件加速 Rootfs 镜像（输出 Android sparse .simg）
set -euo pipefail

if [ "$(id -u)" -ne 0 ]; then
	echo "ERROR: 请以 root 权限在 WSL 中运行: wsl -u root bash $0"
	exit 1
fi

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
WIN_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
WSL_WS="/home/cjh/workspace/MT6983-Mainline"
CACHE_DIR="$WSL_WS/cache"
WORK_DIR="$WSL_WS/work"
ROOT="$WORK_DIR/arch_rootfs"
SHELL_ROOT="$WSL_WS/initramfs_shell/root"
OUT_DIR="$WIN_ROOT/out"

ARCH_URL="${ARCH_ROOTFS_URL:-http://os.archlinuxarm.org/os/ArchLinuxARM-aarch64-latest.tar.gz}"
ARCHIVE="$CACHE_DIR/ArchLinuxARM-aarch64-latest.tar.gz"
RAW_IMG="$WORK_DIR/rootfs_matisse_arch_pmos.ext4"
ASSETS_TAR="$CACHE_DIR/matisse_device_assets.tar.gz"

mkdir -p "$CACHE_DIR" "$WORK_DIR"

echo "=== [1/7] 检查宿主构建工具与实机资产包 ==="
for cmd in curl tar qemu-aarch64-static mkfs.ext4 e2fsck zstd unshare chroot python3; do
	command -v "$cmd" >/dev/null 2>&1 || { echo "ERROR: 缺少依赖工具 $cmd"; exit 1; }
done
[ -f "$ASSETS_TAR" ] || { echo "ERROR: 缺少实机固件与工具归档 $ASSETS_TAR"; exit 1; }

arch_chroot() {
	unshare --mount --propagation private bash -euc '
		root="$1"; shift
		mount --bind "$root" "$root"
		mkdir -p "$root/dev" "$root/proc" "$root/sys" "$root/run" "$root/tmp"
		mount -t tmpfs -o mode=0755 tmpfs "$root/dev"
		for node in null zero random urandom; do
			touch "$root/dev/$node"
			mount --bind "/dev/$node" "$root/dev/$node"
		done
		mkdir -p "$root/dev/pts" "$root/dev/shm"
		mount -t devpts devpts "$root/dev/pts"
		mount -t tmpfs -o mode=1777 tmpfs "$root/dev/shm"
		ln -s pts/ptmx "$root/dev/ptmx"
		ln -s /proc/self/fd "$root/dev/fd"
		ln -s fd/0 "$root/dev/stdin"
		ln -s fd/1 "$root/dev/stdout"
		ln -s fd/2 "$root/dev/stderr"
		mount -t proc proc "$root/proc"
		mount -t sysfs sysfs "$root/sys"
		mount -t tmpfs tmpfs "$root/run"
		mount -t tmpfs -o mode=1777 tmpfs "$root/tmp"
		chroot "$root" /usr/bin/env \
			PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin \
			LANG=C.UTF-8 "$@"
	' bash "$ROOT" "$@"
}

configure_pacman() {
	cat > "$ROOT/etc/pacman.d/mirrorlist" <<'EOF'
Server = https://mirrors.bfsu.edu.cn/archlinuxarm/$arch/$repo
Server = https://mirrors.nju.edu.cn/archlinuxarm/$arch/$repo
Server = https://mirrors.aliyun.com/archlinuxarm/$arch/$repo
Server = http://mirror.archlinuxarm.org/$arch/$repo
EOF
	sed -i 's/^#ParallelDownloads.*/ParallelDownloads = 3/' "$ROOT/etc/pacman.conf" || true
	if ! grep -q '^DisableSandbox' "$ROOT/etc/pacman.conf"; then
		sed -i '/^\[options\]/a DisableSandbox' "$ROOT/etc/pacman.conf" || true
	fi
	sed -i '/^DisableDownloadTimeout/d' "$ROOT/etc/pacman.conf" || true
}

if [ "${RESUME_ROOTFS:-0}" = "1" ] && [ -f "$ROOT/etc/pacman.conf" ]; then
	echo "=== [RESUME] 复用已有 $ROOT 与 pacman 缓存直接续跑 ==="
	rm -f "$ROOT/var/lib/pacman/db.lck" "$ROOT/var/cache/pacman/pkg/"*.part
	configure_pacman
else
	echo "=== [2/7] 准备 Arch Linux ARM AArch64 基础归档 ==="
	if [ -f "$ARCHIVE" ]; then
		if ! gzip -t "$ARCHIVE" 2>/dev/null; then
			echo "缓存归档校验失败，重新下载..."
			rm -f "$ARCHIVE"
		else
			echo "复用已有缓存归档: $ARCHIVE"
		fi
	fi
	if [ ! -f "$ARCHIVE" ]; then
		curl -fL --retry 3 "$ARCH_URL" -o "$ARCHIVE.part"
		gzip -t "$ARCHIVE.part"
		mv "$ARCHIVE.part" "$ARCHIVE"
	fi

	echo "=== [3/7] 解压基础 Rootfs 到 $ROOT ==="
	rm -rf "$ROOT"
	mkdir -p "$ROOT"
	tar --warning=no-unknown-keyword --numeric-owner --acls --xattrs --xattrs-include='*' -xpzf "$ARCHIVE" -C "$ROOT"

	# 确保 chroot 内部 DNS 可用
	rm -f "$ROOT/etc/resolv.conf"
	{
		if [ -f /etc/resolv.conf ]; then
			grep -E '^nameserver[[:space:]]+' /etc/resolv.conf || true
		fi
		echo "nameserver 223.5.5.5"
		echo "nameserver 1.1.1.1"
	} | awk '!seen[$0]++' > "$ROOT/etc/resolv.conf"
	chmod 0644 "$ROOT/etc/resolv.conf"

	# QEMU 用户态仿真支持（若宿主机 binfmt 未注册 F flag 时亦可在 chroot 内找到解释器）
	install -m 0755 /usr/bin/qemu-aarch64-static "$ROOT/usr/bin/qemu-aarch64-static"

	configure_pacman

	echo "=== [4/7] 初始化 pacman keyring 并升级基础系统 ==="
	arch_chroot pacman-key --init
	arch_chroot pacman-key --populate archlinuxarm
	arch_chroot pacman -Sy --disable-sandbox --noconfirm
	# 移除通用内核，改用随 boot_a 启动的主线 v7.3 内核
	if arch_chroot pacman -Q linux-aarch64 >/dev/null 2>&1; then
		arch_chroot pacman -Rdd --noconfirm linux-aarch64
	fi
	arch_chroot pacman -Syu --disable-sandbox --needed --noconfirm
fi

echo "=== [5/7] 校验包名并安装 Wayland + Plasma Mobile 桌面栈 ==="
CORE_PKGS=(
	systemd dbus polkit networkmanager openssh sudo e2fsprogs
	iproute2 usbutils kmod bash-completion nano vim htop evtest
	upower bluez bluez-utils
	python dnsmasq nftables iw wpa_supplicant curl zstd
)
GFX_PKGS=(
	mesa mesa-utils wayland wayland-utils libinput qt6-wayland
	pipewire pipewire-pulse wireplumber xorg-xwayland
)
PLASMA_PKGS=(
	plasma-mobile plasma-settings systemsettings plasma-nm sddm konsole dolphin
	noto-fonts noto-fonts-cjk noto-fonts-emoji
)
OPT_PKGS=(
	firefox
	maliit-keyboard plasma-keyboard vulkan-panfrost
	kmscube glmark2 vkmark kscreen plasma-pa powerdevil xdg-desktop-portal-kde
	bluedevil kinfocenter qt6-multimedia-ffmpeg
)

INSTALL_LIST=("${CORE_PKGS[@]}" "${GFX_PKGS[@]}" "${PLASMA_PKGS[@]}")
echo "正在核查必需软件包:"
for pkg in "${INSTALL_LIST[@]}"; do
	if ! arch_chroot pacman -Si "$pkg" >/dev/null 2>&1; then
		echo "ERROR: 必需软件包在 Arch ARM 仓库中不存在: $pkg"
		exit 1
	fi
done

echo "正在探查可选软件包:"
for pkg in "${OPT_PKGS[@]}"; do
	if arch_chroot pacman -Si "$pkg" >/dev/null 2>&1; then
		echo "  + 可用可选包: $pkg"
		INSTALL_LIST+=("$pkg")
	else
		echo "  - 跳过不可用包: $pkg"
	fi
done

# 若同时存在 plasma-keyboard 与 maliit-keyboard，仅保留其一避免冲突（优先 plasma-keyboard）
HAS_PK=0
HAS_MK=0
for p in "${INSTALL_LIST[@]}"; do
	[ "$p" = "plasma-keyboard" ] && HAS_PK=1
	[ "$p" = "maliit-keyboard" ] && HAS_MK=1
done
if [ "$HAS_PK" = "1" ] && [ "$HAS_MK" = "1" ]; then
	FILTERED=()
	for p in "${INSTALL_LIST[@]}"; do
		[ "$p" = "maliit-keyboard" ] || FILTERED+=("$p")
	done
	INSTALL_LIST=("${FILTERED[@]}")
fi

arch_chroot pacman -S --disable-sandbox --needed --noconfirm "${INSTALL_LIST[@]}"

echo "=== [6/7] 写入 matisse 设备配置、USB 三合一及 SDDM Wayland 配置 ==="
echo "matisse-arch-pmos" > "$ROOT/etc/matisse-rootfs"
echo "matisse" > "$ROOT/etc/hostname"
cat > "$ROOT/etc/hosts" <<'EOF'
127.0.0.1	localhost
::1		localhost
127.0.1.1	matisse.localdomain matisse
EOF

cat > "$ROOT/etc/fstab" <<'EOF'
LABEL=matisse-arch	/	ext4	defaults,noatime,errors=remount-ro	0	1
EOF

# 配置中英双语 locale（默认简体中文）
sed -i 's/^#en_US.UTF-8 UTF-8/en_US.UTF-8 UTF-8/' "$ROOT/etc/locale.gen"
sed -i 's/^#zh_CN.UTF-8 UTF-8/zh_CN.UTF-8 UTF-8/' "$ROOT/etc/locale.gen"
echo "LANG=zh_CN.UTF-8" > "$ROOT/etc/locale.conf"
arch_chroot locale-gen

# 用户与权限配置（默认用户 matisse，root 与 matisse 密码均为 1234）
if arch_chroot id alarm >/dev/null 2>&1; then
	arch_chroot userdel -r alarm || true
fi
for grp in wheel video render input audio network storage plugdev; do
	arch_chroot getent group "$grp" >/dev/null || arch_chroot groupadd -r "$grp"
done
if ! arch_chroot id matisse >/dev/null 2>&1; then
	arch_chroot useradd -m -s /bin/bash \
		-G "wheel,video,render,input,audio,network,storage,plugdev" matisse
fi
arch_chroot bash -c 'echo "root:1234" | chpasswd && echo "matisse:1234" | chpasswd'
install -d -m 0750 "$ROOT/etc/sudoers.d"
printf '%%wheel ALL=(ALL:ALL) NOPASSWD: ALL\n' > "$ROOT/etc/sudoers.d/10-matisse-wheel"
chmod 0440 "$ROOT/etc/sudoers.d/10-matisse-wheel"

# 允许 SSH 密码与 root 登录以便 NCM USB 网络调试
install -d -m 0755 "$ROOT/etc/ssh/sshd_config.d"
cat > "$ROOT/etc/ssh/sshd_config.d/10-matisse.conf" <<'EOF'
PermitRootLogin yes
PasswordAuthentication yes
EOF

# 注入实机固件 (Mali CSF + MT6637 Wi-Fi/BT + 校准文件)、静态二进制、热点与 USB 配置
ASSETS_STAGE="$(mktemp -d)"
tar -xzf "$ASSETS_TAR" -C "$ASSETS_STAGE"
FW_DST="$ROOT/usr/lib/firmware"
[ -L "$ROOT/lib" ] || FW_DST="$ROOT/lib/firmware"
install -d -m 0755 "$FW_DST" "$ROOT/usr/local/bin" "$ROOT/usr/local/sbin" \
	"$ROOT/etc/NetworkManager/conf.d" "$ROOT/etc/sysctl.d"
cp -a "$ASSETS_STAGE/lib/firmware/." "$FW_DST/"
cp -a "$ASSETS_STAGE/usr/local/bin/." "$ROOT/usr/local/bin/"
if [ -f "$ASSETS_STAGE/usr/local/sbin/matisse-usb-rebind" ]; then
	install -m 0755 "$ASSETS_STAGE/usr/local/sbin/matisse-usb-rebind" "$ROOT/usr/local/sbin/matisse-usb-rebind"
fi
cp -a "$ASSETS_STAGE/etc/NetworkManager/conf.d/." "$ROOT/etc/NetworkManager/conf.d/"
if [ -f "$ASSETS_STAGE/etc/sysctl.d/99-matisse-ip-forward.conf" ]; then
	install -m 0644 "$ASSETS_STAGE/etc/sysctl.d/99-matisse-ip-forward.conf" "$ROOT/etc/sysctl.d/99-matisse-ip-forward.conf"
fi
chmod 0755 "$ROOT/usr/local/bin/"*
rm -rf "$ASSETS_STAGE"

# 1) 首次开机自动扩容 userdata 分区与生成 machine-id/SSH 密钥
cat > "$ROOT/usr/local/sbin/matisse-firstboot" <<'EOF'
#!/bin/sh
set -e
ROOT_SRC="$(findmnt -no SOURCE / 2>/dev/null || true)"
if [ -n "$ROOT_SRC" ] && [ -b "$ROOT_SRC" ]; then
	resize2fs "$ROOT_SRC" || echo "matisse-firstboot: resize2fs skipped/failed"
fi
if [ ! -s /etc/machine-id ]; then
	systemd-machine-id-setup || true
fi
if command -v ssh-keygen >/dev/null 2>&1; then
	ssh-keygen -A || true
fi
touch /var/lib/matisse-firstboot-done
EOF
chmod 0755 "$ROOT/usr/local/sbin/matisse-firstboot"

cat > "$ROOT/etc/systemd/system/matisse-firstboot.service" <<'EOF'
[Unit]
Description=Matisse First Boot Resize and Identity Setup
DefaultDependencies=no
After=systemd-remount-fs.service local-fs.target
Before=sysinit.target sshd.service shutdown.target
ConditionPathExists=!/var/lib/matisse-firstboot-done
Conflicts=shutdown.target

[Service]
Type=oneshot
RemainAfterExit=yes
ExecStart=/usr/local/sbin/matisse-firstboot

[Install]
WantedBy=sysinit.target
EOF

# 2) USB 三合一 ConfigFS 复合设备 (NCM 172.16.42.1/24 + ADB FunctionFS + ACM /dev/ttyGS0)
cat > "$ROOT/usr/local/sbin/matisse-usb-setup" <<'EOF'
#!/bin/sh
set -eu
modprobe libcomposite 2>/dev/null || true
if ! grep -q " /sys/kernel/config configfs " /proc/mounts 2>/dev/null; then
	mount -t configfs none /sys/kernel/config
fi

GADGET="/sys/kernel/config/usb_gadget/g1"
mkdir -p "$GADGET"
echo 0x18d1 > "$GADGET/idVendor"
echo 0x4ee4 > "$GADGET/idProduct"
echo 0xEF > "$GADGET/bDeviceClass"
echo 0x02 > "$GADGET/bDeviceSubClass"
echo 0x01 > "$GADGET/bDeviceProtocol"

mkdir -p "$GADGET/strings/0x409"
echo "matisse-mainline" > "$GADGET/strings/0x409/serialnumber"
echo "Xiaomi" > "$ROOT_MFG" 2>/dev/null || echo "Xiaomi" > "$GADGET/strings/0x409/manufacturer"
echo "Redmi K50 Pro Arch Plasma" > "$GADGET/strings/0x409/product"

mkdir -p "$GADGET/configs/c.1/strings/0x409"
echo "ncm+adb+acm" > "$GADGET/configs/c.1/strings/0x409/configuration"
echo 500 > "$GADGET/configs/c.1/MaxPower"

mkdir -p "$GADGET/functions/ncm.usb0"
echo "02:4d:54:69:83:02" > "$GADGET/functions/ncm.usb0/host_addr" 2>/dev/null || true
echo "02:4d:54:69:83:01" > "$GADGET/functions/ncm.usb0/dev_addr" 2>/dev/null || true
ln -sf "$GADGET/functions/ncm.usb0" "$GADGET/configs/c.1/f1.ncm"

mkdir -p "$GADGET/functions/ffs.adb"
ln -sf "$GADGET/functions/ffs.adb" "$GADGET/configs/c.1/f2.adb"

mkdir -p "$GADGET/functions/acm.ttyGS0"
ln -sf "$GADGET/functions/acm.ttyGS0" "$GADGET/configs/c.1/f3.acm"

mkdir -p /dev/usb-ffs/adb
if ! grep -q " /dev/usb-ffs/adb functionfs " /proc/mounts 2>/dev/null; then
	mount -t functionfs adb /dev/usb-ffs/adb
fi
EOF
sed -i 's/echo "Xiaomi" > "\$ROOT_MFG" 2>\/dev\/null || //' "$ROOT/usr/local/sbin/matisse-usb-setup"
chmod 0755 "$ROOT/usr/local/sbin/matisse-usb-setup"

cat > "$ROOT/usr/local/sbin/matisse-usb-bind" <<'EOF'
#!/bin/sh
set -u
GADGET="/sys/kernel/config/usb_gadget/g1"
UDC_NAME="$(ls /sys/class/udc 2>/dev/null | head -n 1)"
i=0
while [ ! -e /dev/usb-ffs/adb/ep1 ] && [ "$i" -lt 100 ]; do
	sleep 0.05
	i=$((i + 1))
done
if [ -n "$UDC_NAME" ] && [ -e "$GADGET/UDC" ]; then
	cur_udc="$(cat "$GADGET/UDC" 2>/dev/null || true)"
	if [ -z "$cur_udc" ]; then
		echo "$UDC_NAME" > "$GADGET/UDC" 2>/dev/null || true
	fi
fi
ip link set lo up 2>/dev/null || true
if ip link show usb0 >/dev/null 2>&1; then
	ip addr replace 172.16.42.1/24 dev usb0 2>/dev/null || true
	ip link set usb0 up 2>/dev/null || true
	ip route del default via 172.16.42.2 dev usb0 metric 0 2>/dev/null || true
	if ! ip route show default dev usb0 2>/dev/null | grep -q "metric 2000"; then
		ip route replace default via 172.16.42.2 dev usb0 metric 2000 2>/dev/null || true
	fi
fi
if [ -L /etc/resolv.conf ] && [ ! -e /etc/resolv.conf ]; then
	mkdir -p /run/NetworkManager
	printf "nameserver 223.5.5.5\nnameserver 1.1.1.1\n" > /run/NetworkManager/resolv.conf
fi
EOF
chmod 0755 "$ROOT/usr/local/sbin/matisse-usb-bind"

cat > "$ROOT/etc/systemd/system/matisse-usb-gadget.service" <<'EOF'
[Unit]
Description=Matisse USB ConfigFS Composite Gadget Setup
DefaultDependencies=no
After=local-fs.target sys-kernel-config.mount
Before=network.target

[Service]
Type=oneshot
RemainAfterExit=yes
ExecStart=/usr/local/sbin/matisse-usb-setup

[Install]
WantedBy=multi-user.target
EOF

cat > "$ROOT/etc/systemd/system/matisse-adbd.service" <<'EOF'
[Unit]
Description=Matisse Static ADB Daemon & UDC Bind
After=matisse-usb-gadget.service
Requires=matisse-usb-gadget.service

[Service]
Type=simple
Environment=PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
Environment=HOME=/root
Environment=TERM=linux
ExecStart=/usr/local/bin/adbd
ExecStartPost=/usr/local/sbin/matisse-usb-bind
Restart=always
RestartSec=1

[Install]
WantedBy=multi-user.target
EOF

cat > "$ROOT/etc/systemd/system/matisse-usb-rebind.service" <<'EOF'
[Unit]
Description=Matisse USB Gadget UDC & usb0 Hotplug Rebind Monitor
After=matisse-adbd.service systemd-udevd.service
Requires=matisse-adbd.service

[Service]
Type=simple
ExecStart=/usr/bin/python3 /usr/local/sbin/matisse-usb-rebind
Restart=always
RestartSec=2

[Install]
WantedBy=multi-user.target
EOF

# 防止 NetworkManager 重置 usb0 地址，并在 NM 中关闭 ap0 随机 MAC
install -d -m 0755 "$ROOT/etc/NetworkManager/conf.d"
cat > "$ROOT/etc/NetworkManager/conf.d/10-unmanaged-usb0.conf" <<'EOF'
[keyfile]
unmanaged-devices=interface-name:usb0
EOF

# 3) 电源键长按 3s 软关机服务
cat > "$ROOT/etc/systemd/system/matisse-pwrkey.service" <<'EOF'
[Unit]
Description=Matisse 3s Power Key Soft Poweroff Daemon
After=systemd-udev-settle.service

[Service]
Type=simple
ExecStart=/usr/local/bin/pwrkey_daemon
Restart=always
RestartSec=2

[Install]
WantedBy=multi-user.target
EOF

# 4) 动态检测 DSI 显示 DRM 卡并导出给 SDDM/KWin，避免 panthor 先占位导致序号漂移
cat > "$ROOT/usr/local/sbin/matisse-drm-env" <<'EOF'
#!/bin/sh
set -u
mkdir -p /run/matisse
DSI_CARD=""
for dsi in /sys/class/drm/card*-DSI-1; do
	[ -d "$dsi" ] || continue
	base="$(basename "$dsi")"
	card="${base%-DSI-1}"
	if [ -e "/dev/dri/$card" ]; then
		DSI_CARD="/dev/dri/$card"
		break
	fi
done
if [ -n "$DSI_CARD" ]; then
	echo "KWIN_DRM_DEVICES=$DSI_CARD" > /run/matisse/wayland.env
else
	: > /run/matisse/wayland.env
fi
EOF
chmod 0755 "$ROOT/usr/local/sbin/matisse-drm-env"

install -d -m 0755 "$ROOT/etc/systemd/system/sddm.service.d"
cat > "$ROOT/etc/systemd/system/sddm.service.d/10-matisse.conf" <<'EOF'
[Unit]
After=systemd-user-sessions.service systemd-udev-settle.service

[Service]
ExecStartPre=/usr/local/sbin/matisse-drm-env
EnvironmentFile=-/run/matisse/wayland.env
EOF

# 5) 核查 Plasma Mobile session 文件并配置 SDDM Wayland 自动登录
echo "检查 /usr/share/wayland-sessions:"
ls -la "$ROOT/usr/share/wayland-sessions/" || true
SESSION_NAME=""
for cand in plasma-mobile plasmamobile plasma-mobile-wayland plasma; do
	if [ -f "$ROOT/usr/share/wayland-sessions/${cand}.desktop" ]; then
		SESSION_NAME="$cand"
		break
	fi
done
if [ -z "$SESSION_NAME" ]; then
	first_desktop="$(ls "$ROOT/usr/share/wayland-sessions/"*.desktop 2>/dev/null | head -n 1 || true)"
	if [ -n "$first_desktop" ]; then
		SESSION_NAME="$(basename "$first_desktop" .desktop)"
	fi
fi
[ -n "$SESSION_NAME" ] || { echo "ERROR: 未在 /usr/share/wayland-sessions 找到可用的 Wayland 会话"; exit 1; }
echo "选定 Wayland Session: $SESSION_NAME"

install -d -m 0755 "$ROOT/etc/sddm.conf.d"
cat > "$ROOT/etc/sddm.conf.d/10-matisse.conf" <<EOF
[General]
DisplayServer=wayland
GreeterEnvironment=QT_WAYLAND_SHELL_INTEGRATION=layer-shell

[Wayland]
CompositorCommand=kwin_wayland --drm --no-lockscreen --no-global-shortcuts --locale1

[Autologin]
User=matisse
Session=${SESSION_NAME}
Relogin=false
EOF

# 配置高分屏 Wayland 全局环境提示
install -d -m 0755 "$ROOT/etc/environment.d"
cat > "$ROOT/etc/environment.d/50-matisse-wayland.conf" <<'EOF'
MOZ_ENABLE_WAYLAND=1
QT_QPA_PLATFORM=wayland
PAN_MESA_DEBUG=noafbc
KWIN_DRM_PREFER_COLOR_DEPTH=24
EOF

# 修复 Plasma Mobile mobiletaskswitcher QML 在 Qt 6.12 下带类型注解的默认参数报错
python3 - "$ROOT" <<'PY'
import sys
from pathlib import Path

root = Path(sys.argv[1])
ui_dir = root / "usr/share/kwin/effects/mobiletaskswitcher/contents/ui"

task_list = ui_dir / "TaskList.qml"
if task_list.is_file():
    s = task_list.read_text()
    s = s.replace(
        "function dynamicDuration(left = true): int {\n",
        "function dynamicDuration(left): int {\n        if (left === undefined) left = true;\n",
    )
    s = s.replace(
        "function setTaskOffsetValue(value: int, immediately = false, taskEasing = ((taskSwitcherHelpers.notHomeScreenState || (value != 0)) && (baseTaskOffset != taskSwitcherHelpers.taskOffsetValue)) ? Easing.InOutQuart : Easing.OutQuart): void {\n",
        "function setTaskOffsetValue(value, immediately, taskEasing): void {\n        if (immediately === undefined) immediately = false;\n        if (taskEasing === undefined) taskEasing = ((taskSwitcherHelpers.notHomeScreenState || (value != 0)) && (baseTaskOffset != taskSwitcherHelpers.taskOffsetValue)) ? Easing.InOutQuart : Easing.OutQuart;\n",
    )
    task_list.write_text(s)

helpers = ui_dir / "TaskSwitcherHelpers.qml"
if helpers.is_file():
    s = helpers.read_text()
    s = s.replace(
        "function openApp(index: int, duration = Kirigami.Units.shortDuration, horizontalEasing = Easing.OutBack): void {\n",
        "function openApp(index, duration, horizontalEasing): void {\n        if (duration === undefined) duration = Kirigami.Units.shortDuration;\n        if (horizontalEasing === undefined) horizontalEasing = Easing.OutBack;\n",
    )
    s = s.replace(
        "function animateGoToTaskIndex(index: int, duration = Kirigami.Units.longDuration * 2, easing = Easing.OutExpo): void {\n",
        "function animateGoToTaskIndex(index, duration, easing): void {\n        if (duration === undefined) duration = Kirigami.Units.longDuration * 2;\n        if (easing === undefined) easing = Easing.OutExpo;\n",
    )
    helpers.write_text(s)
PY

# 安全守卫版修补 kcm_mobile_wifi.so：将 Wi-Fi 开关 onCheckedChanged 改为 onToggled 避免闪回
python3 - "$ROOT" <<'PY'
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

so_path = Path(sys.argv[1]) / "usr/lib/qt6/plugins/plasma/kcms/systemsettings/kcm_mobile_wifi.so"
if not so_path.is_file():
    print(f"SKIP kcm_mobile_wifi patch: not found {so_path}")
    raise SystemExit(0)

MAGIC = b"\x28\xb5\x2f\xfd"
data = bytearray(so_path.read_bytes())

def zstd_frame_end(buf: bytes, start: int) -> int | None:
    if start + 5 > len(buf) or buf[start:start + 4] != MAGIC:
        return None
    fhd = buf[start + 4]
    fcs_flag = (fhd >> 6) & 3
    single_seg = (fhd >> 5) & 1
    chk_flag = (fhd >> 2) & 1
    did_flag = fhd & 3
    did_len = (0, 1, 2, 4)[did_flag]
    win_len = 0 if single_seg else 1
    fcs_len = (1 if single_seg else 0, 2, 4, 8)[fcs_flag]
    pos = start + 5 + win_len + did_len + fcs_len
    while True:
        if pos + 3 > len(buf):
            return None
        bh = int.from_bytes(buf[pos:pos + 3], "little")
        pos += 3
        last = bh & 1
        btype = (bh >> 1) & 3
        bsize = bh >> 3
        if btype == 3:
            return None
        payload = 1 if btype == 1 else bsize
        pos += payload
        if pos > len(buf):
            return None
        if last:
            break
    if chk_flag:
        pos += 4
    return pos if pos <= len(buf) else None

patched = False
pos = 0
with tempfile.TemporaryDirectory() as tmpdir:
    tmp = Path(tmpdir)
    while True:
        idx = data.find(MAGIC, pos)
        if idx < 0:
            break
        end = zstd_frame_end(data, idx)
        if end is None:
            pos = idx + 1
            continue
        frame = bytes(data[idx:end])
        dec = subprocess.run(["zstd", "-d", "-q", "--stdout"], input=frame, capture_output=True)
        if dec.returncode == 0 and b"wifiSwitch" in dec.stdout and b"onCheckedChanged:" in dec.stdout:
            new_raw = dec.stdout.replace(b"onCheckedChanged:", b"onToggled:")
            in_file = tmp / "in.qml"
            out_file = tmp / "out.zst"
            in_file.write_bytes(new_raw)
            subprocess.run(["zstd", "-19", "-q", "-f", "-o", str(out_file), str(in_file)], check=True)
            new_frame = out_file.read_bytes()
            chk = subprocess.run(["zstd", "-d", "-q", "--stdout"], input=new_frame, capture_output=True)
            if chk.returncode == 0 and chk.stdout == new_raw and len(new_frame) <= len(frame):
                orig_bak = so_path.with_suffix(".so.orig")
                if not orig_bak.exists():
                    shutil.copy2(so_path, orig_bak)
                data[idx:end] = new_frame + b"\x00" * (len(frame) - len(new_frame))
                so_path.write_bytes(data)
                print(f"PATCHED kcm_mobile_wifi.so at 0x{idx:x}: {len(frame)} -> {len(new_frame)} bytes")
                patched = True
                break
        pos = end
if not patched:
    print("SKIP kcm_mobile_wifi patch: target Zstd QML frame not matched (upstream may already be fixed)")
PY

# 6) systemd 服务启用与整理
systemctl --root="$ROOT" set-default graphical.target
systemctl --root="$ROOT" mask systemd-firstboot.service
systemctl --root="$ROOT" disable systemd-networkd.service || true
systemctl --root="$ROOT" enable \
	matisse-firstboot.service \
	matisse-usb-gadget.service \
	matisse-adbd.service \
	matisse-usb-rebind.service \
	matisse-pwrkey.service \
	NetworkManager.service \
	sshd.service \
	upower.service \
	bluetooth.service \
	sddm.service \
	serial-getty@ttyGS0.service

# 清理构建期临时文件与 pacman 缓存以压缩镜像体积
rm -f "$ROOT/etc/resolv.conf" "$ROOT/etc/ssh/ssh_host_"* "$ROOT/var/lib/dbus/machine-id"
ln -s /run/NetworkManager/resolv.conf "$ROOT/etc/resolv.conf"
: > "$ROOT/etc/machine-id"
rm -rf "$ROOT/var/cache/pacman/pkg/"* "$ROOT/tmp/"*

echo "=== [7/7] 打包 WSL 单份 ext4 镜像 ($RAW_IMG) 并清理旧镜像与临时目录 ==="
USED_MIB="$(du -sm "$ROOT" | awk '{print $1}')"
IMG_MIB="$((USED_MIB + 1536))"
echo "Rootfs 实际占用: ${USED_MIB} MiB -> 创建 ext4 镜像大小: ${IMG_MIB} MiB"

rm -f "$RAW_IMG"
truncate -s "${IMG_MIB}M" "$RAW_IMG"
mkfs.ext4 -F -L matisse-arch -d "$ROOT" "$RAW_IMG"
e2fsck -fy "$RAW_IMG" || [ "$?" -eq 1 ]

rm -rf "$ROOT" "$WORK_DIR/rootfs_matisse_pmos.ext4" "$ARCHIVE"
ls -lh "$RAW_IMG"
sha256sum "$RAW_IMG"
echo "BUILD_ARCH_PMOS_ROOTFS_OK"
