# Redmi K50 Pro (`matisse` / MT6983) Linux 7.3 主线移植工程总计划

> 本文档基于已连接的实机（序列号 `ONR44L4TJRCYSGIF`，`product=matisse`，`22011211C`）只读备份与硬件采样，以及本地克隆的 `Linux v7.3`、`MT6895-Mainline/*`、`xiaomi-rubens-s-oss`、`xiaomi-daumier-s-oss` 与 `iqoo-z8-lk-uefi` 实测分析编写。

---

## 1. 工作区与环境基线

### 1.1 目录结构
- **Windows 工作区**（文档、脚本、实机备份、反编译设备树与 Git 基线）：`e:\xiaomi\MT6983-Mainline\`
  - `backups/stock_a_b/`：17 个实机原始分区备份 + `partition_sizes.txt` + `SHA256SUMS.txt`（已由 `.gitignore` 忽略二进制镜像）
  - `device-dump/`：实机设备树 `runtime_fdt.dtb/.dts`、`vendor_boot_dtb_0.dts`、`dtbo/dtbo_0.dts`、`stock_config.txt`、`pl_lk.log`、`pstore/`、`boot_layout_report.txt`、`cmdline.txt`、`iomem.txt`、`interrupts.txt`、`partitions.txt`、`hardware_buses.txt`、`firmware_list.txt`、`dmesg_stock.log`
  - `scripts/`：`backup_and_dump.ps1`、`unpack_and_decompile.py`、`parse_expdb.py`、`clone_*.sh`
  - `docs/PORTING_PLAN.md`：本移植规划
- **WSL Ubuntu 24.04 工作区**（ext4 高速源码与编译目录）：`/home/cjh/workspace/MT6983-Mainline/`
  - `linux/`：主线 Linux 完整仓库（已检出基于 `v7.3` 的分支 `mt6983-matisse-7.3`）
  - `references/MT6895-Mainline/`：全部 11 个组织仓库（`linux` 含完整 history，`fpc1540-ta`、`initramfs`、`libcamera`、`libfprint`、`modemmanager-mtk-soc`、`mtk-ccci-userspace`、`mtk-mod-tee-nogz`、`quirks`、`rootfs`、`vaapi-mtk-vcp` 为 `depth=1`）
  - `references/xiaomi-rubens-s-oss/` & `references/xiaomi-daumier-s-oss/`：小米官方 5.10 参考内核
  - `references/iqoo-z8-lk-uefi/`：MT6895/MT6896 LK `fastboot boot` 与 UEFI 研究参考
  - `scripts/env.sh` & `scripts/tools/mkbootimg/`：WSL 编译环境脚本与 AOSP Boot Image 工具
  - `out/linux/`：内核编译输出目录（已完成 `defconfig` + `prepare` 冒烟验证）

### 1.2 WSL 工具链关键约束
- WSL 用户环境中 `/home/cjh/software/llvm-mingw-.../bin` 默认位于系统路径前，**严禁用于编译内核**。
- 所有构建命令必须先 `source /home/cjh/workspace/MT6983-Mainline/scripts/env.sh`，强制将 `/usr/bin` 置于 `PATH` 最前：
  - `aarch64-linux-gnu-gcc` (`13.3.0`)
  - `clang` (`Ubuntu clang 18.1.3`) & `ld.lld` (`18.1.3`)

---

## 2. K50 Pro (`matisse` / MT6983) 实机硬件资产与分区拓扑

### 2.1 SoC 与启动镜像格式
- **SoC**：MediaTek `MT6983Z/CZA`（天玑 9000），4× Cortex-A55 + 3× Cortex-A78 + 1× Cortex-X2
- **内存**：8 GiB LPDDR5（`Total DRAM = 0x200000000`，物理基址 `0x40000000`）
- **当前活动槽位**：`_a`，UFS 3.1 主盘 `/dev/sdc`（255.9 GB）
- **Boot 镜像格式（Header Version 4）**：
  - `boot_a` (64 MiB, `/dev/sdc43`)：`ANDROID!` v4，`header_size=1584`，`signature_size=4096`
  - `vendor_boot_a` (64 MiB, `/dev/sdc44`)：`VNDRBOOT` v4，`page_size=4096`，`kernel_addr=0x40000000`，`ramdisk_addr=0x66f00000`，`tags_addr=0x47c80000`，`dtb_addr=0x47c80000`，`cmdline='bootopt=64S3,32N2,64N2'`
  - **关键坑点**：`vendor_boot_a` 的 DTB 段前 `0x40` 字节带有 `0xd7b7ab1e` (`dt_table_header`) 封装头，真实 FDT 从 `+0x40` 开始（335048 bytes）；`dtbo_a` (32 MiB) 内含 1 个 DTBO 条目（71334 bytes）。

### 2.2 实机关键物理保留内存（来自 `runtime_fdt.dts` & `pl_lk.log`）
| 区域名称 | 物理基址 | 大小 | 属性 | 用途与移植注意事项 |
| :--- | :--- | :--- | :--- | :--- |
| `mblock-10-aee_debug_kinfo` | `0x48080000` | `0x10000` (64 KiB) | `no-map` | AEE 内核调试信息 |
| `mblock-11-pstore` | `0x48090000` | `0xe0000` (896 KiB) | `no-map` | **`ramoops` 持久化区**（`console=0x40000`, `pmsg=0x10000`） |
| `mblock-12-minirdump` | `0x48170000` | `0x10000` (64 KiB) | `no-map` | LK `kedump` 完成标记（头部 `0x464c4581` 会阻断下次转储） |
| `mblock-17-BL31-reserved` | `0x48200000` | `0x200000` (2 MiB) | `no-map` | ATF (BL31) 保留区 |
| `mblock-13-aee_lk` | `0x50700000` | `0x800000` (8 MiB) | mapped | LK AEE 缓冲（可参考其后或独立分配 `earlylog`） |
| `mblock-4-gz` | `0x7e200000` | `0xd00000` (13 MiB) | `no-map` | GenieZone EL2 Hypervisor |
| `mblock-39-me_GPUEB_SHARED` | `0x7fa30000` | `0x200000` (2 MiB) | `no-map` | GPUEB 共享内存与 IPI 通信 |
| `mblock-40-me_GPUmputab_PMA` | `0x79a00000` | `0x1400000` (20 MiB) | `no-map` | GPU MPU 表/受保护内存 |
| `mblock-7-log_store` | `0x7ffbf000` | `0x40000` (256 KiB) | mapped | Preloader/LK 共享 `log_store` 缓冲 |
| `mblock-9-atf-log-reserved` | `0xbfe00000` | `0x200000` (2 MiB) | `no-map` | ATF 日志区 |
| `mblock-14-framebuffer` | `0xfcb3f000` | `0x34c0000` (54.75 MiB) | mapped | **`simplefb` 帧缓冲**（三重缓冲，1440×3200×4 = `0x1194000`） |
| `md_mem_usage` / `ap_md_*` | `0x8a000000` 等多段 | ~270 MiB | `no-map` | 基带共享内存与固件运行窗口（严禁释放进伙伴系统） |

### 2.3 K50 Pro (`matisse`) 外设硬件矩阵
| 子系统 | 实机硬件与总线/地址 | 下游参考来源 | 主线 `v7.3` 现状 | 参考/移植方案 |
| :--- | :--- | :--- | :--- | :--- |
| **时钟/复位** | `topckgen@10000000`, `apmixed@1000c000`, `infracfg_ao@10001000`, 子系统 clk | `daumier/rubens`: `drivers/clk/mediatek/clk-mt6983*.c` | 无 `mt6983` | 参照 `MT6895-Mainline` `clk-mt6895*.c` 改写为 7.3 `mtk_clk_simple_probe` API |
| **Pinctrl/GPIO** | `10005000.pinctrl` (含 EINT-only pads) | `daumier/rubens`: `pinctrl-mt6983.c`, `pinctrl-mtk-mt6983.h` | 无 `mt6983` | 参照 `pinctrl-mt6895.c` 移植 |
| **Power Domains** | `scpsys` MTCMOS 电源域 | `daumier/rubens`: `drivers/soc/mediatek/mtk-scpsys-mt6983.c` | 主线有 `mtk-pm-domains.c` + `mt8195`/`mt6893` | 短期可移植 `MT6895-Mainline` 的 `mtk-scpsys.c` + `mtk-scpsys-mt6983.c`；长期转主线 `mtk-pm-domains` |
| **SPMI PMIC** | `spmi@1c015000`: `pmic@4` (**MT6363**), `second_pmic@5` (**MT6373**), `mt6685_mfd@9` (**MT6685** RTC/DCXO) | `daumier/rubens`: `mt6363`, `mt6373`, `mt6685` | 主线已有 `spmi-mtk-pmif.c`、`mt6363-regulator.c`、`mt6373-auxadc` | 补充 `mt6373` regulator 与 `mt6685` RTC/时钟缓冲（参考 `MT6895-Mainline` 对 `mt6368` 的处理） |
| **存储 (UFS)** | `ufshci@112b0000` (`mediatek,mt8183-ufshci`) | `daumier/rubens` | **主线原生已含 `IP_VER_MT6983`** (`ufs-mediatek.c`) | 补齐时钟/电源域/regulator 即可工作 |
| **USB / Type-C** | `usb0@11201000` (`mtu3`) + `usb3-phy0@11e43000` + `5-0034` (**MT6375 TCPC**) + `6-0028` (**PS5170**) | `daumier/rubens` | **主线原生已含 `mtu3`** | 参考 `MT6895-Mainline` (`mtu3` 强制 VBUS 补丁 + `mt6375` MFD/TCPC) |
| **显示 (DSI)** | `dsi0@14017000`, `dispsys@14000000`, 面板 **`l11_38_0a_0a_dsc_cmd`** (1440×3200 / 1080×2400 @ 60/120Hz OLED) | `rubens-s-oss`: `panel-l11-38-0a-0a-dsc-cmd.c` | 主线 `mediatek-drm` 缺 MT6983/DSC 支持 | 前期用 `simplefb@fcb3f000`；中期移植 `MT6895-Mainline` `mediatek_v2` + `panel-l11-38-0a-0a-dsc-cmd.c`（参考 `port/rubens-clean` 中 `L11A` 移植提交 `ccd443ba86c1`） |
| **触控 (Touch)** | `spi6.0` (`st,spi` / **`L11_fts_spi`**), IRQ GPIO8, RST GPIO3, `vdd=mt6373_vrf18_aif`, `avdd=mt6373_vtp` | `rubens-s-oss`: `drivers/input/touchscreen/L11_fts_spi/`, `xiaomi_matisse_mt6983_touch.dtsi` | 无 | 直接参考 `port/rubens-clean` 提交 `7db6a3570f0b`（同样是 ST FTS SPI） |
| **GPU** | `mali@13000000` (Mali-G710 MC10, Valhall CSF) + `gpueb@13c00000` (`13c40000.gpueb` + mbox0) | `rubens-s-oss`: `mali_kbase_config_mt6983.c`, `gpufreq_mt6983.c` | **主线已含 `panthor`** + `mtk-mfg-pmdomain.c` | 见第 4 节专题：`panthor` + GPUEB IPI DVFS + CSF 补丁 + Mesa `panvk` |
| **充电/电池** | `i2c-5` `mt6375@34`, `i2c-0` `xmusb350@35`, `i2c-12` `sc8561_master/slave@64,65`, `i2c-9` `bq28z610@55` | `rubens-s-oss` / `mt6983_battery_*` | 无 | 参考 `MT6895-Mainline` `mt6375` + `bq28z610`（可从基础充电/电量上报起步） |
| **音频** | `i2c-15` `mt6338@6b` (Codec/Accdet), `i2c-6` `tfa9874@34,35` (双扬), `i2c-1` `et7480@42` | `rubens-s-oss`: `mt6983-mt6338` + `tfa9874` | 无 | 参考 `MT6895-Mainline` `7.3-xaga` AFE + `tfa9874` + `rubens` `7352bee1` 扬声器路由，替换 codec 为 `mt6338` |
| **线性马达/NFC/指纹** | `1-005a` `awinic_haptic`, `3-0028` `qcom,nq-nci` + `spi5.0` `nxp,p61`, `spi7.0` `goodix-fp` | `rubens-s-oss` | 部分通用 | `aw8697` 与 `nq-nci` 可直接参考 `MT6895-Mainline` 7.3 分支 |
| **无线 (Wi-Fi/BT)** | Connsys `soc7_0` (`wlan7207h`/`wlan7205c`), `btif@1100c000`, `nvdata` NVRAM | `daumier/rubens` + `/vendor/firmware/*soc7_0*` | 无 | 参考 `MT6895-Mainline` `gen4m` Wi-Fi + `BTIF` + `initramfs` NVRAM 注入机制 |
| **基带 (Modem)** | `dpmaif@10014000` (v3), `ap_ccif0..5`, `md1img_a` (200 MiB) | `daumier-s-oss/drivers/misc/mediatek/eccci/` | 无 | 见第 4 节专题：`6.18-qqcandy` `eccci` + `mtk-ccci-userspace` + `modemmanager-mtk-soc` |

---

## 3. 调试链路设计（无串口盲调解决方案）与引导评估

### 3.1 四级递进调试链路（保证“零黑盒”开发）
1. **Level 0 — `expdb`（Preloader / LK / AEE 级日志）**：
   - 位置：`/dev/block/by-name/expdb` (`/dev/sdc11`, 128 MiB)。
   - 实机已验证结构（已由 `scripts/parse_expdb.py` 验证通过）：
     - 尾部 `-0x1000` (`0x07fff000`)：`struct log_emmc_header`，魔数 `LOG_EMMC_SIG = 0x785690ef`，含 `offset`、`log_index`、`boot_step`（当前实测为 `0x222222`）。
     - 尾部 `-0x200000` 与 `-0x1c0000`：两份 256 KiB 环形槽位保存完整 `PL_LOG_STORE`（Preloader + LK 启动、AVB、boot_linux_fdt 跳转日志）。
     - 头部 `0x00000000`：AEE `ipanic_header` 转储区（异常/WDT 后写入）。
   - **关键避坑 1（清理锁定标记）**：LK 在检测到 `expdb` 头部有合法 `ipanic` 魔数（打印 `"skip due to expdb has data"`）或 `0x48170000` (`mblock-12-minirdump`) 存在 `0x81 'E' 'L' 'F'` (`0x464c4581`) 时，会**拒绝转储下一次崩溃/重启的日志**。因此必须在主线内核早期/`init` 中同时清除 `0x48170000` 处的 `0x464c4581`（参考 `4cf620f8fec9`）及 `expdb` 头部前 4 字节（参考 `init.c` `expdb_invalidate()`）。
2. **Level 1 — `ramoops` / `pstore`（早期内核 `dmesg` 回读）**：
   - 物理窗口：复用 LK 固定分配的 **`0x48090000` 大小 `0xe0000` (896 KiB)**（`console=0x40000`, `pmsg=0x10000`, `record-size=0x20000`, `ecc-size=16`）。
   - **关键避坑 2（WDT 热复位保活 DRAM）**：必须在设备树中配置 `&watchdog { mediatek,disable-extrst; };`（参考 `a14b2e3c41ae`），防止看门狗触发 PMIC 冷断电导致 DRAM 数据损坏 13%；在内部热复位下，刷回 Android 后即可在 `/sys/fs/pstore/console-ramoops-0`（或从 `expdb`）完整读出主线 7.3 的最后内核输出！
   - **关键避坑 3（独立早期环形日志双保险）**：可额外借鉴 `rubens-earlylog`（`a1dd45832b9d`）在 `setup_arch()` 最早期向独立保留物理页镜像 `printk`，消除 `pstore` 尚未初始化前死机的盲区。
3. **Level 2 — `simplefb` + `fbcon`（屏幕实时打印）**：
   - 在 DTS 中配置 `simplefb@fcb3f000`：`reg = <0x0 0xfcb3f000 0x0 0x1194000>`（对应 1440×3200×4，位于 `mblock-14-framebuffer` `0xfcb3f000, 0x34c0000` 内），`width = <1440>`, `height = <3200>`, `stride = <(1440 * 4)>`, `format = "a8r8g8b8"`，配合 `clk_ignore_unused console=tty0 consoleblank=0`，主线内核一旦点亮 FB 即可直接在手机屏幕上输出实时启动日志！
4. **Level 3 — `initramfs` + USB Gadget（交互式 Shell / 网络 / ADB）**：
   - 启用 `CONFIG_USB_MTU3`、`CONFIG_USB_CONFIGFS_RNDIS` / `NCM` / `FFS`（`adbd`），参考 `MT6895-Mainline/initramfs`，实现 USB 线连电脑直接 SSH/ADB 调试。

### 3.2 引导方式与 EL2 / `NoGZ` 策略评估
- **Phase 2 引导方案（推荐：直接刷 `boot_a` + 内嵌主线 DTB，不动 `lk`/`tee`/`vendor_boot`）**：
  - 实机 `lk_a` 已解锁 (`seccfg lock_state = 3`)，直接支持加载 `boot_a` (Android Boot v4)。
  - **参考 `MT6895-Mainline` 提交 `1f09fe405f9e`**：在 `arch/arm64/kernel/setup.c` 中，先提取并保存 LK 传入 FDT 中的 `ramoops.*` cmdline 参数，随后直接将 `initial_boot_params` 替换为编译进内核 `.rodata` 的 `mt6983-xiaomi-matisse.dtb`。这样做的好处是：**完全无需修改 `vendor_boot_a`、风险极小、只需刷回 `boot_a.img` 即可秒级恢复原厂 Android**！
- **`iqoo-z8-lk-uefi` 评估**：
  - 该仓库通过修补 LK 可执行零洞（`VBAR=0x1000` 同页 `0x1880`）为无 `fastboot boot` 的 MTK LK 增加临时内存引导能力，但需要针对 `matisse` 的 `lk_a.img` 重新逆向定位函数偏移并解决 `CERT2` 重签。作为**后期可选的免频繁擦写 `boot_a` 优化项**保留，Phase 2 不将其作为前置阻塞条件。
- **`mtk-mod-tee-nogz` (EL1h vs EL2h) 评估**：
  - 实机存在 `gz_a` (GenieZone) 且 `pl_lk.log` 显示 `gz platform flags: 0x800003D5`，ATF 默认将 Linux 交接至 **EL1h**。`MT6895-Mainline` 实证主线内核（含 `panthor`、显示、USB、Modem）可在 **EL1h** 下正常启动运行；`mtk-mod-tee-nogz` 仅在未来需要 `/dev/kvm` 虚拟化且完成 `matisse` `tee_a`/`lk_a` 精确反汇编校验后再行评估，前期切勿擅自修改 `tee_a`。

---

## 4. `MT6895-Mainline` 参考历史拆解与核心子系统专题

### 4.1 `MT6895-Mainline/linux` 移植演进顺序（来自 `port/rubens-clean` & `7.3-mt6895-xiaomi-xaga`）
`MT6895-Mainline/linux` 的提交历史清晰验证了以下**自底向上渐进路线**：
1. **Stage A（最小引导与调试）**：SoC `dtsi` 骨架 + `pinctrl` + `clk` -> 最小板级 `dts` + 内嵌 DTB (`setup.c`) -> `simplefb` + `ramoops` + `disable-extrst` + 清理 `minirdump` 标记。
2. **Stage B（存储与 USB 交互）**：`mtk-scpsys` 电源域 + `mt6363`/`mt6373` SPMI PMIC -> `ufs-mediatek` -> `mtu3` USB Gadget + `initramfs` (`expdb_invalidate`)。
3. **Stage C（原生显示与触控）**：`CMDQ`/`GCE`/`SMI`/`IOMMU` -> 下游 `mediatek_v2` DRM 适配 + `panel-l11-38-0a-0a-dsc-cmd.c`（参照 `rubens` 的 `L11A`） -> `L11_fts_spi` 触控。
4. **Stage D（GPU 与图形加速）**：`gpueb` IPI 握手 + `panthor` 补丁 -> Mesa `panvk`/Panfrost。
5. **Stage E（音频、连接性、电源管理与基带）**：`mt6983-mt6338` + `tfa9874` -> `conninfra` + `gen4m` Wi-Fi + `BTIF` BT -> `mt6375` 充电/TCPC -> `eccci`/`dpmaif v3` 基带。

### 4.2 GPU 专题：`panthor` + `GPUEB` + Mesa `panvk`
- **硬件匹配**：K50 Pro (`matisse`) 为 **Mali-G710 MC10**（Valhall CSF 架构），主线 `v7.3` 的 `drivers/gpu/drm/panthor` 原生匹配 `"arm,mali-valhall-csf"`，且 K50 Pro `/vendor/firmware/mali_csffw.bin` 实机已确认存在。
- **关键驱动机制（参考 `MT6895-Mainline` 提交 `0e693c8cd243`, `4e2c2ae8a1dd`, `be527d1f925e`, `c23bf397b2f0`）**：
  1. **GPUEB 电源与调频握手**：MT6983/MT6895 的 GPU 供电与双 PLL（Core + Shader Stacks）序列由 `gpueb@13c00000`（实机 `13c40000` + `13c5fd80` mbox0 + `0x7fa30000` 共享内存）控制。需要移植 `drivers/gpu/mediatek/gpueb/`（配合小米 `gpufreq_mt6983.c` 的工作 OPP 表），或评估适配主线 `v7.3` 新增的 `drivers/pmdomain/mediatek/mtk-mfg-pmdomain.c`（Collabora 实现），在 `panthor_devfreq.c` 中通过 IPI 提交 OPP 索引。
  2. **MTK CSF 固件已知 Bug 修复**：必须应用 `be527d1f925e` 补丁（直接检测 CS 输入 `REQ` 位处理 `CS_TILER_OOM`，避免 `REQ == ACK` 导致的 5s 作业超时；放宽 tiler heap 超出 `max_chunks` 的增长限制；`c23bf397b2f0` 将 job 超时调整为 60s）。
- **用户态驱动（`panvk` / Panfrost）**：
  - 内核 `panthor` (`CONFIG_DRM_PANTHOR=y`) 对外暴露 `/dev/dri/renderD128`。
  - 用户态使用现代 **Mesa (>= 24.3 / 25.x)** 提供的 **Panfrost (OpenGL ES 3.1) + `panvk` (Vulkan 1.1+)** 驱动（架构 `Mali-G710` 属于 Valhall v10，正是 `panvk` 核心支持目标），配合 `vaapi-mtk-vcp` 实现硬解/编码零拷贝渲染。

### 4.3 基带专题：Modem (`CCCI` / `DPMAIF v3` + 用户态栈)
- **芯片同代复用基础**：MT6983 与 MT6895 使用同代 5G 集成基带，共享内存与寄存器设计高度一致：
  - 实机设备树已确认：`dpmaif@10014000`、`infra_dpmaif@1022c000..f000`、`ap_ccif0..5`、`md1img_a` (200 MiB) 及约 270 MiB `no-map` 保留内存。
  - 小米 `daumier-s-oss/drivers/misc/mediatek/eccci/` 中完整包含了 `hif/dpmaif_drv_v3.c`、`ccci_hif_dpmaif_v3.c` 与 `ccci_hif_ccif.c`（即实机 dmesg 显示的 `[ccci0/dpmaif][ccci_dpmaif_suspend_noirq_v3]`）。
- **端到端移植栈（参考 `6.18-mt6895-oplus-qqcandy` + `MT6895-Mainline` 配套仓库）**：
  1. **内核态**：参考 `c5083dbe107d` 与 `638191a90e40`，移植 `eccci` + `dpmaif_v3` + `ccif` + `ccmni`（网卡），并**严格保留全部 `md_mem_usage` / `ap_md_*` 的 `no-map` 属性**（避免触发 `423980a385bc` 修复的随机 Oops/死机），将 AT 口暴露为 `/dev/ttyCCCI0`。
  2. **用户态生命周期与文件系统服务**：移植适配 `MT6895-Mainline/mtk-ccci-userspace`（负责 MD 启动、CCCI FS 请求处理与内核路由 RPC 响应，及隔离的只读分区/overlay 挂载）。
  3. **ModemManager 接入**：使用 `MT6895-Mainline/modemmanager-mtk-soc`（基于 ModemManager 1.24.2 的 `mtk-soc` 插件），在收到 MD READY 后接管 AT、SIM、3GPP 注册、MIPC 数据拨号与 NetworkManager 联动。

---

## 5. 全阶段里程碑路线图（Phase 1 -> Phase 6）

- **Phase 1（已完成）**：只读分区备份、硬件档案与设备树提取、WSL 工具链配置、全部参考仓库与 Linux `v7.3` 拉取、`expdb` 解析工具实测验证、总计划与本地 Git 基线。
- **Phase 2（下一阶段：最小主线 `v7.3` 启动与调试链路实测）**：
  1. 移植 `mt6983` 最小基建：精简版 `mt6983.dtsi` + `mt6983-xiaomi-matisse.dts` + `clk-mt6983.c`（先仅核心时钟，配合 `clk_ignore_unused`）+ `pinctrl-mt6983.c`。
  2. 集成完整无串口调试组合：内嵌 DTB 覆盖（`setup.c` 保留 LK `ramoops.*` 参数）+ `ramoops @ 0x48090000` + `simplefb @ 0xfcb3f000` + `mtk_wdt` `disable-extrst` + `0x48170000` minirdump 标记清理。
  3. 制作最小 `initramfs`（含 `expdb_invalidate()` + busybox + USB Gadget 测试）。
  4. 使用 `mkbootimg.py` 按实机 v4 参数打包仅包含新内核（内嵌 DTB）的测试 `boot.img`，在用户确认后通过 `fastboot` 刷写 `boot_a` 实测：**验证屏幕 `simplefb` 控制台输出、热重启回读 Android `ramoops` 与 `expdb` 日志**！
- **Phase 3（存储与 USB 交互闭环）**：移植完整 `clk-mt6983-*`、`mtk-scpsys-mt6983`、SPMI `mt6363`/`mt6373`/`mt6685` regulator，点亮 `ufshci@112b0000`（挂载 `userdata` Linux rootfs）与 `mtu3` USB Gadget 网络/ADB。
- **Phase 4（显示、触控与 GPU 加速）**：移植 `mediatek_v2` DRM + `panel-l11-38-0a-0a-dsc-cmd.c` + `L11_fts_spi` 触控；集成 `gpueb` + `panthor` 补丁，运行 Mesa `panvk`/Panfrost + Wayland (Phosh/GNOME/Plasma Mobile)。
- **Phase 5（无线、音频、快充与传感器）**：移植 Connsys `soc7_0` Wi-Fi/BT、MT6338+TFA9874 音频、MT6375/BQ28Z610 电源管理、AW8697 马达与 SCP 传感器。
- **Phase 6（基带与日常可用化）**：移植 `eccci`/`dpmaif v3` + `mtk-ccci-userspace` + `modemmanager-mtk-soc` 打通 4G/5G 数据通话；评估 `vaapi-mtk-vcp` 硬解及可选的 `iqoo-z8-lk-uefi` / `nogz` 深入优化。
