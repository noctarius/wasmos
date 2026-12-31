#!/usr/bin/env bash
# Boot an ESP tree under Bochs, a second x86 implementation next to QEMU. The
# ninja targets run-bochs, run-bochs-ui and run-bochs-test call this script with
# the tree's ESP, CPU count and memory.
#
# Bochs is not vendored. The script fetches the commit it is given (the ninja
# targets pass Kconfig's WASMOS_BOCHS_COMMIT and WASMOS_BOCHS_REPO) into the
# cache on first use and builds it there; the OVMF and VGA BIOS images it boots
# come from the same checkout. Moving to a newer Bochs is a change of the
# Kconfig default.
#
# Modes:
#   test    boot until the CLI prompt reaches the serial console, then stop;
#           exit 0 on the prompt, non-zero on timeout, emulator panic or guest
#           spawn failures (the default)
#   serial  interactive: COM1 is this terminal, no display. Ctrl-C and Ctrl-Z
#           go to the guest; Ctrl-] ends the session, and so does a guest
#           poweroff (Bochs exits on an ACPI soft-off at PM1a_CNT, 0xB004).
#           COM1 input needs the guest's serial driver, which acpi-bus does not
#           start under Bochs today (see docs/STATUS.md)
#   ui      interactive with an SDL2 display window; COM1 is this terminal as
#           in serial mode. Needs SDL2 on the host when Bochs is built
#
# Requirements beyond git, make and a C++ toolchain (and network access on the
# first run):
#   Linux  — dosfstools (mkfs.vfat) and mtools (mcopy); SDL2 (libsdl2-dev) for ui
#   macOS  — none for test/serial, hdiutil and newfs_msdos ship with the OS;
#            SDL2 (brew install sdl2) for ui
#
# Usage: run_bochs.sh --commit SHA [--repo URL] [--mode test|serial|ui]
#                     [--smp N] [--memory MB] [--esp DIR] [--system IMG]
#                     [--work DIR]
#                     [--timeout SECONDS] [--quiet]
#
#   --commit SHA  the full hash of the Bochs commit to fetch and build (required)
#   --repo URL    the repository holding it, default the upstream Bochs repository
#   --mode M      test, serial or ui, default test
#   --smp N       CPU count, default 1. SMP is a compile-time Bochs option, so
#                 each count has its own build, and 4 CPUs reach the prompt in
#                 roughly 300s against 130s for one
#   --memory MB   guest memory, default 512
#   --esp DIR     ESP tree to boot, default out/default/esp
#   --system IMG  the /wasmos system volume, default wasmos.img beside the ESP
#                 tree; the guest boots a copy of it in the work directory
#   --work DIR    image, bochsrc, serial and log directory, default
#                 out/default/bochs
#   --timeout S   test mode: seconds to wait for the CLI prompt, default 600
#   --quiet       test mode: suppress the live serial stream
#
# Flags win over the equivalent environment variables:
#   WASMOS_BOCHS_COMMIT / WASMOS_BOCHS_REPO
#   WASMOS_ESP_DIR / WASMOS_SYSTEM_IMAGE / WASMOS_BOCHS_WORK / WASMOS_BOCHS_SMP /
#   WASMOS_BOCHS_MEMORY
#   WASMOS_BOCHS_TIMEOUT / WASMOS_BOCHS_QUIET
#   WASMOS_BOCHS_SERIAL_PORT  loopback port of COM1 in serial/ui (default random)
#   WASMOS_BOCHS_CACHE    Bochs checkout + build cache (default .cache/bochs)
#   WASMOS_BOCHS_IMG_MB   ESP partition size in MiB (default 128)
#   WASMOS_BOCHS_CLUSTER_SECTORS  FAT cluster size in 512-byte sectors
#                                 (default 32 = 16 KiB; see the note below)
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
# The commit hash names its content, so the checkout needs no further
# integrity check.
BOCHS_REPO="${WASMOS_BOCHS_REPO:-https://github.com/bochs-emu/Bochs.git}"
BOCHS_COMMIT="${WASMOS_BOCHS_COMMIT:-}"
ESP_DIR="${WASMOS_ESP_DIR:-$REPO_ROOT/out/default/esp}"
SYSTEM_SRC="${WASMOS_SYSTEM_IMAGE:-}"
WORK="${WASMOS_BOCHS_WORK:-$REPO_ROOT/out/default/bochs}"
CACHE="${WASMOS_BOCHS_CACHE:-$REPO_ROOT/.cache/bochs}"
# Captured before the assignment below shadows it, so a bare `SMP=4 run_bochs.sh`
# can be reported rather than silently ignored.
INHERITED_SMP="${SMP:-}"

