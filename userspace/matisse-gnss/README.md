# Matisse MT6983 GNSS 用户态与 Denial UI 接入

本目录保存 Redmi K50 Pro (`matisse` / MT6983 / 主线 Linux 7.3 `#114`) 的完整 GNSS 用户态代码与配置：

- **内核层**（已内置于 `#114`）：`linux/drivers/misc/mediatek/connectivity/gps/` (`gps_drv_dl_v050`)，暴露 `/dev/gpsdl0`、`/dev/gpsdl1`、`/dev/gps_emi` 与 7 路 GICv3 中断。
- **沙箱层**：`mtk-gnss-setup.sh` + `ld.config.txt` + `libmtk_props_shim.c` + `mtk-logdw-sink.c` + `mtk-mnld-run.sh` + `mtk-gnss-mounts.service` + `mtk-mnld.service`（纯只读挂载 `super` 内 `system_a` / `system_ext_a` / `vendor_a` 与 runtime / vndk v31 APEX，运行原厂 `mnld`）。
- **Denial / Droidloom 接口层**：`matisse-dmail-locationd.c` + `org.dmail.conf` + `matisse-dmail-location.service`，基于 `libsystemd` `sd-bus` / `sd-event` 在系统总线上提供 `org.dmail` (`/org/dmail`) `org.dmail.Location1`（支持 `State`、`Position`、`Accuracies`、`Satellites`、`SatellitesUsed`、`SatellitesTracked`、`WifiLocation`、`Start`、`Stop`、`SetWifiLocation`）。

## 编译命令（在目标机执行）

```bash
gcc -shared -fPIC -nostdlib -fno-builtin -fno-stack-protector -O2 \
    -o /var/lib/mtk-gnss/libmtk_props_shim.so libmtk_props_shim.c
gcc -O2 -Wall -Wextra -o /usr/local/sbin/mtk-logdw-sink mtk-logdw-sink.c
gcc -O2 -Wall -Wextra -o /usr/local/sbin/matisse-dmail-locationd matisse-dmail-locationd.c \
    $(pkg-config --cflags --libs libsystemd) -lm
```

## 状态检查

```bash
systemctl status mtk-gnss-mounts mtk-mnld matisse-dmail-location
busctl introspect org.dmail /org/dmail org.dmail.Location1
cat /run/matisse-gnss/status.json
```
