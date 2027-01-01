"""C example guest modules, each staged on the volume of its role
(docs/architecture/42-system-volumes-and-search-paths.md, "Volume Layout"):
the bundled applications on the system volume under apps/, and on the examples
volume the hello example under /examples/hello, Doom and the app-registry
fixtures under /examples/apps, test probes and fixtures under /examples/probes,
their libraries under /examples/lib."""

from wasmos_rules import (
    doom_default_iwad,
    guest,
    install,
    kernel_blob,
    library_stub,
    NATIVE_RING3_CFLAGS,
    native,
    native_payload,
    pack,
)

# Examples laid out as <name>/<name>.c with <name>/linker.metadata.
SIMPLE = [
    "block_dma_probe",
    "chardev_preempt",
    "clock_probe",
    "console_flood",
    "console_claim_deny",
    "desktop_layer",
    "dev_probe",
    "fs_leave_open",
    "fsb_probe",
    "fsc_probe",
    "fsmgr_grant_probe",
    "fs_open_smoke",
    "fs_write_smoke",
    "font_probe",
    "fp_preempt",
    "gfx_mode",
    "gfx_smoke",
    "hostcall_refused",
    "init_smoke",
    "inv_forge",
    "irq_route_allow",
    "irq_route_deny",
    "keyring_ca_probe",
    "launch_request",
    "linmem_hold",
    "linmem_host_write",
    "native_call_min",
    "native_call_smoke",
    "net_smoke",
    "net_tcp_server",
    "net_udp_echo",
    "open_probe",
    "phys_map_acpi",
    "phys_map_denied",
    "phys_map_refused",
    "pm_reply_probe",
    "priv_deputy",
    "priv_probe",
    "pty_stream_probe",
    "random_probe",
    "ready_never",
    "ready_then_exit",
    "sleep_probe",
    "spawn_refusal",
    "spawn_reply_probe",
    "surface_attach",
    "surface_revoke",
    "sv_probe",
    "svc_exit",
    "sysfs_probe",
    "vserial_echo",
    "wfs_write_smoke",
    "window_resize_churn",
    "xfer_borrow",
    "xfer_map_alias",
    "xfer_map_churn",
    "xfer_revoke_reuse",
]

# The examples the initfs image or the kernel image carries
# (scripts/initfs.<arch>.toml, chardev_client's blob): built whatever the
# configuration, since those images name them.
UNSWITCHED = {
    "chardev_client",
    "init_smoke",
    "native_call_min",
    "native_call_smoke",
    "net_smoke",
    "net_udp_echo",
    "surface_attach",
}

# The libraries an example links beyond libc and libsys.
LIBS = {
    name: ["-lui"] for name in ("desktop_layer", "gfx_smoke", "window_resize_churn")
}

# The examples of SIMPLE staged on the system volume under apps/ with the
# bundled applications: gfx_smoke, which sysinit starts at boot, when /examples
# may not be mounted yet. Every other one is a test probe, staged under
# /examples/probes.
APPS = {"gfx_smoke"}

# The Kconfig switch of each other example (examples/Kconfig): an application,
# a basic example, or a test probe named after its directory.
SWITCH = {"doom": "WASMOS_APP_DOOM", "gfx_smoke": "WASMOS_APP_GFX_SMOKE"}
SWITCH["hello"] = "WASMOS_EXAMPLE_HELLO_C"
SWITCH["vello_anim"] = "WASMOS_EXAMPLE_VELLO_ANIM"


def switch(name):
    """The Kconfig bool that builds example `name`."""
    return SWITCH.get(name, f"WASMOS_PROBE_{name.upper()}")


def _rsa_test_fixtures(b, probe_wasm):
    """Two RSA test keys, generated once per build directory: the trusted one's
    public half is installed in the keyring directory, the other's nowhere. A
    package signed with each (RSASSA-PSS, SHA-512) starts as a publisher's and is
    refused, respectively (tests/test_signed_packages.py). Built only with
    WASMOS_TEST_SIGNING_KEYS: every image that has rsa-test.pem trusts a key
    whose private half lies in the build directory.

    The packer is an order-only dependency of the key generation: a key is made
    once, not again whenever the packer is relinked, which would rotate the key
    and every package signed with it."""
    packer = b.exports["packer"]
    for key, bits in (("rsa-test", 3072), ("rsa-untrusted", 2048)):
        b.command(
            [f"signing/{key}.key.pem"],
            [f"./{packer}", "--genkey-rsa", str(bits), f"signing/{key}.key.pem"],
            order_only=[packer],
            description=f"KEY signing/{key}.key.pem",
        )
    b.command(
        ["signing/rsa-test.pem"],
        [
            f"./{packer}",
            "--rsa-pubkey-pem",
            "signing/rsa-test.key.pem",
            "signing/rsa-test.pem",
        ],
        inputs=["signing/rsa-test.key.pem"],
        implicit=[packer],
        description="KEY signing/rsa-test.pem",
    )
    # The trusted test key stays on the system volume, in the keyring
    # directory: the keyring registers its keys from there at boot, before
    # /examples is mounted, and a trust anchor belongs with the system that
    # trusts it (docs/architecture/42-system-volumes-and-search-paths.md).
    install(b, "system/keys/rsa-test.pem", b.out / "signing/rsa-test.pem")
    for name, key in (
        ("priv_rsa", "rsa-test"),
        ("priv_rsa_untrusted", "rsa-untrusted"),
    ):
        wap = pack(
            b,
            name,
            probe_wasm,
            b.src("priv_probe/linker.metadata"),
            aot=False,
            sign=b.out / f"signing/{key}.key.pem",
        )
        install(b, f"/examples/probes/{name}.wap", wap)
    # The untrusted key's public half, for `trust add-key` (tests/test_trust.py).
    # It is installed with the probes, not in the keyring directory.
    b.command(
        ["signing/rsa-untrusted.pem"],
        [
            f"./{packer}",
            "--rsa-pubkey-pem",
            "signing/rsa-untrusted.key.pem",
            "signing/rsa-untrusted.pem",
        ],
        inputs=["signing/rsa-untrusted.key.pem"],
        implicit=[packer],
        description="KEY signing/rsa-untrusted.pem",
    )
    install(
        b, "/examples/probes/rsa-untrusted.pem", b.out / "signing/rsa-untrusted.pem"
    )


