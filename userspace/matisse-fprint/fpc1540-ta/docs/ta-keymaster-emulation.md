# Keymaster trustlet: where it is, and how we run it in userspace

## Result (verified on device)

Full native path with **no vendor TEE**:

```
enroll finger                         -> done ok=38, rem=0, bio_end ret=0
db_export                             -> 332544-byte wrapped blob (FPC_CRY:1.0)
kill helper  / start fresh helper
db_import <blob>                      -> unwrap return: 0, Crypto key len : 32
db_size                               -> 332544   (gallery restored)
identify  (finger press)              -> identify=0 p3=68 p4=68 p5=4095   MATCH
```

## TL;DR

The FPC1540 trustlet does **not** derive its long-term HMAC/DB key itself.  It
calls a separate keymaster trustlet:

```
ut_pf_km_get_hmac_key(key, &keylen)      # FPC TA @ 0x4a8158
   TEE_OpenTASession(uuid=c09c9c5d-aa50-4b78-b0e4-6eda61556c3a,
                     timeout=0, paramTypes=0x62, params, &session, NULL)
   TEE_InvokeTACommand(session, 0, cmd=1001, paramTypes=0x62, params, NULL)
```

Command 1001 is tiny:

* `params[0]` = VALUE_OUTPUT  -> keymaster status word (0 = ok)
* `params[1]` = MEMREF_OUTPUT -> 32-byte HMAC key

## Where the keymaster actually lives

* `vendor/xiaomi/xaga/.../vendor/thh/ta/14498ace2a8f11e880c8509a4c146f4c.ta`
  is **not** the keymaster.  It is a client: its static local `km_ta_uuid`
  (VA `0x4483f0`, file `0x383f0`) is the same FPC-client UUID, and it also
  contains a `ut_pf_km_get_hmac_key` that sends command 1001.
* The server is `vendor/thh/ta/c09c9c5daa504b78b0e46eda61556c3a.ta` (the
  filename *is* the UUID).  That file is **TAC-encrypted**, so only the TEE OS
  can decrypt it using an eFuse key.  It cannot be executed as a raw ELF.
* `tee.img` is the **TEE operating system**, not a keymaster:
  `atf` (ARM TF) + an L4Re/Fiasco boot image whose Microtrust modules are
  `libuTsys`, `libuTgate`, `libuTsecManager_verify`, `libuTsst`,
  `libuTbta` + `uTbtaLoader`, `libuTfp`, `libuTpf_spi`, `libuTcrypto`, ...
  There is **no** `keymaster`/`km_ta`/`ut_pf_km`/`TEE_OpenTASession` string
  anywhere in it, so the keymaster is not a built-in TEE function either.

## Emulating it in-process

Since the call surface is one command, we answer it in `ta_host` instead of
running the encrypted TA.  `src/ta_host.c` implements
`TEE_OpenTASession` / `TEE_InvokeTACommand(1001)` / `TEE_CloseTASession`,
returning a deterministic 32-byte key from `/var/lib/fpc1540ta/hmac.key`.  Direct
check:

```
$ ./fpc1540ta-cli km_key
ret=0 len=32 key=99c22f88f55ebbe441aa1770dd0663cc2992ff5885ee4bb4117aa7006dd6339c
[km] OpenTASession uuid=0x768ab0 ptypes=0x62 (emulated keymaster)
[km] InvokeTACommand sess=0x4b4d0001 cmd=1001 ptypes=0x62 params=0xffffcaaf7060
```

## Bug 1: the DB-crypto crash was a free() of static memory

`db_open` aborted with `free(): invalid size`.  Instrumenting the TA's
`free` calls showed the bad pointer was `0x100b1910` = `&g_devinfo`, a
**static** in the host.  The TA frees the pointer returned by
`ut_pf_info_get_deviceinfo`, so the stub must return `TEE_Malloc`-style heap
memory.  After handing back a `malloc` copy the crash went away.

## Identify response field mapping (important)

