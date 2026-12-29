#!/usr/bin/env bash
# 只读挂载 super 分区内的 system_a/system_ext_a/vendor_a 与 APEX，构建原厂 mnld Bionic 沙箱。
# 严禁以读写方式挂载或修改 super 分区。
set -euo pipefail

SUPER="/dev/disk/by-partlabel/super"
ROOTFS="/opt/mtk-gnss/rootfs"
STATE="/var/lib/mtk-gnss"
APEX_DIR="$STATE/apex"

mkdir -p "$ROOTFS" "$APEX_DIR"

if ! mountpoint -q "$ROOTFS" || [ ! -x "$ROOTFS/vendor/bin/mnld" ]; then
    # 解析 Android LP 元数据（只读读取 offset 0x3000），获取线性 erofs 分区范围
    mapfile -t PARTS < <(python3 - <<'PY'
import struct

SUPER = "/dev/disk/by-partlabel/super"
WANT = {"system_a", "system_ext_a", "vendor_a"}

with open(SUPER, "rb") as f:
    f.seek(0x3000)
    hdr = f.read(256)
    magic, major, minor, hdr_size = struct.unpack_from("<IHH I", hdr, 0)
    if magic != 0x414C5030:
        raise SystemExit(f"bad LP magic: {hex(magic)}")
    tables_size = struct.unpack_from("<I", hdr, 44)[0]
    p_off, p_num, p_sz = struct.unpack_from("<III", hdr, 80)
    e_off, e_num, e_sz = struct.unpack_from("<III", hdr, 92)
    f.seek(0x3000 + hdr_size)
    tables = f.read(tables_size)

    exts = []
    for i in range(e_num):
        o = e_off + i * e_sz
        num_sec, tgt_type, tgt_data, tgt_src = struct.unpack_from("<QIQI", tables, o)
        exts.append((num_sec, tgt_type, tgt_data, tgt_src))

    found = {}
    for i in range(p_num):
        o = p_off + i * p_sz
        name = tables[o:o+36].split(b"\x00", 1)[0].decode("ascii", "ignore")
        attrs, first_ext, num_ext, group_idx = struct.unpack_from("<IIII", tables, o + 36)
        if name in WANT:
            if num_ext != 1:
                raise SystemExit(f"partition {name} has {num_ext} extents (expected 1)")
            num_sec, tgt_type, tgt_data, tgt_src = exts[first_ext]
            if tgt_type != 0:
                raise SystemExit(f"partition {name} extent target_type={tgt_type} != linear")
            found[name] = (tgt_data, num_sec)

for name in ("system_a", "system_ext_a", "vendor_a"):
    if name not in found:
        raise SystemExit(f"missing partition: {name}")
    s, n = found[name]
    print(f"{name} {s} {n}")
PY
)

    mount_ro_part() {
        local name="$1" start_sec="$2" num_sec="$3" target="$4"
        local offset=$((start_sec * 512))
        local sizelimit=$((num_sec * 512))
        local loopdev
        if mountpoint -q "$target"; then
            return 0
        fi
        mkdir -p "$target"
        loopdev=$(losetup --find --show --read-only --offset "$offset" --sizelimit "$sizelimit" "$SUPER")
        mount -t erofs -o ro "$loopdev" "$target"
    }

    for line in "${PARTS[@]}"; do
        read -r pname pstart pnum <<< "$line"
        case "$pname" in
            system_a)     mount_ro_part "$pname" "$pstart" "$pnum" "$ROOTFS" ;;
            system_ext_a) mount_ro_part "$pname" "$pstart" "$pnum" "$ROOTFS/system_ext" ;;
            vendor_a)     mount_ro_part "$pname" "$pstart" "$pnum" "$ROOTFS/vendor" ;;
        esac
    done
fi

# 提取 runtime 与 vndk v31 的 apex_payload.img（只读来源）
if [ ! -f "$APEX_DIR/com.android.runtime.img" ] || [ ! -f "$APEX_DIR/com.android.vndk.v31.img" ]; then
    python3 - <<'PY'
