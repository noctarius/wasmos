"""The examples volume: examples.img mounts at /examples, holds every example,
probe and example library by role, and a boot without it still reaches the
prompt.

docs/architecture/42-system-volumes-and-search-paths.md, step 4 of the
Migration Plan. The build stages examples/ beside esp/ and wasmos/ from the
install() destinations under /examples/ (hello/, apps/, probes/, lib/),
formats it into examples.img under EXAMPLES_VOLUME_UUID, and appends the rule
that mounts the WFS volume carrying that uuid at /examples to the system
rules. The harness attaches the image over virtio-blk at
EXAMPLES_VIRTIO_BLK_ADDR. Nothing in the boot waits for /examples: it is not
needed to boot, and a boot without it reaches the prompt with the examples
segments of PATH naming directories that do not exist.
"""

import os
import re
import shutil
import sys
import tempfile
import unittest
from unittest import mock

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
SCRIPTS = os.path.join(ROOT, "scripts")
if ROOT not in sys.path:
    sys.path.insert(0, ROOT)
if SCRIPTS not in sys.path:
    sys.path.insert(0, SCRIPTS)

from qemu_test_framework import (
    EXAMPLES_VIRTIO_BLK_ADDR,
    QemuSession,
    build_config_enabled,
    command_output_lines,
    default_config,
    default_examples_image,
    examples_tree_dir,
    requires_package,
    skip_unless_built,
    system_tree_dir,
)

# The virtio-blk unit of the examples disk: (slot << 3) | function.
EXAMPLES_UNIT = int(EXAMPLES_VIRTIO_BLK_ADDR.split(".")[0], 16) << 3
# The role directories of the examples volume (EXAMPLES_DIRS,
# scripts/system/BUILD.py).
ROLES = ("hello", "apps", "probes", "lib")
HELLO_LINE = b"Hello from C on WASMOS!"
# The app registry's lines for why its first pass started: every wait that
# holds it answered, or the mount grace ran out with these waits outstanding
# (src/services/appreg/appreg.c, first_pass_start).
HOLDS_ANSWERED = b"[appreg] first pass: holds answered"
FIRST_PASS = re.compile(rb"\[appreg\] first pass(?::| after)[^\r\n]*")
GRACE_UNANSWERED = re.compile(
    rb"\[appreg\] first pass after the mount grace, unanswered=(\S+)"
)


def _files(tree: str) -> dict:
    """Every file under `tree`, by basename, with its path relative to it."""
    found = {}
    for parent, _, names in os.walk(tree):
        for name in names:
            found.setdefault(name, []).append(
                os.path.relpath(os.path.join(parent, name), tree)
            )
    return found


def _require_examples_volume() -> None:
    if not build_config_enabled("WASMOS_EXAMPLES_VOLUME"):
        raise unittest.SkipTest("the tree is configured without the examples volume")


class ExamplesStagingTest(unittest.TestCase):
    """The staged trees: the examples tree holds the examples and probes by
    role, and neither the ESP nor the system tree wasmos.img is formatted from
    holds any of them."""

    @classmethod
    def setUpClass(cls) -> None:
        _require_examples_volume()
        cls.cfg = default_config()
        skip_unless_built(examples_tree_dir(cls.cfg), reason="the staged examples tree")
        cls.examples = _files(examples_tree_dir(cls.cfg))

    def test_every_example_is_under_a_role_directory(self):
        for name, paths in self.examples.items():
            for path in paths:
                self.assertIn(
                    path.split(os.sep)[0],
                    ROLES,
                    f"{path} is staged outside the role directories {ROLES}",
                )
        for role in ROLES:
            self.assertTrue(
                any(
                    p.startswith(role + os.sep)
                    for ps in self.examples.values()
                    for p in ps
                ),
                f"nothing staged under /examples/{role}",
            )

    def test_neither_the_esp_nor_the_system_volume_holds_an_example(self):
        for label, tree in (
            ("the ESP", self.cfg.esp_dir),
            ("wasmos.img", system_tree_dir(self.cfg)),
        ):
            staged = _files(tree)
            both = sorted(
                f"{p} (also /examples/{self.examples[n][0]})"
                for n in set(staged) & set(self.examples)
                for p in staged[n]
            )
            self.assertEqual(both, [], f"{label} holds examples or probes")


