"""The coroutine runtimes of src/shared/coroutines, per runtime: the C sources a
consumer compiles and the define that selects the runtime the shared core
(coroutines_core.c) is built for (docs/architecture/
32-coroutines-futures-promises.md §49.3). The native runtime also needs its
context switch, coroutines_<arch>.S (toolchains.py, `coroutine_asm`).

The define is harmless to every other source, so a consumer that compiles
several sources with one flag set passes it to all of them."""

from pathlib import Path

DIR = "src/shared/coroutines"

WASM_DEFINE = "-DWASMOS_COROUTINES_RUNTIME_WASM"
NATIVE_DEFINE = "-DWASMOS_COROUTINES_RUNTIME_NATIVE"


def wasm(root):
    """The stackless WASM runtime's C sources."""
    return [
        Path(root) / DIR / "coroutines_wasm.c",
        Path(root) / DIR / "coroutines_core.c",
    ]


def native(root):
    """The stackful native runtime's C sources (without its assembly)."""
    return [
        Path(root) / DIR / "coroutines_native.c",
        Path(root) / DIR / "coroutines_core.c",
    ]
