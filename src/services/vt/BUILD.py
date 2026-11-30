"""vt: service guest module."""

from wasmos_rules import guest, install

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
    flags = [f'-DVT_KEYMAP_PATH="/boot/system/keymaps/{keymap}.kmap"']
    wap = guest(b, "vt", [b.src("vt_main.c"), b.src("vt_outmux.c")], flags=flags)
    install(b, "system/services/vt.wap", wap)
    install(b, "apps/vt.wap", wap)
