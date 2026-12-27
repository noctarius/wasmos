"""fs_fat: driver guest module."""

from wasmos_rules import guest, install

# The Kconfig switch that builds this driver (defined in the Kconfig beside
# this file).
CONFIG = "WASMOS_DRV_FS_FAT"


def build(b):
    common = b.root / "src/drivers/fs/common"
    wap = guest(
        b,
        "fs_fat",
        [
            b.src("fs_fat.c"),
            b.src("fat_util.c"),
            b.src("fat_block.c"),
            b.src("fat_geom.c"),
            b.src("fat_name.c"),
            b.src("fat_alloc.c"),
            b.src("fat_dir.c"),
            b.src("fat_file.c"),
            common / "fs_backend_trust.c",
        ],
        flags=[f"-I{common}"],
    )
    install(b, "system/drivers/fs_fat.wap", wap)
