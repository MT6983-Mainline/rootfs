#!/bin/sh
# Redmi K50 Pro (matisse) Phase 5B 初始化脚本 (/init_matisse)
# 启用 USB 三合一 ConfigFS 复合设备 (NCM 网卡 + ADB + ACM 串口) 与 Rootfs 引导支持

export PATH=/bin:/sbin:/usr/bin:/usr/sbin
export HOME=/root

mkdir -p /proc /sys /dev /dev/pts /tmp /run /root /mnt /newroot

mount -t proc proc /proc 2>/dev/null || true
mount -t sysfs sysfs /sys 2>/dev/null || true
if ! grep -q " /dev devtmpfs " /proc/mounts 2>/dev/null; then
	mount -t devtmpfs devtmpfs /dev 2>/dev/null || true
fi
mkdir -p /dev/pts
mount -t devpts devpts /dev/pts -o mode=0620,ptmxmode=0666 2>/dev/null || true
if [ ! -e /dev/ptmx ]; then
	ln -sf pts/ptmx /dev/ptmx 2>/dev/null || true
fi
mount -t tmpfs tmpfs /tmp 2>/dev/null || true
mount -t tmpfs tmpfs /run 2>/dev/null || true
mount -t configfs none /sys/kernel/config 2>/dev/null || true
mount -t debugfs none /sys/kernel/debug 2>/dev/null || true

mdev -s 2>/dev/null || true

# 优先解除 38s 早期 deadman 自动重启（同时清除 bootloader 标志）
DEADMAN_MSG="unknown"
if [ -w /sys/kernel/matisse_deadman ]; then
	if echo 0 > /sys/kernel/matisse_deadman 2>/dev/null; then
		DEADMAN_MSG="$(cat /sys/kernel/matisse_deadman 2>/dev/null)"
	fi
fi

# 0. 若存在跳过标志则直接进入救援调试壳；否则检测并自动 switch_root 到 Arch Linux ARM (matisse-arch)
SKIP_ROOTFS=0
if grep -qw "matisse_shell=1" /proc/cmdline 2>/dev/null; then
	SKIP_ROOTFS=1
fi

if [ "$SKIP_ROOTFS" = "0" ]; then
	ROOT_DEV=""
	i=0
	while [ "$i" -lt 60 ]; do
		mdev -s 2>/dev/null || true
		ROOT_DEV="$(blkid -L matisse-arch 2>/dev/null || true)"
		if [ -z "$ROOT_DEV" ] && [ -b /dev/sdc88 ]; then
			if blkid /dev/sdc88 2>/dev/null | grep -q 'TYPE="ext4"'; then
				ROOT_DEV="/dev/sdc88"
			fi
		fi
		[ -n "$ROOT_DEV" ] && break
		sleep 0.1
		i=$((i + 1))
	done

	if [ -n "$ROOT_DEV" ] && [ -b "$ROOT_DEV" ]; then
		mkdir -p /newroot
		if mount -t ext4 -o rw,noatime "$ROOT_DEV" /newroot 2>/dev/null; then
			INIT_BIN=""
			if [ -x /newroot/sbin/init ]; then
				INIT_BIN="/sbin/init"
			elif [ -x /newroot/usr/lib/systemd/systemd ]; then
				INIT_BIN="/usr/lib/systemd/systemd"
			elif [ -x /newroot/lib/systemd/systemd ]; then
				INIT_BIN="/lib/systemd/systemd"
			fi

			if [ -f /newroot/etc/matisse-rootfs ] && [ -n "$INIT_BIN" ]; then
				echo "MATISSE-INIT: Switching root to $ROOT_DEV ($INIT_BIN)..." > /dev/kmsg 2>/dev/null || true
				umount /sys/kernel/debug 2>/dev/null || true
				umount /sys/kernel/config 2>/dev/null || true
				umount /dev/pts 2>/dev/null || true
				umount /tmp 2>/dev/null || true
				mkdir -p /newroot/proc /newroot/sys /newroot/dev /newroot/run
				mount --move /proc /newroot/proc 2>/dev/null || true
				mount --move /sys /newroot/sys 2>/dev/null || true
				mount --move /dev /newroot/dev 2>/dev/null || true
				mount --move /run /newroot/run 2>/dev/null || true
				exec /bin/switch_root /newroot "$INIT_BIN"
			fi
			umount /newroot 2>/dev/null || true
		fi
	fi
fi

# 1. 创建 USB ConfigFS 三合一复合设备: NCM + ADB (MI_02) + ACM
GADGET="/sys/kernel/config/usb_gadget/g1"
UDC_NAME="$(ls /sys/class/udc 2>/dev/null | head -n 1)"

