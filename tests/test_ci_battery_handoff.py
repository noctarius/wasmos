"""scripts/ci_battery_handoff.py: a ninja run target's command carried from the
host that built the tree to one that only runs its battery, no QEMU.

The contract: paths under the repository root travel relative to it and resolve
against the running checkout, a variable the running host sets non-empty wins
over the stored one, and the battery's exit status is the script's.
"""

import json
import os
import subprocess
import sys
import tempfile
import unittest

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
sys.path.insert(0, os.path.join(ROOT, "scripts"))

import ci_battery_handoff as handoff  # noqa: E402

SCRIPT = os.path.join(ROOT, "scripts", "ci_battery_handoff.py")


class ParseCommand(unittest.TestCase):
    def test_env_and_argv_with_root_relative_paths(self):
        cmd = (
            "cd /build/repo && WASMOS_ARCH=aarch64 WASMOS_OVMF_VARS='' "
            "WASMOS_ESP=/build/repo/out/build/esp WASMOS_QEMU=/usr/bin/qemu "
            "/usr/bin/python3 /build/repo/scripts/run_unittest_suite.py "
            "--start-dir tests"
        )
        spec = handoff.parse_command(cmd, "/build/repo")
        self.assertEqual(
            spec["env"],
            {
                "WASMOS_ARCH": "aarch64",
                "WASMOS_OVMF_VARS": "",
                "WASMOS_ESP": {"path": "out/build/esp"},
                "WASMOS_QEMU": "/usr/bin/qemu",
            },
        )
        self.assertEqual(
            spec["argv"],
            [
                "/usr/bin/python3",
                {"path": "scripts/run_unittest_suite.py"},
                "--start-dir",
                "tests",
            ],
        )

    def test_sibling_of_root_stays_absolute(self):
        """/build/repo-other shares a prefix with the root but is not under it."""
        spec = handoff.parse_command("X=/build/repo-other/f prog", "/build/repo")
        self.assertEqual(spec["env"], {"X": "/build/repo-other/f"})

    def test_command_without_program_is_refused(self):
        with self.assertRaises(ValueError):
            handoff.parse_command("cd /r && A=1 B=2", "/r")


class MissingPaths(unittest.TestCase):
    """`run` refuses a tree that lacks what the battery reads, rather than
    letting configuration checks read every option as off."""

    def test_absent_stored_path_and_tree_file_are_reported(self):
        with tempfile.TemporaryDirectory() as root:
            build = os.path.join(root, "out", "build")
            os.makedirs(os.path.join(build, "esp"))
            open(os.path.join(build, ".config"), "w").close()
            spec = {
                "env": {
                    "WASMOS_ESP": {"path": "out/build/esp"},
                    "WASMOS_KERNEL": {"path": "out/build/kernel.elf"},
                    "WASMOS_GAMES_IMAGE": "",
                },
                "argv": ["python3"],
            }
            env = handoff.battery_env(spec, root, {})
            self.assertEqual(
                handoff.missing_paths(spec, root, build, env),
                sorted(
                    [
                        os.path.join(build, "examples-plan.json"),
                        os.path.join(build, "kernel.elf"),
                        os.path.join(build, "wasmos-plan.json"),
                    ]
                ),
            )

    def test_absent_firmware_is_reported_whoever_names_it(self):
        """The stored firmware path is the build host's; the running host's
        replaces it, and a path that exists on neither is reported."""
        with tempfile.TemporaryDirectory() as build:
            for name in handoff.TREE_FILES:
                open(os.path.join(build, name), "w").close()
            fw = os.path.join(build, "fw.fd")
            spec = {
                "env": {
                    "WASMOS_OVMF_CODE": "/nonexistent/build-host/fw.fd",
                    "WASMOS_QEMU": "qemu-system-aarch64",
                },
                "argv": ["python3"],
            }
            stored = handoff.battery_env(spec, build, {})
            self.assertEqual(
                handoff.missing_paths(spec, build, build, stored),
                ["/nonexistent/build-host/fw.fd"],
            )
            open(fw, "w").close()
            hosted = handoff.battery_env(spec, build, {"WASMOS_OVMF_CODE": fw})
            self.assertEqual(handoff.missing_paths(spec, build, build, hosted), [])

    def test_run_without_run_env_exits_2(self):
        with tempfile.TemporaryDirectory() as build:
            rc = subprocess.call(
                [sys.executable, SCRIPT, "run", build], stderr=subprocess.DEVNULL
            )
            self.assertEqual(rc, 2)

    def test_run_refuses_an_incomplete_tree(self):
        with tempfile.TemporaryDirectory() as build:
            with open(os.path.join(build, handoff.ENV_FILE), "w") as f:
                json.dump({"env": {}, "argv": ["python3", "-c", "pass"]}, f)
            rc = subprocess.call(
                [sys.executable, SCRIPT, "run", build], stderr=subprocess.DEVNULL
            )
            self.assertEqual(rc, 2)