import os, zipfile

pairs = [
    ("/opt/mtk-gnss/rootfs/system/apex/com.android.runtime.apex", "/var/lib/mtk-gnss/apex/com.android.runtime.img"),
    ("/opt/mtk-gnss/rootfs/system_ext/apex/com.android.vndk.v31.apex", "/var/lib/mtk-gnss/apex/com.android.vndk.v31.img"),
]
for src, dst in pairs:
    if os.path.exists(dst) and os.path.getsize(dst) > 0:
        continue
    tmp = dst + ".tmp"
    with zipfile.ZipFile(src, "r") as zf, zf.open("apex_payload.img") as fin, open(tmp, "wb") as fout:
        while True:
            buf = fin.read(1024 * 1024)
            if not buf:
                break
            fout.write(buf)
    os.replace(tmp, dst)
PY
fi

# 挂载 APEX
if ! mountpoint -q "$ROOTFS/apex"; then
    mount -t tmpfs -o mode=0755,nosuid,nodev tmpfs "$ROOTFS/apex"
fi
mkdir -p "$ROOTFS/apex/com.android.runtime" "$ROOTFS/apex/com.android.vndk.v31"
if ! mountpoint -q "$ROOTFS/apex/com.android.runtime"; then
    mount -o ro,loop "$APEX_DIR/com.android.runtime.img" "$ROOTFS/apex/com.android.runtime"
fi
if ! mountpoint -q "$ROOTFS/apex/com.android.vndk.v31"; then
    mount -o ro,loop "$APEX_DIR/com.android.vndk.v31.img" "$ROOTFS/apex/com.android.vndk.v31"
fi

# 挂载 proc / sys / dev / 独立 dev/socket / data / linkerconfig
if ! mountpoint -q "$ROOTFS/proc"; then
    mount -t proc proc "$ROOTFS/proc"
fi
if ! mountpoint -q "$ROOTFS/sys"; then
    mount -t sysfs sysfs "$ROOTFS/sys"
fi
if ! mountpoint -q "$ROOTFS/dev"; then
    mount --bind /dev "$ROOTFS/dev"
fi
if ! mountpoint -q "$ROOTFS/dev/socket"; then
    mkdir -p "$ROOTFS/dev/socket"
    mount -t tmpfs -o mode=0755,nosuid,nodev tmpfs "$ROOTFS/dev/socket"
fi
# 纯只读挂载原厂产线 nvdata（overlay 到内存 tmpfs 兼容 libnvram.so）/ nvcfg + 只读 /dev/block/by-name/*
if ! mountpoint -q "$ROOTFS/mnt"; then
    mount -t tmpfs -o mode=0755,nosuid,nodev tmpfs "$ROOTFS/mnt"
fi
mkdir -p "$ROOTFS/mnt/.nvdata_ro" "$ROOTFS/mnt/.nvdata_upper" "$ROOTFS/mnt/.nvdata_work" \
         "$ROOTFS/mnt/vendor/nvdata" "$ROOTFS/mnt/vendor/nvcfg"

# 若旧版直接以 ext4 挂载了 nvdata，先卸载以便切换为 ro lowerdir + tmpfs overlay
if mountpoint -q "$ROOTFS/mnt/vendor/nvdata"; then
    if ! awk -v mp="$ROOTFS/mnt/vendor/nvdata" '$2==mp && $3=="overlay"{f=1} END{exit !f}' /proc/mounts; then
        umount "$ROOTFS/mnt/vendor/nvdata" || true
    fi
fi

if [ -e /dev/disk/by-partlabel/nvdata ] && ! mountpoint -q "$ROOTFS/mnt/.nvdata_ro"; then
    mount -t ext4 -o ro,noload,nosuid,nodev,noexec /dev/disk/by-partlabel/nvdata "$ROOTFS/mnt/.nvdata_ro" || \
    mount -t ext4 -o ro,nosuid,nodev,noexec /dev/disk/by-partlabel/nvdata "$ROOTFS/mnt/.nvdata_ro" || true
