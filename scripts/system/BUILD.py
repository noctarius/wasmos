"""System image: initfs, the ESP tree, the disk fixtures, and the QEMU run and
test targets that boot them.

This manifest runs last: it consumes what every component published through
b.exports (kernel, loader, the packer, esp.files)."""

import json
import os
import platform
import re
import tomllib
from pathlib import Path

import font_sources
import qemu_gl
from toolchains import arch
from wasmos_rules import EXAMPLES_MOUNT, doom_extra_wads, doom_wad_pack

WFS_UUID = "5746532d74654573742d766f6c756d65"
WFS_VIRTIO_UUID = "5746532d76697274696f2d766f6c3031"
# "WFS-games-volume": the games image, mounted at /games by the device-manager
# rule that names this UUID (scripts/system/devmgr/rules/default.<arch>.rules).
GAMES_UUID = "5746532d67616d65732d766f6c756d65"
# The games disk's PCI slot in the run targets and in tests/test_doom.py: clear
# of the test disks pinned to slots 5 and 6.
GAMES_VIRTIO_ADDR = "0x8.0"
# "WASMOS-system-v1": the system volume wasmos.img, mounted at /wasmos
# (docs/architecture/42-system-volumes-and-search-paths.md). The rule names no
# uuid: kernel_cmdline writes this one as `system.volume=`, and device-manager
# marks the volume carrying it (ATTR{system}).
WASMOS_UUID = "5741534d4f532d73797374656d2d7631"
# The system disk's PCI slot, on both architectures: the harness pins it to the
# same slot (SYSTEM_VIRTIO_BLK_ADDR, scripts/qemu_test_framework.py).
WASMOS_VIRTIO_ADDR = "0x19.0"
# "WASMOS-examples1": the examples volume examples.img, mounted at /examples by
# the system rule that names this uuid (CONFIG_RULES, WASMOS_EXAMPLES_VOLUME).
# The harness formats a test's private copy under the same uuid
# (EXAMPLES_VOLUME_UUID, scripts/qemu_test_framework.py).
EXAMPLES_UUID = "5741534d4f532d6578616d706c657331"
# The examples disk's PCI slot, on both architectures, beside the system disk's;
# the harness pins it to the same slot (EXAMPLES_VIRTIO_BLK_ADDR).
EXAMPLES_VIRTIO_ADDR = "0x18.0"
# wasmos.img and examples.img are sized from their staged trees: the tree's
# size plus a tenth, plus WASMOS_IMAGE_HEADROOM_MIB for WFS metadata and the
# journal, and never below WASMOS_IMAGE_MIN_MIB.
WASMOS_IMAGE_MIN_MIB = 32
WASMOS_IMAGE_HEADROOM_MIB = 16
# The top-level directories of the examples volume (doc 42, "Volume Layout"),
# which exist even when empty.
EXAMPLES_DIRS = ("hello", "apps", "probes", "lib")
# What the ESP holds besides the boot loader under EFI/: the kernel, its
# command line, the initfs and the firmware shell's script (doc 42, "The
# Bootstrap Set"). Every other staged file is on the system volume only.
BOOTSTRAP_FILES = (
    "kernel.elf",
    "kernel.cmdline",
    "initfs.img",
    "startup.nsh",
)
# The games image's size: room for WADs added later and for Doom's config and
# savegames, which it writes beside the WADs. It grows past this only when the
# configured WADs need more (plus GAMES_IMAGE_HEADROOM for WFS metadata).
GAMES_IMAGE_MIN = 512 * 1024 * 1024
GAMES_IMAGE_HEADROOM = 16 * 1024 * 1024
# Tool paths a ring-3 shadow tree inherits from its parent (configure options).
SHADOW_TOOLS = [
    "clang",
    "clangxx",
    "ld.lld",
    "lld-link",
    "llvm-objcopy",
    "llvm-nm",
    "llvm-ar",
    "wasm-ld",
    "zig",
    "asc",
    "rustc",
    "cargo",
    "tinygo",
    "wasm-opt",
    "qemu",
    "ovmf-code",
    "ovmf-vars",
    "qemu-aarch64",
    "aavmf-code",
    "aavmf-vars",
]


def shadow_tool_options(tools):
    """The configure options that give a ring-3 shadow tree its parent's
    tools: each recorded path of SHADOW_TOOLS, and the parent's compiler
    launcher -- its ccache, or --no-ccache when it compiles without one, so a
    shadow tree never picks one up from PATH on its own."""
    options = [f"--{key}={tools[key]}" for key in SHADOW_TOOLS if tools.get(key)]
    ccache = tools.get("ccache")
    return options + ([f"--ccache={ccache}"] if ccache else ["--no-ccache"])


# Kconfig switches a ring-3 shadow tree takes from its parent. The shadow tree
# is reseeded from configs/wasmos_defconfig, which turns each of them on: an
# offline tree (CA fetch off) keeps its shadow trees offline, and a tree built
# without Rust or Go (RUST_ENABLE=n for a machine without RUST_LIBRARY_TOOLCHAIN,
# whose Cargo-built libraries otherwise fail the build) builds its shadow trees
# without them. AS_ENABLE and ZIG_ENABLE are forced on (WASMOS_CORE_LANGUAGES).
SHADOW_SWITCHES = [
    "WASMOS_TRACE",
    "WASMOS_TLS_CA_BUNDLE_FETCH",
    "RUST_ENABLE",
    "GO_ENABLE",
]


def shadow_config_sets(machine, cfg):
    """The configure --set assignments (SYMBOL=VALUE) of a ring-3 shadow
    tree, applied over configs/wasmos_defconfig and the ring3-smoke fragment:
    the parent's architecture and its value of each SHADOW_SWITCHES symbol,
    and no SoundFont, since the gates play no music."""
    return [
        f"WASMOS_ARCH_{machine.name.upper()}=y",
        *(f"{name}={'y' if cfg.get(name, False) else 'n'}" for name in SHADOW_SWITCHES),
        "WASMOS_MIDI_SOUNDFONT_NONE=y",
    ]


# What run-qemu-bringup-test waits for on an architecture whose kernel cannot
# reach the CLI yet: the preemption self-test passed, which takes the MMU and
# demand paging, context switches, the scheduler, the timer interrupt and
# preemption of a running thread.
BRINGUP_MARKER = "[test] preempt ok"


def interactive_display(machine, cfg):
    """The architecture's display device, sized to the preferred resolution:
    a virtio GPU offers no mode larger than its xres/yres (QEMU's default
    1280x800), so the boot loader could not choose a larger one."""
    size = f",xres={cfg.WASMOS_DISPLAY_WIDTH},yres={cfg.WASMOS_DISPLAY_HEIGHT}"
    return [
        a + size if a.startswith("virtio-gpu-pci") else a for a in machine.qemu_display
    ]


