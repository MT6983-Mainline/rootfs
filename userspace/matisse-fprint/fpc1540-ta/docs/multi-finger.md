# Per-finger GID (fingerprint set) design

## Model

One GID per enrolled finger, each with its own wrapped DB file
`<dir>/set-<gid>.bin` (default dir `/var/lib/fpc1540ta`).  This mirrors the
vendor HAL, whose `fpc_set_active_group` does:

```
set_gid(gid) -> load_template_db(path) -> set_active_group() -> load_instance_data()
```

The gid must match the one the templates were enrolled under (the TA filters
`get_finger_ids`/identify by it).

## Helper commands (added)

| command | does |
|---------|------|
| `new_set <gid>` | set_gid + load_empty_db (0xb/0x7) + set_active_group (0xb/0xa) + load_instance_data (0xb/0x13) |
| `use_set <gid> <file>` | set_gid + db_import(file) + set_active_group + load_instance_data |
| `save_set <file>` | db_export |
| `get_ids` | get_finger_ids for the active set |
| `identify_sets <dir>` | capture once, then for each `set-<gid>.bin`: use_set + identify; emits `result <status> <matched> <gid> <score>` |
| `set_group <gid>`, `load_instance` | the individual primitives |

## Driver (`fpc1540ta.c`)

* storage dir `FPC1540TA_DIR` (default `/var/lib/fpc1540ta`).
* `enroll`: `ta_next_gid()` (max existing + 1) -> `new_set <gid>` ->
  `enroll_run` -> `save_set <dir>/set-<gid>.bin`; the print's `fpi-data` is the gid.
* `identify`: `identify_sets <dir>`; maps the returned gid to the gallery print.
* `verify`: same, success only if the returned gid equals the target print's gid.
* `list`: scan `set-*.bin`; for each, `use_set` + `get_ids`; one print per
  non-empty set (gid in `fpi-data`).
* `delete`: `use_set`, `delete <id>` for each id, then unlink the set file.
* `clear_storage`: unlink every `set-*.bin`.

## Verified on device (no finger needed)

```
new_set 1                -> 0 0 0 0 ; get_ids -> count 0
save_set /tmp/set1.bin   -> 128 bytes (empty wrapped DB)
use_set 0 db.bin         -> 0 332544 0 0 ; get_ids -> count 1 id 1111638594
manage-prints            -> "Device contains 1 prints"  (set-0.bin)
manage-prints delete     -> set-0.bin unlinked
clear-storage            -> all set-*.bin unlinked
```

Also hardened `open`: retries the sensor power-cycle up to 4x and only calls
`bio_init` when the sensor came up (otherwise the TA null-derefs at 0x40aaa0).

## Verified end-to-end (on device)

* Two fingers enrolled, each in its own GID set (`set-1.bin`, `set-2.bin`).
* **Identify matches each finger to its own set (correct gid), consistently.**
* The driver's async API is exercised with `fp_device_{enroll,verify,identify,
  list_prints,delete_print,clear}_*` (e.g. the libfprint examples).

### Fixes that made it work

1. **`end_enroll` before `begin_enroll`** in `enroll_run`: a second
   enrollment otherwise returned `0xF11FC064` (stale enroll state; only a
   fresh helper used to work).
2. **Do not re-import the set on every identify** - cache the active gid.
   Repeated `db_import` toggled the matcher state, giving the alternating
   match / no-match the user saw.
3. **All helper I/O on GTask worker threads** in the driver; the blocking
   version stalled the caller's main context.
4. **`fpi_device_enroll_complete` takes ownership of the print**
   (`transfer full`): pass a fresh ref; the app must not unref the template.

Match quality depends on finger moisture - dry fingers matched cleanly, damp
ones produced the alternating no-match.

### Remaining (optional)

* `verify` gid comparison is implemented; harden it with the same dry-finger
  conditions.
* One capture per set is still required (the captured image does not survive a
  set switch), so Identify may need a press per set tried.
