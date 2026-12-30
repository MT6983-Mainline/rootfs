# Vendor HAL protocol (from fingerprint.fpc.default.so dynamic symbols)

The HAL blob keeps named dynamic symbols, so each `fpc_tee_*` entry can be read
directly (aarch64, base 0).  Every function builds a 16-byte descriptor
`{u32 module; u32 subcmd; u32 status; u32 size}`, stores the module/subcmd
constant at +0, optional params at +8/+12, then calls `fpc_tac_transfer`.
Response fields live at desc+8, +12, +16, +20, +24, +28.

## Command map

| HAL function | module/sub | params | returns (desc+) |
|---|---|---|---|
| `fpc_tee_bio_init` | 0xb/0x0 | - | - |
| `fpc_tee_begin_enrol` | 0xb/0x1 | - | - |
| `fpc_tee_enrol` | 0xb/0x2 | - | +8 = remaining samples |
| `fpc_tee_end_enrol` | 0xb/0x3 | - | +8 = **finger id** |
| `fpc_tee_identify` | 0xb/0x4 | - | +8 = id, +12/+16, +24 = match code (==2), +28 = score |
| `fpc_tee_update_template` | 0xb/0x5 | - | +8 |
| `fpc_tee_load_empty_db` | 0xb/0x7 | - | - |
| `fpc_tee_load_instance_data` | 0xb/0x13 | - | - |
| `fpc_tee_get_finger_ids` | 0xb/0x8 | +8 = max count | +8 = count, then ids |
| `fpc_tee_delete_template` | 0xb/0x9 | +8 = template id | - |
| `fpc_tee_set_active_group` | 0xb/0xa | - | - (sets active_set_key from gid) |
| `fpc_tee_get_template_db_id` | 0xb/0xb | - | +16 = 16-byte db id |
| `fpc_tee_get_identify_statistics` | 0xb/0x12 | - | +12,+16,+20,+24,+28 |
| `fpc_tee_set_gid` | 0xb/0x14 | +8 = gid | - |
| `fpc_tee_is_template_nice` | 0xb/0x15 | - | - |
| `fpc_tee_get_enrol_challenge` | 0x3/0x2 | - | +8 = challenge |
| `fpc_tee_set_auth_challenge` | 0x3/0x1 | +8 = challenge | - |
| `fpc_tee_authorize_enrol` | 0x5/0x6 | +12 = token len | - |
| db blob size/open/read/write/close | 0x4/0x6, 0xe, 0x10, 0x11, 0xf | | |

This matches the userspace helper exactly — its route commands are the same
module/subcmd pairs.

## Multi-finger findings

* The TA **does** allow multiple enrollments (Android-style); there is no
  duplicate rejection.  A second enroll on the existing gallery succeeded and
  grew the wrapped DB from 332544 to 664800 bytes.
* Templates are scoped by **GID** ("fingerprint set"): `set_gid` (0xb/0x14)
  stores the value, `set_active_group` (0xb/0xa) makes it the
  `active_set_key`.  `get_finger_ids` and identify are relative to it.
* Enrolling the second finger under the default GID 0 produced **two templates
  with the same id** (0x42424242) and identify then failed (0xf11fc064).
* Setting a distinct GID (7) before a second enroll **also failed**
  (0xf0afc0ad): a fresh fingerprint set is not accepted without the Android
  authorize path.
* The vendor binds the enrollment to the Android framework via
  `fpc_tee_get_enrol_challenge` (0x3/0x2), `fpc_tee_set_auth_challenge`
  (0x3/0x1) and `fpc_tee_authorize_enrol` (0x5/0x6).  We bypass that (the
  token/keymaster path we stubbed), so the per-template identity falls back to
  a default.


## The vendor `set_active_group` sequence (from `fpc_set_active_group` @ 0x28ad0)

```
fpc_tee_set_gid (tee, gid)              0xb/0x14
fpc_tee_load_template_db (tee, path)    reads the per-gid DB file and loads it
if (tee->dirty) fpc_tee_store_template_db (tee, path)
fpc_tee_set_active_group (tee)          0xb/0xa
fpc_tee_load_instance_data (tee)        0xb/0x13   <-- loads templates into the matcher
```

**We were missing `load_instance_data`** — our `open` did `db_import` but never
loaded the templates into the algorithm.  It worked for a single template by
accident; with two templates identify returned `0xf11fc064`.  `load_instance`
is now a helper command.

## The authorize path

`fpc_enroll` @ 0x29714 starts with:

```
fpc_tee_authorize_enrol (tee, dev->auth_token /*+0xb4*/, 0x45 /*69 bytes*/)  0x5/0x6
fpc_tee_begin_enrol (tee)                                                    0xb/0x1
```

* The 69-byte `hw_auth_token_t` is supplied by the Android framework to
  `fingerprint_device_t::enroll(hat, gid, timeout)`; the HAL stores it at
  `dev+0xb4` and hands it to the TA.
* The TA validates it via the keymaster HMAC (module 0x5).  That is exactly the
  path we neutralised (`validate_incoming_token` patched at load).
* Note the HAL **continues even if `authorize_enrol` fails** (0x297bc), so it is
  not strictly required — but it is what binds the per-template identity.

## What this means for multiple fingers

* The GID is the **user/fingerprint set**, not the finger.  The vendor HAL is
  given the gid by the framework (`set_active_group(gid, path)`), one DB file
  per gid.
* Multiple fingers share a gid; the TA assigns the finger ids that
  `end_enrol`/`get_finger_ids` return.  Because we bypass
  `authorize_enrol`, every enrollment falls back to the same default id
  (`0x42424242`), so two templates are indistinguishable and identify fails.

To "satisfy the authorize path" we have two options:

1. **Construct a valid `hw_auth_token_t`** (69 B) using our emulated keymaster
   HMAC key, so `authorize_enrol` accepts it and binds a real identity.  Needs
   the token layout + the HMAC the TA computes.
2. **Keep bypassing `authorize_enrol`** and make the matcher work per-group by
   giving each finger its **own GID** (own DB file), then:
   `set_gid(g) -> db_import -> set_active_group -> load_instance_data -> identify`.
   Distinguishing the result then relies on the gid, not the finger id.

Conclusion: multi-finger support is not a duplicate-check problem; it needs the
fingerprint-set / identity binding (the 0x3 hw_auth + 0x5 authorize flow),
which is the part we deliberately stubbed.  Single-template enroll/identify is
fully working.

## Enrollment-state fix (one TA context per client)

The trustlet keeps its enroll/matcher state in its own globals.  The helper used
to load the TA **once** and serve every client on it, so once a client had
completed an enrollment the next client's `begin_enroll` failed with
`0xf11fc064` (preceded by a spurious `end_enroll` `0xf0afc08d`).  Re-running
`bio_init` (0xb/0) on that process does not recover it — after a template
exists it fails with `0xf17fc068` and `load_instance_data` then fails with
`0xf0afc067`.

A second trigger is an `identify` that **succeeds** (a match) on the same TA:
the connection stays open (fprintd runs identify then enroll on it) and the next
`begin_enroll` fails the same way.  Re-running `bio_init` does not clear that
either.

Fix: give every enrollment a pristine context.

1. `serve` now `fork()`s a child per connection, so a long-lived client cannot
   leak state to the next connection.
2. The `new_set` command (start of an enrollment) calls `reload_ta()`, which
   munmaps and re-maps the whole trustlet from disk, then power-cycles/re-inits
   the sensor and `bio_init`s it.  That is exactly the context of a freshly
   started helper, so an enrollment is unaffected by a preceding identify on the
   same connection.
