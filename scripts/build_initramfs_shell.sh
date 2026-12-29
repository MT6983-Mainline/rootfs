#!/usr/bin/env bash
set -euo pipefail
source /home/cjh/workspace/MT6983-Mainline/scripts/env.sh

SRC_SCRIPTS="/mnt/e/xiaomi/MT6983-Mainline/scripts"
BUSYBOX_BIN="/home/cjh/workspace/MT6983-Mainline/references/MT6895-Mainline/initramfs/root/bin/busybox"
ADBD_BIN="/home/cjh/workspace/MT6983-Mainline/references/MT6895-Mainline/initramfs/root/adbd"
DIR="/home/cjh/workspace/MT6983-Mainline/initramfs_shell"
ROOT="$DIR/root"

rm -rf "$ROOT"
mkdir -p "$ROOT"/{bin,sbin,usr/bin,usr/sbin,proc,sys,dev,dev/pts,tmp,run,root,mnt,newroot,etc}

# 1. 安装静态 ARM64 BusyBox 并创建全量 applet 软链
cp "$BUSYBOX_BIN" "$ROOT/bin/busybox"
chmod 755 "$ROOT/bin/busybox"

APPLETS=(
	ash awk base64 basename blkid cat chmod chown cp cut date dd df dirname
	dmesg du echo env expr false fdisk find free fsck grep gunzip gzip halt
	head hexdump id ifconfig insmod ip kill less ln losetup ls lsmod md5sum
	mdev mkdir mke2fs modprobe mount mv nc od ping poweroff printf ps pwd
	readlink realpath reboot rm rmdir rmmod route sed seq sh sha256sum sleep
	sort stat switch_root sync tail tar tee test top touch tr true umount
	uname uniq uptime vi wc wget whoami xargs yes zcat
)
for app in "${APPLETS[@]}"; do
	ln -sf busybox "$ROOT/bin/$app"
done

# 2. 安装静态 ARM64 adbd 与 Mali CSF 固件
cp "$ADBD_BIN" "$ROOT/bin/adbd"
chmod 755 "$ROOT/bin/adbd"
ln -sf bin/adbd "$ROOT/adbd"

MALI_FW_SRC="/home/cjh/workspace/MT6983-Mainline/references/MT6895-Mainline/initramfs/root/lib/firmware/arm/mali/arch10.8/mali_csffw.bin"
mkdir -p "$ROOT/lib/firmware/arm/mali/arch10.8"
cp "$MALI_FW_SRC" "$ROOT/lib/firmware/arm/mali/arch10.8/mali_csffw.bin"
chmod 644 "$ROOT/lib/firmware/arm/mali/arch10.8/mali_csffw.bin"

# 3. 编译静态工具 (ttygs_shell, fastboot, touch_test & pwrkey_daemon)
aarch64-linux-gnu-gcc -static -Os -Wall -Wextra -o "$ROOT/bin/ttygs_shell" "$SRC_SCRIPTS/ttygs_shell.c"
aarch64-linux-gnu-gcc -static -Os -Wall -Wextra -o "$ROOT/bin/fastboot" "$SRC_SCRIPTS/matisse_fastboot.c"
aarch64-linux-gnu-gcc -static -Os -Wall -Wextra -o "$ROOT/bin/touch_test" "$SRC_SCRIPTS/touch_test.c"
aarch64-linux-gnu-gcc -static -Os -Wall -Wextra -o "$ROOT/bin/pwrkey_daemon" "$SRC_SCRIPTS/pwrkey_daemon.c"
aarch64-linux-gnu-strip "$ROOT/bin/ttygs_shell" "$ROOT/bin/fastboot" "$ROOT/bin/touch_test" "$ROOT/bin/pwrkey_daemon"
ln -sf fastboot "$ROOT/bin/rb"
ln -sf touch_test "$ROOT/bin/input_test"

# 4. 安装 /init_matisse 与便捷工具 (/bin/log, /bin/status, /bin/boot_rootfs)
tr -d '\r' < "$SRC_SCRIPTS/init_shell.sh" > "$ROOT/init_matisse"
chmod 755 "$ROOT/init_matisse"

cat > "$ROOT/bin/log" <<'EOF'
#!/bin/sh
exec dmesg "$@"
EOF
chmod 755 "$ROOT/bin/log"

