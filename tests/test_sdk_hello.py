"""The staged SDK's zero-configuration path, end to end in the guest, per driver.

examples/c/sdk_hello/hello.c is plain C with no linker.metadata, built by
scripts/sdk/BUILD.py with the staged driver and no flags but -o. That link line
is not the in-tree one -- it goes through the sysroot, crt1.o and libc.a rather
than recompiling libc into the module -- so the in-tree build being green says
nothing about it. This is the test that says the SDK produces a program WASMOS
actually runs.

Three claims, in increasing depth, because a shallower one passing says little
about a deeper one:
  - console output works (crt1 + libc + the console host call);
  - argv is real, with argv[1] the first argument -- crt1 tokenizes the
    spawn-info argument string, and the off-by-one that puts the first argument
    in argv[0] would still print something plausible;
  - open/read reach the filesystem SERVICE over IPC, which is where a missing
    archive object or a bad sysroot header surfaces at runtime rather than at
    the link step.
"""

import os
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
    default_config,
    examples_tree_dir,
    requires_build_output,
    requires_package,
)

# A language whose toolchain is missing builds no SDK smoke app
# (wasmos_rules.lang_available), and then the app never reaches the system tree. Skip rather than
# fail: the absence is a toolchain gap on the host, not a regression in the guest.
EXAMPLES_TREE = examples_tree_dir()
SDK_HELLO_WAP = os.path.join(EXAMPLES_TREE, "hello", "sdkhello.wap")
SDK_ZIG_WAP = os.path.join(EXAMPLES_TREE, "hello", "sdkzig.wap")
SDK_AS_WAP = os.path.join(EXAMPLES_TREE, "hello", "sdkas.wap")
SDK_RUST_WAP = os.path.join(EXAMPLES_TREE, "hello", "sdkrust.wap")
SDK_GO_WAP = os.path.join(EXAMPLES_TREE, "hello", "sdkgo.wap")


