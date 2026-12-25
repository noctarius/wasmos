# Build configurations

Kconfig defconfigs for the supported (architecture × WASM runtime × CPU
topology) build combinations, named `<arch>_<runtime>_<single|smp>_defconfig`.
WARP builds always execute through the ring-3 path; that mode is not separately
configurable.

| defconfig                        | arch    | runtime | CPUs   |
|----------------------------------|---------|---------|--------|
| `x86_64_wasm3_single_defconfig`  | x86_64  | wasm3   | single |
| `x86_64_wasm3_smp_defconfig`     | x86_64  | wasm3   | SMP    |
| `x86_64_warp_single_defconfig`   | x86_64  | WARP    | single |
| `x86_64_warp_smp_defconfig`      | x86_64  | WARP    | SMP    |
| `aarch64_wasm3_single_defconfig` | aarch64 | wasm3   | single |

`wasmos_defconfig` is the shared base (language toolchains, IRQ mode, etc.).

`fragments/` holds Kconfig fragments, partial `.config` files that combine
with any defconfig to switch a few symbols for a test or a debugging session
(`docs/BUILD_SYSTEM.md` Section 2):

```sh
./configure out/stress configs/x86_64_warp_smp_defconfig \
    --fragment sched-stress --fragment no-games
scripts/run_config.sh x86_64_warp_smp+sched-stress run-qemu-sched-stress-test
```

## Build and run

Each config builds into its own `out/<config>` directory, whose `.config` is
seeded once from the defconfig. Use the helper:

```sh
scripts/run_config.sh x86_64_warp_smp               # boot + halt test, WARP+SMP
scripts/run_config.sh x86_64_wasm3_smp run-qemu     # boot wasm3+SMP to the CLI
scripts/run_config.sh x86_64_wasm3_single kernel    # just build the kernel
```

or drive `configure` and `ninja` directly:

```sh
./configure out/x86_64_warp_smp configs/x86_64_warp_smp_defconfig
ninja -C out/x86_64_warp_smp run-qemu-test
```

A defconfig is read only when a build directory is first configured (or with
`./configure out/<dir> configs/<name>_defconfig --reseed`); afterwards the
directory's own `.config` is the configuration. Edit it with
`ninja -C out/<dir> menuconfig` or `./configure out/<dir> --set SYMBOL=VALUE`;
`build.ninja` regenerates itself on the next build.

`run-qemu-test` is the boot-to-CLI gate. The runtime-independent SMP scheduler
stress test is a separate target on an SMP build with the Kconfig symbol
`WASMOS_SCHED_SMP_STRESS` enabled (`run-qemu-sched-stress-test`):

```sh
./configure out/x86_64_warp_smp configs/x86_64_warp_smp_defconfig
./configure out/x86_64_warp_smp --fragment sched-stress
ninja -C out/x86_64_warp_smp run-qemu-sched-stress-test
```

Flipping the symbol on an existing tree rebuilds only the kernel. Run
the target without it and the gate refuses (exit 2) instead of booting, because
a kernel that cannot emit the marker is indistinguishable from a stalled ring.