fi
if mountpoint -q "$ROOTFS/mnt/.nvdata_ro" && ! mountpoint -q "$ROOTFS/mnt/vendor/nvdata"; then
    mount -t overlay overlay \
        -o "lowerdir=$ROOTFS/mnt/.nvdata_ro,upperdir=$ROOTFS/mnt/.nvdata_upper,workdir=$ROOTFS/mnt/.nvdata_work" \
        "$ROOTFS/mnt/vendor/nvdata" || true
fi
if [ -e /dev/disk/by-partlabel/nvcfg ] && ! mountpoint -q "$ROOTFS/mnt/vendor/nvcfg"; then
    mount -t ext4 -o ro,noload,nosuid,nodev,noexec /dev/disk/by-partlabel/nvcfg "$ROOTFS/mnt/vendor/nvcfg" || \
    mount -t ext4 -o ro,nosuid,nodev,noexec /dev/disk/by-partlabel/nvcfg "$ROOTFS/mnt/vendor/nvcfg" || true
fi

# 提供内核级强制只读 /dev/block/by-name/{nvram,nvdata,nvcfg} 供 libfs_mgr/libnvram 解析 fstab.mt6983
mkdir -p /dev/block/by-name
if [ -e /dev/disk/by-partlabel/nvram ]; then
    NVRAM_LOOP=$(losetup -j /dev/disk/by-partlabel/nvram | awk -F: 'NR==1{print $1}')
    if [ -z "$NVRAM_LOOP" ]; then
        NVRAM_LOOP=$(losetup --find --show --read-only /dev/disk/by-partlabel/nvram)
    fi
    ln -sf "$NVRAM_LOOP" /dev/block/by-name/nvram
fi
[ -e /dev/disk/by-partlabel/nvdata ] && ln -sf /dev/disk/by-partlabel/nvdata /dev/block/by-name/nvdata
[ -e /dev/disk/by-partlabel/nvcfg ] && ln -sf /dev/disk/by-partlabel/nvcfg /dev/block/by-name/nvcfg

# 持久化 /data/vendor/gps（保留星历、历书、收敛晶振频偏 mtkgps.dat / cache.dat）
mkdir -p "$STATE/data/vendor/gps/mtk_gnss"
chmod 0777 "$STATE/data/vendor/gps" "$STATE/data/vendor/gps/mtk_gnss"
if ! mountpoint -q "$ROOTFS/data"; then
    mount -t tmpfs -o mode=0755,nosuid,nodev tmpfs "$ROOTFS/data"
fi
mkdir -p "$ROOTFS/data/vendor/gps"
if ! mountpoint -q "$ROOTFS/data/vendor/gps"; then
    mount --bind "$STATE/data/vendor/gps" "$ROOTFS/data/vendor/gps"
fi
chmod 0777 "$ROOTFS/data/vendor/gps" "$ROOTFS/data/vendor/gps/mtk_gnss"
if [ ! -f "$ROOTFS/data/vendor/gps/MNL_Config.xml" ] && [ -f "$ROOTFS/vendor/etc/MNL_Config.xml" ]; then
    cp -f "$ROOTFS/vendor/etc/MNL_Config.xml" "$ROOTFS/data/vendor/gps/MNL_Config.xml"
    chmod 0644 "$ROOTFS/data/vendor/gps/MNL_Config.xml"
fi

if ! mountpoint -q "$ROOTFS/linkerconfig"; then
    mount -t tmpfs -o mode=0755,nosuid,nodev tmpfs "$ROOTFS/linkerconfig"
fi
cp -f "$STATE/ld.config.txt" "$ROOTFS/linkerconfig/ld.config.txt"
chmod 0644 "$ROOTFS/linkerconfig/ld.config.txt"

if [ -f "$STATE/libmtk_props_shim.so" ]; then
    cp -f "$STATE/libmtk_props_shim.so" "$ROOTFS/data/vendor/gps/libmtk_props_shim.so"
    chmod 0755 "$ROOTFS/data/vendor/gps/libmtk_props_shim.so"
fi

echo "MTK_GNSS_SANDBOX_READY"