The TA `bio_identify` (module 0xb sub 0x4) returns route status 0 whenever a
frame was processed; the *actual* result is in the payload at SCRATCH+8:

| word | offset | meaning |
|------|--------|---------|
| p2 | +8  | **matched template id** (0 = no match) |
| p3 | +12 | finger / subfactor (68 for every sample - do NOT use) |
| p4 | +16 | quality / coverage |
| p5 | +20 | 4095 constant |
| p6 | +24 | match flag (0/1) |
| p7 | +28 | match score |

```
enrolled finger     -> p2=0x42424242  p6=1  p7=718..1000   MATCH
non-enrolled finger -> p2=0           p6=0  p7=40..59     no match (fresh helper)
marginal capture    -> p2=0           p6=0  p7=5
```

`p2` equals the id `get_template_ids` (module 0xb sub 8) returns, so it is the
key that maps a match back to the right `FpPrint` (needed for multi-template).

**Bug found and fixed:** the first helper/driver read the id from `p3` (always
68) and only checked the route status, so *every* finger was reported as a
match.  Matching now uses `p2 != 0`, and `identify_run` retries up to 12
marginal frames before declaring no-match.

## Microtrust software crypto provider (ut_pf_cp_*) ABI

Decoded from the FPC TA wrappers at `0x407f98` (MAC) and `0x4082xx` (cipher):

```c
ut_pf_cp_open(void **ctx, int type, uint32_t algo);   // type 2=sc, 3=mc
ut_pf_cp_close(void *ctx);

ut_pf_cp_sc_start(ctx, key, keylen, iv, mode, dir);
ut_pf_cp_sc_update(ctx, in, inlen, out, uint32_t *outlen);
ut_pf_cp_sc_finish(ctx, ...);

ut_pf_cp_mc_start(ctx, key, keylen, 0, 0);
ut_pf_cp_mc_update(ctx, data, len);
ut_pf_cp_mc_finish(ctx, out, uint32_t *outlen);   // outlen preset to 32

ut_pf_cp_rd_random(NULL, buf, len);
```

The host uses a deterministic pass-through cipher and constant MAC; because
wrap and unwrap share the same provider, the stock blob round-trips.

## DB blob protocol (TA module 4)

Param layout is 16-byte words at `SCRATCH`: `[0]`=module, `[1]`=subcmd,
`[3]`=arg/size, `[4]`/later = payload.

| sub | name | args | returns |
|-----|------|------|---------|
| 0x06 | get_db_blob_size | - | packed size in `[3]` |
| 0x0e | db_open | `[3]`=mode, `[4]`=size | mode 0 = open-for-read; mode 1 = allocate a write buffer of size |
| 0x10 | db_read | `[3]`=chunk | data at `[4]`, **returns bytes remaining** |
| 0x11 | db_write | `[3]`=len, data at `[4]` | **returns bytes remaining** |
| 0x0f | db_close | - | triggers `unwrap` (decrypt + DB create) |

Two traps that cost real time:

* The declared route command length must be `>= 0x10 + chunk`, otherwise the
  TA's `byte_array_valid` rejects it with "Insufficient command buffer size".
* `db_read`/`db_write` return the *remaining* byte count, not a status; a
  naive `if (r) break` stops after the first chunk.  Loop until `size` is
  transferred.

## Sensor note

After a helper crash the sensor `device_init` can fail
(`0x8d10c12c`) and a later capture then segfaults on a null ctx.  `open` now
power-cycles the sensor (POWER 0 -> 200 ms -> POWER 2 -> 300 ms) before init.

## Known remaining quirk

`bio_list` (bio subcmd 8, get_template_ids) still returns `0xe8a28053`
("fpc_db_get_indices: lookup"), while enroll/identify work and the TA logs
"got 1 templates".  It is an active-group/index issue, not a persistence one.

## Rebuild

```
make && make install
```

To recover an enrolled gallery from a running helper, use `db_export <file>`
(or `fpc1540ta-cli db_export`), which walks the DB blob protocol directly.
