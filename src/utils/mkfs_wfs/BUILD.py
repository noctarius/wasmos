"""mkfs_wfs: system utility guest module."""

from wasmos_rules import guest, install

# The Kconfig switch that builds this utility (defined in the Kconfig beside
# this file).
CONFIG = "WASMOS_UTIL_MKFS_WFS"


def build(b):
    wap = guest(
        b,
        "mkfs_wfs",
        [
            b.src("mkfs_wfs.c"),
            b.root / "src/tools/mkfs_wfs/wfs_mkfs.c",
            b.root / "src/drivers/fs/wfs/wfs_block.c",
            b.root / "src/drivers/fs/wfs/wfs_super.c",
            b.root / "src/drivers/fs/wfs/wfs_crc32c.c",
        ],
        flags=[
            f"-I{b.dir}",
            f"-I{b.root / 'src/tools/mkfs_wfs'}",
            f"-I{b.root / 'src/drivers/fs/wfs'}",
        ],
    )
    install(b, "system/utils/mkfs.wfs.wap", wap)