if [ -n "$UDC_NAME" ] && [ -d /sys/kernel/config/usb_gadget ]; then
	mkdir -p "$GADGET"
	echo 0x18d1 > "$GADGET/idVendor"
	echo 0x4ee4 > "$GADGET/idProduct"
	echo 0xEF > "$GADGET/bDeviceClass"
	echo 0x02 > "$GADGET/bDeviceSubClass"
	echo 0x01 > "$GADGET/bDeviceProtocol"

	mkdir -p "$GADGET/strings/0x409"
	echo "matisse-mainline" > "$GADGET/strings/0x409/serialnumber"
	echo "Xiaomi" > "$GADGET/strings/0x409/manufacturer"
	echo "Redmi K50 Pro Mainline" > "$GADGET/strings/0x409/product"

	mkdir -p "$GADGET/configs/c.1/strings/0x409"
	echo "ncm+adb+acm" > "$GADGET/configs/c.1/strings/0x409/configuration"
	echo 500 > "$GADGET/configs/c.1/MaxPower"

	# 功能 1: NCM 网卡 (接口 0/1)
	mkdir -p "$GADGET/functions/ncm.usb0"
	echo "02:4d:54:69:83:02" > "$GADGET/functions/ncm.usb0/host_addr" 2>/dev/null || true
	echo "02:4d:54:69:83:01" > "$GADGET/functions/ncm.usb0/dev_addr" 2>/dev/null || true
	ln -sf "$GADGET/functions/ncm.usb0" "$GADGET/configs/c.1/f1.ncm"

	# 功能 2: ADB FunctionFS (固定为 MI_02)
	mkdir -p "$GADGET/functions/ffs.adb"
	ln -sf "$GADGET/functions/ffs.adb" "$GADGET/configs/c.1/f2.adb"

	# 功能 3: CDC-ACM 串口 (/dev/ttyGS0)
	mkdir -p "$GADGET/functions/acm.ttyGS0"
	ln -sf "$GADGET/functions/acm.ttyGS0" "$GADGET/configs/c.1/f3.acm"

	# 挂载 FunctionFS 并后台守护 adbd
	mkdir -p /dev/usb-ffs/adb
	mount -t functionfs adb /dev/usb-ffs/adb 2>/dev/null || true

	if [ -x /bin/adbd ]; then
		(
			while true; do
				PATH=/bin:/sbin:/usr/bin:/usr/sbin HOME=/root TERM=linux /bin/adbd >/dev/null 2>&1
				sleep 1
			done
		) &
	fi

	# 等待 adbd 写完 ep1 描述符后再绑定 UDC（最多 5 秒）
	i=0
	while [ ! -e /dev/usb-ffs/adb/ep1 ] && [ "$i" -lt 100 ]; do
		sleep 0.05
		i=$((i + 1))
	done

	echo "$UDC_NAME" > "$GADGET/UDC" 2>/dev/null || true
fi

# 2. 配置本地回环与 USB NCM 网络接口
ip link set lo up 2>/dev/null || true
if ip link show usb0 >/dev/null 2>&1; then
	ip addr add 172.16.42.1/24 dev usb0 2>/dev/null || true
	ip link set usb0 up 2>/dev/null || true
fi

# 3. 检查 deadman 状态（若前置流程尚未解除则再次解除）
if [ "$DEADMAN_MSG" = "unknown" ] && [ -w /sys/kernel/matisse_deadman ]; then
	if echo 0 > /sys/kernel/matisse_deadman 2>/dev/null; then
		DEADMAN_MSG="$(cat /sys/kernel/matisse_deadman 2>/dev/null)"
	fi
fi

# 启动电源键长按 3 秒软关机守护进程
if [ -x /bin/pwrkey_daemon ]; then
	/bin/pwrkey_daemon >/dev/null 2>&1 &
fi

# 降低控制台日志等级，避免低级 printk 刷屏影响交互
if [ -w /proc/sys/kernel/printk ]; then
	echo 4 > /proc/sys/kernel/printk 2>/dev/null || true
fi

# 等待 ttyGS0 节点
i=0
while [ ! -c /dev/ttyGS0 ] && [ "$i" -lt 40 ]; do
	sleep 0.05
	i=$((i + 1))
done

# 4. 在屏幕 fbcon 与 kmsg 输出状态横幅
{
	echo ""
	echo "=========================================================="
	echo "  Redmi K50 Pro (matisse) Phase 5B Debug & Rootfs Boot"
	echo "=========================================================="
	echo "Kernel   : $(uname -r)"
	echo "Deadman  : $DEADMAN_MSG (/sys/kernel/matisse_deadman)"
	echo "DRM/FB   : $(ls /sys/class/drm 2>/dev/null | tr '\n' ' ')"
	echo "Panel    : status=$(cat /sys/class/drm/card0-DSI-1/status 2>/dev/null) enabled=$(cat /sys/class/drm/card0-DSI-1/enabled 2>/dev/null)"
	echo "UFS      : $(grep -c 'sd[a-z][0-9]' /proc/partitions 2>/dev/null) partitions"
	echo "USB UDC  : $UDC_NAME -> $(cat /sys/class/udc/$UDC_NAME/state 2>/dev/null)"
	echo "  [1] ADB    : adb -s matisse-mainline shell (VID=18D1 PID=4EE4)"
	echo "  [2] NCM    : usb0 172.16.42.1/24 (host 172.16.42.2)"
	echo "  [3] Serial : /dev/ttyGS0 (CDC-ACM COM port)"
	echo "Tools    : status | log | boot_rootfs <dev_or_img> | fastboot | poweroff -f (hold PWR 3s = poweroff)"
	echo "=========================================================="
} | tee /dev/tty0 > /dev/kmsg 2>/dev/null || true

exec /bin/ttygs_shell /dev/ttyGS0