MODE=test
SMP="${WASMOS_BOCHS_SMP:-1}"
MEMORY="${WASMOS_BOCHS_MEMORY:-512}"
TIMEOUT="${WASMOS_BOCHS_TIMEOUT:-600}"
QUIET="${WASMOS_BOCHS_QUIET:-0}"
SMP_EXPLICIT=0
[ -n "${WASMOS_BOCHS_SMP:-}" ] && SMP_EXPLICIT=1

while [ $# -gt 0 ]; do
    case "$1" in
        --commit)  BOCHS_COMMIT="${2:?--commit needs a commit hash}"; shift 2 ;;
        --repo)    BOCHS_REPO="${2:?--repo needs a URL}"; shift 2 ;;
        --mode)    MODE="${2:?--mode needs test, serial or ui}"; shift 2 ;;
        --smp)     SMP="${2:?--smp needs a CPU count}"; SMP_EXPLICIT=1; shift 2 ;;
        --memory)  MEMORY="${2:?--memory needs MiB}"; shift 2 ;;
        --esp)     ESP_DIR="${2:?--esp needs a directory}"; shift 2 ;;
        --system)  SYSTEM_SRC="${2:?--system needs an image}"; shift 2 ;;
        --work)    WORK="${2:?--work needs a directory}"; shift 2 ;;
        --timeout) TIMEOUT="${2:?--timeout needs seconds}"; shift 2 ;;
        --quiet)   QUIET=1; shift ;;
        -h|--help)
            sed -n '2,58p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'
            exit 0 ;;
        *) printf 'unknown argument: %s (try --help)\n' "$1" >&2; exit 2 ;;
    esac
done

case "$BOCHS_COMMIT" in
    '') printf '[run-bochs] ERROR: no Bochs commit; pass --commit (the ninja targets pass CONFIG_WASMOS_BOCHS_COMMIT)\n' >&2; exit 2 ;;
esac
# A full hash only: an abbreviation cannot be fetched by hash and could match
# more than one commit.
if ! printf '%s' "$BOCHS_COMMIT" | grep -Eq '^[0-9a-f]{40}$'; then
    printf '[run-bochs] ERROR: --commit must be a full 40-digit hash, got %s\n' "$BOCHS_COMMIT" >&2
    exit 2
fi
CHECKOUT="$CACHE/src-$BOCHS_COMMIT"
BOCHS_SRC="$CHECKOUT/bochs"

case "$MODE" in
    test|serial|ui) ;;
    *) printf '[run-bochs] ERROR: --mode must be test, serial or ui, got %s\n' "$MODE" >&2; exit 2 ;;
esac
case "$SMP" in
    ''|*[!0-9]*) printf '[run-bochs] ERROR: --smp must be a number, got %s\n' "$SMP" >&2; exit 2 ;;
esac
case "$MEMORY" in
    ''|*[!0-9]*) printf '[run-bochs] ERROR: --memory must be MiB, got %s\n' "$MEMORY" >&2; exit 2 ;;
esac

# 128 MiB at 16 KiB clusters yields ~8190 clusters, comfortably inside the FAT16
# window [4085, 65525). FAT16 is required: fs_fat detects FAT32 but serves no
# FAT-table access on it (src/drivers/fs/fat/fat_geom.c).
#
# 16 KiB clusters also keep every directory inside a single cluster. fs_fat does
# not find entries past a subdirectory's first cluster, so small enough clusters
# make /boot/examples span several and its later entries become unreadable. QEMU's
# synthesized FAT hides this by keeping those directories single-cluster.
#
# WASMOS_BOCHS_IMG_MB=64 WASMOS_BOCHS_CLUSTER_SECTORS=4 reproduces it: /boot/examples
# then occupies three clusters and chardevc.wap, which lives in the second, fails
# to spawn. Both knobs matter — cluster count must stay inside the FAT16 window
# [4085, 65525), so 2 KiB clusters need the smaller volume.
IMG_MB="${WASMOS_BOCHS_IMG_MB:-128}"
CLUSTER_SECTORS="${WASMOS_BOCHS_CLUSTER_SECTORS:-32}"

