"""vt: service guest module."""

import keymap_layouts
from wasmos_rules import guest, install

# The slot table is an idtable (src/shared), linked with the libc-heap
# allocator; see src/services/supervisor/BUILD.py for the include rules.
SHARED = [
    "list.c",
    "list_linked.c",
    "list_array_chunk.c",
    "idtable.c",
    "container_alloc_libc.c",
    # UTF-8 and column arithmetic of the line discipline's erase, with the
    # wcwidth libterm lays cells out with.
    "termline.c",
    "termline_wcwidth.c",
]

# The layout files scripts/gen_keymaps.py generates from XKB, each installed
# at /wasmos/system/keymaps/<name>.kmap when its Kconfig switch is on
# (scripts/system/keymaps/Kconfig, symbols from scripts/buildgen/keymap_layouts.py),
# and the licence of their data beside them.
KEYMAP_SRC = "scripts/system/keymaps"


def build(b):
    keymaps = b.root / KEYMAP_SRC
    names = [p.stem for p in b.glob("*.kmap", root=keymaps)]
    for name in names:
        on = b.cfg.get(keymap_layouts.kconfig_symbol(name), False)
        install(
            b, f"system/keymaps/{name}.kmap", keymaps / f"{name}.kmap" if on else None
        )
    install(
        b,
        "system/keymaps/COPYING.xkeyboard-config",
        keymaps / "COPYING.xkeyboard-config",
    )
    # The boot configuration (wasmos/keymap.h, VT_KEYMAP_CONFIG_PATH): shipped
    # naming no layout, so the default below applies until `keymap set --save`
    # replaces it, and so the file and its format are where a user edits them.
    # Restaging the system tree installs this copy again.
    install(b, "etc/keyboard", b.root / "scripts/system/keyboard")
    # The "Default keyboard layout" choice; a configuration with no layout
    # switched on has none, and the vt then decodes with its built-in US.
    default = next(
        (
            n
            for n in names
            if b.cfg.get(keymap_layouts.kconfig_default_symbol(n), False)
        ),
        keymap_layouts.DEFAULT_LAYOUT,
    )
    shared = b.root / "src/shared"
    flags = [
        f'-DVT_KEYMAP_DEFAULT="{default}"',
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
            b.src("vt_keymap.c"),
            b.src("vt_keymap_load.c"),
            b.src("vt_keys.c"),
            b.src("vt_sysfs.c"),
            *(shared / s for s in SHARED),
        ],
        flags=flags,
        libs=["-lterm"],
        pie=True,
    )
    install(b, "system/services/vt.wap", wap)
    install(b, "apps/vt.wap", wap)
