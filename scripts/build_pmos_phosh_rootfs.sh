#!/usr/bin/env bash
# Redmi K50 Pro (matisse / MT6983) postmarketOS (Nura) edge + OpenRC + Phosh 构建脚本
# 仅在 WSL 内生成单份 ext4 镜像，绝不向 Windows 输出 .simg / .ext4。
set -euo pipefail

if [ "$(id -u)" -ne 0 ]; then
	echo "ERROR: 请以 root 权限在 WSL 中运行: wsl -u root bash $0"
	exit 1
fi

WSL_WS="/home/cjh/workspace/MT6983-Mainline"
CACHE_DIR="$WSL_WS/cache"
WORK_DIR="$WSL_WS/work"
ROOT="$WORK_DIR/pmos_rootfs"
RAW_IMG="$WORK_DIR/rootfs_matisse_pmos.ext4"
ASSETS_TAR="$CACHE_DIR/matisse_device_assets.tar.gz"
APK_STATIC="$CACHE_DIR/apk.static"

PMOS_REPO="${PMOS_REPO:-https://mirror.nura.eco/postmarketos/main}"
ALPINE_MIRROR="${ALPINE_MIRROR:-https://dl-cdn.alpinelinux.org/alpine}"

DEFAULT_USER="matisse"
DEFAULT_PASS="147147"

echo "=== [1/9] 检查构建依赖与实机硬件资产包 ==="
for cmd in curl tar mkfs.ext4 e2fsck python3 unshare chroot du; do
	command -v "$cmd" >/dev/null 2>&1 || { echo "ERROR: 缺少宿主工具 $cmd"; exit 1; }
done
if [ ! -f "$ASSETS_TAR" ]; then
	echo "ERROR: 缺少实机硬件资产包 $ASSETS_TAR"
	exit 1
fi
if [ ! -e /proc/sys/fs/binfmt_misc/qemu-aarch64 ]; then
	echo "ERROR: 未注册 qemu-aarch64 binfmt_misc，请先配置 qemu-user-static"
	exit 1
fi

mkdir -p "$CACHE_DIR" "$WORK_DIR"

echo "=== [2/9] 准备 x86_64 apk.static ==="
if [ ! -x "$APK_STATIC" ]; then
	TMP_APK_DIR="$(mktemp -d)"
	PKG_NAME="$(curl -fsSL "$ALPINE_MIRROR/edge/main/x86_64/" | python3 -c 'import sys,re; print(re.findall(r"apk-tools-static-[0-9][^\"<> ]+\.apk", sys.stdin.read())[0])')"
	echo "下载 $PKG_NAME ..."
	curl -fL --retry 3 "$ALPINE_MIRROR/edge/main/x86_64/$PKG_NAME" -o "$TMP_APK_DIR/apk-tools-static.apk"
	tar -xzf "$TMP_APK_DIR/apk-tools-static.apk" -C "$TMP_APK_DIR" sbin/apk.static
	install -m 0755 "$TMP_APK_DIR/sbin/apk.static" "$APK_STATIC"
	rm -rf "$TMP_APK_DIR"
fi
"$APK_STATIC" --version

run_with_mounts() {
	local target_root="$1"
	shift
	unshare --mount --propagation private bash -eu -c '
		r="$1"; shift
		mount --bind "$r" "$r"
		mkdir -p "$r/dev" "$r/proc" "$r/sys" "$r/run" "$r/tmp"
		mount -t tmpfs -o mode=0755 tmpfs "$r/dev"
		for n in null zero random urandom tty; do
			touch "$r/dev/$n"
			mount --bind "/dev/$n" "$r/dev/$n"
		done
		mkdir -p "$r/dev/pts" "$r/dev/shm"
		mount -t devpts devpts "$r/dev/pts" || true
		ln -sf pts/ptmx "$r/dev/ptmx"
		ln -sf /proc/self/fd "$r/dev/fd"
		mount -t proc proc "$r/proc"
		mount -t sysfs sysfs "$r/sys"
		mount -t tmpfs tmpfs "$r/run"
		"$@"
	' bash "$target_root" "$@"
}

run_chroot() {
	local target_root="$1"
	shift
	run_with_mounts "$target_root" chroot "$target_root" /usr/bin/env PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin HOME=/root "$@"
}