class DefaultExamplesImageTest(unittest.TestCase):
    """Which examples image a session attaches when its QemuConfig names none
    (default_examples_image, scripts/qemu_test_framework.py)."""

    def _tree(self, volume: bool) -> str:
        tree = tempfile.mkdtemp(prefix="wasmos-examples-image-")
        self.addCleanup(shutil.rmtree, tree, True)
        line = (
            "CONFIG_WASMOS_EXAMPLES_VOLUME=y"
            if volume
            else "# CONFIG_WASMOS_EXAMPLES_VOLUME is not set"
        )
        with open(os.path.join(tree, ".config"), "w", encoding="utf-8") as fh:
            fh.write(line + "\n")
        # An image in the tree either way: the one a volume-off tree holds is
        # what an earlier configuration of the same directory left behind.
        with open(os.path.join(tree, "examples.img"), "wb") as fh:
            fh.write(b"\0")
        return tree

    def _default(self, tree: str) -> str:
        env = {
            k: v
            for k, v in os.environ.items()
            if k not in ("WASMOS_EXAMPLES_IMAGE", "WASMOS_KERNEL")
        }
        with mock.patch.dict(os.environ, env, clear=True):
            return default_examples_image(tree)

    def test_a_tree_with_the_volume_attaches_its_image(self):
        tree = self._tree(volume=True)
        self.assertEqual(self._default(tree), os.path.join(tree, "examples.img"))

    def test_a_stale_image_in_a_tree_without_the_volume_is_not_attached(self):
        self.assertEqual(self._default(self._tree(volume=False)), "")

    def test_the_image_comes_from_the_tree_whose_config_was_read(self):
        # WASMOS_KERNEL names the tree under test, whatever directory the
        # caller passes (default_build_dir).
        tree = self._tree(volume=True)
        env = {k: v for k, v in os.environ.items() if k != "WASMOS_EXAMPLES_IMAGE"}
        env["WASMOS_KERNEL"] = os.path.join(tree, "kernel.elf")
        with mock.patch.dict(os.environ, env, clear=True):
            image = default_examples_image(os.path.join(tree, "no-such-dir"))
        self.assertEqual(image, os.path.join(tree, "examples.img"))

    def test_the_run_targets_variable_wins_even_empty(self):
        tree = self._tree(volume=True)
        with mock.patch.dict(os.environ, {"WASMOS_EXAMPLES_IMAGE": ""}):
            self.assertEqual(default_examples_image(tree), "")


@requires_package("/examples/hello/hello_c.wap")
class ExamplesVolumeTest(unittest.TestCase):
    """The examples volume mounts at /examples and its programs run by bare
    name through the CLI's PATH."""

    session: QemuSession | None = None

    @classmethod
    def setUpClass(cls) -> None:
        _require_examples_volume()
        cfg = default_config()
        skip_unless_built(cfg.examples_image, reason="the examples volume image")
        cls.session = QemuSession(cfg, timeout_s=150)
        cls.session.start()
        cls.session.require_prompt()
        cls.session.require_examples_mount()

    @classmethod
    def tearDownClass(cls) -> None:
        if cls.session:
            cls.session.force_stop()
            cls.session.close()
            cls.session = None

    def _run(self, cmd: str, timeout_s: int = 30) -> bytes:
        assert self.session is not None
        start = self.session.send_command(cmd, timeout_s=timeout_s)
        self.assertTrue(
            self.session.expect_from(start, b"wamos> ", timeout_s=timeout_s),
            f"{cmd!r} never returned to the prompt\n--- tail ---\n{self.session.tail()}\n",
        )
        return bytes(self.session.buf[start:])

    def test_the_examples_volume_is_selected_by_its_uuid(self):
        """The /examples rule matched the volume on the examples disk."""
        assert self.session is not None
        needle = (
            f"volume rule queued mount=/examples id=volume:block:virtio-blk:{EXAMPLES_UNIT} "
        ).encode()
        self.assertIn(
            needle,
            bytes(self.session.buf),
            f"/examples was not selected on the examples disk (unit {EXAMPLES_UNIT})\n"
            f"--- tail ---\n{self.session.tail()}\n",
        )

    def test_the_volume_lists_the_role_directories(self):
        self._run("cd /examples")
        listing = b"\n".join(command_output_lines(self._run("ls")))
        self._run("cd /")
        for role in ROLES:
            self.assertIn(
                role.encode(), listing, f"/examples lists no {role}\n{listing!r}"
            )

    def test_the_system_volume_holds_no_examples_directory(self):
        self._run("cd /wasmos")
        listing = b"\n".join(command_output_lines(self._run("ls")))
        self._run("cd /")
        self.assertIn(b"system", listing, f"/wasmos did not list\n{listing!r}")
        self.assertNotIn(b"examples", listing, f"/wasmos holds examples\n{listing!r}")

    def test_a_hello_runs_by_bare_name_from_anywhere(self):
        """/examples/hello is a segment of the CLI's default PATH."""
        self._run("cd /")
        out = self._run("hello_c")
        self.assertIn(HELLO_LINE, out, out.decode(errors="replace"))