# Each commit and CPU count is its own build (SMP is compile-time), shared by
# every build directory.
BUILD_DIR="$CACHE/build-${BOCHS_COMMIT:0:12}-smp$SMP"
BOCHS_BIN="$BUILD_DIR/bochs"
IMG="$WORK/esp.img"
PART="$WORK/esp-part.img"
SYSTEM_IMG="$WORK/wasmos.img"
BOCHSRC="$WORK/wasmos.bochsrc"
SERIAL="$WORK/serial.out"
BOCHS_LOG="$WORK/bochs.log"
VOLNAME=WASMOS

OS="$(uname -s)"
say() { printf '[run-bochs] %s\n' "$*"; }
die() { printf '[run-bochs] ERROR: %s\n' "$*" >&2; exit 1; }

need() { command -v "$1" >/dev/null 2>&1; }

SDL2_HINT="install SDL2 (macOS: brew install sdl2; Linux: libsdl2-dev) and rerun; Bochs is rebuilt with it"

# --------------------------------------------------------------- 1. fetch Bochs
# A shallow fetch of exactly BOCHS_COMMIT. The checkout is complete only once
# the marker is written, so an interrupted fetch is redone rather than built.
fetch_bochs() {
    local marker="$CHECKOUT/.wasmos-fetched"
    if [ -f "$marker" ]; then
        return
    fi
    need git || die "git not found"
    say "fetching Bochs ${BOCHS_COMMIT:0:12} into $CHECKOUT"
    rm -rf "$CHECKOUT"
    mkdir -p "$CHECKOUT"
    {
        git -C "$CHECKOUT" init -q &&
        git -C "$CHECKOUT" fetch -q --depth 1 "$BOCHS_REPO" "$BOCHS_COMMIT" &&
        git -C "$CHECKOUT" -c advice.detachedHead=false checkout -q FETCH_HEAD
    } || die "could not fetch $BOCHS_COMMIT from $BOCHS_REPO"
    [ "$(git -C "$CHECKOUT" rev-parse HEAD)" = "$BOCHS_COMMIT" ] \
        || die "fetched tree is not $BOCHS_COMMIT"
    : > "$marker"
}

# --------------------------------------------------------------- 2. build Bochs
build_bochs() {
    # A cached binary is only reusable for the configuration it was built
    # with (the commit and CPU count name its directory): the flags marker
    # rebuilds after a change to the configure flags below (bump it with them),
    # and the SDL2 marker once SDL2 is installed or removed.
    local sdl=0
    need sdl2-config && sdl=1
    local want="flags=2 sdl2=$sdl"
    local stamp="$BUILD_DIR/.wasmos-build-config"

    if [ -x "$BOCHS_BIN" ]; then
        if [ "$(cat "$stamp" 2>/dev/null)" = "$want" ]; then
            say "bochs already built ($want): $BOCHS_BIN"
            return
        fi
        say "rebuilding: cached build is $(cat "$stamp" 2>/dev/null || echo 'unstamped'), need $want"
    fi
    [ -f "$BOCHS_SRC/configure" ] || die "no Bochs sources at $BOCHS_SRC"

    # Built from a copy: configure writes into its source tree, and one
    # checkout serves every CPU count.
    say "copying Bochs sources to $BUILD_DIR"
    rm -rf "$BUILD_DIR"
    mkdir -p "$CACHE"
    cp -R "$BOCHS_SRC" "$BUILD_DIR"

    local smp_flag="" sdl_flag=""
    [ "$SMP" -gt 1 ] && smp_flag="--enable-smp"
    # One binary serves every mode: display_library in the bochsrc picks nogui
    # or sdl2 at run time.
    [ "$sdl" = 1 ] && sdl_flag="--with-sdl2"

    local jobs
    if need nproc; then jobs="$(nproc)"
    elif need sysctl; then jobs="$(sysctl -n hw.ncpu)"
    else jobs=4
    fi

    say "configuring ($want)"
    (
        cd "$BUILD_DIR"
        # cpu-level=6 + avx cover the CPU model selected below. evex is required
        # to compile, not for the model: upstream declares the AVX10.2
        # VMOVW/VMOVD handlers under BX_SUPPORT_EVEX but defines them under
        # BX_SUPPORT_AVX, so --enable-avx without --enable-evex fails to build.
        ./configure \
            --enable-x86-64 \
            --enable-cpu-level=6 \
            --enable-avx \
            --enable-evex \
            --enable-pci \
            --enable-clgd54xx \
            --enable-long-phy-address \
            --enable-all-optimizations \
            $smp_flag \
            --with-nogui \
            $sdl_flag \
            --disable-docbook
    ) > "$BUILD_DIR/wasmos-configure.log" 2>&1 \
        || die "configure failed, see $BUILD_DIR/wasmos-configure.log"

    say "building with -j$jobs (a few minutes)"
    make -C "$BUILD_DIR" -j"$jobs" > "$BUILD_DIR/wasmos-make.log" 2>&1 \
        || die "build failed, see $BUILD_DIR/wasmos-make.log"
    [ -x "$BOCHS_BIN" ] || die "build produced no bochs binary"
    printf '%s\n' "$want" > "$stamp"
    say "built $BOCHS_BIN ($want)"
}