# doomgeneric's engine, built unmodified from the subtree: its Makefile's
# SRC_DOOM list without the X11 platform file. examples/c/doom/doom_wasmos.c is
# the WASMOS platform layer that completes it.
DOOM_ENGINE = [
    "dummy",
    "am_map",
    "doomdef",
    "doomstat",
    "dstrings",
    "d_event",
    "d_items",
    "d_iwad",
    "d_loop",
    "d_main",
    "d_mode",
    "d_net",
    "f_finale",
    "f_wipe",
    "g_game",
    "hu_lib",
    "hu_stuff",
    "info",
    "i_cdmus",
    "i_endoom",
    "i_joystick",
    "i_scale",
    "i_sound",
    "i_system",
    "i_timer",
    "memio",
    "mus2mid",
    "m_argv",
    "m_bbox",
    "m_cheat",
    "m_config",
    "m_controls",
    "m_fixed",
    "m_menu",
    "m_misc",
    "m_random",
    "p_ceilng",
    "p_doors",
    "p_enemy",
    "p_floor",
    "p_inter",
    "p_lights",
    "p_map",
    "p_maputl",
    "p_mobj",
    "p_plats",
    "p_pspr",
    "p_saveg",
    "p_setup",
    "p_sight",
    "p_spec",
    "p_switch",
    "p_telept",
    "p_tick",
    "p_user",
    "r_bsp",
    "r_data",
    "r_draw",
    "r_main",
    "r_plane",
    "r_segs",
    "r_sky",
    "r_things",
    "sha1",
    "sounds",
    "statdump",
    "st_lib",
    "st_stuff",
    "s_sound",
    "tables",
    "v_video",
    "wi_stuff",
    "w_checksum",
    "w_file",
    "w_main",
    "w_wad",
    "z_zone",
    "w_file_stdc",
    "i_input",
    "i_video",
    "doomgeneric",
]


def _doom(b):
    engine = b.root / "libs/doomgeneric/doomgeneric"
    # OPL music: chocolate-doom's OPL music driver and MIDI file reader, its
    # OPL callback queue, and the Nuked-OPL3 emulator, all unmodified. Their
    # own headers are found beside them, so they compile against
    # chocolate-doom's declarations and link with doomgeneric's engine
    # (doom_opl.c supplies the OPL library and the helpers the engine lacks).
    chocolate = b.root / "libs/chocolate-doom"
    nuked = b.root / "libs/nuked-opl3"
    wap = guest(
        b,
        "doom",
        [
            b.src("doom/doom_wasmos.c"),
            b.src("doom/doom_sound.c"),
            b.src("doom/doom_opl.c"),
            *(engine / f"{name}.c" for name in DOOM_ENGINE),
            chocolate / "src/i_oplmusic.c",
            chocolate / "src/midifile.c",
            chocolate / "opl/opl_queue.c",
            nuked / "opl3.c",
        ],
        manifest=b.src("doom/linker.metadata"),
        # -O2 over the SDK's -Oz: the renderer is the hot path. The engine is
        # 1990s C and is compiled as it is, so its warnings are not this
        # build's to fix.
        flags=[
            f"-I{b.src('doom/compat')}",
            f"-I{engine}",
            f"-I{chocolate / 'opl'}",
            f"-I{nuked}",
            # Sound effects through the audio service (doom_sound.c supplies
            # DG_sound_module and DG_music_module); the engine's i_sound.c
            # includes <SDL_mixer.h> under it, which compat/ answers.
            "-DFEATURE_SOUND",
            "-O2",
            "-w",
            f'-DDOOM_DEFAULT_IWAD="{doom_default_iwad(b.cfg)}"',
        ],
        # The engine's I_AtExit calls go through the port, which replaces an
        # exit function whose type does not match the call (doom_wasmos.c,
        # __wrap_I_AtExit).
        libs=["-Wl,--wrap=I_AtExit"],
    )
    install(b, "/examples/apps/doom.wap", wap)