class ExamplesVolumeMissingTest(unittest.TestCase):
    """A boot without examples.img reaches the prompt and runs the system's
    programs; a hello is no command."""

    session: QemuSession | None = None

    @classmethod
    def setUpClass(cls) -> None:
        cfg = default_config()
        # A path that does not exist: the harness attaches no examples disk.
        cfg.examples_image = os.path.join(cfg.esp_dir, "no-such-examples.img")
        cls.session = QemuSession(cfg, timeout_s=150)
        cls.session.start()
        cls.session.require_prompt()

    @classmethod
    def tearDownClass(cls) -> None:
        if cls.session:
            cls.session.force_stop()
            cls.session.close()
            cls.session = None

    def _run(self, cmd: str, timeout_s: int = 30) -> bytes:
        assert self.session is not None
        start = self.session.send_command(cmd, timeout_s=timeout_s)
        self.assertTrue(
            self.session.expect_from(start, b"wamos> ", timeout_s=timeout_s),
            f"{cmd!r} never returned to the prompt\n--- tail ---\n{self.session.tail()}\n",
        )
        return bytes(self.session.buf[start:])

    def test_the_system_runs_without_the_examples_volume(self):
        self._run("cd /wasmos/apps")
        out = self._run("ls")
        self._run("cd /")
        self.assertIn(b"cli.wap", out, out.decode(errors="replace"))
        self.assertNotIn(
            QemuSession.EXAMPLES_MOUNTED,
            bytes(self.session.buf),
            "/examples was mounted without its disk",
        )

    def test_the_registry_does_not_wait_for_the_examples_volume(self):
        """The app registry's first pass is held by /user's mount wait, not by
        /examples': a machine without examples.img never mounts it. The first
        pass starts once its holds are answered -- impossible if /examples
        held it -- or, when /user is slow, after the mount grace with
        /examples not among the waits outstanding."""
        assert self.session is not None
        self.assertTrue(
            self.session.expect(FIRST_PASS, timeout_s=60),
            "the app registry's first pass never started\n--- tail ---\n"
            + self.session.tail(),
        )
        line = FIRST_PASS.search(bytes(self.session.buf)).group(0)
        unanswered = GRACE_UNANSWERED.findall(bytes(self.session.buf))
        self.assertTrue(
            line.startswith(HOLDS_ANSWERED) or unanswered,
            f"unexpected first-pass line {line!r}",
        )
        self.assertNotIn(
            b"/examples",
            unanswered,
            "the registry's first pass waited out its grace for /examples",
        )
        self.assertTrue(
            self.session.expect(b"[appreg] applications: ", timeout_s=60),
            "the app registry never listed\n--- tail ---\n" + self.session.tail(),
        )

    def test_a_hello_is_no_command(self):
        self._run("cd /")
        out = self._run("hello_c")
        self.assertIn(
            b"no such command found: hello_c", out, out.decode(errors="replace")
        )
        self.assertNotIn(HELLO_LINE, out)


if __name__ == "__main__":
    unittest.main()