cat > "$ROOT/bin/status" <<'EOF'
#!/bin/sh
echo "=== Kernel & Deadman ==="
uname -a
uptime
free -m | head -n 3
echo "Deadman: $(cat /sys/kernel/matisse_deadman 2>/dev/null)"
echo ""
echo "=== Display (DRM / FB) ==="
echo "/sys/class/drm: $(ls /sys/class/drm 2>/dev/null | tr '\n' ' ')"
for dsi in /sys/class/drm/card*-DSI-1; do
	[ -d "$dsi" ] || continue
	echo "$(basename "$dsi"): status=$(cat "$dsi/status" 2>/dev/null) enabled=$(cat "$dsi/enabled" 2>/dev/null)"
	echo "modes: $(tr '\n' ',' < "$dsi/modes" 2>/dev/null)"
done
echo "fb0: name=$(cat /sys/class/graphics/fb0/name 2>/dev/null) virtual_size=$(cat /sys/class/graphics/fb0/virtual_size 2>/dev/null)"
for bl in /sys/class/backlight/*; do
	[ -d "$bl" ] && echo "backlight $(basename "$bl"): brightness=$(cat "$bl/brightness" 2>/dev/null)/$(cat "$bl/max_brightness" 2>/dev/null)"
done
echo ""
echo "=== Input Devices (Touch & Keys) ==="
for ev in /sys/class/input/event*; do
	[ -e "$ev" ] && echo "  $(basename "$ev"): $(cat "$ev/device/name" 2>/dev/null)"
done
echo ""
echo "=== Battery & Charger ==="
for psy in /sys/class/power_supply/*; do
	[ -d "$psy" ] || continue
	echo "  $(basename "$psy"): type=$(cat "$psy/type" 2>/dev/null) status=$(cat "$psy/status" 2>/dev/null) online=$(cat "$psy/online" 2>/dev/null) cap=$(cat "$psy/capacity" 2>/dev/null)% v=$(cat "$psy/voltage_now" 2>/dev/null)uV i=$(cat "$psy/current_now" 2>/dev/null)uA temp=$(cat "$psy/temp" 2>/dev/null)"
done
echo ""
echo "=== CPUFreq ==="
for pol in /sys/devices/system/cpu/cpufreq/policy*; do
	[ -d "$pol" ] || continue
	echo "  $(basename "$pol") [$(cat "$pol/related_cpus" 2>/dev/null)]: cur=$(cat "$pol/scaling_cur_freq" 2>/dev/null)kHz range=$(cat "$pol/cpuinfo_min_freq" 2>/dev/null)..$(cat "$pol/cpuinfo_max_freq" 2>/dev/null)kHz gov=$(cat "$pol/scaling_governor" 2>/dev/null)"
done
echo ""
echo "=== GPU (Panthor / GPUEB) ==="
echo "/dev/dri: $(ls /dev/dri 2>/dev/null | tr '\n' ' ')"
for df in /sys/class/devfreq/*13000000*; do
	[ -d "$df" ] || continue
	echo "devfreq $(basename "$df"): cur=$(cat "$df/cur_freq" 2>/dev/null)Hz range=$(cat "$df/min_freq" 2>/dev/null)..$(cat "$df/max_freq" 2>/dev/null)Hz gov=$(cat "$df/governor" 2>/dev/null)"
done
if [ -r /sys/kernel/debug/gpueb_gpufreq_status ]; then
	grep -E 'cur_oppidx|opp_num|cur_fgpu|cur_fstack|cur_vgpu|cur_vstack|power_control|shader_present|power_count' /sys/kernel/debug/gpueb_gpufreq_status | tr '\n' ' '; echo ""
fi
echo ""
echo "=== USB Composite (NCM + ADB + ACM) ==="
UDC_NAME="$(ls /sys/class/udc 2>/dev/null | head -n 1)"
echo "UDC $UDC_NAME: state=$(cat /sys/class/udc/$UDC_NAME/state 2>/dev/null) speed=$(cat /sys/class/udc/$UDC_NAME/current_speed 2>/dev/null)"
echo "Gadget funcs: $(ls /sys/kernel/config/usb_gadget/g1/configs/c.1 2>/dev/null | grep '^f[0-9]' | tr '\n' ' ')"
echo "adbd pids: $(pidof adbd 2>/dev/null || ps | awk '/adbd/ && !/awk/{printf "%s ", $1}')"
echo "usb0 IP: $(ip -o -4 addr show usb0 2>/dev/null | awk '{print $4}' | tr '\n' ' ')"
echo "/dev/ttyGS0: $([ -c /dev/ttyGS0 ] && echo PRESENT || echo MISSING)"
echo ""
echo "=== UFS Partitions ==="
echo "sd* partitions: $(grep -c 'sd[a-z][0-9]' /proc/partitions 2>/dev/null) (total proc lines=$(wc -l < /proc/partitions 2>/dev/null))"
EOF
chmod 755 "$ROOT/bin/status"

cat > "$ROOT/bin/boot_rootfs" <<'EOF'
#!/bin/sh
set -e

if [ "$#" -lt 1 ]; then
	echo "Usage: boot_rootfs <block_dev_or_img> [--ro|--rw] [--chroot|--switch]"
	echo "  Default: --ro --chroot (safe inspection without replacing initramfs)"
	exit 1
fi

TARGET="$1"
shift
RO_FLAG="ro"
MODE="chroot"

for arg in "$@"; do
	case "$arg" in
		--ro) RO_FLAG="ro" ;;
		--rw) RO_FLAG="rw" ;;
		--chroot) MODE="chroot" ;;
		--switch) MODE="switch" ;;
		*) echo "Unknown option: $arg"; exit 1 ;;
	esac
done

DEV="$TARGET"
LOOP_DEV=""
if [ -f "$TARGET" ]; then
	LOOP_DEV="$(losetup -f)"
	losetup "$LOOP_DEV" "$TARGET"
	DEV="$LOOP_DEV"
	echo "Attached $TARGET -> $DEV"
elif [ ! -b "$TARGET" ]; then
	echo "ERROR: $TARGET is neither a block device nor an image file"
	exit 1
fi

mkdir -p /newroot
mount -o "$RO_FLAG" "$DEV" /newroot
echo "Mounted $DEV ($RO_FLAG) on /newroot"

if [ "$MODE" = "chroot" ]; then
	mkdir -p /newroot/proc /newroot/sys /newroot/dev /newroot/tmp
	mount --bind /proc /newroot/proc 2>/dev/null || true
	mount --bind /sys /newroot/sys 2>/dev/null || true
	mount --bind /dev /newroot/dev 2>/dev/null || true
	SH="/bin/sh"
	[ -x /newroot/bin/bash ] && SH="/bin/bash"
	echo "Entering chroot ($SH)..."
	chroot /newroot "$SH" || true
	umount /newroot/dev 2>/dev/null || true
	umount /newroot/sys 2>/dev/null || true
	umount /newroot/proc 2>/dev/null || true
	umount /newroot 2>/dev/null || true
	[ -n "$LOOP_DEV" ] && losetup -d "$LOOP_DEV" 2>/dev/null || true
	echo "Cleaned up chroot and unmounted /newroot."
	exit 0
fi

# --switch: 切换至完整 Linux rootfs (/sbin/init)
INIT_BIN="/sbin/init"
if [ ! -x "/newroot$INIT_BIN" ]; then
	if [ -x /newroot/lib/systemd/systemd ]; then
		INIT_BIN="/lib/systemd/systemd"
	elif [ -x /newroot/bin/sh ]; then
		INIT_BIN="/bin/sh"
	else
		echo "ERROR: no /sbin/init found in /newroot!"
		exit 1
	fi
fi

mkdir -p /newroot/proc /newroot/sys /newroot/dev /newroot/run /newroot/tmp /newroot/dev/pts
mount -t proc proc /newroot/proc 2>/dev/null || mount --move /proc /newroot/proc
mount -t sysfs sysfs /newroot/sys 2>/dev/null || mount --move /sys /newroot/sys
mount --move /dev /newroot/dev
mount --move /run /newroot/run 2>/dev/null || true
mount --move /tmp /newroot/tmp 2>/dev/null || true

echo "Switching root to $INIT_BIN..."
exec switch_root /newroot "$INIT_BIN"
EOF
chmod 755 "$ROOT/bin/boot_rootfs"

# 基础 /etc 文件
cat > "$ROOT/etc/passwd" <<'EOF'
root:x:0:0:root:/root:/bin/sh
EOF
cat > "$ROOT/etc/group" <<'EOF'
root:x:0:
EOF
echo "matisse" > "$ROOT/etc/hostname"

# 5. 打包 initramfs_shell.cpio.lz4
(cd "$ROOT" && find . | cpio -H newc -o --owner=0:0 | lz4 -l -9 > "$DIR/initramfs_shell.cpio.lz4")
ls -lh "$ROOT/bin/adbd" "$ROOT/bin/busybox" "$ROOT/bin/ttygs_shell" "$ROOT/bin/fastboot" "$ROOT/lib/firmware/arm/mali/arch10.8/mali_csffw.bin" "$DIR/initramfs_shell.cpio.lz4"
echo "BUILD_INITRAMFS_SHELL_OK"