def build(b):
    with b.component(switch("doom")) as c:
        _doom(c)
    # chardev_client ships as /examples/probes/chardevc.wap, the copy the
    # shell runs, and is also embedded in the kernel image as a blob of its
    # bytecode; the boot runs the initfs copy (scripts/system/sysinit.rc).
    wap = guest(
        b,
        "chardev_client",
        [b.src("chardev_client/chardev_client.c")],
        manifest=b.src("chardev_client/linker.metadata"),
    )
    install(b, "/examples/probes/chardevc.wap", wap)
    b.exports.setdefault("kernel.blobs", []).append(
        kernel_blob(b, "chardev_client.wasm")
    )
    with b.component(switch("aot_probe")) as c:
        _aot_probe(c)
    with b.component(switch("unknown_hostcall")) as c:
        _unknown_hostcall(c)
    with b.component(switch("startfn_probe")) as c:
        _startfn_probe(c)
    with b.component(switch("builtin_probe")) as c:
        _builtin_probe(c)
    with b.component(switch("big_probe")) as c:
        _big_probe(c)
    with b.component(switch("hello")) as c:
        _simple(
            c,
            "hello_c",
            "hello/hello_c.c",
            "hello/linker.metadata",
            folder="/examples/hello",
        )
    with b.component(switch("launch_probe")) as c:
        # An app with an [app] launcher, listed and started through the
        # workbench's catalog (tests/test_workbench_apps.py). It and its
        # registry fixtures are in /examples/apps, a directory of the app
        # registry's search path, which /examples/probes is not.
        _simple(c, "launch_probe", folder="/examples/apps")
        _registry_fixtures(c)
    with b.component(switch("entry_status")) as c:
        # A module whose `initialize` entry returns a failure code instead of
        # calling proc_exit; the code is its exit status
        # (tests/test_entry_status.py).
        _simple(c, "entry_status")
    with b.component(switch("net_tcp_echo")) as c:
        wap = guest(
            c,
            "net_tcp_echo",
            [c.src("net_tcp_echo/net_tcp_echo.c")],
            manifest=c.src("net_tcp_echo/linker.metadata"),
        )
        install(c, "/examples/probes/net_tcp_echo.wap", wap)
    with b.component(switch("atomics_smoke")) as c:
        # Built with the WebAssembly atomics feature: the module exists to run
        # the 0xFE atomic loads and stores (8, 16 and 32 bit).
        _simple(c, "atomics_smoke", flags=["-matomics"])
    with b.component(switch("atomic_probe")) as c:
        # Built with the WebAssembly atomics feature: C11 <stdatomic.h>
        # read-modify-writes compile to the 0xFE atomic.rmw and cmpxchg opcodes.
        _simple(c, "atomic_probe", flags=["-matomics"])
        # The same module with an aarch64 AOT binary compiled for ARMv8.1 LSE,
        # which its record says it requires: a kernel whose CPUs lack LSE, or
        # that is built without WASMOS_WARP_ARM64_LSE, compiles it at load
        # (tests/test_warp_lse_aot.py).
        wap = pack(
            c,
            "atomic_probe_lse",
            "atomic_probe.wasm",
            c.src("atomic_probe/atomic_probe_lse.metadata"),
            aot_cpu_features={"aarch64": "lse"},
        )
        install(c, "/examples/probes/atomic_probe_lse.wap", wap)
    with b.component(switch("crypto_smoke")) as c:
        # An app using the SDK's Monocypher library.
        _simple(
            c,
            "crypto_smoke",
            flags=c.exports["monocypher"]["include"],
            libs=["-lmonocypher"],
        )
    with b.component(switch("priv_probe")) as c:
        _simple(c, "priv_probe")
        _priv_fixtures(c)
    with b.component(switch("trust_fixtures")) as c:
        _trust_fixtures(c)
    with b.component(switch("spaces")) as c:
        # One source, two packages: the space requests and the shell's window
        # flags with and without system.control, which they require.
        _simple(c, "spaces", libs=["-lui"])
        _simple(
            c,
            "spaces_unprivileged",
            "spaces/spaces.c",
            "spaces/unprivileged.metadata",
            libs=["-lui"],
        )
    with b.component(switch("trunc_sat")) as c:
        # The saturating conversions, emitted as their own opcodes: the SDK
        # builds with -mno-nontrapping-fptoint, and this module turns them
        # back on.
        _simple(c, "trunc_sat", flags=["-mnontrapping-fptoint"])
    with b.component(switch("dylink_probe")) as c:
        _dylink_probe(c)
    with b.component(switch("dlopen_probe")) as c:
        _dlopen_probe(c)
    with b.component(switch("native_probe")) as c:
        _native_probe(c)
    with b.component(switch("libtls_probe")) as c:
        # Known-answer tests of libtls.wlp's crypto API, a -pie module that
        # takes the library from the sysroot (-ltls).
        _simple(c, "libtls_probe", pie=True, libs=["-ltls"])
    with b.component(switch("libz_probe")) as c:
        # Checks of libz.wlp and the zlib API it exports, a -pie module that
        # takes the library from the sysroot (-lz). Its zlib.h is generated
        # (src/libz/BUILD.py), so the compile database names its directory.
        zlib = b.exports.get("zlib", {})
        _simple(c, "libz_probe", flags=zlib.get("include", []), pie=True, libs=["-lz"])
    with b.component(switch("libzstd_probe")) as c:
        # Checks of libzstd.wlp and the zstd API it exports, a -pie module
        # that takes the library from the sysroot (-lzstd).
        zstd = b.exports.get("zstd", {})
        _simple(
            c, "libzstd_probe", flags=zstd.get("include", []), pie=True, libs=["-lzstd"]
        )
    with b.component(switch("libbz2_probe")) as c:
        # Checks of libbz2.wlp and the libbzip2 API it exports, a -pie module
        # that takes the library from the sysroot (-lbz2).
        bzip2 = b.exports.get("bzip2", {})
        _simple(
            c, "libbz2_probe", flags=bzip2.get("include", []), pie=True, libs=["-lbz2"]
        )
    with b.component(switch("liblzma_probe")) as c:
        # Checks of liblzma.wlp and the liblzma API it exports, a -pie module
        # that takes the library from the sysroot (-llzma).
        lzma = b.exports.get("lzma", {})
        _simple(
            c, "liblzma_probe", flags=lzma.get("include", []), pie=True, libs=["-llzma"]
        )
    with b.component(switch("libcompress_probe")) as c:
        # Checks of libcompress.wlp's streams and zip archives, a -pie module
        # that takes the library from the sysroot (-lcompress); the codec
        # libraries come with it (its NEEDED list).
        _simple(c, "libcompress_probe", pie=True, libs=["-lcompress"])
    with b.component(switch("libvector_probe")) as c:
        # Checks of libvector.wlp's API and a scene rendered with it, a -pie
        # module that takes the library from the sysroot (-lvector).
        _simple(c, "libvector_probe", pie=True, libs=["-lvector"])
    with b.component(switch("vello_anim")) as c:
        # The Vello playground's welcome scene, rendered by libvector.wlp and
        # animated in a libui window: a -pie module whose link set is
        # libc.wlp, libui.wlp and libvector.wlp.
        wap = guest(
            c,
            "vello_anim",
            [c.src("vello_anim/vello_anim.c"), c.src("vello_anim/vello_scene.c")],
            manifest=c.src("vello_anim/linker.metadata"),
            libs=["-lui", "-lvector"],
            pie=True,
        )
        install(c, "/examples/probes/vello_anim.wap", wap)
    with b.component(switch("libtls_client")) as c:
        # An HTTPS GET through libtls.wlp's TLS client over a net-stack TCP
        # socket (tests/test_libtls_client_e2e.py).
        _simple(c, "libtls_client", pie=True, libs=["-ltls"])
    with b.component(switch("native_ring3_probe")) as c:
        _native_ring3_probe(c)
    with b.component(switch("dylink_c")) as c:
        # A fixed-layout main module that takes libc.wlp in place of libc.a
        # (docs/architecture/41-dynamic-libraries.md, "Consumers in Other
        # Languages").
        _simple(c, "dylink_c")
    with b.component(switch("memtrace_probe")) as c:
        # The copy trace's host calls and a workload of known copies, through
        # libc.a and through libc.wlp (tests/test_mem_trace.py).
        _simple(c, "memtrace_probe")
        _simple(
            c,
            "memtrace_probe_pie",
            source="memtrace_probe/memtrace_probe.c",
            manifest="memtrace_probe/pie.metadata",
            pie=True,
        )
    with b.component(switch("mem_probe")) as c:
        # libc's memory functions checked, and a copy workload for the
        # kernel's copy trace, inside the program's module (libc.a) and across
        # into libc.wlp (tests/test_mem_probe.py).
        _simple(c, "mem_probe")
        _simple(
            c,
            "mem_probe_pie",
            source="mem_probe/mem_probe.c",
            manifest="mem_probe/pie.metadata",
            pie=True,
        )
    with b.component(switch("malloc_probe")) as c:
        # libc's allocator returns max_align_t-aligned blocks, in the
        # program's own libc.a and in libc.wlp (tests/test_malloc_probe.py).
        _simple(c, "malloc_probe")
        _simple(
            c,
            "malloc_probe_pie",
            source="malloc_probe/malloc_probe.c",
            manifest="malloc_probe/pie.metadata",
            pie=True,
        )
    with b.component(switch("libc_files")) as c:
        # A fixed-layout main module whose only library is libc.wlp, which
        # carries the service runtime its file calls run on.
        _simple(c, "libc_files")
    for name in SIMPLE:
        if name in UNSWITCHED:
            _simple(b, name)
        elif name != "priv_probe":
            with b.component(switch(name)) as c:
                folder = "apps" if name in APPS else "/examples/probes"
                _simple(c, name, libs=LIBS.get(name, ()), folder=folder)