def interactive_netdev(cfg):
    """The -netdev and NIC arguments of the interactive run targets, from the
    "Network backend" choice in Kconfig. The test targets keep user-mode NAT
    (scripts/qemu_test_framework.py), whose fixed addresses the networking
    tests name. Returns [] for no network device."""
    if cfg.WASMOS_QEMU_NET_NONE:
        return []
    if cfg.WASMOS_QEMU_NET_VMNET_SHARED:
        backend = "vmnet-shared,id=net0"
    elif cfg.WASMOS_QEMU_NET_VMNET_BRIDGED:
        backend = f"vmnet-bridged,id=net0,ifname={cfg.WASMOS_QEMU_NET_IFNAME}"
    elif cfg.WASMOS_QEMU_NET_BRIDGE:
        backend = f"bridge,id=net0,br={cfg.WASMOS_QEMU_NET_IFNAME}"
    else:
        backend = "user,id=net0"
    rom = "" if arch(cfg).qemu_nic_option_rom else ",romfile="
    return ["-netdev", backend, "-device", "virtio-net-pci,netdev=net0" + rom]


def interactive_sound(cfg, out):
    """The sound card and host audio backend of the interactive run targets,
    from the "Sound card" and "Sound output on the host" choices in Kconfig.
    Returns [] for no sound card."""
    if cfg.WASMOS_QEMU_SOUND_VIRTIO:
        card = "virtio-sound-pci"
    elif cfg.WASMOS_QEMU_SOUND_AC97:
        card = "AC97"
    else:
        return []
    if cfg.WASMOS_QEMU_AUDIO_COREAUDIO:
        backend = "coreaudio,id=snd0"
    elif cfg.WASMOS_QEMU_AUDIO_PIPEWIRE:
        backend = "pipewire,id=snd0"
    elif cfg.WASMOS_QEMU_AUDIO_ALSA:
        backend = "alsa,id=snd0"
    elif cfg.WASMOS_QEMU_AUDIO_WAV:
        # 48 kHz is the card's own rate, so the file holds what was played.
        backend = f"wav,id=snd0,path={out / 'run/audio.wav'},out.frequency=48000"
    elif cfg.WASMOS_QEMU_AUDIO_NONE:
        backend = "none,id=snd0"
    else:
        backend = "pa,id=snd0"
    return ["-audiodev", backend, "-device", f"{card},audiodev=snd0"]


def system_disk(out):
    """The system volume /wasmos over virtio-blk at its pinned slot, on both
    architectures (doc 42, Decision 7). The run targets attach their copy
    (run/wasmos.img) whatever "Extra disks" says: the system boots from it."""
    return [
        "-drive",
        f"if=none,format=raw,file={out / 'run/wasmos.img'},id=wasmos0",
        "-device",
        f"virtio-blk-pci,drive=wasmos0,id=wasmos,addr={WASMOS_VIRTIO_ADDR}",
    ]


def esp_drive(esp):
    """The run targets' -drive value for the ESP tree `esp`: QEMU's vvfat
    without `rw:`, so it never commits a guest write (#676), under a
    snapshot=on overlay, since an IDE disk refuses a read-only node
    ("Block node is read-only"). The harness attaches it the same way
    (scripts/qemu_test_framework.py build_qemu_cmd)."""
    return f"format=raw,snapshot=on,file=fat:{esp}"


def examples_disk(out, images):
    """The examples volume /examples over virtio-blk at its pinned slot, when
    the configuration builds it. The run targets attach their copy
    (run/examples.img) whatever "Extra disks" says, as they attach the system
    volume: the CLI's PATH names it. A boot without it still reaches the
    prompt (doc 42, "Images and Attachment")."""
    if "examples.img" not in images:
        return []
    return [
        "-drive",
        f"if=none,format=raw,file={out / 'run/examples.img'},id=examples0",
        "-device",
        f"virtio-blk-pci,drive=examples0,id=examples,addr={EXAMPLES_VIRTIO_ADDR}",
    ]


def interactive_disks(machine, out, images):
    """The disks beside the boot ESP, user.img and wasmos.img ("Extra disks" in
    Kconfig): the WFS volumes and, when built, the games disk."""
    disks = []
    # The ata driver's WFS unit; a machine without IDE has no such unit.
    if machine.qemu_ide:
        disks += [
            "-drive",
            f"if=ide,index=2,media=disk,format=raw,file={out / 'run/wfs.img'}",
        ]
    disks += [
        "-drive",
        f"if=none,format=raw,file={out / 'run/wfs_virtio.img'},id=vwfs0",
        "-device",
        "virtio-blk-pci,drive=vwfs0,id=vwfs,addr=0x6.0",
    ]
    if "games.img" in images:
        disks += [
            "-drive",
            f"if=none,format=raw,file={out / 'run/games.img'},id=games0",
            "-device",
            f"virtio-blk-pci,drive=games0,id=games,addr={GAMES_VIRTIO_ADDR}",
        ]
    return disks


def interactive_cpu_accel(machine, host_os):
    """CPU model and accelerators for the interactive run targets. An aarch64
    guest on an aarch64 host runs under the host's hypervisor: HVF on macOS
    (edk2 does not start with -cpu max there, so the host model), KVM on Linux
    with TCG as QEMU's fallback when /dev/kvm is absent. Everything else is
    TCG, which is what x86_64 is validated under. The test harness makes the
    same choice per session (scripts/qemu_test_framework.py default_accel)."""
    host = {"arm64": "aarch64", "amd64": "x86_64"}.get(
        platform.machine().lower(), platform.machine().lower()
    )
    if machine.name == "aarch64" and host == "aarch64":
        if host_os == "Darwin":
            return ["-accel", "hvf", "-cpu", "host"]
        return ["-accel", "kvm", "-accel", "tcg", "-cpu", "max"]
    return ["-cpu", "max"]


# The initfs probes init spawns by module name (kernel_init_runtime.c), left out
# when WASMOS_BOOT_SELFTESTS is off; init skips a module the initfs lacks.
SELFTEST_INITFS = [
    "apps/native_call_min.wap",
    "apps/native_call_smoke.wap",
    "apps/init_smoke.wap",
]


def initfs_omitted(b):
    """initfs entry paths the configuration switches off."""
    return [] if b.cfg.WASMOS_BOOT_SELFTESTS else SELFTEST_INITFS


def initfs(b):
    """initfs.img + initfs_config.bin from the architecture's manifest
    (scripts/initfs.<arch>.toml) and bootstrap rules
    (scripts/initfs/devmgr/rules/default.<arch>.rules). Each architecture keeps
    its own complete set: the boot disk's driver and the platform drivers
    differ. Payloads are resolved by file name from the build directory, so
    each one named in the manifest is an input."""
    root = b.root
    name = arch(b.cfg).name
    toml = root / f"scripts/initfs.{name}.toml"
    b.regen_on(toml)
    payloads = re.findall(r'^\s*source\s*=\s*"([^"]+)"', toml.read_text(), re.M)
    rules = "devmgr_rules_init_default.rules"
    default_rules = root / f"scripts/initfs/devmgr/rules/default.{name}.rules"
    b.command(
        [rules],
        ["cp", default_rules, rules],
        inputs=[default_rules],
        description=f"COPY {rules}",
    )
    make = root / "scripts/make_initfs.py"
    b.command(
        ["initfs.img"],
        [
            b.tools["python"],
            make,
            "--manifest",
            toml,
            "--build-dir",
            ".",
            "--output",
            "initfs.img",
            "--config-output",
            "initfs_config.bin",
            *[a for p in initfs_omitted(b) for a in ("--omit", p)],
        ],
        inputs=[toml],
        implicit=[make, *dict.fromkeys(payloads)],
        implicit_outputs=["initfs_config.bin"],
        description="INITFS initfs.img",
    )
    return "initfs.img"


