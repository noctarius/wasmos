"""acpi_bus: service guest module.

The ACPI namespace is evaluated by uACPI (libs/uacpi, vendored unmodified),
compiled into the module from the subtree's sources. UACPI_REDUCED_HARDWARE
leaves out the event subsystem, which would install the SCI: acpi-bus evaluates
the namespace without enabling ACPI events (docs/architecture/16).
UACPI_OVERRIDE_ATOMIC takes uACPI's atomic helpers from uacpi_atomic.h here:
its own use read-modify-write atomics, which no guest runtime implements.
tests/unit/BUILD.py builds test_acpi_enum with the same flags.
"""

from wasmos_rules import guest, install

UACPI_FLAGS = ["-DUACPI_REDUCED_HARDWARE", "-DUACPI_OVERRIDE_ATOMIC"]


def build(b):
    uacpi = b.root / "libs/uacpi"
    sources = [
        b.src("acpi_bus.c"),
        b.src("acpi_enum.c"),
        *b.glob("*.c", root=uacpi / "source"),
    ]
    flags = ["-iquote", str(b.src(".")), "-I" + str(uacpi / "include"), *UACPI_FLAGS]
    wap = guest(b, "acpi_bus", sources, flags=flags)
    install(b, "system/services/acpi_bus.wap", wap)
