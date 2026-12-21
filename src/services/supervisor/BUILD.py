"""supervisor: service guest module."""

from wasmos_rules import guest

# The unit table is an idtable (src/shared), linked with the libc-heap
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
    guest(
        b,
        "supervisor",
        [
            b.src("supervisor.c"),
            b.src("supervisor_unit.c"),
            b.src("supervisor_sysfs.c"),
            *(shared / s for s in SHARED),
        ],
        flags=["-iquote", str(shared), "-iquote", str(b.root / "abi/generated/c")],
    )