echo "=== [3/9] 初始化 postmarketOS (Nura) edge + Alpine edge 基础环境 ==="
rm -rf "$ROOT"
mkdir -p "$ROOT/etc/apk" "$ROOT/etc/apk/keys" "$ROOT/tmp"
cat > "$ROOT/etc/apk/repositories" <<EOF
$PMOS_REPO
$ALPINE_MIRROR/edge/main
$ALPINE_MIRROR/edge/community
$ALPINE_MIRROR/edge/testing
EOF

# 复制宿主机 DNS，确保 chroot / apk 脚本可用
if [ -f /etc/resolv.conf ]; then
	cp /etc/resolv.conf "$ROOT/etc/resolv.conf"
else
	printf "nameserver 223.5.5.5\nnameserver 1.1.1.1\n" > "$ROOT/etc/resolv.conf"
fi

# 先导入 Alpine + postmarketOS 签名密钥与基础目录结构
run_with_mounts "$ROOT" "$APK_STATIC" --root "$ROOT" --arch aarch64 --allow-untrusted add --initdb \
	alpine-keys postmarketos-keys alpine-baselayout

# 签名就绪后执行正式 update
run_with_mounts "$ROOT" "$APK_STATIC" --root "$ROOT" --arch aarch64 update

echo "=== [4/9] 安装 postmarketOS + OpenRC + Phosh + 网络/蓝牙/图形软件包 ==="
BASE_PKGS=(
	postmarketos-base
	postmarketos-base-openrc
	postmarketos-base-nofde
	postmarketos-base-sudo
	postmarketos-base-nosplash
	openrc
	eudev
	eudev-openrc
	bash
	shadow
	sudo
	dbus
	dbus-openrc
	elogind
	elogind-openrc
	polkit-elogind
	ca-certificates
	tzdata
	networkmanager
	networkmanager-openrc
	networkmanager-wifi
	networkmanager-cli
	postmarketos-base-ui-networkmanager
	wpa_supplicant
	dnsmasq
	nftables
	bluez
	bluez-openrc
	postmarketos-base-ui-bluez-openrc
	iio-sensor-proxy
	iio-sensor-proxy-openrc
	openssh
	e2fsprogs
	e2fsprogs-extra
	util-linux
	kmod
	iproute2
	iw
	python3
	curl
	nano
	less
	htop
	usbutils
	procps-ng
	mesa-dri-gallium
	mesa-egl
	mesa-gles
	mesa-gbm
	postmarketos-ui-phosh
	postmarketos-ui-phosh-openrc
	postmarketos-base-ui-audio-backend-pipewire
	postmarketos-base-ui-alsa-utils
	pipewire
	wireplumber
	pipewire-pulse
	pipewire-alsa
	alsa-utils
	firefox
	font-noto-cjk
	font-noto
)

OPTIONAL_PKGS=(
	mesa-vulkan-panfrost
	polkit-elogind-openrc
	pipewire-openrc
	wireplumber-openrc
	networkmanager-dnsmasq
	networkmanager-wifi-openrc
	wpa_supplicant-openrc
	dnsmasq-openrc
	phosh-mobile-settings
	gnome-console
)

INSTALL_PKGS=("${BASE_PKGS[@]}")
for opt in "${OPTIONAL_PKGS[@]}"; do
	if "$APK_STATIC" --root "$ROOT" --arch aarch64 search -ex "$opt" 2>/dev/null | grep -q "^${opt}-"; then
		echo "  + 可选包可用: $opt"
		INSTALL_PKGS+=("$opt")
	else
		echo "  - 可选包跳过: $opt"
	fi
done

run_with_mounts "$ROOT" "$APK_STATIC" --root "$ROOT" --arch aarch64 add "${INSTALL_PKGS[@]}"

echo "=== [5/9] 解压注入实机固件、静态工具与网络配置 (兼容 merge-usr) ==="
ASSETS_STAGE="$(mktemp -d)"
tar -xzf "$ASSETS_TAR" -C "$ASSETS_STAGE"

FW_DST="$ROOT/lib/firmware"
if [ -L "$ROOT/lib" ]; then
	FW_DST="$ROOT/usr/lib/firmware"
fi
install -d -m 0755 "$FW_DST"
cp -a "$ASSETS_STAGE/lib/firmware/." "$FW_DST/"

