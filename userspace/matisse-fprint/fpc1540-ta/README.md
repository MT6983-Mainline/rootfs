# fpc1540-ta — stock FPC1540 trustlet in userspace

Runs the vendor fingerprint trustlet `fpc1540.ta` as an ordinary aarch64 ELF
on mainline Linux, with the Microtrust TEE imports stubbed on the host.  No
vendor TEE / TrustZone is used.  The stock enroll, identify and template-DB
code paths run unchanged.

Target: Xiaomi Redmi Note 11T Pro (`xaga`, MT6895 / Dimensity 8100).

## Architecture on Android
FPC1540 is a match-on-host fingerprint sensor.  
On Android, the real driver is `fpc1540.ta` binary, running in TEE.  
Stock kernel driver is just a TEE client, it does not contain real hardware control or match algorithm.  
Almost everything is done inside `fpc1540.ta`, including matching algorithm.

## Why not write standard fpc driver over spi and match with libfprint
We have already tried it, using [SanniZ/fpc1020-driver](https://github.com/SanniZ/fpc1020-driver) as base.  
Most code reusable, and it works finally, returning correct image, including visible fingerprint pattern.  
But picture quality is very bad, and libfprint failed to match them according to manual tests.  
So we now reuse stock match algorithm inside `fpc1540.ta`. It's accurate.

## Why not port TEE driver and load TA regularly
It's our primary thought to keep same architecture as Android stock.  
However, in our early attempts, `ioctl` to teei triggers immediate hard reboot, without visible new log in expdb or kmsg.  
So TEE is dead end for us. It may still be possible in the future, but I can't keep working on it blindly.

## Layout

```
src/         ta_host.c        ELF loader + stubs + keymaster emulation + SPI bridge + helper daemon
             fpc1540ta-cli.c  one-shot client for the helper socket
             ta-cli.py        streaming client (multi-line replies)
             fpc-rawx.c       raw-SPI ioctl probe
bin/         fpc1540.ta       the vendor trustlet (ELF64 aarch64, ET_EXEC)
systemd/     tahelper.service helper unit
docs/        architecture.md, hal-protocol.md, multi-finger.md, ta-keymaster-emulation.md
Makefile     host tools + install
```

## Build

```
make                                    # ta_host + fpc1540ta-cli (static)
make install                             # helpers + trustlet + systemd unit
```

`PREFIX` defaults to `/opt/fpc1540ta` and is compiled into the helper, so the
trustlet is found without `TA_FILE`.  `DESTDIR` is honoured for staging into
a rootfs.  The helper is linked at `0x10000000` because it maps the trustlet's
`PT_LOAD` with `MAP_FIXED` at `0x400000`.

### Install layout

```
$(PREFIX)/bin/ta_host          helper daemon
$(PREFIX)/bin/fpc1540ta-cli    socket client
$(PREFIX)/ta/fpc1540.ta        the vendor trustlet
/etc/systemd/system/tahelper.service
/var/lib/fpc1540ta/            runtime state (wrapped DB, hmac.key)
```

The unit is installed with `@PREFIX@` substituted, so a non-default
`PREFIX` produces a matching `ExecStart`.

## Run on device

The systemd unit is the normal path:

```
systemctl enable --now tahelper       # helper on /run/fpc1540ta.sock
```

Run the helper by hand instead:

```
# kernel must provide /dev/fpc1540 (drivers/misc/fpc1540.c in the kernel tree)
/opt/fpc1540ta/bin/ta_host --serve /run/fpc1540ta.sock &

export FPC1540TA_SOCK=/run/fpc1540ta.sock
/opt/fpc1540ta/bin/fpc1540ta-cli open         # power-cycle sensor + TA init
/opt/fpc1540ta/bin/fpc1540ta-cli enroll_loop  # press finger repeatedly
/opt/fpc1540ta/bin/fpc1540ta-cli bio_end
/opt/fpc1540ta/bin/fpc1540ta-cli db_size
/opt/fpc1540ta/bin/fpc1540ta-cli db_export /var/lib/fpc1540ta/db.bin

# later / after reboot:
/opt/fpc1540ta/bin/fpc1540ta-cli open
/opt/fpc1540ta/bin/fpc1540ta-cli db_import /var/lib/fpc1540ta/db.bin
/opt/fpc1540ta/bin/fpc1540ta-cli identify_loop   # press -> identify=0 p3=<id>
```

`TA_FILE` overrides the trustlet path; `KM_HMAC_KEY_FILE` overrides the
keymaster key path.

## Helper command reference (socket, one command per line)

| command | meaning |
|---------|---------|
| `open` | power-cycle sensor, TA init, sensor+bio init |
| `enroll_loop` | begin_enroll + capture/enroll until `rem=0` |
| `bio_end` | end_enroll |
| `identify_loop` | capture/identify until a match |
| `db_size` | packed wrapped-DB size |
| `db_export <file>` | write the wrapped DB blob |
| `db_import <file>` | load + unwrap a wrapped DB blob |
| `km_key` | call the TA's `ut_pf_km_get_hmac_key` directly |
| `route <mod> <sub>` | raw module/subcommand call |

See `docs/multi-finger.md` for the per-GID set commands and the libfprint
driver's protocol (`new_set`, `use_set`, `save_set`, `identify_sets`, ...).

## Status

Verified on xaga hardware:

| Piece | Status |
|-------|--------|
| `fpc1540.ta` loaded and executed as a userspace ELF | yes |
| Microtrust TEE imports (`TEE_*`, `ut_pf_cp_*`, `ut_pf_spi_*`, libc) stubbed | yes |
| Real sensor I/O via `/dev/fpc1540` + `FPC1540_IOC_RAW_XFER` | yes |
| `bio_init`, sensor init, algorithm configuration | yes |
| Enroll | `done ok=38 rem=0`, finger id assigned |
| Identify / match | `identify=0 p3=<finger id> p5=4095` |
| Keymaster HMAC key (emulated service) | `km_key -> ret=0 len=32` |
| Template DB wrap (export) | 332544-byte `FPC_CRY:1.0` blob |
| Template DB unwrap (import) | `unwrap return: 0`, `Crypto key len : 32` |
| Persistence across helper restart | `db_size` returns 332544 after import; identify still matches |
| libfprint driver (enroll / identify / list / clear_storage) | matches, reports `IDENTIFIED!` on device |

The chain that was the hard part:

```
enroll -> db_pack_v7 -> db_read -> save blob
restart helper -> db_open(mode 1) -> db_write -> db_close -> unwrap(ok) -> identify(match)
```

## libfprint driver

It's now exposed as a "match-on-'chip'" device in libfprint. Please visit [MT6895-Mainline/libfprint](https://github.com/MT6895-Mainline/libfprint).
