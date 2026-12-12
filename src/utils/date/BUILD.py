"""date: AssemblyScript system utility."""

from wasmos_rules import asc_tool, install

# The Kconfig switch that builds this utility (defined in the Kconfig beside
# this file).
CONFIG = "WASMOS_UTIL_DATE"


def build(b):
    install(
        b,
        "system/utils/date.wap",
        asc_tool(b, "date", b.src("date.ts"), "date_tool.wasm"),
    )