install -d -m 0755 "$ROOT/usr/local/bin" "$ROOT/usr/local/sbin"
cp -a "$ASSETS_STAGE/usr/local/bin/." "$ROOT/usr/local/bin/"
cp -a "$ASSETS_STAGE/usr/local/sbin/." "$ROOT/usr/local/sbin/"
chmod 0755 "$ROOT/usr/local/bin/"* "$ROOT/usr/local/sbin/"*

install -d -m 0755 "$ROOT/etc/NetworkManager/conf.d" "$ROOT/etc/sysctl.d"
cp -a "$ASSETS_STAGE/etc/NetworkManager/conf.d/." "$ROOT/etc/NetworkManager/conf.d/"
cp -a "$ASSETS_STAGE/etc/sysctl.d/." "$ROOT/etc/sysctl.d/"
rm -rf "$ASSETS_STAGE"

# 更新 USB Gadget 产品描述为 postmarketOS
sed -i 's/Redmi K50 Pro Arch Plasma/Redmi K50 Pro postmarketOS/' "$ROOT/usr/local/sbin/matisse-usb-setup"

echo "=== [6/9] 写入 matisse 身份标识、fstab、用户与 SSH/sudo ==="
echo "matisse-pmos-phosh" > "$ROOT/etc/matisse-rootfs"
echo "matisse" > "$ROOT/etc/hostname"
cat > "$ROOT/etc/fstab" <<'EOF'
LABEL=matisse-pmos	/	ext4	defaults,noatime,errors=remount-ro	0	1
EOF

cat > "$ROOT/etc/deviceinfo" <<'EOF'
deviceinfo_format_version="0"
deviceinfo_name="Redmi K50 Pro"
deviceinfo_manufacturer="Xiaomi"
deviceinfo_codename="xiaomi-matisse"
deviceinfo_arch="aarch64"
deviceinfo_chassis="handset"
EOF

# 创建默认用户并加入所需设备访问组
for grp in wheel audio video render input plugdev netdev dialout tty seat video; do
	run_chroot "$ROOT" getent group "$grp" >/dev/null 2>&1 || run_chroot "$ROOT" groupadd -r "$grp" >/dev/null 2>&1 || true
done
if ! run_chroot "$ROOT" id "$DEFAULT_USER" >/dev/null 2>&1; then
	USER_GROUPS=""
	for grp in wheel audio video render input plugdev netdev dialout tty seat; do
		if run_chroot "$ROOT" getent group "$grp" >/dev/null 2>&1; then
			USER_GROUPS="${USER_GROUPS:+$USER_GROUPS,}$grp"
		fi
	done
	run_chroot "$ROOT" useradd -m -s /bin/bash -G "$USER_GROUPS" "$DEFAULT_USER"
fi
echo "root:$DEFAULT_PASS" | run_chroot "$ROOT" chpasswd
echo "$DEFAULT_USER:$DEFAULT_PASS" | run_chroot "$ROOT" chpasswd

install -d -m 0750 "$ROOT/etc/sudoers.d"
printf '%%wheel ALL=(ALL:ALL) NOPASSWD: ALL\n' > "$ROOT/etc/sudoers.d/10-matisse"
chmod 0440 "$ROOT/etc/sudoers.d/10-matisse"

install -d -m 0755 "$ROOT/etc/ssh/sshd_config.d"
cat > "$ROOT/etc/ssh/sshd_config.d/10-matisse.conf" <<'EOF'
PermitRootLogin yes
PasswordAuthentication yes
EOF

echo "=== [7/9] 适配 DRM/Panthor 环境变量与 Phosh 自动登录显示管理器 ==="
cat > "$ROOT/usr/local/sbin/matisse-drm-env" <<'EOF'
#!/bin/sh
set -u
mkdir -p /run/matisse /etc/profile.d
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
{
	if [ -n "$DSI_CARD" ]; then
		echo "export WLR_DRM_DEVICES=$DSI_CARD"
	fi
	echo "export PAN_MESA_DEBUG=noafbc"
	echo "export MOZ_ENABLE_WAYLAND=1"
	echo "export QT_QPA_PLATFORM=wayland"
} > /run/matisse/drm.env
cp /run/matisse/drm.env /etc/profile.d/50-matisse-drm.sh
chmod 0644 /run/matisse/drm.env /etc/profile.d/50-matisse-drm.sh
EOF
chmod 0755 "$ROOT/usr/local/sbin/matisse-drm-env"

