"""rtc: the CMOS clock driver (x86_64), the cmos backend linked with the shared
RTC core (rtc_core.ts, rtc_time.ts)."""

from wasmos_rules import guest, install

# The Kconfig switch that builds this driver (defined in the Kconfig beside
# this file).
CONFIG = "WASMOS_DRV_RTC_CMOS"


def build(b):
    core = b.root / "src/drivers/rtc/core"
    wap = guest(
        b,
        "rtc",
        [b.src("cmos.ts"), core / "rtc_core.ts", core / "rtc_time.ts"],
        lang="as",
    )
    install(b, "system/drivers/rtc.wap", wap)