class TargetInputs(unittest.TestCase):
    def test_inputs_of_every_kind_and_not_the_rule(self):
        query = (
            "run-qemu-cli-test:\n"
            "  input: console\n"
            "    kernel.elf\n"
            "    | esp.stamp\n"
            "    | wfs.img\n"
            "    || order.stamp\n"
            "  outputs:\n"
            "    other\n"
        )
        self.assertEqual(
            handoff.target_inputs(query),
            ["kernel.elf", "esp.stamp", "wfs.img", "order.stamp"],
        )


# Existing files standing in for the build host's and the running host's
# firmware: `run` refuses an absolute firmware path that does not exist.
BUILD_FW = os.path.join(ROOT, "AGENTS.md")
HOST_FW = os.path.join(ROOT, "README.md")


class Run(unittest.TestCase):
    """`run` against a stored spec whose program dumps its environment."""

    def run_spec(self, env, exit_code=0, extra_env=None):
        with tempfile.TemporaryDirectory(dir=os.path.join(ROOT, "out")) as build:
            dump = os.path.join(build, "env.json")
            probe = os.path.join(build, "probe.py")
            with open(probe, "w", encoding="utf-8") as f:
                f.write(
                    "import json, os, sys\n"
                    f"json.dump(dict(os.environ, CWD=os.getcwd()), open({dump!r}, 'w'))\n"
                    f"sys.exit({exit_code})\n"
                )
            spec = {
                "env": env,
                "argv": ["/elsewhere/python3", handoff._relative(probe, ROOT)],
            }
            with open(os.path.join(build, handoff.ENV_FILE), "w") as f:
                json.dump(spec, f)
            for name in handoff.TREE_FILES:
                open(os.path.join(build, name), "w").close()
            rc = subprocess.call(
                [sys.executable, SCRIPT, "run", build],
                env=dict(os.environ, **(extra_env or {})),
            )
            with open(dump, "r", encoding="utf-8") as f:
                return rc, json.load(f)

    def setUp(self):
        os.makedirs(os.path.join(ROOT, "out"), exist_ok=True)

    def test_paths_resolve_against_this_checkout(self):
        rc, seen = self.run_spec({"WASMOS_ESP": {"path": "tests"}})
        self.assertEqual(rc, 0)
        self.assertEqual(seen["WASMOS_ESP"], os.path.join(ROOT, "tests"))
        self.assertEqual(os.path.realpath(seen["CWD"]), os.path.realpath(ROOT))
        self.assertEqual(seen["WASMOS_TEST_PREBUILT"], "1")

    def test_running_host_overrides_stored_value(self):
        _, seen = self.run_spec(
            {"WASMOS_OVMF_CODE": BUILD_FW, "WASMOS_ARCH": "aarch64"},
            extra_env={"WASMOS_OVMF_CODE": HOST_FW},
        )
        self.assertEqual(seen["WASMOS_OVMF_CODE"], HOST_FW)
        self.assertEqual(seen["WASMOS_ARCH"], "aarch64")

    def test_empty_host_value_keeps_stored_value(self):
        """A workflow sets WASMOS_OVMF_CODE on a self-hosted runner and leaves
        it empty on a hosted one, whose tree names its own firmware."""
        _, seen = self.run_spec(
            {"WASMOS_OVMF_CODE": BUILD_FW}, extra_env={"WASMOS_OVMF_CODE": ""}
        )
        self.assertEqual(seen["WASMOS_OVMF_CODE"], BUILD_FW)

    def test_exit_status_is_the_batterys(self):
        rc, _ = self.run_spec({}, exit_code=3)
        self.assertEqual(rc, 3)


if __name__ == "__main__":
    unittest.main()