{
	echo "PAN_MESA_DEBUG=noafbc"
	echo "MOZ_ENABLE_WAYLAND=1"
	echo "QT_QPA_PLATFORM=wayland"
} >> "$ROOT/etc/environment"

# 探测 phosh 会话实际命令
PHOSH_EXEC="/usr/bin/phosh-session"
if [ -f "$ROOT/usr/share/wayland-sessions/phosh.desktop" ]; then
	DETECTED_EXEC="$(grep -m1 '^Exec=' "$ROOT/usr/share/wayland-sessions/phosh.desktop" | cut -d= -f2- || true)"
	if [ -n "$DETECTED_EXEC" ]; then
		PHOSH_EXEC="$DETECTED_EXEC"
	fi
fi
echo "检测到 Phosh 会话入口: $PHOSH_EXEC"

cat > "$ROOT/usr/local/bin/matisse-phosh-session" <<EOF
#!/bin/sh
if [ -f /run/matisse/drm.env ]; then
	. /run/matisse/drm.env
else
	for dsi in /sys/class/drm/card*-DSI-1; do
		[ -d "\$dsi" ] || continue
		base="\$(basename "\$dsi")"
		card="\${base%-DSI-1}"
		if [ -e "/dev/dri/\$card" ]; then
			export WLR_DRM_DEVICES="/dev/dri/\$card"
			break
		fi
	done
fi
export PAN_MESA_DEBUG=noafbc
export MOZ_ENABLE_WAYLAND=1
export QT_QPA_PLATFORM=wayland
export XDG_SESSION_TYPE=wayland
export XDG_CURRENT_DESKTOP=Phosh:GNOME
exec $PHOSH_EXEC
EOF
chmod 0755 "$ROOT/usr/local/bin/matisse-phosh-session"

# 检测显示管理器类型 (greetd vs tinydm) 并配置
DM_SERVICE=""
if [ -f "$ROOT/etc/init.d/greetd" ] || [ -d "$ROOT/etc/greetd" ]; then
	DM_SERVICE="greetd"
	echo "显示管理器探测结果: greetd"
	install -d -m 0755 "$ROOT/etc/greetd"
	if [ -f "$ROOT/etc/greetd/config.toml" ]; then
		cp "$ROOT/etc/greetd/config.toml" "$ROOT/etc/greetd/config.toml.orig"
		echo "--- 原始 /etc/greetd/config.toml ---"
		cat "$ROOT/etc/greetd/config.toml"
		echo "------------------------------------"
	fi
	DEFAULT_GREETER_CMD="/usr/local/bin/matisse-phosh-session"
	if [ -x "$ROOT/usr/bin/phrog" ]; then
		cat > "$ROOT/usr/local/bin/matisse-phrog-greeter" <<'EOF'
#!/bin/sh
[ -f /run/matisse/drm.env ] && . /run/matisse/drm.env
export PAN_MESA_DEBUG=noafbc
export MOZ_ENABLE_WAYLAND=1
exec /usr/bin/phrog
EOF
		chmod 0755 "$ROOT/usr/local/bin/matisse-phrog-greeter"
		DEFAULT_GREETER_CMD="/usr/local/bin/matisse-phrog-greeter"
	fi
	GREETD_USER="greetd"
	if ! run_chroot "$ROOT" id greetd >/dev/null 2>&1; then
		GREETD_USER="$DEFAULT_USER"
	else
		for grp in video render input seat audio; do
			if run_chroot "$ROOT" getent group "$grp" >/dev/null 2>&1; then
				run_chroot "$ROOT" usermod -aG "$grp" greetd >/dev/null 2>&1 || true
			fi
		done
	fi
	cat > "$ROOT/etc/greetd/config.toml" <<EOF
[terminal]
vt = 1

[default_session]
command = "$DEFAULT_GREETER_CMD"
user = "$GREETD_USER"

[initial_session]
command = "/usr/local/bin/matisse-phosh-session"
user = "$DEFAULT_USER"
EOF
elif [ -f "$ROOT/etc/init.d/tinydm" ]; then
	DM_SERVICE="tinydm"
	echo "显示管理器探测结果: tinydm"
	install -d -m 0755 "$ROOT/var/lib/tinydm/default-session.d" "$ROOT/etc/conf.d"
	if [ -f "$ROOT/usr/share/wayland-sessions/phosh.desktop" ]; then
		ln -sf /usr/share/wayland-sessions/phosh.desktop "$ROOT/var/lib/tinydm/default-session.d/00-phosh.desktop"
	fi
	cat > "$ROOT/etc/conf.d/tinydm" <<EOF
