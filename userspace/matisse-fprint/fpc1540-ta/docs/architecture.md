# fpc1540ta architecture

Stock FPC1540 fingerprint trustlet run in userspace on mainline Linux, with the
matcher ("match on chip") exposed to libfprint — no vendor TEE, no vendor HAL.

```
          KDE / fprintd / GNOME            (future)
                     |
                libfprint-2.so
                     |  FpDevice API
        +------------+---------------------------+
        |  fpc1540ta driver (libfprint)          |
        |  enroll/verify/identify/list/delete    |
        +------------------+---------------------+
                           | line protocol over /run/fpc1540ta.sock
        +------------------v---------------------+
        |  ta_host : trustlet loader + stubs     |   src/ta_host.c
        |   - maps fpc1540.ta, patches .rela.plt |
        |   - TEE_* / ut_pf_cp_* / SPI stubs     |
        |   - keymaster emulation (cmd 1001)     |
        |   - per-GID template sets              |
        +------------------+---------------------+
                           | FPC1540_IOC_RAW_XFER / _POWER
        +------------------v---------------------+
        |  fpc1540 SPI misc driver               |   drivers/misc/fpc1540.c (kernel tree)
        |  /dev/fpc1540, reset/IRQ/regulator     |
        +------------------+---------------------+
                           | SPI3_A (GPIO217-220)
                    FPC1540 sensor (HWID 0x1811)
```

## Kernel changes

| file | change |
|------|--------|
| `drivers/misc/fpc1540.c` | new SPI misc driver (~1140 lines): owns reset GPIO / IRQ GPIO / regulators, `/dev/fpc1540`, register + image capture, 2-bit readout decode to 112x88, finger-detect via poll/ioctl/sysfs |
| `include/uapi/linux/fpc1540.h` | new UAPI: `struct fpc1540_{reg,cmd,image,raw_xfer}_io` and the ioctl set |
| `drivers/misc/Kconfig` | `config FPC1540` |
| `drivers/misc/Makefile` | `obj-$(CONFIG_FPC1540) += fpc1540.o` |
| `arch/arm64/configs/xaga.config` | `CONFIG_FPC1540=y` (built into the boot image) |
| `arch/arm64/boot/dts/mediatek/mt6895-xiaomi-xaga.dts` | `fpc@0` SPI node (`compatible = "fpc,fpc1540"`, 1 MHz, `vdd-supply = &mt6368_vibr`, `reset-gpios = <&pio 216>`, `irq-gpios = <&pio 136>`) + `fp_pins_default` pinctrl for SPI3_A on GPIO217-220 |

ioctls exposed: `GET_HWID, POWER, RESET, READ_REG, WRITE_REG, SEND_CMD,
CAPTURE, WAIT_FINGER, FINGER_STATE, GET_RAW, RAW_XFER`.

The userspace-TA path uses **RAW_XFER** (raw SPI to the sensor) and **POWER**;
the higher-level CAPTURE path is what the separate match-on-host `fpc1540`
libfprint driver uses.

## Userspace changes

| piece | role |
|-------|------|
| `src/ta_host.c` | the core: ELF loader for `fpc1540.ta`, TEE stubs, keymaster emulation, `ut_pf_cp_*` software crypto, SPI bridge to `RAW_XFER`, per-GID set management, line-protocol daemon |
| `bin/fpc1540.ta` | the stock FPC trustlet (ELF64 aarch64, ET_EXEC, base 0x400000) |
| `src/fpc1540ta-cli.c`, `src/ta-cli.py` | socket clients |
| `src/fpc-rawx.c` | raw-SPI ioctl probe |

Device install layout:

```
/opt/fpc1540ta/bin/ta_host         helper daemon
/opt/fpc1540ta/bin/fpc1540ta-cli   socket client
/opt/fpc1540ta/ta/fpc1540.ta       stock trustlet
/var/lib/fpc1540ta/hmac.key        deterministic keymaster key (created on first use)
/var/lib/fpc1540ta/set-<gid>.bin   enrolled gallery, one file per finger
/root/src/libfprint/           libfprint build containing the fpc1540ta driver
systemd: tahelper (helper)
```

Environment: `FP_FPC1540TA=1`, `FPC1540TA_SOCK=/run/fpc1540ta.sock|/tmp/...`,
`FPC1540TA_DIR=/var/lib/fpc1540ta`.

## What we deliberately do NOT use

* The vendor TEE / TrustZone and the encrypted keymaster trustlet
  (`c09c9c5d...ta`) — emulated in-process instead.
* The vendor HAL (`fingerprint.fpc.default.so`) — uses the open HAL wrappers
  as the protocol reference only.
* The kernel driver's own matcher path for this route.

## Enroll flow

```
FpDevice enroll
  -> worker thread: "new_set <gid>"   (set_gid -> load_empty_db -> set_active_group -> load_instance_data)
  -> "enroll_run"                     (end_enroll -> begin_enroll -> capture/enroll loop)
  -> helper bridges sensor reads to /dev/fpc1540 RAW_XFER
  -> "save_set /var/lib/fpc1540ta/set-<gid>.bin"
  -> print fpi-data = gid
```

## Identify flow

```
FpDevice identify
  -> worker thread: "identify_sets /var/lib/fpc1540ta"
       per set: use_set (set_gid -> db_import -> set_active_group -> load_instance_data)
                capture -> identify -> matched gid
  -> result <status> <matched> <gid> <score>
  -> driver maps gid back to the gallery FpPrint
```

One capture per set is needed (loading a set invalidates a captured image), so
Identify may require a press per set tried.

## Known constraints

* Finger moisture strongly affects matching (dry = clean match).
* Each GID set is a full wrapped DB (~325 KB); one file per enrolled finger.
* The keymaster/crypto are deterministic stand-ins, so DB blobs are portable
  only between builds of this helper.