def _simple(
    b,
    name,
    source=None,
    manifest=None,
    flags=(),
    libs=(),
    pie=False,
    folder="/examples/probes",
):
    """Example `name` from <name>/<name>.c and <name>/linker.metadata, staged
    as <folder>/<name>.wap (an install() destination); `pie` builds it
    position-independent (guest())."""
    wap = guest(
        b,
        name,
        [b.src(source or f"{name}/{name}.c")],
        manifest=b.src(manifest or f"{name}/linker.metadata"),
        flags=list(flags),
        libs=list(libs),
        pie=pie,
    )
    install(b, f"{folder}/{name}.wap", wap)


def _native_ring3_probe(b):
    # A ring-3 native service with nothing but the wasmos_driver_api_t the
    # libsys_native start file builds to work with (tests/test_native_ring3.py).
    objs = b.toolchain("native").compile(
        [b.src("native_ring3_probe/native_ring3_probe.c")],
        flags=[
            "-ffreestanding",
            "-fno-builtin",
            "-fno-stack-protector",
            "-fno-delete-null-pointer-checks",
            *NATIVE_RING3_CFLAGS,
            "-O2",
            "-Wall",
            "-Wextra",
            "-Werror",
            f"-I{b.root / 'src/drivers/include'}",
            f"-I{b.root / 'abi/generated/c'}",
        ],
        subdir="obj/native_ring3_probe",
    )
    wap = native(
        b,
        "native_ring3_probe",
        objs,
        entry="initialize",
        manifest=b.src("native_ring3_probe/linker.metadata"),
        ring3=True,
    )
    install(b, "/examples/probes/r3probe.wap", wap)
    # The same source for the ring-0 loader with only its fb-gate and hold
    # modes (PROBE_RING0): the image the ring-0 table's framebuffer gate is
    # tested with (#762).
    # TODO(#175): goes with the ring-0 loader in the last phase.
    objs = b.toolchain("native").compile(
        [b.src("native_ring3_probe/native_ring3_probe.c")],
        flags=[
            "-DPROBE_RING0",
            "-ffreestanding",
            "-fno-builtin",
            "-fno-stack-protector",
            "-fno-delete-null-pointer-checks",
            "-fno-pic",
            "-fno-pie",
            "-O2",
            "-Wall",
            "-Wextra",
            "-Werror",
            f"-I{b.root / 'src/drivers/include'}",
            f"-I{b.root / 'abi/generated/c'}",
        ],
        subdir="obj/native_ring0_probe",
    )
    wap = native(
        b,
        "native_ring0_probe",
        objs,
        entry="initialize",
        manifest=b.src("native_ring3_probe/r0probe.metadata"),
    )
    install(b, "/examples/probes/r0probe.wap", wap)
    # The same ring-0 image packed unsigned and signed with the build's app key
    # (a publisher's) for tests/test_signed_packages.py: the kernel runs a
    # ring-0 native image only when the system key signed it (#838), so both are
    # refused at spawn.
    for image, sign in (("r0unsig", False), ("r0pub", b.exports["signing.app_seed"])):
        wap = pack(
            b,
            f"native_ring0_{image}",
            "native_ring0_probe.elf",
            b.src("native_ring3_probe/r0probe.metadata"),
            aot=False,
            sign=sign,
        )
        install(b, f"/examples/probes/{image}.wap", wap)


