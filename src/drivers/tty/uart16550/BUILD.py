"""uart16550: UART driver guest module, the uart16550 backend linked with the shared
serial core (src/drivers/tty/serial)."""

from wasmos_rules import guest, install

# The Kconfig switch that builds this driver (defined in the Kconfig beside
# this file).
CONFIG = "WASMOS_DRV_UART16550"


def build(b):
    core = b.root / "src/drivers/tty/serial"
    wap = guest(
        b,
        "uart16550",
        [
            b.src("uart16550.ts"),
            core / "serial_core.ts",
            core / "serial_name.ts",
            core / "uart.ts",
        ],
        lang="as",
    )
    install(b, "system/drivers/uart16550.wap", wap)