@requires_package("/examples/hello/sdkhello.wap")
@requires_build_output(
    SDK_HELLO_WAP,
    reason="SDK smoke app not staged on the system volume (needs llvm-ar and the wasmos-sdk target)",
)
class SdkHelloTest(unittest.TestCase):
    """One boot, one case per driver. The non-C cases skip on their own when their
    compiler is absent, rather than living in subclasses that would boot the guest
    again to run a single case each."""

    @classmethod
    def setUpClass(cls):
        cfg = default_config()
        cls.session = QemuSession(cfg, timeout_s=120, echo=True)
        cls.session.start()
        cls.session.require_prompt()

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            cls.session.send("halt")
            cls.session.close()

    def _cmd_expect(self, cmd: str, needles: list[bytes], timeout_s: int = 30) -> None:
        start = self.session.send_command(cmd, timeout_s=timeout_s)
        for needle in needles:
            if not self.session.expect_from(start, needle, timeout_s=timeout_s):
                self.fail(
                    f"Expected output not found for '{cmd}': {needle!r}\n"
                    f"--- tail ---\n{self.session.tail()}\n"
                )
        if not self.session.expect_from(start, b"wamos> ", timeout_s=timeout_s):
            self.fail(
                f"Prompt not found after '{cmd}'.\n--- tail ---\n{self.session.tail()}\n"
            )

    def test_exec_sdk_hello(self):
        self._cmd_expect("cd /examples/hello", [b"/examples/hello wamos>"])
        self._cmd_expect(
            "sdkhello",
            [
                b"Hello WASMOS from the SDK!",
                # No argument: argc is 1, the program-name slot alone.
                b"argc=1",
                b"fs: read ",
            ],
        )

    def test_sdk_hello_receives_argv(self):
        """An argument reaches argv[1], not argv[0].

        The path is echoed back by the program, so a tokenizer that shifted the
        arguments down would print argc=1 and the default path instead.
        """
        self._cmd_expect("cd /examples/hello", [b"/examples/hello wamos>"])
        self._cmd_expect(
            "sdkhello /wasmos/system/net/interfaces",
            [
                b"argc=2 argv[1]=/wasmos/system/net/interfaces",
                b"fs: read ",
            ],
        )

    def test_a_quoted_argument_with_a_space_is_one_argument(self):
        """Regression: #537 -- the shell stripped the quotes and the guest split
        what was left at every space, so a path with a space reached the program
        as two arguments, neither of them the file."""
        self._cmd_expect("cd /examples/hello", [b"/examples/hello wamos>"])
        self._cmd_expect(
            'sdkhello "/boot/no such file" x',
            [
                b"argc=3 argv[1]=/boot/no such file argv[2]=x",
                b"fs: open /boot/no such file failed",
            ],
        )

    @requires_package("/examples/hello/sdkzig.wap")
    @requires_build_output(
        SDK_ZIG_WAP,
        reason="SDK Zig smoke app not staged (needs zig and the wasmos-sdk target)",
    )
    def test_exec_sdk_zig_hello(self):
        """wasmos-zig hides more than the C driver, and none of it is visible in
        the source: the runtime shims are staged flat so @import("wasmos.zig")
        resolves, and the 8 KiB shadow stack is mandatory because Zig's 1 MB
        default puts the app's globals past the kernel's user-VA mirror region,
        where host calls that write to WASM memory fail SILENTLY. Running the
        module is the only way to know the driver got both right."""
        self._cmd_expect("cd /examples/hello", [b"/examples/hello wamos>"])
        self._cmd_expect(
            "sdkzig",
            [
                b"Hello WASMOS from Zig via the SDK!",
                # helper.c's SDK_HELLO_GREETING, passed with its spaces as one
                # -D argument through the driver's -cflags block.
                b"sdkzig: C helper greeting=from the C helper",
            ],
        )

    @requires_package("/examples/hello/sdkas.wap")
    @requires_build_output(
        SDK_AS_WAP,
        reason="SDK AssemblyScript smoke app not staged (needs asc and the wasmos-sdk target)",
    )
    def test_exec_sdk_assemblyscript_hello(self):
        """asc has no include path and resolves imports relative to the entry, so
        wasmos-asc stages the whole AS runtime flat beside a copy of the app --
        under the name runtime.ts imports, not the developer's filename. Whether
        that staging produced a module the runtime can instantiate is only
        answerable by running it."""
        self._cmd_expect("cd /examples/hello", [b"/examples/hello wamos>"])
        self._cmd_expect("sdkas", [b"Hello WASMOS from AssemblyScript via the SDK!"])

    @requires_package("/examples/hello/sdkrust.wap")
    @requires_build_output(
        SDK_RUST_WAP,
        reason="SDK Rust smoke app not staged (needs rustc and the wasmos-sdk target)",
    )
    def test_exec_sdk_rust_hello(self):
        """rustc defaults to a 1 MB shadow stack with --stack-first, which puts the
        app's data above 1 MB -- past the user-VA mirror region host calls
        validate against. wasmos-rustc overrides it to the same small size the Zig
        driver uses and checks the resulting layout, and the binding is staged as a
        sibling module so a plain `mod wasmos;` resolves. Running the module is what
        says both worked.

        Regression: #1208 -- the driver dropped -D, so the app's own C source,
        helper.c, which needs -DSDK_HELLO_ANSWER=42 from scripts/sdk/BUILD.py,
        did not build. The answer and greeting it prints are the defines'
        values, compiled into the module; the greeting's spaces show each
        define reached clang as one argument."""
        self._cmd_expect("cd /examples/hello", [b"/examples/hello wamos>"])
        self._cmd_expect(
            "sdkrust",
            [
                b"Hello WASMOS from Rust via the SDK!",
                b"sdkrust: C helper answer=42 greeting=from the C helper",
            ],
        )

    @requires_package("/examples/hello/sdkgo.wap")
    @requires_build_output(
        SDK_GO_WAP,
        reason="SDK Go smoke app not staged (needs tinygo, wasm-opt and the wasmos-sdk target)",
    )
    def test_exec_sdk_go_hello(self):
        """TinyGo is configured by a target FILE whose extra-files are resolved
        relative to TINYGOROOT, so wasmos-tinygo generates that file per invocation
        after asking tinygo where its root is, with the C shims' paths computed
        against it. Nothing about that is checkable short of running the module."""
        self._cmd_expect("cd /examples/hello", [b"/examples/hello wamos>"])
        self._cmd_expect("sdkgo", [b"Hello WASMOS from Go via the SDK!"])


if __name__ == "__main__":
    unittest.main()
