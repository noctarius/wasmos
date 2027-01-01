"""A running process's package assets, from the process manager (#529).

The process manager keeps every process's package for the process's life and
hands an asset of it on verbatim (PROC_IPC_APP_ASSET), never decoding it:
the app manifest, or the icon the manifest names, so a process can be shown
by its app's name and icon. /examples/probes/open_probe (examples/c/open_probe)
asks for an asset of a process by name and prints the answer. The calculator
the desktop starts (examples/zig/calculator) carries a manifest naming
"Calculator" and its icon, which the packer stores as the TinyVG asset
calculator.tvg (docs/architecture/13-runtime-and-packaging.md, "App
Manifest"). A manifest's keys are sorted (deterministic CBOR), so the icon's
name comes before the display name.

The workbench names a running app's windows in its Windows menu by the
display name its package gives, with its icon, and logs
"[workbench] app <pid>: <display name> (icon)" once it has them: the
explorer, whose process is "explorer", shows as "File Explorer".
"""

import os
import re
import sys
import unittest

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
SCRIPTS = os.path.join(ROOT, "scripts")
if ROOT not in sys.path:
    sys.path.insert(0, ROOT)
if SCRIPTS not in sys.path:
    sys.path.insert(0, SCRIPTS)

from qemu_test_framework import (
    QemuSession,
    await_desktop_apps,
    default_config,
    requires_package,
)

ICON_TOO_LARGE = re.compile(
    rb"\[test\] open_probe asset calculator\.tvg "
    rb"status=proc_pm\.ASSET_TOO_LARGE format=0 size=(\d+)"
)


@requires_package("system/drivers/virtio_gpu.wap", on=("aarch64",))
@requires_package(
    "/examples/probes/open_probe.wap",
    "apps/calculator.wap",
    "system/services/workbench.wap",
    "system/utils/explorer.wap",
)
class AppAssetsTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cfg = default_config()
        # The calculator draws through the compositor, which needs a
        # framebuffer: -nographic would remove the display device.
        cfg.nographic = False
        cfg.display = "none"
        cls.session = QemuSession(cfg, timeout_s=240, echo=True)
        cls.session.start()
        cls.session.require_prompt(timeout_s=180)
        cls.session.require_boot_mount(timeout_s=120)
        await_desktop_apps(cls.session)

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            cls.session.send("halt")
            cls.session.close()

    def expect(self, start, needle, what):
        if not self.session.expect_from(start, needle, timeout_s=60):
            self.fail(
                f"{what}: {needle!r} never arrived\n--- tail ---\n{self.session.tail()}\n"
            )

    def ask(self, process, asset, room):
        return self.session.send_command(
            f"spawn /examples/probes/open_probe asset {process} {asset} {room}"
        )

    def test_a_process_manifest_is_handed_on_verbatim(self):
        start = self.ask("Calculator", "app.manifest", 4096)
        self.expect(
            start,
            re.compile(
                rb"\[test\] open_probe asset app\.manifest status=none format=1 size=[1-9]\d*"
            ),
            "the calculator's manifest was not handed on as CBOR",
        )
        self.expect(
            start,
            re.compile(
                rb"\[test\] open_probe asset text=[^\r\n]*icon[^\r\n]*calculator\.tvg"
                rb"[^\r\n]*display_name[^\r\n]*Calculator"
            ),
            "the manifest's bytes are not the calculator's",
        )

    def test_b_an_icon_too_large_for_the_room_says_its_size(self):
        start = self.ask("Calculator", "calculator.tvg", 16)
        self.expect(start, ICON_TOO_LARGE, "an icon over the room was not refused")
        size = int(ICON_TOO_LARGE.search(self.session.buf, start).group(1))
        self.assertGreater(size, 16)
        self.assertLessEqual(size, 65536, "the probe takes at most 64 KiB")
        start = self.ask("Calculator", "calculator.tvg", size)
        self.expect(
            start,
            f"[test] open_probe asset calculator.tvg status=none format=3 "
            f"size={size}".encode(),
            "the icon did not come with the room it asked for",
        )
        # TinyVG's magic, 0x72 0x56.
        self.expect(
            start, b"[test] open_probe asset text=rV", "the icon's bytes are not TinyVG"
        )

    def test_c_an_asset_the_package_lacks_is_not_found(self):
        start = self.ask("Calculator", "nope.svg", 64)
        self.expect(
            start,
            b"[test] open_probe asset nope.svg status=proc_pm.ASSET_NOT_FOUND",
            "an asset the package lacks was found",
        )

    def test_d_a_pid_without_a_package_has_no_assets(self):
        start = self.ask("no-such-process", "app.manifest", 64)
        self.expect(
            start,
            b"[test] open_probe asset app.manifest status=proc_pm.ASSET_NO_PACKAGE",
            "a pid of no process answered",
        )

    def test_e_the_workbench_names_windows_by_their_apps(self):
        start = self.session.send_command("spawn explorer /boot")
        self.expect(
            start,
            re.compile(rb"\[workbench\] app \d+: File Explorer \(icon\)"),
            "the workbench did not name the explorer's window by its app",
        )

    def test_f_a_bad_request_is_refused(self):
        """The process manager runs in ring 0 and reads the descriptor from a
        buffer the caller controls: every malformed one is refused, and it
        writes only into a buffer the caller lent it READ|WRITE."""
        cases = {
            "version": "proc_pm.ASSET_BAD_DESC",
            "noname": "proc_pm.ASSET_BAD_DESC",
            "longname": "proc_pm.ASSET_BAD_DESC",
            "namewrap": "proc_pm.ASSET_BAD_DESC",
            "datapast": "proc_pm.ASSET_BAD_DESC",
            "regionpast": "proc_pm.CALLER_FSBUF",
            "notlent": "proc_pm.CALLER_FSBUF",
            "readonly": "proc_pm.CALLER_FSBUF",
        }
        for case, status in cases.items():
            start = self.session.send_command(
                f"spawn /examples/probes/open_probe badasset {case}"
            )
            self.expect(
                start,
                f"[test] open_probe badasset {case} status={status}".encode(),
                f"the {case} request was not refused as {status}",
            )


if __name__ == "__main__":
    unittest.main()
