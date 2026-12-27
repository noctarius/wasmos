"""The libsys sources of src/shared/libsys, shared by the WASM and the native
runtime (docs/architecture/14-libsys-and-service-runtime.md, "Shared
Sources"). Each is compiled once per runtime, with that runtime's define: the
coroutine runtime's (coroutines_sources.py), re-exported here, because a shared
libsys source settles futures of the coroutine core built for the same
runtime. A consumer links the coroutine runtime as well.

The shared sources call strlen, memcpy and memset. A WASM consumer has them
from libc.a (or, for a Zig guest, from its C shim). A native module has no libc
of its own: one that compiles a shared source compiles src/libc/src/string.c
and mem.c as well, as gfx_compositor does; nothing here adds them, because a
native module may already compile them for its own code."""

from pathlib import Path

import coroutines_sources

DIR = "src/shared/libsys"

WASM_DEFINE = coroutines_sources.WASM_DEFINE
NATIVE_DEFINE = coroutines_sources.NATIVE_DEFINE


def svc_watch(root):
    """Service-name watches and awaits (wasmos_sys_svc_watch_* and
    wasmos_sys_native_svc_watch_*): one source for either runtime."""
    return [Path(root) / DIR / "svc_watch.c"]


def sysfs_owner(root):
    """The sysfs owner helper (wasmos_sys_sysfs_owner_* and
    wasmos_sys_native_sysfs_owner_*): one source for either runtime."""
    return [Path(root) / DIR / "sysfs_owner.c"]
