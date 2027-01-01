## System Volumes and Search Paths

> **Documentation status: Mixed reference and proposal.** Steps 1-4 of the
> Migration Plan are implemented: the build stages and formats `wasmos.img`,
> it mounts at `/wasmos`, the system runs from it, the ESP holds only the
> bootstrap set, mounted read-only at `/boot`, and the examples and probes are
> on their own volume, `examples.img` at `/examples`. Paragraphs marked
> "today" or "implemented" describe the shipped system; the rest is proposal.
> The decisions under "Decisions" and the migration order are settled; names
> below the top-level directories of `/wasmos` and the mechanisms of steps
> 5-10 are proposals; Open Questions lists what the code does not settle.

**Related**: [Boot and Handoff](04-boot-and-handoff.md),
[Filesystem Stack](18-filesystem-stack.md), [Volume Manager](37-volume-manager.md),
[Partition Manager](36-partition-manager-and-block-identity.md),
[Drivers and Services](15-drivers-and-services.md), [Process and IPC](09-process-and-ipc.md),
[Environment Scopes](24-environment-scopes-and-inheritance.md),
[Dynamic Libraries](41-dynamic-libraries.md),
[Python Test Framework](27-python-test-framework.md), [WFS](../WFS_WASMOS_FILE_SYSTEM.md).

---

### Motivation