def _dylink_probe(b):
    # A library staged in the examples volume's library directory, which the
    # loader searches after the system's and /user/lib (doc 41, "Naming and
    # Search"), and a fixed-layout main module that names it in its manifest
    # (docs/architecture/41-dynamic-libraries.md).
    wlp = guest(
        b,
        "libdlprobe",
        [b.src("dylink_probe/libdlprobe.c")],
        manifest=b.src("dylink_probe/lib.metadata"),
        shared=True,
    )
    install(b, "/examples/lib/libdlprobe.wlp", wlp)
    _simple(b, "dylink_probe")
    # A fixed-layout main module whose manifest names no library: a link set
    # of one module.
    _simple(b, "dylink_alone")
    # Position-independent main modules that take the C library and the
    # service runtime from libc.wlp and the toolkit from libui.wlp.
    _simple(b, "libc_pie", pie=True)
    _simple(b, "runtime_pie", pie=True)
    _simple(b, "libui_pie", pie=True, libs=["-lui"])
    # A position-independent main module linking the position-independent
    # nanosvg, TinyVG and Monocypher archives (lib/pic).
    _simple(b, "pic_libs_pie", pie=True, libs=["-ltinyvg", "-lnanosvg", "-lmonocypher"])


def _dlopen_probe(b):
    # A position-independent main module that loads libraries while it runs
    # (docs/architecture/41-dynamic-libraries.md, "dlopen"): libdla.wlp, by
    # path, which needs libdlb.wlp, and libdlc.wlp, by name through the search
    # directories, whose unresolved import dlopen refuses. All of them are in
    # /examples/lib: libdlb.wlp stays beside libdla.wlp, the directory a
    # NEEDED name of a library dlopened by path is looked for in last.
    libdlb = guest(
        b,
        "libdlb",
        [b.src("dlopen_probe/libdlb.c")],
        manifest=b.src("dlopen_probe/libdlb.metadata"),
        shared=True,
    )
    install(b, "/examples/lib/libdlb.wlp", libdlb)
    libdla = guest(
        b,
        "libdla",
        [b.src("dlopen_probe/libdla.c")],
        manifest=b.src("dlopen_probe/libdla.metadata"),
        shared=True,
        libs=[library_stub("libdlb")],
    )
    install(b, "/examples/lib/libdla.wlp", libdla)
    libdlc = guest(
        b,
        "libdlc",
        [b.src("dlopen_probe/libdlc.c")],
        manifest=b.src("dlopen_probe/libdlc.metadata"),
        shared=True,
    )
    install(b, "/examples/lib/libdlc.wlp", libdlc)
    # Two libraries whose data segment lies outside the data block dl_load
    # gives them, hand-assembled (make_bad_library.py) and packed unsigned, as
    # anyone may: dl_load must refuse both (tests/test_library_ro_window.py).
    make = b.src("dlopen_probe/make_bad_library.py")
    for kind in ("abs", "long"):
        name = f"libdl{kind}"
        b.command(
            [f"dylib/{name}.wasm"],
            [b.tools["python"], make, "--kind", kind, "--output", f"dylib/{name}.wasm"],
            implicit=[make],
            description=f"GEN dylib/{name}.wasm",
        )
        wlp = pack(
            b,
            name,
            f"dylib/{name}.wasm",
            b.src(f"dlopen_probe/{name}.metadata"),
            aot=False,
            sign=False,
            ext="wlp",
        )
        install(b, f"/examples/lib/{name}.wlp", wlp)
    _simple(b, "dlopen_probe", pie=True)


