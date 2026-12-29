"""appreg: the app registry service."""

from wasmos_rules import guest, install

# The Kconfig switch that builds this service (defined in the Kconfig beside
# this file).
CONFIG = "WASMOS_SVC_APPREG"


def build(b):
    # The scan, the catalog and the package probe are the workbench's: one
    # reader of the search path and of app manifests for both.
    wap = guest(
        b,
        "appreg",
        [
            b.src("appreg.c"),
            b.src("appreg_catalog.c"),
            b.src("appreg_describe.c"),
            b.src("appreg_install.c"),
            b.src("appreg_names.c"),
            b.src("appreg_waiters.c"),
            b.src("../workbench/app_catalog.c"),
            b.src("../workbench/app_scan.c"),
            b.src("../workbench/pkg_probe.c"),
        ],
        flags=[f"-I{b.src('../workbench')}"],
        # Package manifests are CBOR: wasmos/wap_meta.h, on TinyCBOR, both in
        # libcbor.a.
        libs=["-lcbor"],
    )
    install(b, "system/services/appreg.wap", wap)