- **vvfat cannot carry guest writes.** QEMU's `fat:rw:` aborts when a guest
  grows a directory into a new cluster (#676). fs-fat's exact sector writes,
  replayed with `qemu-io` 10.1.3, abort in `commit_direntries` (`vvfat.c:105`;
  `vvfat.c:1901` in a full boot) whether the long name straddles the clusters,
  the entry sits wholly in the new one, or the data is written first. The same
  result written to an image passes `fsck_msdos` and mounts on macOS. vvfat
  write support is experimental upstream, so the ESP takes no guest write:
  `/boot` is read-only and vvfat is attached without `rw:` (step 3).
- **The system runs from FAT.** Every package and configuration file is read
  through fs-fat and vvfat; WFS carries only fixtures (`/wfs`, `/vwfs`) and
  game data (`/games`). On `/wasmos` our own filesystem carries every boot.
- **The ESP grows with every package.** A WARP aarch64 ESP holds 181 files and
  58 MiB (`out/aarch64_warp/esp`): 89 under `apps/`, probes beside bundled
  apps, 32 MiB of soundfont. `run-qemu-cli-test` copies it per session
  (`WASMOS_QEMU_ISOLATE_ESP=1`, `scripts/system/BUILD.py`).
- **PATH is a shell variable.** The CLI seeds it from a constant
  (`cli_env_init_defaults`, `src/services/cli/cli.c`) and resolves bare
  names itself (`cli_resolve_exec_path`); it is not exported (doc 24, invariant 3), and
  sysinit, the supervisor and device-manager name programs by absolute path
  (`/wasmos/...` since step 2).

### Decisions

1. **`/boot`** is the ESP (FAT), for UEFI only: the bootloader, the kernel and
   the minimal set needed to mount `/wasmos`. Nothing writes it after boot, so
   it mounts read-only and the harness attaches it as `fat:` instead of
   `fat:rw:`.
2. **`/wasmos`** is a WFS volume holding the OS: services, drivers, libraries,
   utilities, bundled apps and configuration, including `sysinit.rc` and the
   default environment.
3. **`/examples`** is a separate volume with the examples, the language hellos
   and the test probes.
4. **`PATH`** is a process environment variable. Its default comes from
   configuration on `/wasmos`, a child inherits it, and one libc resolver,
   used by the CLI, sysinit and the supervisor, resolves bare names through it.
5. **`LIB_PATH`** lists the directories searched for `.wlp` libraries.
6. **The volumes come first.** `/wasmos`, a read-only `/boot` and
   `/examples` land before the process environment: the move rewrites the
   `/boot/` paths in sources and configuration to absolute `/wasmos/` and
   `/examples/` paths, the CLI's `PATH` constant included, and the
   environment steps then replace those constants.
7. **Both images attach over virtio-blk** on both architectures; the x86_64
   initfs gains `virtio_blk`, which the aarch64 initfs already carries.
8. **`/wasmos/apps/` and `/wasmos/etc/`**: bundled applications under
   `apps/` (not `bin/`), configuration under `etc/` beside `system/`.
9. **No rescue shell.** A boot whose `/wasmos` does not mount panics
   (`init_no_system_mount`); the initfs carries no `cli` or `vt`.
10. **`/examples` is laid out by role**: `hello/` (the language hellos and the
    SDK's hellos), `apps/` (example programs, and the fixtures the app
    registry lists), `probes/` (the test probes and their fixtures) and
    `lib/` (example and probe libraries). Bundled applications stay in
    `/wasmos/apps`.
11. **The `/examples` segments are in the default search paths only in a
    configuration that builds the examples volume** (`WASMOS_EXAMPLES_VOLUME`):
    the CLI's `PATH`, `APP_PATH` and the app registry's and workbench's
    fallback for it. An image without examples names no directory it lacks.
12. **`/examples/lib` is an interim fixed library directory** until
    `LIB_PATH` (step 9): searched after `/wasmos/system/lib` and `/user/lib`,
    only in a configuration that builds the examples volume, at spawn and by
    `dlopen` (doc 41, "Naming and Search"). Step 9 moves it into the default
    `LIB_PATH`.

---

### Volume Layout

`apps/`, `system/` and `etc/` are settled (Decision 8) and names below them
are proposals; `/examples` is implemented (step 4, Decision 10). The move keeps the
relative paths (`/boot/system/services/vt.wap` became
`/wasmos/system/services/vt.wap` in step 2); the `etc/` regrouping is a later
step, except `etc/keyboard`, which step 2 places there.

```
/boot                         ESP, FAT, read-only after boot
├── EFI/BOOT/BOOTX64.EFI      (BOOTAA64.EFI on aarch64)
├── kernel.elf
├── kernel.cmdline            boot options, incl. system.volume=<uuid>
├── initfs.img                everything that runs before /wasmos mounts
└── startup.nsh

/wasmos                       WFS, the system volume
├── apps/                     bundled applications (calculator, tetris, ...)
├── system/
│   ├── services/  drivers/  utils/
│   ├── lib/                  system .wlp libraries (doc 41)
│   └── fonts/  sounds/  keymaps/
└── etc/
    ├── environment           the default environment (PATH, LIB_PATH, APP_PATH)
    ├── keyboard              the keyboard layout the vt loads at boot (doc 19)
    ├── sysinit.rc
    ├── devmgr/rules/default.rules
    ├── net/interfaces  net/certificates/ca-certs.pem
    └── keys/                 trusted package-signing keys

/examples                     WFS, examples and probes (step 4)
├── hello/                    hello_{c,rust,go,zig,as}, the SDK's sdkhello,
│                             sdkzig, sdkas, sdkrust, sdkgo
├── apps/                     doom, and the app-registry fixtures launch_probe
│                             and reg_*
├── probes/                   test probes and fixtures (priv_*, aot*, xfer_*,
│                             *_pie, cli_*.rc, rsa-untrusted.pem, ...)
└── lib/                      example and probe libraries (libdla, libdlb,
                              libdlc, libdlprobe, libnbprobe*, libstartfn_*,
                              librustwlp, the bad-library probes; doc 41)
```

**Implemented (step 4), what goes where.** `install()` destinations under
`/examples/` (`scripts/buildgen/wasmos_rules.py`) name the volume and the role
directory. The SDK's smoke apps are its hellos, so they sit with the language
hellos. The app registry and the workbench list `/examples/apps`, not
`/examples/probes` (`APP_PATH`), so the packages a registry test needs listed
(`launch_probe`, `reg_*`) are in `apps/`. `gfx_smoke` stays in `/wasmos/apps`:
sysinit spawns it at boot, before `/examples` may be mounted. So does the
chardev tutorial's client, which sysinit starts from the initfs copy
(`/init/apps/chardev_client.wap`); the shell's copy is `probes/chardevc.wap`.
`libdlb` sits beside `libdla`, because a dlopened library's NEEDED is found in
the directory it was read from. `rsa-test.pem`, the build's test signing key,
stays in `/wasmos/system/keys`: the keyring registers its keys at boot, before
`/examples` mounts, and a trust anchor belongs with the system that trusts it;
`rsa-untrusted.pem`, a key no keyring trusts, is a probe fixture.

`/user` (`user.img`, FAT) is unchanged: `pkg install` writes `/user/apps` and
`/user/lib`, and FAT write tests use it once `/boot` is read-only.

### The Bootstrap Set

What runs before `/wasmos` mounts is the initfs. Kernel init spawns
the supervisor, whose boot units (`k_boot_units`,
`src/services/supervisor/supervisor.c`) are fs-manager, fs-tmpfs, fs-init and
device-manager (doc 15, "Bootstrap Startup Chain"); the initfs rules
(`scripts/initfs/devmgr/rules/default.<arch>.rules`) start the partition and
volume managers, the boot disk's driver (`ata`; `virtio_blk` on aarch64) and
fs-fat for `/boot`, all initfs payloads (`scripts/initfs.<arch>.toml`). A WFS
mount needs three more things, which the initfs carries (implemented, step 1):

- **fs-wfs.** fs-manager's type table names `/init/system/drivers/fs_wfs.wap`
  (`g_fstypes`, `src/services/fs_manager/fs_manager.c`), an initfs payload
  on both architectures (330 KiB), and the only copy since step 3. It
  cannot live on `/wasmos`: a backend is a supervised unit (doc 18, "Who
  Mounts What"), and a restarted `fs_wfs@/wasmos` would read its image from
  the volume it serves. The `/wfs`, `/vwfs` and `/games` mounts use the same
  copy.
- **The mount rule.** The `/wasmos` rule is in the initfs rules only (implemented,
  step 2). Loading the system rules (`DEVMGR_RULES_SYSTEM_ROOT`,
  `device_manager_types.h`) REPLACES each rule kind the initfs set holds
  (`dm_rules_load_block_fs`, `device_manager_rules.c`). Device-manager loads
  them once `/wasmos`, which holds them, is mounted (`dm_system_rules_due`,
  `device_manager.c`), whether `/boot` is or not: the system reads nothing
  from `/boot` after boot, so the system configuration does not wait for it. The system
  rules carry a copy of the `/boot` rule, as step 1's ESP rules carried one of
  the `/wasmos` rule. The copy stands down when `/boot` is mounted already
  (`dm_rule_mount_stands_down`) and otherwise asks fs-manager for the same
  read-only mount. A rule left mid-flight by the replace is disarmed by
  the reload if it is queued, or armed with its request not yet sent; a
  request in flight keeps the spawn pending until it is answered
  (`rule_spawn_complete`), and the copy then stands down.
- **On x86_64, `virtio_blk`** (see "Images and Attachment"), whose PCI rules
  are in the initfs rules, as on aarch64: loading the system rules replaces
  the bootstrap PCI rules, and a copy there would bind the disks again. They follow the `ata` rule, which declares
  `storage_bootstrap` and so names the boot controller first.

The volume is named by identity, not position. A uuid in an initfs rule would
pin the initfs to one built image, the argument the `/boot` rule makes for
`ATTR{boot}`. The build writes the uuid it gives `mkfs_wfs` (`WASMOS_UUID`,
`scripts/system/BUILD.py`) into `kernel.cmdline` as `system.volume=<uuid>`;
the kernel publishes it into kenv with the other options
(`kernel_apply_cmdline`, `src/kernel/kernel.c`), and device-manager marks the
volume carrying it with `VOLUME_DESCRIPTOR_FLAG_SYSTEM` (`load_system_volume`,
`mark_volume_if_system`, `src/services/device_manager/device_manager.c`), as
it marks the one `boot.partition` names; the uuid is compared over the whole
field, as `ATTR{uuid}` compares it. Implemented (step 1):

```
SUBSYSTEM=="volume", ATTR{fstype}=="wfs", ATTR{system}=="1", ENV{MOUNT}="/wasmos", ENV{FSTYPE}="wfs"
```

The other device rules are configuration on `/wasmos`
(`/wasmos/system/devmgr/rules/default.rules`, implemented, step 2);
device-manager loads them once `/wasmos` is mounted, whether `/boot` is or
not (`dm_system_rules_due`), and resolves
a relative `RUN+=` path under `/init/`, then `/wasmos/` (`DEVMGR_SYSTEM_PREFIX`,
`device_manager.c`). The ESP holds the five files above, and the system reads
nothing from it after boot; it stays mounted at `/boot`, read-only
(implemented, step 3), where a user or a test may still read it: the initfs
rule names `ENV{FSTYPE}="fat"` and `ENV{RO}="1"`, fs-manager starts fs-fat with
`ro=1`, and fs-fat refuses every request that would change the volume with
`WASMOS_ERR_FS_READ_ONLY` before it reaches the device (doc 18, "Read-Only
Mounts"). The system rules'
copy of the `/boot` rule, which mounts it when the initfs rule did not, carries
the key too.

### Mounting `/wasmos`, and Failing To

`/wasmos` is fs-manager's mount (`ENV{FSTYPE}`); fs-manager owns and
supervises its backend, and like `/init` and `/boot` it is not unmounted while
the system runs. Kernel init's one wait is for `/wasmos`, and it then spawns
`/wasmos/system/services/sysinit.wap` (`src/kernel/kernel_init_runtime.c`,
implemented, step 2).

A boot whose `/wasmos` does not mount panics as `init_no_system_mount` after
a bounded wait of 60 s (`INIT_SYSTEM_MOUNT_TIMEOUT_MS`), first logging the
`system.volume` uuid it looked for (`[init] looked for the volume
system.volume=<uuid>`, or that `kernel.cmdline` names none), so a missing
volume reads differently from a mount fs-manager refused (whose reason is
logged); `tests/test_wasmos_volume.py` boots without the image to check it. There is no rescue
shell (Decision 9): `cli` needs `vt`, a keymap and the console chain, which
would make the initfs a second system.

### Images and Attachment

**Implemented (steps 1 and 3), `wasmos.img`.** `esp()` in
`scripts/system/BUILD.py` splits one file list into two trees through
`scripts/stage_esp.py`: `esp/` the boot loader and `BOOTSTRAP_FILES`
(`kernel.elf`, `kernel.cmdline`, `initfs.img`, `startup.nsh`), and `wasmos/`
every other `install()` destination, under the same relative paths. Both trees
are pruned, so a file that leaves the list leaves the tree. The harness reads the system tree's staging plan (`wasmos-plan.json`) for
the packages a configuration leaves out (`switched_off_packages`). `wasmos_image` formats the tree with
`mkfs_wfs --uuid WASMOS_UUID --populate wasmos wasmos.img <size>`
(`src/tools/mkfs_wfs/main.c`). The tree holds build outputs whose sizes are
unknown when the manifest runs, so the size is computed when the image is
built, by `games_image`'s formula: the tree's size plus a tenth plus 16 MiB,
at least 32 MiB (a 66 MiB aarch64 tree gives an 88 MiB image).

The image attaches over virtio-blk on both architectures at slot `0x19`
(`SYSTEM_VIRTIO_BLK_ADDR`, `scripts/qemu_test_framework.py`;
`WASMOS_VIRTIO_ADDR`, `scripts/system/BUILD.py`), so its disk is
`block:virtio-blk:200`: on x86_64 three of the four IDE units are taken (ESP,
`user.img`, `wfs.img`), and one transport keeps the architectures alike. The
harness attaches it as a `snapshot=on` overlay (`QemuConfig.system_image`,
`WASMOS_SYSTEM_IMAGE`); the run targets attach their copy `run/wasmos.img`
whatever "Extra disks" says (`system_disk`), since the system will boot from
it.

**Implemented (step 4), `examples.img`.** An `install()` destination that is
an absolute path under `/examples/` is on the examples volume; a relative one
is on `/wasmos` (or the ESP for the bootstrap files), and any other absolute
path fails configure. `esp()` stages a third tree, `examples/`, beside `esp/`
and `wasmos/`, with the `hello/`, `apps/`, `probes/` and `lib/` directories,
pruned like the others, and writes its plan (`examples-plan.json`) in every
configuration. `volume_image` formats it as it formats `wasmos.img`, under
`EXAMPLES_UUID` (`WASMOS-examples1`), by the same size formula.
`WASMOS_EXAMPLES_VOLUME` (default on) builds the volume; without it an
`/examples/` destination stages nothing and is reported switched off, and the
components installing only there (`WASMOS_EXAMPLE_BASIC`,
`WASMOS_TEST_PROBES`, `WASMOS_APP_DOOM`) depend on it. `/examples` mounts by a
uuid rule the build appends to `/wasmos`'s device rules (`CONFIG_RULES`), like
`/games`, writable. It is not boot-critical: nothing waits for it, a boot
without it reaches the prompt, and its mount can land after the prompt. The
app registry lists `/examples/apps` in one more pass when the mount lands;
its first pass does not wait for it. The
image attaches over virtio-blk at slot `0x18` on both architectures
(`EXAMPLES_VIRTIO_BLK_ADDR`; `EXAMPLES_VIRTIO_ADDR`), so its disk is
`block:virtio-blk:192`. The harness attaches it as a `snapshot=on` overlay
(`QemuConfig.examples_image`, `WASMOS_EXAMPLES_IMAGE`; set empty, or a path
that does not exist, attaches none); the run targets attach their copy
`run/examples.img` (`examples_disk`). Bochs has no virtio and boots without
it.

**Implemented (step 3), the ESP.** The harness and the run targets attach the
ESP as `format=raw,snapshot=on,file=fat:<esp>` (`build_qemu_cmd`,
`scripts/qemu_test_framework.py`; `esp_drive`, `scripts/system/BUILD.py`). The
directory is attached without `rw:`, so QEMU's vvfat never carries a guest
write back (#676); the `snapshot=on` overlay is there because an IDE disk
refuses a read-only node, and it takes a firmware write, discarded when QEMU
exits. `run-qemu-3d` attaches its packed image (`esp-image`,
`scripts/qemu_gl.py`) under the same overlay.

---

### The Process Environment

**Today there is no per-process environment.** The `env_*` host calls, which
`abi/hostcalls.yaml` calls the "process environment", reach one global table
(`src/kernel/kenv.c`: 64 slots, 33-byte keys, 129-byte values) shared by every
process and seeded from `kernel.cmdline`. libc's `getenv` reads it
(`src/libc/src/process.c`), sysinit's `export` writes it (`APP_PATH`), and the
CLI's own list never leaves the CLI.

**Proposed: the environment is process data, carried by spawn.**

- **Storage.** The environment lives in the process's own memory: libc keeps
  `environ` with `getenv`/`setenv`/`unsetenv` over it, native libsys the same
  list. The kernel holds no copy and imposes no slot count or value length
  (a `PATH` of `/wasmos/...` segments already nears kenv's 128 bytes).
- **Encoding.** `NAME=VALUE` entries, each followed by a NUL, the length
  counting every byte: the argument-list encoding (doc 09, "Arguments").
- **Spawn request.** The list travels in the spawn request descriptor in the
  client-owned transfer buffer (`arg0=buffer_id, arg1=offset, arg2=size`),
  never in argument words. `wasmos_spawn_watch_desc_t`
  (`src/drivers/include/wasmos_driver_abi.h`) gains `env_off`/`env_len` under
  a new version. `PROC_IPC_SPAWN_PATH`/`_SYNC`, whose `arg1` packs
  `buffer_id<<12 | path_len` (`abi/opcodes.yaml`), take the same descriptor
  form, the conversion #151 tracks.
- **Startup.** The process manager copies the list into the child's
  spawn-info buffer, `wasmos_spawn_info_t` version 2, as the `env_off`/
  `env_len` the header reserves (`src/drivers/include/wasmos_spawn_info.h`).
  Each language's startup reads it as it reads arguments; libc builds
  `environ` before `main`.
- **Inheritance is the spawner's.** The process manager cannot read a
  parent's memory. The libc and libsys spawn wrappers send the caller's
  `environ` unless the caller passes a list; an empty list is an empty
  environment.
- **Supervised units.** The supervisor starts before any configuration is
  readable and is every unit's parent, so a unit carries its submitter's
  environment: `wasmos_supervisor_submit_desc_t` (`SUPERVISOR_IPC_SUBMIT_REQ`)
  gains one, kept with the unit and passed to every spawn and restart.
- **The default.** sysinit reads `/wasmos/etc/environment` (`NAME=VALUE`
  lines, `#` comments) into its own environment before `sysinit.rc`; what it
  starts inherits it, the CLI included, whose variable list is seeded from its
  environment instead of a constant. `export` in `sysinit.rc` sets sysinit's
  environment. The bootstrap set runs with an empty one.
- **kenv stays the kernel's parameter store** (`kernel.cmdline` options,
  `boot.partition`, `system.volume`). `getenv` stops reading it; the host
  calls are renamed in the IDL to say that they reach kenv.

Proposed `/wasmos/etc/environment`:

```
PATH=/wasmos/apps:/wasmos/system/utils:/wasmos/system/services:/wasmos/system/drivers:/examples/hello:/examples/apps:/examples/probes
LIB_PATH=/user/lib:/examples/lib
APP_PATH=/wasmos/apps:/examples/apps:/wasmos/system/utils
```

The `/examples` segments are there only in a configuration that builds the
examples volume (Decision 11).

### PATH Resolution

One resolver in libc (and native libsys), used by the CLI, sysinit (`spawn`,
`exec`, `service`) and the supervisor. The caller passes the `PATH` value: its
own for the CLI and sysinit, the unit's for the supervisor, which resolves a
bare unit path at each spawn of the unit. The core is a candidate iterator
that issues no I/O: it yields `<segment>/<name>` and folds in each probe's
result. A blocking wrapper (`wasmos_path_resolve`) serves the CLI; services
probe with the libsys fs layer's futures on their own loop's fs channel
(`wasmos_sys_wasm_fs_*_async`), since the supervisor and
sysinit must not block on fs-manager (AGENTS.md, #139).

- A name containing `/` is not searched. An absolute name is used as is; a
  relative one (`./tool`, `bin/tool`) is the caller's to resolve against its
  working directory.
- A bare name without the `.wap` suffix gains it (today's CLI rule,
  `cli_extract_exec_path`).
- `PATH` segments are tried left to right; an empty segment is skipped and
  the working directory is never searched implicitly.
- A candidate that opens is the result. `WASMOS_ERR_FS_NOT_FOUND` moves the
  search on; any other failure is remembered, and the search still continues.
- When nothing matches, the result is the first failure that was not absence
  (a filesystem error is reported as itself, never as "no such command"),
  else a new packed code `NOT_IN_PATH`; an unset or empty `PATH` is `NO_PATH`
  (`abi/errors.yaml`, domain chosen per `skills/wasmos-add-error`). These are
  the CLI's semantics today (`cli_resolve_path_from_pathvar`), made shared.
- Candidate length is bounded by the VFS path limit, not by a local 96-byte
  buffer (`cli_resolve_exec_path`).

The CLI's fallback to the working directory after `PATH` (`cli_resolve_exec_path`) goes:
a program in the working directory runs as `./name`.

### LIB_PATH and Doc 41

**Today** doc 41's loader searches `/wasmos/system/lib`, `/user/lib`, then,
in a configuration that builds the examples volume, `/examples/lib`, then the
requester's directory (`k_pm_lib_dirs`,
`src/kernel/process_manager_lib_search.c`); libc's `dlopen` searches the same
fixed directories for a bare soname (`k_dl_dirs`, `src/libc/src/dlfcn.c`). No
search-path variable exists; `/examples/lib` is the interim entry of Decision
12, marked `TODO(#1262)` at both lists. **Proposed**, with `LIB_PATH`:

1. `/wasmos/system/lib`, always first and not part of `LIB_PATH`, so an
   installed library still cannot replace a system library of the same
   soname (doc 41's guarantee);
2. each directory of `LIB_PATH`, left to right (default `/user/lib`, and
   `/examples/lib` where the examples volume is built, which leaves the fixed
   list);
3. the directory of the requesting package.

The process manager takes `LIB_PATH` from the environment in the spawn
request, which is the child's. `dl_load` runs in a live process whose
environment the process manager does not hold, so its request descriptor
carries the caller's `LIB_PATH`. Absence moves the search on, an unreadable
package fails the spawn, and nothing found is `dl.NOT_FOUND`, as now. Doc 41's
"Naming and Search" changes in the step that implements this.

---

### Test Harness

- **`/boot` is shared and read-only** (implemented, step 3), so no session
  copies it to isolate writes. `kernel_options` still needs a private ESP,
  since the options are written into `kernel.cmdline`; that copy is the
  bootstrap set, about 10 MiB. On aarch64 every session has options (the
  diagnosis doorbell, `QemuConfig.diag_doorbell`), so every aarch64 session
  makes the copy.
- **`/wasmos` and `/examples` boot as `snapshot=on` overlays** of the shared
  images, as `wfs.img` does: every boot starts from the pristine image
  (implemented, `QemuConfig.system_image` and `QemuConfig.examples_image`).
- **`/examples` is waited for** (implemented, step 4). Nothing in the boot
  waits for it, so a session with the examples disk attached waits for its
  mount after the prompt (`require_prompt` calls `require_examples_mount`,
  which waits for fs-wfs's `fs.backend registered mount=/examples`).
- **snapshot=on hides durability bugs**: a write that never reaches the media
  is invisible under an overlay that is discarded anyway. Tests that assert
  persistence own a private, non-snapshot copy, as `test_wfs_clean_unmount.py`
  and `test_pkg_install.py` do (`wfs_snapshot`, `userfs_snapshot`). Two
  things write to `/wasmos` at run time:
  - `keymap set --save` writes `/wasmos/etc/keyboard`;
  - the keyring writes a `trust` change to `/wasmos/system/keys`;
  Installs go to `/user` and logs to the tmpfs root. The language hellos
  write their long-name check file into the working directory, which their
  tests set to `/examples/hello`. Under the overlay a write to `/wasmos` or
  `/examples` lasts for the one boot and is discarded when QEMU exits. The tests that assert a write survives a restart (`test_keymap.py`,
  `test_trust.py`) boot a private image without the overlay
  (`system_snapshot=False`).
- **`volume_prepare` gives a test its own system volume** (implemented,
  step 2). `QemuConfig.volume_prepare` receives a copy of the staged tree
  (`out/<dir>/wasmos`), rearranges it, and the harness formats a private
  image from it with `mkfs_wfs --populate` under the uuid `kernel.cmdline`
  names, so the same rule mounts it (`prepare_system_image`,
  `scripts/qemu_test_framework.py`). Step 2 needs it: once the system reads
  `/wasmos`, a test that changes keys, rules, fonts, packages, certificates,
  keymaps or sysinit on a copy of the ESP changes nothing the system reads.
  Its users are the tests that did that (`test_trust`, `test_keyring`,
  `test_keyring_ca_roots`, `test_app_verify`, `test_app_registry`,
  `test_app_catalog`, `test_pkg_install`, `test_font_service_large_font`,
  `test_serial_second_uart`, `test_serial_takeover_tx`,
  `test_init_sysinit_giveup`, `test_dylink_probe`, `test_libtls_client_e2e`,
  the HTTPS and DHCP net-stack tests, `test_unicode_keyboard`,
  `test_keymap`). A test that asserts persistence across boots formats its
  image once with `prepare_system_image` and attaches it with
  `system_snapshot=False` (`test_trust`, `test_keymap`). Step 3 retired
  `esp_prepare` and `isolate_esp`; a test reads a staged package on the host
  from the system tree (`system_tree_dir`), or an example, probe or example
  library from the examples tree (`examples_tree_dir`, step 4).
  `QemuConfig.examples_prepare` does for `/examples` what `volume_prepare`
  does for `/wasmos` (`prepare_examples_image`; `test_app_catalog` alters a
  registry fixture with it).
- **Guest writes to `/boot` moved** (step 3). `test_fs_open_smoke` and
  `test_fs_write_smoke` read and rewrite fixtures on `/user`
  (`userfs/smoke.txt`, `userfs/large.txt`, in `user.img`); the language hellos
  write `/examples/hello`. `tests/test_boot_read_only.py` checks that `/boot`
  holds only the bootstrap set and refuses writes with `fs.READ_ONLY`.
- **Paths in tests.** Step 2 rewrote the tests' system paths to absolute
  `/wasmos/...`; step 4 moved the examples' and probes' to `/examples/...`
  (and `requires_package` names them so, `switched_off_packages` reading
  `examples-plan.json`); step 8 turns most of them into bare names.

### Migration Plan

Each step lands alone and keeps both architectures booting. The volumes come
first (Decision 6); until steps 5-8 replace them, the paths the move writes
are absolute constants.

1. **`/wasmos` is built and mounted, unused.** (#1254, implemented) The staged tree, `wasmos.img`,
   `system.volume=` in `kernel.cmdline`, `ATTR{system}`, fs-wfs and x86_64
   `virtio_blk` in the initfs, the initfs rule (and a copy in the ESP's
   rules, which step 2 removed), the harness attachment.
   The ESP is unchanged. *Check:* `ls /wasmos/system/services` on both
   architectures (`tests/test_wasmos_volume.py`); boot time recorded against
   the previous `main` (Open Questions, "Boot time").
2. **The system runs from `/wasmos`.** (#1255, implemented) Init waits for `/wasmos` and spawns
   sysinit from it; device-manager's second rule stage and relative paths;
   the `/wasmos` rule's copy leaves the ESP's rules;
   the `/boot/` constants in the sources (among them
   `SYSINIT_SCRIPT_PATH`, the device rule root, `KEYRING_DIR`,
   `VT_CLI_PATH`, `NET_STACK_IFCFG_PATH`, `VT_KEYMAP_DIR`, the font and
   soundfont paths, the CLI's `PATH` constant, `k_pm_lib_dirs`); the
   29 `/boot/` paths of `sysinit.rc`; tests, skills and docs. The keyboard
   configuration moves here too, ahead of the rest of `etc/` (step 10),
   because `keymap set --save` writes it at run time (#1239):
   `VT_KEYMAP_CONFIG_PATH` becomes `/wasmos/etc/keyboard`, staged from
   `scripts/system/keyboard`. The harness gains `volume_prepare` (see
   "Test Harness"), since tests that rearranged an ESP copy must rearrange
   the system volume instead. *Check:* the full suite on both architectures,
   the ESP still populated, `tests/test_keymap.py` finding the saved file on
   the system volume.
3. **`/boot` is read-only.** (#1256, implemented) The ESP staging drops everything but the
   bootstrap files; FAT write tests move to `/user`; the harness attaches
   `fat:<esp>`; `esp_prepare` and `isolate_esp` are retired; a `ro`
   mount key makes fs-fat refuse writes with `WASMOS_ERR_FS_READ_ONLY` before
   reaching the device. *Check:* a write under `/boot` fails with that code;
   no run uses `fat:rw:`.
4. **`/examples`.** (#1257, implemented) `examples.img`, its rule, the `install()` destinations of
   `examples/*` and the probes, the `/examples` segments of the CLI's `PATH`
   constant, `APP_PATH` and its fallbacks, `/examples/lib` as an interim
   library directory (Decisions 10-12). *Check:* the language-runtime battery
   runs the hellos by bare name; neither the ESP nor `wasmos.img` holds a probe
   (`tests/test_examples_volume.py`, which also boots without the image).
5. **Spawn carries an environment.** (#1258) Spawn-info v2, the descriptor fields,
   the descriptor form of `SPAWN_PATH`/`_SYNC` (#151), libc `environ`/
   `setenv`/`unsetenv` and the inheriting spawn wrappers, native libsys in
   step. `getenv` reads the process environment, then kenv until step 7
   (`TODO(#N)`). *Check:* a parent sets a variable, spawns a child by each
   spawn form, and the child prints it.
6. **Units carry an environment.** (#1259) The submit descriptor gains it; sysinit
   submits its own. *Check:* a unit started from `sysinit.rc` after
   `export X=1` reads `X`, also after a restart.
7. **Default environment from configuration.** (#1260) sysinit reads
   `/wasmos/etc/environment`; the CLI seeds `g_env` from
   its environment; the `PATH` constant goes; `APP_PATH` moves from
   `sysinit.rc` into the file; `getenv` drops the kenv fallback; appreg and
   workbench read `APP_PATH` with `getenv`. *Check:* `echo ${PATH}` in the CLI
   prints the file's value, and a `volume_prepare`d file changes it.
8. **One resolver.** (#1261) `wasmos_path_resolve` in libc and native libsys, the new
   error codes, the CLI moved onto it, sysinit and the supervisor resolving
   bare names. *Check:* host unit tests for order, suffix, absence and the
   first hard error; `service vt vt.wap` resolves.
9. **`LIB_PATH`.** (#1262) The process manager's search takes it from the spawn
   environment, `dl_load` carries it, doc 41 updated. *Check:* a library found
   only through a `LIB_PATH` directory loads; the same soname in `/user/lib`
   does not shadow the system copy.
10. **Configuration under `etc/`.** (#1263) `sysinit.rc`, rules, network
    configuration and keys move to their `etc/` names (the keyboard
    configuration is there from step 2, the environment from step 7).
    *Check:* the keyring, network and device-rule tests on both
    architectures.

---

### Open Questions

- **Per-test images:** overlays by default and private images only for
  durability and `volume_prepare` tests, or private images throughout. A
  prepared session's copy and `mkfs_wfs --sparse --populate` cost 0.4-0.6 s
  (87 MiB image from a 66 MiB tree, aarch64 host, five runs), against a boot
  of about 5 s.
- **Boot time:** one more mount before sysinit, against package reads through
  fs-wfs instead of vvfat. The mount's share, measured at step 1 (#1254)
  against the previous `main`, boot to the CLI prompt, interleaved boots of
  the WARP SMP trees: aarch64 under HVF 2.16 s against 2.09 s (median of
  six), x86_64 under TCG 24.1 s against 23.4 s (median of four), both within
  the run-to-run spread. With step 2 (#1255) reading every package through
  fs-wfs, measured the same way against the previous `main`: aarch64 under
  HVF 4.84 s against 4.73 s (median of six, on a busier host than step 1's),
  x86_64 under KVM on a Linux host 4.47 s against 5.97 s (median of eight).
  The x86_64 boot reads its packages over virtio-blk where the previous
  `main` read the ESP over IDE.
- **Volume identity:** `system.volume=` on the command line, or a GPT
  partition type, which needs a partition table the bare image lacks.
- **`LIB_PATH` before the system directory** for debugging a system library,
  which the guarantee in "LIB_PATH and Doc 41" rules out.
- **Trust anchors:** `etc/keys` sits on the volume whose packages it
  verifies, as `system/keys` shares the ESP with them today; whether keys
  belong in the initfs or on `/boot` instead.