TINYDM_USER="$DEFAULT_USER"
[ -f /run/matisse/drm.env ] && . /run/matisse/drm.env
export PAN_MESA_DEBUG=noafbc
export MOZ_ENABLE_WAYLAND=1
EOF
else
	echo "WARNING: 未检测到 greetd 或 tinydm init 脚本，检查 /etc/init.d/"
	ls -la "$ROOT/etc/init.d/"
fi

echo "=== [8/9] 编写并启用 6 个 OpenRC Matisse 服务并禁用冲突 usb-moded ==="
cat > "$ROOT/etc/init.d/matisse-firstboot" <<'EOF'
#!/sbin/openrc-run
description="Matisse firstboot ext4 partition resize"

depend() {
	need localmount
	before bootmisc
}

start() {
	if [ ! -f /etc/.matisse-resized ]; then
		ebegin "Resizing /dev/sdc88 ext4 rootfs"
		resize2fs /dev/sdc88 >/dev/null 2>&1 || true
		touch /etc/.matisse-resized
		eend 0
	fi
}
EOF

cat > "$ROOT/etc/init.d/matisse-drm-env" <<'EOF'
#!/sbin/openrc-run
description="Matisse detect DSI-1 DRM device for Phosh/wlroots"

depend() {
	after udev udev-settle dbus elogind
	before greetd tinydm
}

start() {
	ebegin "Generating /run/matisse/drm.env"
	/usr/local/sbin/matisse-drm-env
	eend $?
}
EOF

cat > "$ROOT/etc/init.d/matisse-usb-gadget" <<'EOF'
#!/sbin/openrc-run
description="Matisse USB ConfigFS Composite Gadget (NCM+ADB+ACM)"

depend() {
	need localmount
	after modules
	before matisse-adbd
}

start() {
	ebegin "Setting up USB ConfigFS gadget"
	/usr/local/sbin/matisse-usb-setup
	eend $?
}
EOF

cat > "$ROOT/etc/init.d/matisse-adbd" <<'EOF'
#!/sbin/openrc-run
description="Matisse static ADB daemon and UDC bind"
supervisor=supervise-daemon
command="/usr/local/bin/adbd"
respawn_delay=1
respawn_max=0

export PATH="${PATH}:/usr/local/sbin:/usr/local/bin"
export HOME="/root"
export TERM="linux"

depend() {
	need matisse-usb-gadget
}

start_post() {
	/usr/local/sbin/matisse-usb-bind >>/var/log/matisse-usb.log 2>&1 || true
}
EOF

cat > "$ROOT/etc/init.d/matisse-usb-rebind" <<'EOF'
#!/sbin/openrc-run
description="Matisse USB Gadget UDC & usb0 hotplug monitor"
supervisor=supervise-daemon
command="/usr/bin/python3"
command_args="/usr/local/sbin/matisse-usb-rebind"
respawn_delay=2
respawn_max=0

depend() {
	need matisse-adbd
	after udev udev-settle
}
EOF

cat > "$ROOT/etc/init.d/matisse-pwrkey" <<'EOF'
#!/sbin/openrc-run
description="Matisse 3s power-key soft poweroff daemon"
supervisor=supervise-daemon
command="/usr/local/bin/pwrkey_daemon"
respawn_delay=2
respawn_max=0

depend() {
	after udev udev-settle
}
EOF

chmod 0755 \
	"$ROOT/etc/init.d/matisse-firstboot" \
	"$ROOT/etc/init.d/matisse-drm-env" \
	"$ROOT/etc/init.d/matisse-usb-gadget" \
	"$ROOT/etc/init.d/matisse-adbd" \
	"$ROOT/etc/init.d/matisse-usb-rebind" \
	"$ROOT/etc/init.d/matisse-pwrkey"