def wfs_link_manifest(b, tree: Path) -> str:
    """Record every symbolic link under `tree` with its target, for the image
    rules to depend on.

    The glob resolves a link to the file it names, and ninja stats through one,
    so neither notices a link that is retargeted or dangling. Replacing a link
    changes its directory, which re-runs the generator; this file is rewritten
    only when a target changed, so that is what rebuilds the image.
    """
    lines = []
    for d, dirs, files in sorted(os.walk(tree)):
        dirs.sort()
        for name in sorted(dirs + files):
            p = Path(d) / name
            if p.is_symlink():
                lines.append(f"{p.relative_to(tree)} -> {os.readlink(p)}\n")
    out = Path(b.out) / "wfs_links.manifest"
    text = "".join(lines)
    if not out.exists() or out.read_text() != text:
        out.write_text(text)
    return "wfs_links.manifest"


def disk_images(b):
    root = b.root
    mkfs = b.exports["mkfs_wfs"]
    content = b.glob("**/*", root=root / "scripts/wfs")
    content.append(wfs_link_manifest(b, root / "scripts/wfs"))
    # wfs.img is a bare volume on a whole disk. wfs_virtio.img carries the same
    # content inside a GPT partition, so the WFS suites cover both shapes: a
    # partition puts the partition manager between fs-wfs and the disk, and
    # every transfer and journal flush is relayed through it.
    gpt = root / "scripts/make_gpt_image.py"
    for image, uuid in (("wfs.img", WFS_UUID), ("wfs_virtio.vol", WFS_VIRTIO_UUID)):
        b.command(
            [image],
            [
                f"./{mkfs}",
                "--quiet",
                "--sparse",
                "--uuid",
                uuid,
                "--populate",
                root / "scripts/wfs",
                image,
                "16M",
            ],
            implicit=[mkfs, *content],
            description=f"MKFS {image}",
        )
    b.command(
        ["wfs_virtio.img"],
        [
            b.tools["python"],
            gpt,
            "--output",
            "wfs_virtio.img",
            "--label",
            "vwfs",
            "--volume",
            "wfs_virtio.vol",
        ],
        inputs=["wfs_virtio.vol"],
        implicit=[gpt],
        description="GPT wfs_virtio.img",
    )
    images = []
    if b.cfg.get("WASMOS_GAMES_IMAGE", False):
        games = games_image(b, mkfs)
        if games:
            images.append(games)
    userfs = root / "userfs"
    userfs.mkdir(exist_ok=True)
    b.command(
        ["user.img"],
        [
            b.tools["python"],
            gpt,
            "--output",
            "user.img",
            "--label",
            "user",
            "--source",
            userfs,
        ],
        implicit=[gpt, *b.glob("**/*", root=userfs)],
        description="GPT user.img",
    )
    volumes = ["wasmos.img"]
    if b.cfg.get("WASMOS_EXAMPLES_VOLUME", False):
        volumes.append("examples.img")
    images = ["wfs.img", "wfs_virtio.img", "user.img", *volumes, *images]
    # Interactive sessions boot copies, never the fixtures the tests expect.
    for image in images:
        b.command(
            [f"run/{image}"],
            ["cp", image, f"run/{image}"],
            inputs=[image],
            description=f"COPY run/{image}",
        )
    return images