# ------------------------------------------------------------ 3. build ESP image
# The disk is MBR-partitioned with the FAT16 volume as its only, active
# partition. /boot is the volume on the partition the firmware booted from
# (device-manager matches the LBA range of OVMF's HARDDRIVE device-path node,
# docs/architecture/37-volume-manager.md), and a whole-disk FAT has no such
# node, so init would find no /boot.
#
# Geometry: Bochs derives a flat image's CHS geometry from its size at 16 heads
# and 63 sectors per track, so the disk is rounded up to whole 1008-sector
# cylinders. The partition starts at LBA 2048 and fills the rest.
PART_START=2048
CYL_SECTORS=1008

disk_sectors() {
    local want=$((PART_START + IMG_MB * 2048))
    echo $(((want + CYL_SECTORS - 1) / CYL_SECTORS * CYL_SECTORS))
}

# A sparse file of $2 512-byte sectors.
zero_file() {
    rm -f "$1"
    dd if=/dev/zero of="$1" bs=512 count=0 seek="$2" 2>/dev/null || die "cannot create $1"
}

# Four bytes of $1, little-endian, as printf octal escapes.
le32() {
    local v=$1 i out=""
    for i in 0 1 2 3; do
        out="$out\\$(printf '%03o' $(((v >> (8 * i)) & 0xff)))"
    done
    printf '%s' "$out"
}

