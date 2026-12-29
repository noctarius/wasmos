"""libtsm (libs/libtsm, the Aetf fork, a subtree vendored unmodified) as
libterm.wlp builds it: the terminal-emulator state machine of src/tsm, the
hash table of src/shared it needs, and the bundled wcwidth, compiled from an
explicit source list instead of running upstream's meson build.

- No GTK demo and no pty helpers: src/gtktsm, shl-pty.c and shl-ring.c are
  not built (meson builds them only for gtktsm).
- No xkbcommon: the bundled external/xkbcommon/xkbcommon-keysyms.h supplies
  the keysym values tsm_vte_handle_keyboard decodes, as meson falls back to
  when the library is absent.
- Feature macros as meson's add_project_arguments sets them (defines()):
  libtsm calls strdup, which glibc declares under -std=c11 only with
  _POSIX_C_SOURCE >= 200809L or _GNU_SOURCE.
- No config.h: meson force-includes one that defines BUILD_ENABLE_DEBUG only
  for its extra_debug option; leaving it out builds the non-debug paths.

Licensing: src/tsm and external/wcwidth are MIT, src/shared/shl-htable.c is
LGPL-2.1-or-later (CCAN, LICENSE_htable). libtsm is therefore linked only into
the shared library libterm.wlp and never into a statically linked module
(#834); a host unit test links it into a test binary that is never
distributed."""

from pathlib import Path

DIR = "libs/libtsm"

SOURCES = [
    "src/tsm/tsm-render.c",
    "src/tsm/tsm-screen.c",
    "src/tsm/tsm-selection.c",
    "src/tsm/tsm-unicode.c",
    "src/tsm/tsm-vte-charsets.c",
    "src/tsm/tsm-vte.c",
    "src/shared/shl-htable.c",
    "external/wcwidth/wcwidth.c",
]


def sources(root):
    """libtsm's C sources."""
    return [Path(root) / DIR / s for s in SOURCES]


def defines():
    """The feature macros upstream's meson build compiles libtsm with."""
    return ["-D_GNU_SOURCE", "-D_POSIX_C_SOURCE=200809L"]


def include(root):
    """The include flags libtsm's sources and libtsm.h need: libtsm.h and
    libtsm-int.h, the shl helpers, wcwidth.h, and the directory holding
    xkbcommon/xkbcommon-keysyms.h."""
    base = Path(root) / DIR
    return [
        f"-I{base / 'src/tsm'}",
        f"-I{base / 'src/shared'}",
        f"-I{base / 'external/wcwidth'}",
        f"-I{base / 'external'}",
    ]
