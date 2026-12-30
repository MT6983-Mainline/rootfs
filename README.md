# MT6983-Mainline Rootfs & Userspace (`matisse` / Redmi K50 Pro)

Arch Linux ARM (`aarch64`) rootfs builder, systemd services, hardware configs, and userspace daemons for **Xiaomi Redmi K50 Pro (`matisse` / MediaTek MT6983)** running mainline Linux `7.3`.

## Related Repositories
- **Kernel**: https://github.com/MT6983-Mainline/linux
- **UEFI (EDK2 `MatissePkg`)**: https://github.com/MT6983-Mainline/edk2-matisse
- **Denial apps fork**: https://github.com/MT6983-Mainline/denial-apps

## Supported Hardware & Features
- Display (`MTK DRM`), GPU (`Mali-G610 MC10` / `panthor`), touch, auto-rotation & auto-brightness (`matisse-steinerd`)
- Wi-Fi / SoftAP & Bluetooth (`MT6637` + WirePlumber auto-switch for external BT/USB audio sinks)
- Cellular modem (`ModemManager` `mtk-soc` plugin, 4G/5G mode switching persisted as `4g-only` default, VoLTE via `matisse-imsd` + `matisse-voiceaudiod`, SMS & calls via `org.dmail`)
- Audio (`mt6983-mt6338` UCM2 `HiFi.conf` & `VoiceCall.conf`)
- GNSS (`mtk-mnld` read-only NVRAM sandbox + `matisse-dmail-locationd`)
- USB OTG/gadget, 35W fast charge (`matisse-power-daemon`), ZRAM 4G+ tuning, IR, torch, fingerprint (`fprintd` / `teed`)
- Droidloom (Android container) integration configs & pacman hooks
- 2 Rootfs variants: **Denial Mobile** (primary) and **Plasma Mobile (KDE)** (minimal)

## Compatibility & Default Accounts
- **RAM**: 8 GB / 12 GB / 16 GB (dynamic from LK FDT via kernel `#175+`)
- **Partition layout**: Any `linux` GPT partition size (initramfs locates `LABEL=matisse-arch`, auto-resizes on first boot)
- **Desktop user**: `matisse` / `123456` (autologin, clean upstream defaults — no personal theme or settings baked in)
- **Root user**: `root` / `root`

Please change default passwords after first boot.

## Layout
- `userspace/` — `matisse-*` daemons, systemd units, ModemManager patch, GNSS/VoLTE/audio/power/BT scripts
- `configs/` — System-level configs (`/etc/sddm.conf.d`, `/etc/denial/session.conf`, `/etc/wireplumber`, `/etc/bluetooth/main.conf`, `/etc/polkit-1/rules.d`, `/etc/udev/rules.d`, `/etc/pacman.d`, `journald`)
- `ucm2/` — ALSA UCM2 configs for `mt6983-mt6338`
- `scripts/` — Rootfs build and flashing scripts
- `docs/` — Porting notes and documentation

## Note on Large Binaries
Prebuilt large shared libraries (e.g. `denial-settings`, custom `panvk` `.so`) are distributed via [GitHub Releases](https://github.com/MT6983-Mainline/rootfs/releases) and https://github.com/MT6983-Mainline/denial-apps.
