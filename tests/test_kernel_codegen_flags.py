"""The kernel's code-generation flags (docs/BUILD_SYSTEM.md Sections 4 and 6).

Host-only: resolves the repository's Kconfig with kconfiglib and evaluates
toolchains.profiles for every WASMOS_KERNEL_OPT level on both architectures.
Nothing is configured or built.

- The "Kernel optimization level" choice defaults to -O2.
- Every C and C++ object of kernel.elf carries the selected level and
  -fno-strict-aliasing; the assembler flags carry neither.
- Kernel C and C++ and the WARP glue are -mgeneral-regs-only; the vendored
  WARP sources (kernel-warp-lib) are -mno-implicit-float instead and never
  -mgeneral-regs-only.
- The ring-3 probes keep -Os at every level.
"""

import os
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "scripts/buildgen"))

import buildgen  # noqa: E402
import toolchains  # noqa: E402

TOOLS = {
    "clang": "/llvm/bin/clang",
    "clangxx": "/llvm/bin/clang++",
    "ld.lld": "/llvm/bin/ld.lld",
    "lld-link": "/llvm/bin/lld-link",
    "llvm-ar": "/llvm/bin/llvm-ar",
    "wasm-ld": "/llvm/bin/wasm-ld",
    "clang-resource-dir": "/llvm/lib/clang/22",
    "ccache": "",
}
LEVELS = {
    "WASMOS_KERNEL_OPT_O0": "-O0",
    "WASMOS_KERNEL_OPT_O1": "-O1",
    "WASMOS_KERNEL_OPT_O2": "-O2",
    "WASMOS_KERNEL_OPT_OS": "-Os",
}
OPT_FLAGS = set(LEVELS.values()) | {"-O3", "-Oz"}


def resolved_config(lines):
    """A buildgen.Config of the repository's Kconfig with `lines` as .config."""
    with tempfile.TemporaryDirectory() as tmp:
        dotconfig = Path(tmp) / ".config"
        dotconfig.write_text("".join(f"{line}\n" for line in lines))
        old = os.environ.get("srctree")
        os.environ["srctree"] = str(ROOT)
        try:
            return buildgen.Config(ROOT / "Kconfig", dotconfig)
        finally:
            if old is None:
                del os.environ["srctree"]
            else:
                os.environ["srctree"] = old


def arch_lines(arch):
    return ["CONFIG_WASMOS_ARCH_AARCH64=y"] if arch == "aarch64" else []


class KernelCodegenFlags(unittest.TestCase):
    def profiles(self, arch, level=None):
        lines = arch_lines(arch) + ([f"CONFIG_{level}=y"] if level else [])
        return toolchains.profiles(ROOT, resolved_config(lines), TOOLS)

    def opt_flags(self, flags):
        return [f for f in flags if f in OPT_FLAGS]

    def test_the_default_level_is_O2(self):
        for arch in ("x86_64", "aarch64"):
            p = self.profiles(arch)
            self.assertEqual(self.opt_flags(p["kernel"].cflags), ["-O2"], arch)

    def test_every_kernel_c_and_cxx_object_carries_the_selected_level(self):
        for arch in ("x86_64", "aarch64"):
            for level, flag in LEVELS.items():
                p = self.profiles(arch, level)
                sets = {
                    "kernel C": p["kernel"].cflags,
                    "kernel C++": p["kernel"].cxxflags,
                    "WARP glue C": p["kernel-warp"].cflags,
                    "WARP glue C++": p["kernel-warp"].cxxflags,
                    "vendored WARP": p["kernel-warp-lib"].cxxflags,
                }
                for what, flags in sets.items():
                    with self.subTest(arch=arch, level=level, flags=what):
                        self.assertEqual(self.opt_flags(flags), [flag])
                        self.assertIn("-fno-strict-aliasing", flags)
                self.assertEqual(self.opt_flags(p["kernel"].asflags), [])
                self.assertEqual(self.opt_flags(p["probe"].cflags), ["-Os"])

    def test_only_vendored_warp_may_use_fp_simd_registers(self):
        for arch in ("x86_64", "aarch64"):
            for level in LEVELS:
                p = self.profiles(arch, level)
                for flags in (
                    p["kernel"].cflags,
                    p["kernel"].cxxflags,
                    p["kernel-warp"].cflags,
                    p["kernel-warp"].cxxflags,
                ):
                    self.assertIn("-mgeneral-regs-only", flags, (arch, level))
                lib = p["kernel-warp-lib"].cxxflags
                self.assertNotIn("-mgeneral-regs-only", lib, (arch, level))
                self.assertIn("-mno-implicit-float", lib, (arch, level))
                self.assertNotIn("-mgeneral-regs-only", p["kernel"].asflags)


if __name__ == "__main__":
    unittest.main()
