"""rtc_efi: the firmware clock driver (UEFI GetTime/SetTime), the efi backend
linked with the shared RTC core (src/drivers/rtc/core)."""

from wasmos_rules import guest, install

# The aarch64 "Real-time clock" choice builds this driver (src/drivers/Kconfig).
CONFIG = "WASMOS_RTC_EFI"


def build(b):
    core = b.root / "src/drivers/rtc/core"
    wap = guest(
        b,
        "rtc_efi",
        [b.src("rtc_efi.ts"), core / "rtc_core.ts", core / "rtc_time.ts"],
        lang="as",
    )
    install(b, "system/drivers/rtc_efi.wap", wap)