# 禁用冲突 USB / 路由守护服务（usb-moded, usb-signaller, unudhcpd.usb0, routewrangler）
for rl in sysinit boot default shutdown; do
	rm -f \
		"$ROOT/etc/runlevels/$rl/"*usb-moded* \
		"$ROOT/etc/runlevels/$rl/"*usb_moded* \
		"$ROOT/etc/runlevels/$rl/"*usb-signaller* \
		"$ROOT/etc/runlevels/$rl/"*unudhcpd* \
		"$ROOT/etc/runlevels/$rl/routewrangler" \
		2>/dev/null || true
done

# 放行主线热点接口 ap0 通过 nftables 防火墙
install -d -m 0755 "$ROOT/etc/nftables.d"
cat > "$ROOT/etc/nftables.d/52_matisse_ap0.nft" <<'EOF'
#!/usr/sbin/nft -f
table inet filter {
	chain input {
		iifname "ap0" accept comment "Allow DHCP/DNS/traffic from ap0 hotspot"
	}
	chain forward {
		iifname "ap0" accept comment "Allow hotspot forwarding from ap0"
		oifname "ap0" ct state {established, related} accept comment "Allow established to ap0"
	}
}
EOF

add_rc() {
	local svc="$1" rl="$2"
	if [ -x "$ROOT/etc/init.d/$svc" ]; then
		run_chroot "$ROOT" rc-update add "$svc" "$rl" >/dev/null 2>&1 || true
		echo "  rc-update + $svc -> $rl"
	fi
}

# sysinit: 优先使用 eudev，清理冲突 mdev
rm -f "$ROOT/etc/runlevels/sysinit/mdev" 2>/dev/null || true
for s in devfs dmesg udev udev-trigger udev-settle; do
	add_rc "$s" sysinit
done
for s in modules sysctl hostname bootmisc syslog; do
	add_rc "$s" boot
done
for s in dbus elogind networkmanager bluetooth iio-sensor-proxy sshd matisse-firstboot matisse-drm-env matisse-usb-gadget matisse-adbd matisse-usb-rebind matisse-pwrkey; do
	add_rc "$s" default
done
if [ -n "$DM_SERVICE" ]; then
	add_rc "$DM_SERVICE" default
fi

# 开启 OpenRC 启动日志 (/var/log/rc.log)
if [ -f "$ROOT/etc/rc.conf" ]; then
	if grep -q '^#*rc_logger=' "$ROOT/etc/rc.conf"; then
		sed -i 's/^#*rc_logger=.*/rc_logger="YES"/' "$ROOT/etc/rc.conf"
	else
		echo 'rc_logger="YES"' >> "$ROOT/etc/rc.conf"
	fi
fi

echo "--- 检查 OpenRC runlevels 与 /etc/init.d/ 摘要 ---"
ls -la "$ROOT/etc/runlevels/sysinit" "$ROOT/etc/runlevels/boot" "$ROOT/etc/runlevels/default"

echo "=== [9/9] 清理缓存并打包校验单份 WSL ext4 镜像 ==="
rm -rf "$ROOT/var/cache/apk/"* "$ROOT/var/cache/distfiles/"* "$ROOT/tmp/"*
rm -f "$ROOT/etc/ssh/ssh_host_"* "$ROOT/etc/resolv.conf"
install -d -m 0755 "$ROOT/run/NetworkManager"
ln -sf /run/NetworkManager/resolv.conf "$ROOT/etc/resolv.conf"

# 设置时区
if [ -f "$ROOT/usr/share/zoneinfo/Asia/Shanghai" ]; then
	ln -sf /usr/share/zoneinfo/Asia/Shanghai "$ROOT/etc/localtime"
fi

USED_MB="$(du -sm "$ROOT" | awk '{print $1}')"
IMG_MB="$((USED_MB + 1536))"
echo "rootfs 内容约 ${USED_MB} MiB，生成 ${IMG_MB} MiB ext4 镜像: $RAW_IMG"
rm -f "$RAW_IMG"
truncate -s "${IMG_MB}M" "$RAW_IMG"
mkfs.ext4 -F -L "matisse-pmos" -d "$ROOT" "$RAW_IMG"
e2fsck -fy "$RAW_IMG" || { rc=$?; [ "$rc" -le 1 ] || exit "$rc"; }

# 清理临时解包目录和 apk 探测缓存，保证 WSL 仅留单份镜像
rm -rf "$ROOT" "$CACHE_DIR/apk_probe"
ls -lh "$RAW_IMG"
echo "BUILD_PMOS_SUCCESS: $RAW_IMG"