def _native_probe(b):
    # A native-backed library (docs/architecture/41-dynamic-libraries.md,
    # "Native-Backed Libraries") and a position-independent main module that
    # calls it. The library is packed twice from one facade and one payload:
    # libnbprobe.wlp with the facade's AOT binary, which the main module
    # needs, and libnbprobej.wlp without one, which it loads with dlopen.
    gen = b.root / "abi/generated/nlib/nbprobe"
    payload = native_payload(
        b,
        "libnbprobe",
        [b.src("native_probe/nbprobe_native.c"), gen / "nbprobe_native.c"],
        flags=[f"-I{gen}"],
    )
    facade = [gen / "nbprobe_facade.c", b.root / "src/libnbridge/facade/nlib_facade.c"]
    for name, manifest, aot in (
        ("libnbprobe", "native_probe/lib.metadata", None),
        ("libnbprobej", "native_probe/libj.metadata", False),
    ):
        wlp = guest(
            b,
            name,
            facade,
            manifest=b.src(manifest),
            flags=[f"-I{gen}"],
            shared=True,
            aot=aot,
            native=payload,
        )
        install(b, f"/examples/lib/{name}.wlp", wlp)
    wap = guest(
        b,
        "native_probe",
        [b.src("native_probe/native_probe.c")],
        manifest=b.src("native_probe/linker.metadata"),
        flags=[f"-I{gen}"],
        libs=[library_stub("libnbprobe")],
        pie=True,
    )
    install(b, "/examples/probes/native_probe.wap", wap)


def _aot_probe(b):
    # One module packed four ways for tests/test_warp_aot.py: signed with an
    # AOT binary for every architecture; signed with binaries only for the
    # architectures other than the tree's; unsigned, with the tree's own; and
    # signed with a key the kernel does not trust.
    wap = guest(
        b,
        "aot_fat",
        [b.src("aot_probe/aot_probe.c")],
        manifest=b.src("aot_probe/linker.metadata"),
    )
    install(b, "/examples/probes/aotfat.wap", wap)
    if wap is None:
        return
    probe = "aot_fat.wasm"
    wap = pack(
        b, "aot_foreign", probe, b.src("aot_probe/foreign.metadata"), aot="foreign"
    )
    install(b, "/examples/probes/aotforgn.wap", wap)
    wap = pack(
        b,
        "aot_unsigned",
        probe,
        b.src("aot_probe/unsigned.metadata"),
        aot=True,
        sign=False,
    )
    install(b, "/examples/probes/aotunsig.wap", wap)
    # Signed by the build's key, but its AOT record names a host-call table
    # this kernel does not have: the kernel must run it from the bytecode.
    wap = pack(
        b,
        "aot_stale",
        probe,
        b.src("aot_probe/stale.metadata"),
        aot=True,
        hostcall_abi=0x0BADAB10,
    )
    install(b, "/examples/probes/aotstale.wap", wap)
    # Signed, but with a key this kernel does not trust: a fixed test seed,
    # not a secret. The kernel must refuse to start it.
    b.write_file("signing/untrusted-test-seed.hex", "5a" * 32 + "\n")
    wap = pack(
        b,
        "aot_untrusted",
        probe,
        b.src("aot_probe/untrusted.metadata"),
        aot=True,
        sign=b.out / "signing/untrusted-test-seed.hex",
    )
    install(b, "/examples/probes/aotuntru.wap", wap)