def games_image(b, mkfs):
    """games.img: a WFS volume holding the doom example's game data under doom/.
    The configured pack (WASMOS_GAMES_WAD_*) is fetched by a pinned URL and
    checksum into <repo>/.cache/doom, once per checkout, and the WADs of
    WASMOS_GAMES_EXTRA_WAD_DIR are copied beside it; both are staged into
    games/doom/ here. The image is GAMES_IMAGE_MIN, or larger when the WADs
    need it."""
    root = b.root
    archive, members, licence, _ = doom_wad_pack(b.cfg)
    extras = doom_extra_wads(b.cfg)
    staged = []
    payload = 0
    if archive:
        fetch = root / "scripts/fetch_doom_wads.py"
        outs = [f"games/doom/{name}" for name in (*members, licence)]
        b.command(
            outs,
            [
                b.tools["python"],
                fetch,
                "--archive",
                archive,
                "--cache-dir",
                root / ".cache/doom",
                "--out-dir",
                "games/doom",
                *members,
                licence,
            ],
            implicit=[fetch],
            description=f"FETCH {archive}",
        )
        staged += outs
        payload += sum(members.values())
    for name, path in extras.items():
        out = f"games/doom/{name}"
        b.command([out], ["cp", path, out], inputs=[path], description=f"COPY {out}")
        staged.append(out)
        payload += path.stat().st_size
    if not staged:
        return None
    size = max(GAMES_IMAGE_MIN, payload + payload // 10 + GAMES_IMAGE_HEADROOM)
    size_mib = (size + (1 << 20) - 1) >> 20
    # games/ is populated whole, so a WAD staged under an earlier configuration
    # (another pack, a file since removed from the extra directory) is deleted
    # first: the image holds exactly what this configuration names.
    keep = [Path(out).name for out in staged]
    prune = (
        'cd games/doom && for f in *; do case " $* " in *" $f "*) ;; '
        '*) rm -f -- "$f" ;; esac; done'
    )
    b.command(
        ["games.img"],
        [
            ["sh", "-c", prune, "prune", *keep],
            [
                f"./{mkfs}",
                "--quiet",
                "--sparse",
                "--uuid",
                GAMES_UUID,
                "--populate",
                "games",
                "games.img",
                f"{size_mib}M",
            ],
        ],
        implicit=[mkfs, *staged],
        description="MKFS games.img",
    )
    return "games.img"


def rule_uuid(uuid):
    """A mkfs_wfs --uuid value (32 hex digits) as ATTR{uuid} spells it in a
    device rule: 8-4-4-4-12, the form the volume manager reports."""
    return "-".join((uuid[:8], uuid[8:12], uuid[12:16], uuid[16:20], uuid[20:]))


# Boot rules selected by a Kconfig symbol, appended to the architecture's rules
# file when the symbol is set.
#
# The aarch64 "rtc" service, by Kconfig choice (WASMOS_RTC_*): the PL031 that
# acpi-bus publishes from its board table, or the firmware clock, which has no
# device to match and starts at boot (a boot rule takes no ENV{RESTART}).
# x86_64's CMOS rule is in its rules file.
#
# sysfs at /sys (docs/architecture/40-sysfs.md, "Placement and Identity"), on
# both architectures, whenever its driver is built: fs-manager places it from
# ENV{FSTYPE}, so a switched-off driver must take the rule with it.
#
# /examples (docs/architecture/42-system-volumes-and-search-paths.md), the
# volume formatted with EXAMPLES_UUID, whenever the configuration builds it:
# like /games, one specific WFS volume named by its uuid, mounted by fs-manager.
# It is a system rule, so it loads once /wasmos is mounted, and nothing in the
# boot waits for it.
CONFIG_RULES = {
    "WASMOS_RTC_PL031": 'SUBSYSTEM=="acpi", ATTR{hid}=="PL031", '
    'ENV{RESTART}="on-failure", RUN+="system/drivers/pl031.wap"',
    "WASMOS_RTC_EFI": 'SUBSYSTEM=="boot", RUN+="system/drivers/rtc_efi.wap"',
    "WASMOS_DRV_FS_SYSFS": 'SUBSYSTEM=="boot", ENV{MOUNT}="/sys", ENV{FSTYPE}="sysfs"',
    "WASMOS_EXAMPLES_VOLUME": 'SUBSYSTEM=="volume", ATTR{fstype}=="wfs", '
    f'ATTR{{uuid}}=="{rule_uuid(EXAMPLES_UUID)}", '
    'ENV{MOUNT}="/examples", ENV{FSTYPE}="wfs"',
}


def initfs_paths(b):
    """The entry paths the initfs image carries (scripts/initfs.<arch>.toml),
    without the ones the configuration omits."""
    toml = b.root / f"scripts/initfs.{arch(b.cfg).name}.toml"
    b.regen_on(toml)
    omitted = set(initfs_omitted(b))
    return {
        e["path"]
        for e in tomllib.loads(toml.read_text()).get("entries", [])
        if e["path"] not in omitted
    }


def boot_rules(b):
    """The architecture's system rules file (/wasmos/system/devmgr/rules) without the rules whose package a
    switched-off component would have installed (the export "esp.files.off",
    scripts/buildgen/buildgen.py load_manifest), and with the Kconfig-selected
    rules (CONFIG_RULES) appended, staged as default.rules. A RUN+= package that neither the
    ESP, the initfs nor a switched-off component provides is a configure
    error: device-manager would fail to spawn it at boot."""
    base = b.dir / f"devmgr/rules/default.{arch(b.cfg).name}.rules"
    b.regen_on(base)
    present = {dest for dest, _ in b.exports.get("esp.files", [])} | initfs_paths(b)
    off = set(b.exports.get("esp.files.off", []))
    dropped = []
    for target in sorted(set(re.findall(r'RUN\+="([^"/][^"]*)"', base.read_text()))):
        if target in present:
            continue
        if target not in off:
            raise SystemExit(
                f'buildgen: {base}: RUN+="{target}" names a package nothing builds'
            )
        dropped.append(f'RUN+="{target}"')
    lines = [rule for symbol, rule in CONFIG_RULES.items() if b.cfg.get(symbol, False)]
    extra = b.write_file(
        "devmgr-rules-config.rules",
        "".join(
            ["# Selected by Kconfig (scripts/system/BUILD.py CONFIG_RULES).\n"]
            + [line + "\n" for line in lines]
        ),
    )
    b.command(
        ["devmgr-default.rules"],
        [
            "sh",
            "-c",
            # $0 the base rules, $1 the Kconfig rules, then -e <pattern> pairs.
            # grep -v exits 1 when it keeps no line; only >1 is an error.
            'b="$0"; x="$1"; shift; '
            'if [ $# -eq 0 ]; then cat "$b"; else grep -v -F "$@" "$b"; [ $? -le 1 ]; fi '
            '> devmgr-default.rules && cat "$x" >> devmgr-default.rules',
            base,
            extra,
            *[a for p in dropped for a in ("-e", p)],
        ],
        inputs=[base, extra],
        description="RULES devmgr-default.rules",
    )
    return "devmgr-default.rules"


def net_interfaces(b):
    """/wasmos/system/net/interfaces from Kconfig's "Networking" menu, in the
    /etc/network/interfaces subset net-stack parses (net_stack_ifcfg.c): the
    first `iface eth0 inet <dhcp|static>` stanza applies."""
    lines = ["# Generated from Kconfig (Networking).\n"]
    if b.cfg.WASMOS_NET_DHCP:
        lines.append("iface eth0 inet dhcp\n")
    else:
        lines += [
            "iface eth0 inet static\n",
            f"    address {b.cfg.WASMOS_NET_ADDRESS}\n",
            f"    netmask {b.cfg.WASMOS_NET_NETMASK}\n",
            f"    gateway {b.cfg.WASMOS_NET_GATEWAY}\n",
        ]
    if b.cfg.WASMOS_NET_DNS:
        lines.append(f"    dns-nameservers {b.cfg.WASMOS_NET_DNS.strip()}\n")
    return b.write_file("net-interfaces", "".join(lines))


def kernel_cmdline(b):
    """\\kernel.cmdline from Kconfig's "Boot command line" menu, led by
    `system.volume=`, the uuid wasmos.img is formatted with (WASMOS_UUID)."""
    options = [f"system.volume={WASMOS_UUID}"]
    if b.cfg.WASMOS_CMDLINE_LOG_UART:
        options.append("log.serial=com2")
    if b.cfg.WASMOS_CMDLINE_LINMEM_SLOTS:
        options.append(f"linmem.slots={b.cfg.WASMOS_CMDLINE_LINMEM_SLOTS}")
    if b.cfg.WASMOS_CMDLINE_EXTRA:
        options.append(b.cfg.WASMOS_CMDLINE_EXTRA.strip())
    return b.write_file("kernel.cmdline", " ".join(options) + "\n")


def fonts(b):
    """The fonts the ESP installs under system/fonts, generated by
    scripts/fetch_fonts.py from the upstream files font_sources.py pins: the
    three faces the font service loads, the icon font, their licences, and with
    WASMOS_FONTS_ALL_WEIGHTS every weight and italic under roboto/. The
    downloads are cached in <repo>/.cache/fonts, once per checkout. Returns
    (ESP destination, build output) pairs."""
    root = b.root
    all_weights = bool(b.cfg.WASMOS_FONTS_ALL_WEIGHTS)
    names = font_sources.outputs(all_weights)
    outs = [f"fonts/{name}" for name in names]
    fetch = root / "scripts/fetch_fonts.py"
    header = root / "src/libui/include/wasmos/libui_icons.h"
    b.command(
        outs,
        [
            b.tools["python"],
            fetch,
            "--cache-dir",
            root / ".cache/fonts",
            "--out-dir",
            "fonts",
            "--icons-header",
            header,
            *(["--all-weights"] if all_weights else []),
        ],
        implicit=[fetch, root / "scripts/buildgen/font_sources.py", header],
        description="FONTS fonts/",
    )
    return [(f"system/fonts/{name}", out) for name, out in zip(names, outs)]


def ca_bundle(b):
    """The TLS CA trust bundle, downloaded by scripts/fetch_ca_certs.py from the
    URL and SHA-256 it pins and cached in <repo>/.cache/ca-certs, once per
    checkout. Returns the build output."""
    fetch = b.root / "scripts/fetch_ca_certs.py"
    out = "net/certificates/ca-certs.pem"
    b.command(
        [out],
        [
            b.tools["python"],
            fetch,
            "--cache-dir",
            b.root / ".cache/ca-certs",
            "--out",
            out,
        ],
        implicit=[fetch],
        description=f"CA-CERTS {out}",
    )
    return out


SOUNDFONTS = {
    "WASMOS_MIDI_SOUNDFONT_GENERALUSER": "generaluser",
    "WASMOS_MIDI_SOUNDFONT_TIMGM6MB": "timgm6mb",
    "WASMOS_MIDI_SOUNDFONT_FLUIDR3": "fluidr3",
}


def soundfont(b):
    """The General MIDI SoundFont the configuration selects and its license,
    downloaded by scripts/fetch_soundfont.py from the URLs and SHA-256s it pins
    and cached in <repo>/.cache/soundfonts, once per checkout. Returns the ESP
    entries, none for WASMOS_MIDI_SOUNDFONT_NONE or without the midi service."""
    name = next((font for sym, font in SOUNDFONTS.items() if b.cfg.get(sym)), None)
    if name is None:
        return []
    fetch = b.root / "scripts/fetch_soundfont.py"
    out, license_out = "sounds/gm.sf2", "sounds/gm.sf2.license"
    b.command(
        [out, license_out],
        [
            b.tools["python"],
            fetch,
            "--font",
            name,
            "--cache-dir",
            b.root / ".cache/soundfonts",
            "--out",
            out,
            "--license-out",
            license_out,
        ],
        implicit=[fetch],
        description=f"SOUNDFONT {name} -> {out}",
    )
    return [
        ("system/sounds/gm.sf2", out),
        ("system/sounds/gm.sf2.license", license_out),
    ]


def guest_path(dest):
    """The guest path of install() destination `dest`: an /examples/ path as
    it is, any other under /wasmos/."""
    return dest if dest.startswith("/") else f"/wasmos/{dest}"


def app_catalog_dirs(cfg):
    """The directories of the app registry's default search path
    (APPREG_DEFAULT_PATH in src/services/appreg/appreg.c), which the app catalog
    covers, as guest paths: /examples/apps only in a configuration that builds
    the examples volume."""
    dirs = ["/wasmos/apps"]
    if cfg.get("WASMOS_EXAMPLES_VOLUME", False):
        dirs.append("/examples/apps")
    return [*dirs, "/wasmos/system/utils"]


def app_catalog(b, files):
    """The build's signed app catalog (make_wasmos_app --catalog;
    docs/architecture/23-cli-and-user-space.md, "App Registry"): every package
    `files` (install() (dest, src) pairs) installs directly in one of
    app_catalog_dirs, with the trust the kernel will give it, judged with the
    system key and the PEM keys installed in system/keys -- the keys the
    keyring registers at boot. Signed with the system seed. Returns the build
    output, which esp() stages at system/apps.catalog."""
    staged = dict(files)  # a later entry for one dest replaces an earlier one
    dirs = app_catalog_dirs(b.cfg)
    packages = sorted(
        (guest_path(dest), src)
        for dest, src in staged.items()
        if dest.endswith(".wap") and guest_path(dest).rsplit("/", 1)[0] in dirs
    )
    keys = sorted(
        (dest, src)
        for dest, src in staged.items()
        if dest.startswith("system/keys/") and dest.endswith(".pem")
    )
    packer, seed = b.exports["packer"], b.exports["signing.seed"]
    out = "apps.catalog"
    cmd = [f"./{packer}", "--catalog", "--sign", seed, "--out", out]
    for d in dirs:
        cmd += ["--dir", d]
    for _, src in keys:
        cmd += ["--key", src]
    for path, src in packages:
        cmd += ["--entry", f"{path}={src}"]
    b.command(
        [out],
        cmd,
        inputs=[src for _, src in packages] + [src for _, src in keys],
        implicit=[packer, seed],
        description=f"CATALOG {out} ({len(packages)} packages)",
    )
    return out


def sysinit_rc(b):
    """/wasmos/system/sysinit.rc: scripts/system/sysinit.rc as it is, or, in a
    configuration without WASMOS_EXAMPLES_VOLUME, with the /examples/apps
    segment taken out of its APP_PATH (the search path appreg and the
    workbench compile in follows the same switch)."""
    source = b.dir / "sysinit.rc"
    if b.cfg.get("WASMOS_EXAMPLES_VOLUME", False):
        return source
    b.command(
        ["sysinit.rc"],
        [
            "sh",
            "-c",
            'sed "/^export APP_PATH=/s#:/examples/apps##" "$0" > sysinit.rc',
            source,
        ],
        inputs=[source],
        description="SYSINIT sysinit.rc",
    )
    return "sysinit.rc"


def esp(b, initfs_img):
    root, system = b.root, b.dir
    files = [
        (f"EFI/BOOT/{arch(b.cfg).efi_boot_name}", b.exports["bootloader"]),
        ("kernel.elf", b.exports["kernel.elf"]),
        ("kernel.cmdline", kernel_cmdline(b)),
        ("initfs.img", initfs_img),
        ("system/sysinit.rc", sysinit_rc(b)),
        # The system rules, per architecture like the initfs set plus the
        # configured RTC rule; installed under the one name the device manager
        # reads.
        ("system/devmgr/rules/default.rules", boot_rules(b)),
        ("system/net/interfaces", net_interfaces(b)),
        # Read only by the font service.
        *(fonts(b) if b.cfg.WASMOS_SVC_FONTSVC else []),
        *soundfont(b),
        ("startup.nsh", root / "scripts/startup.nsh"),
        # The licence of the text console's bitmap font, derived from Terminus
        # Font (scripts/gen_console_font.py): the kernel's panic screen always
        # carries its ASCII glyphs, the FBTEXT drivers all of them.
        (
            "system/licenses/OFL-console-font.txt",
            root / "src/drivers/gpu/framebuffer/OFL-console-font.txt",
        ),
        *b.exports.get("esp.files", []),
    ]
    if b.cfg.WASMOS_SVC_APPREG:
        files.append(("system/apps.catalog", app_catalog(b, files)))
    # The keyboard layouts are files of the vt's (src/services/vt/BUILD.py),
    # installed one by one as Kconfig switches them on.
    trees = []
    # Trees an option adds, removed from an existing ESP when it is off.
    remove = []
    if not b.cfg.WASMOS_SVC_FONTSVC:
        remove.append("system/fonts")
    elif not b.cfg.WASMOS_FONTS_ALL_WEIGHTS:
        remove.append("system/fonts/roboto")
    # The packages of switched-off components (buildgen load_manifest), each
    # in the plan of the tree it would have been staged in.
    off = b.exports.get("esp.files.off", [])
    remove += [d for d in off if not d.startswith(EXAMPLES_MOUNT)]
    examples_remove = [
        d[len(EXAMPLES_MOUNT) :] for d in off if d.startswith(EXAMPLES_MOUNT)
    ]
    if not any(b.cfg.get(sym) for sym in SOUNDFONTS):
        remove += ["system/sounds/gm.sf2", "system/sounds/gm.sf2.license"]
    if not b.cfg.WASMOS_SVC_APPREG:
        remove.append("system/apps.catalog")
    # The TLS trust store: the downloaded bundle, or, in an offline build, a
    # bundle placed in the source tree, else an empty placeholder (net-stack
    # then reports no CA store and refuses TLS).
    ca_dest = "system/net/certificates/ca-certs.pem"
    optional = []
    if b.cfg.WASMOS_TLS_CA_BUNDLE_FETCH:
        files.append((ca_dest, ca_bundle(b)))
    else:
        optional.append((ca_dest, system / "net/certificates/ca-certs.pem"))
    dirs = [
        "apps",
        "system/services",
        "system/drivers",
        "system/devices",
        "system/utils",
    ]

    def path(p):
        return str(p) if str(p).startswith("/") else str(b.out / p)

    tree_inputs = [f for _, t in trees for f in b.glob("**/*", root=t)]
    # The trust store may appear, change or vanish after a build; globbing its
    # directory regenerates on creation/removal and tracks existing files.
    tree_inputs += [
        f for _, src in optional for f in b.glob("*", root=Path(src).parent)
    ]
    stage = root / "scripts/stage_esp.py"

    def stage_tree(
        name, files, trees=(), optional=(), dirs=(), remove=(), inputs=(), staged=True
    ):
        """Stage `files`, `trees`, `optional` files and `dirs` into <name>/
        through <name>-plan.json, deleting every entry the plan does not stage
        (stage_esp.py --prune); returns <name>.stamp. `remove` names the
        packages and trees the configuration switched off, which the harness
        reads back from the plan (switched_off_packages,
        scripts/qemu_test_framework.py). With `staged` false only the plan is
        written, for the harness, and None is returned."""
        plan = b.write_file(
            f"{name}-plan.json",
            json.dumps(
                {
                    "files": [[d, path(s)] for d, s in files],
                    "trees": [[d, str(s)] for d, s in trees],
                    "optional": [[d, str(s)] for d, s in optional],
                    # Presence of each optional source: removing one changes
                    # the plan, which re-stages the placeholder.
                    "optional_present": [Path(s).is_file() for _, s in optional],
                    "dirs": list(dirs),
                    "remove": list(remove),
                },
                indent=1,
            )
            + "\n",
        )
        if not staged:
            return None
        b.command(
            [f"{name}.stamp"],
            [
                b.tools["python"],
                stage,
                "--plan",
                plan,
                "--esp",
                name,
                "--stamp",
                f"{name}.stamp",
                "--prune",
            ],
            inputs=[plan],
            implicit=[stage, *(s for _, s in files), *inputs],
            description=f"STAGE {name}/",
        )
        return f"{name}.stamp"

    # The ESP holds the bootstrap set alone (doc 42, "The Bootstrap Set"): the
    # boot loader and BOOTSTRAP_FILES. The examples volume's tree holds every
    # /examples/ destination under its path below /examples, and the system
    # volume's tree every other file under the same relative path (doc 42,
    # "Images and Attachment"). All three are pruned: the harness and the run
    # targets attach the ESP read-only (`fat:`) and nothing writes it, and each
    # image is all of its tree, so a file dropped from a plan leaves its tree.
    # A configuration without WASMOS_EXAMPLES_VOLUME writes the examples plan
    # alone, whose "remove" list names every /examples/ package.
    boot_files = [
        (d, s) for d, s in files if d in BOOTSTRAP_FILES or d.startswith("EFI/")
    ]
    examples_files = [
        (d[len(EXAMPLES_MOUNT) :], s) for d, s in files if d.startswith(EXAMPLES_MOUNT)
    ]
    system_files = [
        (d, s)
        for d, s in files
        if d not in BOOTSTRAP_FILES
        and not d.startswith("EFI/")
        and not d.startswith(EXAMPLES_MOUNT)
    ]
    return (
        stage_tree("esp", boot_files),
        stage_tree(
            "wasmos",
            system_files,
            trees=trees,
            optional=optional,
            dirs=dirs,
            remove=remove,
            inputs=tree_inputs,
        ),
        stage_tree(
            "examples",
            examples_files,
            dirs=EXAMPLES_DIRS,
            remove=examples_remove,
            staged=b.cfg.get("WASMOS_EXAMPLES_VOLUME", False),
        ),
    )


def volume_image(b, tree, uuid, stamp):
    """<tree>.img: the staged <tree>/ tree as a WFS volume with `uuid` --
    wasmos.img (WASMOS_UUID) or examples.img (EXAMPLES_UUID) -- sized from the
    tree at build time the way games_image sizes games.img (its size plus a
    tenth plus WASMOS_IMAGE_HEADROOM_MIB, at least WASMOS_IMAGE_MIN_MIB), since
    the tree holds build outputs whose sizes are unknown when the manifest
    runs."""
    mkfs = b.exports["mkfs_wfs"]
    image = f"{tree}.img"
    size = (
        f"kib=$(du -sk {tree} | cut -f1); "
        f"mib=$(( (kib + kib / 10) / 1024 + {WASMOS_IMAGE_HEADROOM_MIB} )); "
        f'[ "$mib" -ge {WASMOS_IMAGE_MIN_MIB} ] || mib={WASMOS_IMAGE_MIN_MIB}; '
        f'exec ./{mkfs} --quiet --sparse --uuid {uuid} --populate {tree} {image} "${{mib}}M"'
    )
    b.command(
        [image],
        ["sh", "-c", size],
        inputs=[stamp],
        implicit=[mkfs],
        description=f"MKFS {image}",
    )
    return image


def cocoa_options(cfg):
    """The cocoa -display suboptions the interactive targets append, from
    WASMOS_QEMU_FULL_GRAB, WASMOS_QEMU_ZOOM_TO_FIT and WASMOS_QEMU_FULL_SCREEN,
    each a ",name=on" string. Kconfig offers them only on a macOS host, where
    QEMU's display is cocoa."""
    options = [
        (cfg.WASMOS_QEMU_FULL_GRAB, ",full-grab=on"),
        (cfg.WASMOS_QEMU_ZOOM_TO_FIT, ",zoom-to-fit=on"),
        (cfg.WASMOS_QEMU_FULL_SCREEN, ",full-screen=on"),
    ]
    return "".join(text for enabled, text in options if enabled)


def run_qemu_3d(b, display, qemu_bin, machine, esp_stamp, run_images):
    """run-qemu-3d: run-qemu-ui on a QEMU that offers virtio-gpu-gl-pci, with the
    GL device as the display and a GL-hosting -display (scripts/qemu_gl.py).
    configure records that QEMU (tools qemu-gl / qemu-gl-aarch64); without one
    the target prints what to install, and fetch-qemu-gl fetches the pinned macOS
    build into <repo>/.cache/qemu-gl and re-runs configure to pick it up. On
    macOS that build has no vvfat, so the ESP is packed into run/esp-3d.img
    (hdiutil) and attached instead of the `fat:` directory, rebuilt from the
    ESP tree by every build."""
    tools, out, root = b.tools, b.out, b.root
    py = tools["python"]
    helper = root / "scripts/qemu_gl.py"
    host_os = tools.get("host-os", "")
    pin = qemu_gl.pin_from_config(b.cfg)
    b.run_target(
        "fetch-qemu-gl",
        [
            [
                py,
                helper,
                "fetch",
                "--repository",
                pin.repository,
                "--release",
                pin.release,
                "--sha256",
                pin.sha256,
            ],
            [py, root / "configure", out],
        ],
        description="fetch the 3D (virgl) QEMU",
    )
    gl_qemu = tools.get(
        "qemu-gl-aarch64" if machine.name == "aarch64" else "qemu-gl", ""
    )
    gl_display = qemu_gl.gl_display(host_os)
    b.regen_on(helper)
    if not gl_qemu or not gl_display:
        b.run_target(
            "run-qemu-3d",
            [
                py,
                helper,
                "hint",
                machine.name,
                "--qemu",
                qemu_bin,
                "--builddir",
                out,
                "--repository",
                pin.repository,
                "--release",
                pin.release,
            ],
            description="QEMU (3D)",
        )
        return
    size = f",xres={b.cfg.WASMOS_DISPLAY_WIDTH},yres={b.cfg.WASMOS_DISPLAY_HEIGHT}"
    plain = interactive_display(machine, b.cfg)
    cmd = [gl_qemu if a == qemu_bin else a for a in display]
    # Drop the 2D display device and any -display the 2D target chose.
    for i in range(len(cmd) - len(plain) + 1):
        if plain and cmd[i : i + len(plain)] == plain:
            del cmd[i : i + len(plain)]
            break
    while "-display" in cmd:
        i = cmd.index("-display")
        del cmd[i : i + 2]
    gl = ["-device", "virtio-gpu-gl-pci" + size]
    if machine.name == "x86_64":
        gl = ["-vga", "none", *gl]
    cmd = [cmd[0], *gl, "-display", gl_display + cocoa_options(b.cfg), *cmd[1:]]
    deps = [esp_stamp, *run_images]
    if host_os == "Darwin":
        image = out / "run/esp-3d.img"
        b.command(
            [image],
            [py, helper, "esp-image", "--src", out / "esp", "--out", image],
            implicit=[esp_stamp, helper],
            description="ESP image for run-qemu-3d",
        )
        # The packed image replaces the vvfat drive, under the same overlay:
        # the image stays as the build made it.
        cmd = [
            f"format=raw,snapshot=on,file={image}" if a == esp_drive(out / "esp") else a
            for a in cmd
        ]
        deps.append(image)
    b.run_target("run-qemu-3d", cmd, deps=deps, description="QEMU (3D)")


def bochs_targets(b, machine, esp_stamp, system_image, smp, memory_mb):
    """run-bochs, run-bochs-ui and run-bochs-test: the ESP under Bochs, a second
    x86 implementation. scripts/run_bochs.sh fetches WASMOS_BOCHS_COMMIT from
    WASMOS_BOCHS_REPO into .cache/bochs on first use, builds it there per commit
    and CPU count (and again when its configure flags or SDL2's presence
    change), packs the ESP into an MBR-partitioned FAT16 image under
    <builddir>/bochs, and boots it with `system_image` (wasmos.img, the /wasmos
    system volume beside the ESP) as the primary slave disk. examples.img is not
    attached: the boot does not need /examples (docs/architecture/42-system-
    volumes-and-search-paths.md), and the CLI runs without it. The CPU count and
    memory are the tree's, as for run-qemu. Bochs interprets every instruction
    on one host thread, so a boot to the CLI takes minutes; run-bochs-test is a
    manual portability check and belongs to no battery. x86_64 trees only."""
    targets = (
        ("run-bochs", "serial", "Bochs"),
        ("run-bochs-ui", "ui", "Bochs (display)"),
        ("run-bochs-test", "test", "Bochs boot test"),
    )
    refusal = None
    if machine.name != "x86_64":
        refusal = "Bochs emulates x86 only"
    if refusal:
        for name, _, description in targets:
            b.run_target(
                name,
                ["sh", "-c", f"echo '{name}: {refusal}' >&2; exit 1"],
                description=description,
            )
        return
    script = b.root / "scripts/run_bochs.sh"
    for name, mode, description in targets:
        b.run_target(
            name,
            [
                script,
                "--repo",
                b.cfg.WASMOS_BOCHS_REPO,
                "--commit",
                b.cfg.WASMOS_BOCHS_COMMIT,
                "--mode",
                mode,
                "--smp",
                smp,
                "--memory",
                memory_mb,
                "--esp",
                b.out / "esp",
                "--work",
                b.out / "bochs",
            ],
            deps=[esp_stamp, system_image],
            description=description,
        )


def run_targets(b, esp_stamp, images):
    tools, out, root = b.tools, b.out, b.root
    machine = arch(b.cfg)
    smp = b.cfg.WASMOS_QEMU_SMP_CPUS if b.cfg.WASMOS_SMP else 1
    memory = f"{b.cfg.WASMOS_QEMU_MEMORY_MB}M"
    deps = [esp_stamp, *images]
    ovmf_code = tools.get(machine.firmware_code_tool, "")
    ovmf_vars = tools.get(machine.firmware_vars_tool, "")
    qemu_bin = tools.get(machine.qemu_tool) or f"qemu-system-{machine.name}"
    vars_arg = ["--ovmf-vars", ovmf_vars] if ovmf_vars else []
    # The harness builds its QEMU command line for WASMOS_ARCH
    # (scripts/qemu_test_framework.py), from the same ARCHES entry.
    env = {
        "WASMOS_ARCH": machine.name,
        "WASMOS_QEMU": qemu_bin,
        "WASMOS_OVMF_CODE": ovmf_code,
        "WASMOS_OVMF_VARS": ovmf_vars,
        "WASMOS_ESP": out / "esp",
        "WASMOS_KERNEL": out / "kernel.elf",
        "WASMOS_USERFS_IMAGE": out / "user.img",
        "WASMOS_WFS_IMAGE": out / "wfs.img",
        "WASMOS_WFS_VIRTIO_IMAGE": out / "wfs_virtio.img",
        "WASMOS_SYSTEM_IMAGE": out / "wasmos.img",
        # Empty in a configuration without the examples volume: the harness
        # then attaches none (QemuConfig.examples_image).
        "WASMOS_EXAMPLES_IMAGE": (
            out / "examples.img" if "examples.img" in images else ""
        ),
        "WASMOS_GAMES_IMAGE": out / "games.img" if "games.img" in images else "",
        "WASMOS_QEMU_SMP_COUNT": smp,
        "WASMOS_QEMU_MEMORY": memory,
        "PYTHONDONTWRITEBYTECODE": 1,
    }
    py = tools["python"]
    # The halt test's wall-clock budget: 120 s suits KVM/HVF; slow TCG hosts
    # (CI runners) raise it with WASMOS_QEMU_TEST_TIMEOUT at run time.
    b.run_target(
        "run-qemu-test",
        [
            "sh",
            "-c",
            'exec "$0" "$@" --timeout "${WASMOS_QEMU_TEST_TIMEOUT:-120}"',
            py,
            root / "scripts/qemu_halt_test.py",
            "--ovmf-code",
            ovmf_code,
            *vars_arg,
            "--esp",
            out / "esp",
            "--smp",
            smp,
        ],
        deps=deps,
        env=env,
        description="QEMU halt test",
    )
    # Boots to BRINGUP_MARKER and stops: the gate for an architecture under
    # bring-up, whose kernel cannot run run-qemu-test yet. Valid on any tree.
    b.run_target(
        "run-qemu-bringup-test",
        [
            py,
            root / "scripts/qemu_bringup_test.py",
            "--ovmf-code",
            ovmf_code,
            *vars_arg,
            "--esp",
            out / "esp",
            "--marker",
            BRINGUP_MARKER,
        ],
        deps=deps,
        env=env,
        description="QEMU bring-up marker test",
    )
    b.run_target(
        "run-qemu-cli-test",
        [py, root / "scripts/run_unittest_suite.py", "--start-dir", "tests"],
        deps=deps,
        env=env,
        description="QEMU CLI integration tests",
    )
    b.run_target(
        "run-qemu-ui-test",
        [
            py,
            root / "scripts/qemu_ui_test.py",
            "--ovmf-code",
            ovmf_code,
            *vars_arg,
            "--esp",
            out / "esp",
            "--smp",
            smp,
        ],
        deps=deps,
        env=env,
        description="QEMU UI test",
    )

    run_images = [f"run/{i}" for i in images]
    qemu = [
        qemu_bin,
        *machine.qemu_machine,
        *interactive_display(machine, b.cfg),
        *machine.qemu_input,
        "-m",
        memory,
        *interactive_cpu_accel(machine, tools.get("host-os", "")),
        *(["-smp", str(smp)] if smp > 1 else []),
        "-nographic",
        "-serial",
        "mon:stdio",
        # The kernel-log port: a virtio console the virtio_serial driver feeds
        # from the kmsg ring, captured to syslog.log. Slot 0x1e keeps the other
        # devices' slots, from which the virtio-blk disk identity is derived.
        # Booting with log.serial=com2 moves the kernel log to COM2 instead
        # (add `-serial file:...` to capture it).
        "-device",
        "virtio-serial-pci,id=klogbus,addr=0x1e",
        "-chardev",
        f"file,id=klog,path={out / 'syslog.log'}",
        "-device",
        "virtconsole,bus=klogbus.0,chardev=klog",
        *interactive_netdev(b.cfg),
        *(["-device", "virtio-rng-pci"] if b.cfg.WASMOS_QEMU_RUN_RNG else []),
        "-drive",
        f"if=pflash,format=raw,readonly=on,file={ovmf_code}",
        *(["-drive", f"if=pflash,format=raw,file={ovmf_vars}"] if ovmf_vars else []),
        # The ESP, read-only (docs/architecture/42-system-volumes-and-search-
        # paths.md, Decision 1): vvfat without `rw:`, under a snapshot=on
        # overlay because QEMU's IDE disk refuses a read-only node. vvfat
        # never sees a guest write (#676); /boot mounts read-only, and a
        # firmware write lands in the overlay, discarded when QEMU exits.
        "-drive",
        esp_drive(out / "esp"),
        "-drive",
        f"format=raw,file={out / 'run/user.img'}",
        *system_disk(out),
        *examples_disk(out, images),
        *(
            interactive_disks(machine, out, images)
            if b.cfg.WASMOS_QEMU_RUN_DISKS
            else []
        ),
        # Last: a device placed before the drives would take the PCI slot QEMU
        # assigns the next of them, and a virtio-blk disk's identity is derived
        # from its slot.
        *interactive_sound(b.cfg, out),
    ]
    b.run_target("run-qemu", qemu, deps=[esp_stamp, *run_images], description="QEMU")
    display = [a for a in qemu if a != "-nographic"]
    if cocoa_options(b.cfg):
        display += ["-display", "cocoa" + cocoa_options(b.cfg)]
    b.run_target(
        "run-qemu-ui",
        display,
        deps=[esp_stamp, *run_images],
        description="QEMU (display)",
    )

    run_qemu_3d(b, display, qemu_bin, machine, esp_stamp, run_images)
    bochs_targets(b, machine, esp_stamp, "wasmos.img", smp, b.cfg.WASMOS_QEMU_MEMORY_MB)

    # Marker tests a ring-3 test configuration answers (WASMOS_RING3_SMOKE,
    # WASMOS_PM_TEST_HOOKS); run them in such a tree, or through the
    # run-qemu-ring3-*-test wrappers below, which build one.
    ring3 = [
        py,
        root / "scripts/qemu_ring3_halt_test.py",
        "--ovmf-code",
        ovmf_code,
        *vars_arg,
        "--esp",
        out / "esp",
    ]
    b.run_target(
        "run-qemu-ring3-check",
        ring3,
        deps=deps,
        env=env,
        description="QEMU ring3 smoke markers",
    )
    b.run_target(
        "run-qemu-ring3-threading-check",
        ring3 + ["--require-threading"],
        deps=deps,
        env=env,
        description="QEMU ring3 threading markers",
    )
    b.run_target(
        "run-qemu-ring3-fault-storm-check",
        [
            py,
            root / "scripts/qemu_ring3_fault_storm_test.py",
            "--ovmf-code",
            ovmf_code,
            *vars_arg,
            "--esp",
            out / "esp",
        ],
        deps=deps,
        env=env,
        description="QEMU ring3 fault-storm markers",
    )
    # Needs a kernel configured with WASMOS_SCHED_SMP_STRESS; without it the
    # script refuses up front rather than timing out.
    b.run_target(
        "run-qemu-sched-stress-test",
        [
            py,
            root / "scripts/qemu_sched_stress_test.py",
            "--ovmf-code",
            ovmf_code,
            *vars_arg,
            "--esp",
            out / "esp",
            "--smp",
            smp,
        ],
        deps=deps,
        env=env,
        description="QEMU SMP scheduler stress",
    )

    # Ring-3 gates build their own tree with the test probes enabled, beside
    # this one, and run its marker check there. The tree takes the runtime of
    # configs/wasmos_defconfig (WARP).
    configure = [py, root / "configure"]
    shadows = [
        ("run-qemu-ring3-test", "ring3", "run-qemu-ring3-check", []),
        (
            "run-qemu-ring3-threading-test",
            "ring3-threading",
            "run-qemu-ring3-threading-check",
            ["WASMOS_RING3_THREAD_LIFECYCLE_SMOKE=y"],
        ),
        (
            "run-qemu-ring3-fault-storm-test",
            "ring3-fault-storm",
            "run-qemu-ring3-fault-storm-check",
            [],
        ),
    ]
    # The shadow tree builds and boots with exactly this tree's toolchain and
    # firmware, including paths given to this tree's configure. configure
    # keeps a directory's tool overrides across runs and an omitted option
    # removes none (update_overrides), so the shadow tree's record is cleared
    # first: a tool this tree no longer has (a cargo of an older
    # RUST_LIBRARY_TOOLCHAIN, which configure refuses) is not kept there.
    inherited = shadow_tool_options(tools)
    for target, subdir, check, extra in shadows:
        tree = out / subdir
        sets = shadow_config_sets(machine, b.cfg) + extra
        b.run_target(
            target,
            [
                ["rm", "-f", tree / "buildgen-overrides.json"],
                configure
                + [tree, root / "configs/wasmos_defconfig", "--reseed", "--no-ide-link"]
                + ["--fragment", "ring3-smoke"]
                + [x for a in sets for x in ("--set", a)]
                + inherited,
                ["ninja", "-C", tree, check],
            ],
            description=f"{subdir} tree: {check}",
        )
    b.run_target(
        "strict-ring3",
        [
            ["ninja", "-C", out, "run-qemu-test"],
            ["ninja", "-C", out, "run-qemu-ring3-test"],
        ],
        description="strict ring3 gate (run-qemu-test + run-qemu-ring3-test)",
    )
    gdb_port = b.cfg.get("QEMU_GDB_PORT", 1234)
    b.run_target(
        "run-qemu-debug",
        qemu[:1] + ["-S", "-gdb", f"tcp::{gdb_port}"] + qemu[1:],
        deps=[esp_stamp, *run_images],
        description=f"QEMU (gdb :{gdb_port})",
    )


def build(b):
    stamp, wasmos_stamp, examples_stamp = esp(b, initfs(b))
    volume_image(b, "wasmos", WASMOS_UUID, wasmos_stamp)
    if examples_stamp:
        volume_image(b, "examples", EXAMPLES_UUID, examples_stamp)
    images = disk_images(b)
    b.alias("esp", stamp, default=True)
    b.alias("images", *images, default=True)
    run_targets(b, stamp, images)