# mcopy works identically on both platforms and needs no privileges; it is the
# preferred population path wherever mtools is installed.
populate_with_mtools() {
    say "populating with mcopy"
    local entry
    for entry in "$ESP_DIR"/*; do
        [ -e "$entry" ] || continue
        mcopy -s -o -i "$PART" "$entry" ::/ || die "mcopy failed for $entry"
    done
}

make_partition_linux() {
    need mkfs.vfat || die "mkfs.vfat not found (install dosfstools)"
    need mcopy || die "mcopy not found (install mtools)"
    say "formatting FAT16, ${CLUSTER_SECTORS} sectors/cluster"
    mkfs.vfat -F 16 -s "$CLUSTER_SECTORS" -n "$VOLNAME" "$PART" >/dev/null \
        || die "mkfs.vfat failed"
    populate_with_mtools
}

make_partition_macos() {
    local dev
    dev="$(hdiutil attach -nomount -imagekey diskimage-class=CRawDiskImage "$PART" \
           | awk 'NR==1{print $1}')"
    [ -n "$dev" ] || die "hdiutil could not attach $PART"
    say "formatting FAT16 on $dev, ${CLUSTER_SECTORS} sectors/cluster"
    newfs_msdos -F 16 -c "$CLUSTER_SECTORS" -v "$VOLNAME" "$dev" >/dev/null 2>&1 \
        || { hdiutil detach "$dev" -quiet || true; die "newfs_msdos failed"; }
    hdiutil detach "$dev" -quiet

    if need mcopy; then
        populate_with_mtools
        return
    fi

    local mnt
    mnt="$(hdiutil attach -nobrowse -imagekey diskimage-class=CRawDiskImage "$PART" \
           | grep -o '/Volumes/.*' | head -1)"
    [ -n "$mnt" ] && [ -d "$mnt" ] || die "image mounted at no discoverable path"
    say "populating via $mnt"
    # AppleDouble sidecars are written even with --norsrc --noextattr and consume
    # long-name directory entries, so they are removed before unmounting.
    ditto --norsrc --noextattr --noqtn "$ESP_DIR" "$mnt" \
        || { hdiutil detach "$mnt" -quiet || true; die "ditto failed"; }
    find "$mnt" -name '._*' -delete 2>/dev/null || true
    find "$mnt" -name '.DS_Store' -delete 2>/dev/null || true
    sync
    hdiutil detach "$mnt" -quiet
}

make_image() {
    [ -d "$ESP_DIR" ] || die "ESP tree not found at $ESP_DIR (ninja -C <builddir> esp)"
    [ -f "$ESP_DIR/EFI/BOOT/BOOTX64.EFI" ] || die "$ESP_DIR has no EFI/BOOT/BOOTX64.EFI"
    local total part_sectors
    total="$(disk_sectors)"
    part_sectors=$((total - PART_START))

    zero_file "$PART" "$part_sectors"
    case "$OS" in
        Linux)  make_partition_linux ;;
        Darwin) make_partition_macos ;;
        *)      die "unsupported platform: $OS" ;;
    esac

    rm -f "$IMG" "$IMG.lock"
    zero_file "$IMG" "$PART_START"
    # Partition entry 0 at 0x1BE: active, CHS fields saturated (LBA addressing
    # only), type 0x0E (FAT16, LBA), then the start LBA and the sector count.
    # 0x55AA at 0x1FE marks the sector as an MBR.
    # shellcheck disable=SC2059
    printf "\\200\\376\\377\\377\\016\\376\\377\\377$(le32 "$PART_START")$(le32 "$part_sectors")" \
        | dd of="$IMG" bs=1 seek=446 conv=notrunc 2>/dev/null || die "cannot write the MBR"
    printf '\125\252' | dd of="$IMG" bs=1 seek=510 conv=notrunc 2>/dev/null \
        || die "cannot write the MBR signature"
    cat "$PART" >> "$IMG" || die "cannot append the partition"
    rm -f "$PART"
    say "esp.img ready (MBR, ${IMG_MB} MiB FAT16 partition at LBA $PART_START)"
}

# The system volume (docs/architecture/42-system-volumes-and-search-paths.md):
# kernel init spawns sysinit from /wasmos and panics with init_no_system_mount
# when it never mounts. Bochs emulates no virtio-blk, so the image is the
# primary channel's slave disk; the initfs rule mounts it by the uuid
# kernel.cmdline names, whichever disk carries it. The guest writes to a copy,
# rounded up to whole cylinders as the ESP image is.
make_system_image() {
    [ -n "$SYSTEM_SRC" ] || SYSTEM_SRC="$(dirname "$ESP_DIR")/wasmos.img"
    [ -f "$SYSTEM_SRC" ] || die "system volume not found at $SYSTEM_SRC (ninja -C <builddir> wasmos.img)"
    local bytes sectors
    bytes="$(wc -c < "$SYSTEM_SRC" | tr -d ' ')"
    sectors=$(((bytes + 511) / 512))
    sectors=$(((sectors + CYL_SECTORS - 1) / CYL_SECTORS * CYL_SECTORS))
    rm -f "$SYSTEM_IMG" "$SYSTEM_IMG.lock"
    cp "$SYSTEM_SRC" "$SYSTEM_IMG" || die "cannot copy $SYSTEM_SRC"
    dd if=/dev/zero of="$SYSTEM_IMG" bs=512 count=0 seek="$sectors" 2>/dev/null \
        || die "cannot pad $SYSTEM_IMG"
    say "wasmos.img ready ($((sectors / 2048)) MiB, from $SYSTEM_SRC)"
}

# ----------------------------------------------------------------- 4. bochsrc
write_bochsrc() {
    local ovmf="$BOCHS_SRC/bios/OVMF/RELEASEX64_OVMF.fd"
    local vgabios="$BOCHS_SRC/bios/VGABIOS-lgpl/VGABIOS-lgpl-latest.bin"
    [ -f "$ovmf" ] || die "OVMF image not found at $ovmf"

    # Bochs round-robins every CPU on one host thread, switching every `quantum`
    # instructions, so more CPUs divide one interpreter's throughput rather than
    # adding any.
    #
    # Time to the CLI prompt at 4 CPUs on this ESP, by quantum: 1 = 432s,
    # 8 = 250s, 16 (the Bochs default) = 308s, 32 = 470s. The cost is U-shaped —
    # a fine interleave pays switch overhead, a coarse one makes every cross-CPU
    # spin wait longer — so 8 is used rather than the default. Override with
    # WASMOS_BOCHS_QUANTUM. The parameter exists only in an --enable-smp build.
    local quantum=""
    [ "$SMP" -gt 1 ] && quantum=", quantum=${WASMOS_BOCHS_QUANTUM:-8}"

    # test mode keeps COM1 in a file so the boot stays greppable for the success
    # check. The interactive modes serve COM1 on a loopback socket that
    # run_interactive connects this terminal to: Bochs' own term mode sets the
    # terminal raw with no signal characters at all, which leaves no key that
    # ends the session.
    local com1="com1: enabled=1, mode=file, dev=\"$SERIAL\""
    local display="nogui"
    if [ "$MODE" != test ]; then
        com1="com1: enabled=1, mode=socket-server, dev=\"127.0.0.1:$SERIAL_PORT\""
    fi
    [ "$MODE" = ui ] && display="sdl2"

    cat > "$BOCHSRC" <<EOF
# Generated by scripts/run_bochs.sh — edits are overwritten on the next run.

# corei7_haswell_4770 advertises POPCNT/LZCNT/BMI1/BMI2, which the WARP JIT emits
# without a CPUID guard, and stops short of AVX512.
cpu: model=corei7_haswell_4770, count=$SMP, ips=100000000, reset_on_triple_fault=0$quantum
memory: guest=$MEMORY, host=$MEMORY

# The 4 MiB OVMF image sits at the top of the 32-bit address space.
romimage: file=$ovmf, address=0xffc00000
vgaromimage: file=$vgabios

# fw_cfg hands OVMF the E820 map and the ACPI tables (RSDP/XSDT/FADT/MADT/HPET).
# The kernel takes the RSDP from the UEFI config table and parses the MADT itself.
fw_cfg: enabled=1

# pcivga is PCI 1234:1111 — the device the fbpci rule matches under QEMU, and the
# same BGA index/data ports at 0x1CE/0x1CF back its mode switching.
pci: enabled=1, chipset=i440fx, slot1=pcivga

ata0: enabled=1, ioaddr1=0x1f0, ioaddr2=0x3f0, irq=14
ata0-master: type=disk, path="$IMG", mode=flat
ata0-slave: type=disk, path="$SYSTEM_IMG", mode=flat
boot: disk

$com1

display_library: $display
clock: sync=none
log: $BOCHS_LOG
panic: action=report
error: action=report
EOF
    say "wrote $BOCHSRC"
}

# --------------------------------------------------------------------- 5. boot
# panic: action=report keeps Bochs running past device-init failures, so the
# log is the only place an image-lock or geometry error is visible.
# Bochs reports the SIGINT that ends an interactive session as a panic
# ("SIGNAL 2 caught"); that one is the requested stop and is not reported.
report_panics() {
    local panics
    panics="$(grep '>>PANIC<<' "$BOCHS_LOG" 2>/dev/null | grep -v 'SIGNAL 2 caught' || true)"
    if [ -n "$panics" ]; then
        say "bochs reported panics:"
        printf '%s\n' "$panics" | sed 's/^/    /' | head -5
        return 1
    fi
    return 0
}

# Bochs blocks in device init until a client connects to its COM1 socket, and
# announces the wait on stderr. nc is that client, in the foreground on this
# terminal. The terminal is set to pass every byte through except the interrupt
# character, which is moved to Ctrl-]; that SIGINT reaches nc, Bochs and this
# script alike (one process group), and the trap restores the terminal.
run_interactive() {
    need nc || die "nc not found (netcat is the terminal's link to COM1)"
    rm -f "$IMG.lock" "$BOCHS_LOG"
    local out="$WORK/bochs-stdout.log"
    "$BOCHS_BIN" -q -f "$BOCHSRC" > "$out" 2>&1 &
    local pid=$! saved
    saved="$(stty -g)"
    # shellcheck disable=SC2064
    trap "stty '$saved' 2>/dev/null; kill $pid 2>/dev/null || true" EXIT INT TERM

    local waited=0
    until grep -q 'waiting for client to connect' "$out" 2>/dev/null; do
        if ! kill -0 "$pid" 2>/dev/null || grep -q '>>PANIC<<' "$BOCHS_LOG" 2>/dev/null; then
            report_panics || true
            die "bochs did not open COM1 on 127.0.0.1:$SERIAL_PORT, see $BOCHS_LOG"
        fi
        [ "$waited" -lt 600 ] || die "bochs did not open COM1 within 60s"
        sleep 0.1
        waited=$((waited + 1))
    done

    say "booting; COM1 is this terminal. Ctrl-] ends the session"
    stty -icanon -echo -icrnl -inlcr -ixon -ixoff -opost min 1 time 0 \
        intr '^]' quit undef susp undef
    nc 127.0.0.1 "$SERIAL_PORT" || true
    stty "$saved"
    kill "$pid" 2>/dev/null || true
    wait "$pid" 2>/dev/null || true
    trap - EXIT INT TERM
    printf '\n'
    report_panics || true
    say "session ended"
}

run_test() {
    # A killed Bochs leaves this behind; the next run then panics "image locked"
    # during device init and boots on with no disk attached.
    rm -f "$IMG.lock" "$SERIAL" "$BOCHS_LOG"

    say "booting (timeout ${TIMEOUT}s) — serial: $SERIAL"
    # A follower streams the serial file to stdout, which Bochs' remaining
    # serial modes cannot do portably (pipe-* is Windows-only, term needs a pty,
    # socket-* needs a second reader).
    : > "$SERIAL"
    "$BOCHS_BIN" -q -f "$BOCHSRC" > "$WORK/bochs-stdout.log" 2>&1 &
    local pid=$!
    local tail_pid=""
    if [ "$QUIET" != "1" ]; then
        tail -n +1 -f "$SERIAL" &
        tail_pid=$!
    fi
    # shellcheck disable=SC2064
    trap "kill $pid $tail_pid 2>/dev/null || true" EXIT INT TERM

    local waited=0 rc=1
    while [ "$waited" -lt "$TIMEOUT" ]; do
        if [ -f "$SERIAL" ] && grep -aq 'WAMOS CLI' "$SERIAL"; then
            say "reached the CLI prompt after ${waited}s"
            rc=0
            break
        fi
        if grep -aq 'END KERNEL PANIC' "$SERIAL"; then
            say "the kernel panicked"
            break
        fi
        if ! kill -0 "$pid" 2>/dev/null; then
            say "bochs exited before the prompt appeared"
            break
        fi
        sleep 2
        waited=$((waited + 2))
    done

    kill "$pid" 2>/dev/null || true
    wait "$pid" 2>/dev/null || true
    if [ -n "$tail_pid" ]; then
        sleep 1  # let the follower drain what the guest wrote last
        kill "$tail_pid" 2>/dev/null || true
        wait "$tail_pid" 2>/dev/null || true
    fi
    trap - EXIT INT TERM

    report_panics || rc=1

    if grep -aq 'spawn failed\|fs read failed' "$SERIAL" 2>/dev/null; then
        say "guest reported spawn/read failures:"
        grep -a 'spawn failed\|fs read failed' "$SERIAL" | sed 's/^/    /' | head -5
        rc=1
    fi

    if [ "$rc" -ne 0 ] && [ "$QUIET" = "1" ]; then
        say "FAILED — serial tail:"
        tail -15 "$SERIAL" 2>/dev/null | sed 's/^/    /'
    fi
    return "$rc"
}

# The loopback port COM1 is served on in the interactive modes: unprivileged,
# and varied per run so two sessions do not collide.
SERIAL_PORT="${WASMOS_BOCHS_SERIAL_PORT:-$((20000 + RANDOM % 20000))}"
if [ "$MODE" != test ] && [ ! -t 0 ]; then
    die "--mode $MODE needs a terminal on stdin"
fi

mkdir -p "$WORK"

if [ "$SMP_EXPLICIT" -eq 0 ] && [ -n "$INHERITED_SMP" ]; then
    say "note: SMP=$INHERITED_SMP in the environment is not read; use --smp $INHERITED_SMP"
fi
say "config: mode=$MODE, bochs=${BOCHS_COMMIT:0:12}, smp=$SMP, memory=${MEMORY}MiB, image=${IMG_MB}MiB, cluster=$((CLUSTER_SECTORS * 512))B, esp=$ESP_DIR"

fetch_bochs
build_bochs
if [ "$MODE" = ui ] && ! grep -q 'sdl2=1' "$BUILD_DIR/.wasmos-build-config"; then
    die "run-bochs-ui needs Bochs built with SDL2: $SDL2_HINT"
fi
make_image
make_system_image
write_bochsrc
if [ "$MODE" = test ]; then
    run_test
else
    run_interactive
fi
