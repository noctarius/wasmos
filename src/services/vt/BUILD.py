"""vt: service guest module."""

from wasmos_rules import guest, install

# The slot table is an idtable (src/shared), linked with the libc-heap
# allocator; see src/services/supervisor/BUILD.py for the include rules.
SHARED = [
    "list.c",
    "list_linked.c",
    "list_array_chunk.c",
    "idtable.c",
    "container_alloc_libc.c",
]

# Kconfig's "Keyboard layout" choice -> the layout file under
# scripts/system/keymaps, installed at /boot/system/keymaps.
KEYMAPS = {
    "WASMOS_KEYMAP_US": "us-qwerty",
    "WASMOS_KEYMAP_DE_NODEADKEYS": "de-nodeadkeys",
}


def build(b):
    keymap = next(
        (name for sym, name in KEYMAPS.items() if b.cfg.get(sym, False)), "us-qwerty"
    )
    shared = b.root / "src/shared"
    flags = [
        f'-DVT_KEYMAP_PATH="/boot/system/keymaps/{keymap}.kmap"',
        "-iquote",
        str(shared),
        "-iquote",
        str(b.root / "abi/generated/c"),
    ]
    wap = guest(
        b,
        "vt",
        [
            b.src("vt_main.c"),
            b.src("vt_outmux.c"),
            b.src("vt_ldisc.c"),
            b.src("vt_slots.c"),
            b.src("vt_stream.c"),
            b.src("vt_ttydev.c"),
            b.src("vt_keymap_load.c"),
            b.src("vt_sysfs.c"),
            *(shared / s for s in SHARED),
        ],
        flags=flags,
        libs=["-lterm"],
        pie=True,
    )
    install(b, "system/services/vt.wap", wap)
    install(b, "apps/vt.wap", wap)