def _unknown_hostcall(b):
    # A package importing a host call no kernel provides, for
    # tests/test_unknown_hostcall.py: the kernel refuses it at spawn. Never
    # AOT-compiled -- warp_aot refuses the unknown import at build time.
    wap = guest(
        b,
        "unknown_hostcall",
        [b.src("unknown_hostcall/unknown_hostcall.c")],
        manifest=b.src("unknown_hostcall/linker.metadata"),
        aot=False,
    )
    install(b, "/examples/probes/badimprt.wap", wap)


def _startfn_probe(b):
    # Packages whose wasm start function is one of startfn_probe.c's exports
    # (tests/test_start_function.py): a static module per start function, and
    # a position-independent main module, which starts as a dylink.0 link set,
    # per trapping one. The start section is written after the link
    # (scripts/wasm_set_start.py); the packages run from JIT code.
    set_start = b.root / "scripts/wasm_set_start.py"
    manifest = b.src("startfn_probe/linker.metadata")
    variants = (
        ("startfn_probe", False, ("unreachable", "divide", "recurse", "ok")),
        ("startfn_pie", True, ("unreachable", "divide", "recurse")),
    )
    for core, pie, starts in variants:
        if (
            guest(
                b,
                core,
                [b.src("startfn_probe/startfn_probe.c")],
                manifest=manifest,
                aot=False,
                pie=pie,
            )
            is None
        ):
            return
        for start in starts:
            name = f"{core}_{start}"
            b.command(
                [f"{name}.wasm"],
                [
                    b.tools["python"],
                    set_start,
                    f"{core}.wasm",
                    f"{name}.wasm",
                    f"startfn_{start}",
                ],
                inputs=[f"{core}.wasm"],
                implicit=[set_start],
                description=f"START {name}.wasm",
            )
            wap = pack(b, name, f"{name}.wasm", manifest, aot=False)
            install(b, f"/examples/probes/{name}.wap", wap)
    # A library per start function of libstartfn.c, which startfn_dlopen, a
    # position-independent main module, loads with dlopen (doc 41, "dlopen"):
    # JIT code for each, and the returning one also from AOT code.
    lib_manifest = b.src("startfn_probe/libstartfn.metadata")
    lib = guest(
        b,
        "libstartfn",
        [b.src("startfn_probe/libstartfn.c")],
        manifest=lib_manifest,
        shared=True,
    )
    if lib is None:
        return
    for start, aot in (
        ("unreachable", False),
        ("divide", False),
        ("recurse", False),
        ("ok", False),
        ("ok", True),
    ):
        name = f"libstartfn_{start}" + ("_aot" if aot else "")
        b.command(
            [f"{name}.wasm"],
            [
                b.tools["python"],
                set_start,
                library_stub("libstartfn"),
                f"{name}.wasm",
                f"startfn_lib_{start}",
            ],
            inputs=[library_stub("libstartfn")],
            implicit=[set_start],
            description=f"START {name}.wasm",
        )
        wlp = pack(b, name, f"{name}.wasm", lib_manifest, aot=aot, ext="wlp")
        install(b, f"/examples/lib/{name}.wlp", wlp)
    _simple(
        b,
        "startfn_dlopen",
        source="startfn_probe/startfn_dlopen.c",
        manifest="startfn_probe/startfn_dlopen.metadata",
        pie=True,
    )


def _builtin_probe(b):
    # WARP's own "builtin" imports: one it provides (admitted) and one it does
    # not (refused at spawn).
    for variant, image in (("ok", "bltinok"), ("bad", "bltinbad")):
        wap = guest(
            b,
            f"builtin_{variant}",
            [b.src(f"builtin_probe/builtin_{variant}.c")],
            manifest=b.src(f"builtin_probe/{variant}.metadata"),
            aot=False,
        )
        install(b, f"/examples/probes/{image}.wap", wap)


def _big_probe(b):
    # A package larger than one transfer buffer for
    # tests/test_spawn_large_module.py: the probe's wasm padded with a 4.5 MiB
    # custom section, which the loader has to read in several chunks.
    core = guest(
        b,
        "big_probe_core",
        [b.src("big_probe/big_probe.c")],
        manifest=b.src("big_probe/linker.metadata"),
    )
    if core is None:
        return
    pad = b.root / "scripts/wasm_custom_pad.py"
    b.command(
        ["big_probe.wasm"],
        [b.tools["python"], pad, "big_probe_core.wasm", "big_probe.wasm", 4718592],
        inputs=["big_probe_core.wasm"],
        implicit=[pad],
        description="PAD big_probe.wasm",
    )
    wap = pack(b, "big_probe", "big_probe.wasm", b.src("big_probe/linker.metadata"))
    install(b, "/examples/probes/bigprobe.wap", wap)


