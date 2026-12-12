"""C example guest modules, each staged on the ESP under apps/."""

from wasmos_rules import doom_default_iwad, guest, install, kernel_blob, pack

# Examples laid out as <name>/<name>.c with <name>/linker.metadata.
SIMPLE = [
    "chardev_preempt",
    "console_flood",
    "console_claim_deny",
    "fs_leave_open",
    "fs_open_smoke",
    "fs_write_smoke",
    "font_probe",
    "gfx_mode",
    "gfx_smoke",
    "hostcall_refused",
    "init_smoke",
    "inv_forge",
    "irq_route_allow",
    "irq_route_deny",
    "linmem_hold",
    "linmem_host_write",
    "native_call_min",
    "native_call_smoke",
    "net_smoke",
    "net_tcp_server",
    "net_udp_echo",
    "phys_map_acpi",
    "phys_map_denied",
    "phys_map_refused",
    "priv_deputy",
    "priv_probe",
    "surface_attach",
    "surface_revoke",
    "sv_probe",
    "wfs_write_smoke",
    "window_resize_churn",
    "xfer_borrow",
    "xfer_map_alias",
    "xfer_map_churn",
]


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
        install(b, f"apps/{name}.wap", wap)
    # The untrusted key's public half, for `trust add-key` (tests/test_trust.py).
    # It is installed where packages live, not in the keyring directory.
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
    install(b, "apps/rsa-untrusted.pem", b.out / "signing/rsa-untrusted.pem")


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
    install(b, "apps/doom.wap", wap)


