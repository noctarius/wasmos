import os
import sys
import unittest

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
SCRIPTS = os.path.join(ROOT, "scripts")
if ROOT not in sys.path:
    sys.path.insert(0, ROOT)
if SCRIPTS not in sys.path:
    sys.path.insert(0, SCRIPTS)

from qemu_test_framework import QemuSession, default_config


class HelloGoTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cfg = default_config()
        cls.session = QemuSession(cfg, timeout_s=120, echo=True)
        cls.session.start()
        cls.session.require_prompt()
        cls.session.require_boot_mount()

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            cls.session.send("halt")
            cls.session.close()

    def _cmd_expect(self, cmd: str, needles: list[bytes], timeout_s: int = 20) -> None:
        start = self.session.send_command(cmd, timeout_s=timeout_s)
        for needle in needles:
            ok = self.session.expect_from(start, needle, timeout_s=timeout_s)
            if not ok:
                self.fail(
                    f"Expected output not found for '{cmd}': {needle!r}\n--- tail ---\n{self.session.tail()}\n"
                )
        ok = self.session.expect_from(start, b"wamos> ", timeout_s=timeout_s)
        if not ok:
            self.fail(
                f"Prompt not found after '{cmd}'.\n--- tail ---\n{self.session.tail()}\n"
            )

    def test_exec_hello_go(self):
        # Regression: #1173 -- the CatchGo continuation for the final stat was
        # a local of fileUnlinked, left on the Go stack after it returned; a
        # reused slot cleared it and the rejection never reached the callback,
        # so the program hung after "startup.nsh readable: true".
        self._cmd_expect("cd /examples/hello", [b"/examples/hello wamos>"])
        self._cmd_expect(
            "hello_go",
            [
                b"Hello from Go on WASMOS!",
                b"startup: pm=true argc=0",
                b"startup.nsh readable: true",
                b"long filename write: true",
                b"long filename unlink: true",
            ],
        )

    def test_the_go_runtime_is_initialised_before_main(self):
        """Regression: #684. The TinyGo runtime was never initialised: its heap
        started at address 0, inside the module's shadow stack."""
        self._cmd_expect("cd /examples/hello", [b"/examples/hello wamos>"])
        self._cmd_expect("hello_go", [b"runtime: heap=true"])

    def test_startup_contract_reaches_the_guest(self):
        """The Go port reads its startup values from the spawn-info buffer.

        It used to return the four wasmos_main entry-arg registers, which PM
        fills with zeros (pm_apply_entry_bindings), so `pm=` proves the guest can
        reach its process manager at all and the `arg:` lines prove the argv blob
        is parsed. Both are spawn-info fields; neither is reachable through the
        entry registers."""
        self._cmd_expect("cd /examples/hello", [b"/examples/hello wamos>"])
        self._cmd_expect(
            "hello_go alpha 'two words' beta",
            [
                # Regression: #537 -- the argument text was split at every
                # space in the guest, so a quoted argument arrived in pieces.
                b"startup: pm=true argc=3",
                b"arg: alpha",
                b"arg: two words",
                b"arg: beta",
            ],
        )

    def test_readdir_lists_a_directory_larger_than_one_chunk(self):
        """Regression: #627. fs.ReadDir lists the working directory through a
        buffer the guest lends fs-manager, in as many requests as the listing
        needs: 48 directories with 100-byte names are more than one 4 KiB
        chunk, and every name arrives whole, once."""
        self._cmd_expect("mkdir -p /tmp/golist627", [b"wamos>"])
        self._cmd_expect("cd /tmp/golist627", [b"/tmp/golist627 wamos>"])
        self._cmd_expect(
            "/examples/hello/hello_go listdir",
            [b"listdir: 48 entries, all present: true"],
            timeout_s=60,
        )
        self._cmd_expect("cd /", [b"/ wamos>"])


if __name__ == "__main__":
    unittest.main()