def _priv_fixtures(b):
    # priv_probe's bytecode packed three more ways for the signature policy
    # (tests/test_signed_packages.py): without a signature; signed and then
    # altered by one byte in its payload, so the signature no longer matches;
    # and signed with the build's app key.
    probe_wasm = "priv_probe.wasm"
    unsigned = pack(
        b,
        "priv_unsigned",
        probe_wasm,
        b.src("priv_probe/linker.metadata"),
        aot=False,
        sign=False,
    )
    install(b, "/examples/probes/priv_unsigned.wap", unsigned)
    signed = pack(
        b, "priv_resigned", probe_wasm, b.src("priv_probe/linker.metadata"), aot=False
    )
    tamper = b.root / "scripts/tamper_byte.py"
    b.command(
        ["priv_tampered.wap"],
        [b.tools["python"], tamper, signed, "priv_tampered.wap"],
        inputs=[signed],
        implicit=[tamper],
        description="TAMPER priv_tampered.wap",
    )
    install(b, "/examples/probes/priv_tampered.wap", "priv_tampered.wap")
    # Signed with the build's app key: trusted, but a publisher's, so its
    # svc.control is refused while it still starts.
    publisher = pack(
        b,
        "priv_publisher",
        probe_wasm,
        b.src("priv_probe/linker.metadata"),
        aot=False,
        sign=b.exports["signing.app_seed"],
    )
    install(b, "/examples/probes/priv_publisher.wap", publisher)
    if b.cfg.get("WASMOS_TEST_SIGNING_KEYS", True):
        _rsa_test_fixtures(b, probe_wasm)


def _registry_fixtures(b):
    # The launch probe packed two more ways for the app registry
    # (tests/test_app_registry.py): unsigned, under the signed media player's name,
    # which the registry must not let it show under; and signed, then altered
    # by one byte, which the registry lists as invalid.
    probe_wasm = "launch_probe.wasm"
    unsigned = pack(
        b,
        "reg_unsigned",
        probe_wasm,
        b.src("launch_probe/registry_unsigned.metadata"),
        aot=False,
        sign=False,
    )
    install(b, "/examples/apps/reg_unsigned.wap", unsigned)
    # Unsigned and declaring svc.control: the workbench asks before starting it
    # for another process, and says it is unverified
    # (tests/test_workbench_launch_confirm.py).
    privileged = pack(
        b,
        "reg_privileged",
        probe_wasm,
        b.src("launch_probe/registry_privileged.metadata"),
        aot=False,
        sign=False,
    )
    install(b, "/examples/apps/reg_privileged.wap", privileged)
    signed = pack(
        b,
        "reg_signed",
        probe_wasm,
        b.src("launch_probe/registry_altered.metadata"),
        aot=False,
    )
    tamper = b.root / "scripts/tamper_byte.py"
    b.command(
        ["reg_altered.wap"],
        [b.tools["python"], tamper, signed, "reg_altered.wap"],
        inputs=[signed],
        implicit=[tamper],
        description="TAMPER reg_altered.wap",
    )
    install(b, "/examples/apps/reg_altered.wap", "reg_altered.wap")


def _trust_fixtures(b):
    # The "start anyway" fixtures (tests/test_trust.py): hello_c signed with
    # the untrusted Ed25519 test seed, which `trust allow` lets start, and the
    # trust utility without keyring.admin, whose requests the keyring refuses.
    # The untrusted RSA key's public half, which `trust add-key` adds, comes
    # with the RSA test keys (_rsa_test_fixtures).
    b.write_file("signing/untrusted-test-seed.hex", "5a" * 32 + "\n")
    wap = pack(
        b,
        "hello_untrusted",
        "hello_c.wasm",
        b.src("trust_fixtures/hello_untrusted.metadata"),
        aot=False,
        sign=b.out / "signing/untrusted-test-seed.hex",
    )
    install(b, "/examples/probes/hello_untrusted.wap", wap)
    # The trust utility's module under a manifest without the admin
    # capability; it exists only with the utility (src/utils/trust).
    with b.component("WASMOS_UTIL_TRUST") as c:
        wap = pack(
            c,
            "trust_noadmin",
            "trust.wasm",
            c.src("trust_fixtures/trust_noadmin.metadata"),
            aot=False,
        )
        install(c, "/examples/probes/trust_noadmin.wap", wap)
    # The pkg utility's module under a manifest without apps.install, whose
    # INSTALL and REMOVE requests the app registry refuses
    # (tests/test_pkg_install.py); it exists only with the utility (src/utils/pkg).
    with b.component("WASMOS_UTIL_PKG") as c:
        wap = pack(
            c,
            "pkg_noinstall",
            "pkg.wasm",
            c.src("pkg_fixtures/pkg_noinstall.metadata"),
            aot=False,
        )
        install(c, "/examples/probes/pkg_noinstall.wap", wap)
    # The keymap utility's module under a manifest without keymap.set, whose
    # VT_IPC_SET_KEYMAP_REQ the vt refuses (tests/test_keymap.py); it exists
    # only with the utility (src/utils/keymap).
    with b.component("WASMOS_UTIL_KEYMAP") as c:
        wap = pack(
            c,
            "keymap_noset",
            "keymap.wasm",
            c.src("keymap_fixtures/keymap_noset.metadata"),
            aot=False,
        )
        install(c, "/examples/probes/keymap_noset.wap", wap)