def build(b):
    _doom(b)
    # chardev_client ships as apps/chardevc.wap and is also embedded in the
    # kernel image as a blob of its bytecode.
    wap = guest(
        b,
        "chardev_client",
        [b.src("chardev_client/chardev_client.c")],
        manifest=b.src("chardev_client/linker.metadata"),
    )
    install(b, "apps/chardevc.wap", wap)
    b.exports.setdefault("kernel.blobs", []).append(
        kernel_blob(b, "chardev_client.wasm")
    )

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
    install(b, "apps/aotfat.wap", wap)
    if wap is not None:
        probe = "aot_fat.wasm"
        wap = pack(
            b, "aot_foreign", probe, b.src("aot_probe/foreign.metadata"), aot="foreign"
        )
        install(b, "apps/aotforgn.wap", wap)
        wap = pack(
            b,
            "aot_unsigned",
            probe,
            b.src("aot_probe/unsigned.metadata"),
            aot=True,
            sign=False,
        )
        install(b, "apps/aotunsig.wap", wap)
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
        install(b, "apps/aotstale.wap", wap)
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
        install(b, "apps/aotuntru.wap", wap)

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
    install(b, "apps/badimprt.wap", wap)
    # WARP's own "builtin" imports: one it provides (admitted on WARP, refused on
    # wasm3, which has none) and one no runtime provides.
    for variant, image in (("ok", "bltinok"), ("bad", "bltinbad")):
        wap = guest(
            b,
            f"builtin_{variant}",
            [b.src(f"builtin_probe/builtin_{variant}.c")],
            manifest=b.src(f"builtin_probe/{variant}.metadata"),
            aot=False,
        )
        install(b, f"apps/{image}.wap", wap)

    # A package larger than one transfer buffer for
    # tests/test_spawn_large_module.py: the probe's wasm padded with a 4.5 MiB
    # custom section, which the loader has to read in several chunks.
    core = guest(
        b,
        "big_probe_core",
        [b.src("big_probe/big_probe.c")],
        manifest=b.src("big_probe/linker.metadata"),
    )
    if core is not None:
        pad = b.root / "scripts/wasm_custom_pad.py"
        b.command(
            ["big_probe.wasm"],
            [b.tools["python"], pad, "big_probe_core.wasm", "big_probe.wasm", 4718592],
            inputs=["big_probe_core.wasm"],
            implicit=[pad],
            description="PAD big_probe.wasm",
        )
        wap = pack(b, "big_probe", "big_probe.wasm", b.src("big_probe/linker.metadata"))
        install(b, "apps/bigprobe.wap", wap)

    wap = guest(
        b,
        "hello_c",
        [b.src("hello/hello_c.c")],
        manifest=b.src("hello/linker.metadata"),
    )
    install(b, "apps/hello_c.wap", wap)

    # An app with an [app] launcher, listed and started through the workbench's
    # catalog (tests/test_workbench_apps.py).
    wap = guest(
        b,
        "launch_probe",
        [b.src("launch_probe/launch_probe.c")],
        manifest=b.src("launch_probe/linker.metadata"),
    )
    install(b, "apps/launch_probe.wap", wap)

    # A module whose `initialize` entry returns a failure code instead of
    # calling proc_exit; the code is its exit status (tests/test_entry_status.py).
    wap = guest(
        b,
        "entry_status",
        [b.src("entry_status/entry_status.c")],
        manifest=b.src("entry_status/linker.metadata"),
    )
    install(b, "apps/entry_status.wap", wap)

    wap = guest(
        b,
        "net_tcp_echo",
        [
            b.src("net_tcp_echo/net_tcp_echo.c"),
            b.root / "src/libsys/wasm/ipc_future_wasm.c",
        ],
        manifest=b.src("net_tcp_echo/linker.metadata"),
    )
    install(b, "apps/net_tcp_echo.wap", wap)

    # Built with the WebAssembly atomics feature: the module exists to run the
    # 0xFE atomic loads and stores (8, 16 and 32 bit) on both runtimes.
    wap = guest(
        b,
        "atomics_smoke",
        [b.src("atomics_smoke/atomics_smoke.c")],
        manifest=b.src("atomics_smoke/linker.metadata"),
        flags=["-matomics"],
    )
    install(b, "apps/atomics_smoke.wap", wap)

    # An app using the SDK's Monocypher library.
    wap = guest(
        b,
        "crypto_smoke",
        [b.src("crypto_smoke/crypto_smoke.c")],
        manifest=b.src("crypto_smoke/linker.metadata"),
        flags=b.exports["monocypher"]["include"],
        libs=["-lmonocypher"],
    )
    install(b, "apps/crypto_smoke.wap", wap)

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
    install(b, "apps/priv_unsigned.wap", unsigned)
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
    install(b, "apps/priv_tampered.wap", "priv_tampered.wap")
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
    install(b, "apps/priv_publisher.wap", publisher)

    if b.cfg.get("WASMOS_TEST_SIGNING_KEYS", True):
        _rsa_test_fixtures(b, probe_wasm)

    # The "start anyway" fixtures (tests/test_trust.py): hello_c signed with the
    # untrusted Ed25519 test seed, which `trust allow` lets start, and the trust
    # utility without keyring.admin, whose requests the keyring refuses. The
    # untrusted RSA key's public half, which `trust add-key` adds, comes with the
    # RSA test keys (_rsa_test_fixtures).
    b.write_file("signing/untrusted-test-seed.hex", "5a" * 32 + "\n")
    wap = pack(
        b,
        "hello_untrusted",
        "hello_c.wasm",
        b.src("trust_fixtures/hello_untrusted.metadata"),
        aot=False,
        sign=b.out / "signing/untrusted-test-seed.hex",
    )
    install(b, "apps/hello_untrusted.wap", wap)
    # The trust utility's module under a manifest without the admin
    # capability; it exists only with the utility (src/utils/trust).
    if b.cfg.WASMOS_UTIL_TRUST:
        wap = pack(
            b,
            "trust_noadmin",
            "trust.wasm",
            b.src("trust_fixtures/trust_noadmin.metadata"),
            aot=False,
        )
        install(b, "apps/trust_noadmin.wap", wap)

    # The saturating conversions, emitted as their own opcodes: the SDK builds
    # with -mno-nontrapping-fptoint, and this module turns them back on.
    wap = guest(
        b,
        "trunc_sat",
        [b.src("trunc_sat/trunc_sat.c")],
        manifest=b.src("trunc_sat/linker.metadata"),
        flags=["-mnontrapping-fptoint"],
    )
    install(b, "apps/trunc_sat.wap", wap)

    for name in SIMPLE:
        if name == "gfx_smoke" and not b.cfg.WASMOS_DEMO_APPS:
            continue
        wap = guest(
            b,
            name,
            [b.src(f"{name}/{name}.c")],
            manifest=b.src(f"{name}/linker.metadata"),
        )
        install(b, f"apps/{name}.wap", wap)
