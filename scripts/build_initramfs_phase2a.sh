#!/usr/bin/env bash
set -euo pipefail
source /home/cjh/workspace/MT6983-Mainline/scripts/env.sh
DIR="/home/cjh/workspace/MT6983-Mainline/initramfs_phase2a"
mkdir -p "$DIR/root"
cp /mnt/e/xiaomi/MT6983-Mainline/scripts/init_matisse.c "$DIR/init_matisse.c"
aarch64-linux-gnu-gcc -nostdlib -static -fno-stack-protector -fno-builtin -ffreestanding -Os -Wall -Wextra -o "$DIR/root/init_matisse" "$DIR/init_matisse.c"
file "$DIR/root/init_matisse"
(cd "$DIR/root" && find . | cpio -H newc -o --owner=0:0 | lz4 -l -9 > "$DIR/initramfs_phase2a.cpio.lz4")
ls -lh "$DIR/root/init_matisse" "$DIR/initramfs_phase2a.cpio.lz4"
python3 /mnt/e/xiaomi/MT6983-Mainline/scripts/parse_expdb.py /mnt/e/xiaomi/MT6983-Mainline/backups/stock_a_b/expdb_stock.img >/dev/null
echo "INITRAMFS_AND_EXPDB_PARSER_OK"
