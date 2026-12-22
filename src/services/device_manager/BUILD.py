"""device_manager: service guest module."""

from wasmos_rules import guest, install

# The record table is an idtable (src/shared), linked with the libc-heap
# allocator. Its headers are reached by quote include only, so they cannot
# shadow the sysroot's libc headers; wasmos_status.h, which idtable.h names
# unprefixed, is the in-tree copy of the sysroot's wasmos/abi/ one.
SHARED = [
    "list.c",
    "list_linked.c",
    "list_array_chunk.c",
    "idtable.c",
    "container_alloc_libc.c",
]


def build(b):
    shared = b.root / "src/shared"
    wap = guest(
        b,
        "device_manager",
        [
            b.src("device_manager.c"),
            b.src("device_manager_records.c"),
            b.src("device_manager_rules.c"),
            b.src("device_manager_sysfs.c"),
            b.src("device_manager_unit.c"),
            *(shared / s for s in SHARED),
        ],
        flags=["-iquote", str(shared), "-iquote", str(b.root / "abi/generated/c")],
    )
    install(b, "system/services/device_manager.wap", wap)
