#!/usr/bin/env bash
# 启动内置 logdw 吞吐接收器并在只读 Bionic 沙箱中运行原厂 mnld。
set -euo pipefail

ROOTFS="/opt/mtk-gnss/rootfs"
LOGDW_SOCK="$ROOTFS/dev/socket/logdw"
SINK_PID=""
MNLD_PID=""

cleanup() {
    if [ -n "$MNLD_PID" ]; then
        kill "$MNLD_PID" 2>/dev/null || true
        wait "$MNLD_PID" 2>/dev/null || true
    fi
    if [ -n "$SINK_PID" ]; then
        kill "$SINK_PID" 2>/dev/null || true
        wait "$SINK_PID" 2>/dev/null || true
    fi
}
trap cleanup EXIT INT TERM

/usr/local/sbin/mtk-logdw-sink "$LOGDW_SOCK" &
SINK_PID=$!

for _ in $(seq 1 50); do
    [ -S "$LOGDW_SOCK" ] && break
    sleep 0.05
done

# 启动原厂 mnld（不污染宿主环境）
env -i LD_PRELOAD=/data/vendor/gps/libmtk_props_shim.so \
    PATH=/vendor/bin:/system/bin \
    chroot "$ROOTFS" /vendor/bin/mnld &
MNLD_PID=$!

wait "$MNLD_PID"
