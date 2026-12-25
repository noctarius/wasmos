#!/bin/sh
# run_config.sh - configure, build, and run a named wasmos build config.
#
# Usage: scripts/run_config.sh <config>[+<fragment>...] [target]
#   <config>  one of the defconfigs in configs/ (without the _defconfig suffix),
#             e.g. x86_64_warp_smp or aarch64_warp_smp, optionally followed by
#             +<name> for each Kconfig fragment configs/fragments/<name>.config
#             merged on top of it, in order
#   [target]  ninja target to build (default: run-qemu-test). Useful targets:
#             run-qemu-test, run-qemu-sched-stress-test (needs
#             the sched-stress fragment), kernel, run-qemu, run-qemu-debug.
#
# Each config gets its own build directory (out/<config>, fragments included in
# the name), seeded once from its defconfig and fragments, so switching configs
# never reconfigures another config's tree.
#
# Examples:
#   scripts/run_config.sh x86_64_warp_smp               # boot + halt test, WARP+SMP
#   scripts/run_config.sh x86_64_wasm3_smp run-qemu     # boot wasm3+SMP to the CLI
#   scripts/run_config.sh x86_64_wasm3_single kernel    # just build the kernel
#   scripts/run_config.sh x86_64_warp_smp+sched-stress run-qemu-sched-stress-test
set -eu

cfg="${1:?usage: run_config.sh <arch>_<runtime>_<single|smp>[+<fragment>...] [target]}"
target="${2:-run-qemu-test}"

base="${cfg%%+*}"
defconfig="configs/${base}_defconfig"
if [ ! -f "$defconfig" ]; then
    echo "run_config.sh: unknown config '$base' (no $defconfig)" >&2
    echo "available:" >&2
    ls configs/*_defconfig 2>/dev/null | sed 's,configs/,  ,; s,_defconfig,,' >&2
    exit 2
fi

# The positional parameters become the --fragment options.
rest="${cfg#"$base"}"
set --
while [ -n "$rest" ]; do
    rest="${rest#+}"
    name="${rest%%+*}"
    rest="${rest#"$name"}"
    set -- "$@" --fragment "$name"
done

build="out/${cfg}"
if [ ! -f "$build/build.ninja" ]; then
    ./configure "$build" "$defconfig" "$@"
fi
exec ninja -C "$build" "$target"
