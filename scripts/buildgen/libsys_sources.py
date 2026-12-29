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


def event_loop(root):
    """The libsys event loop (wasmos_sys_event_loop_*, wasmos_sys_intent_* and
    wasmos_sys_native_event_loop_*, wasmos_sys_native_intent_*): one source for
    either runtime."""
    return [Path(root) / DIR / "event_loop.c"]


# The WASM service runtime of src/libsys/wasm that every WASM build of the
# shared sources goes with: the IPC- and FS-future bridges and the language
# bindings' loop exports, and the async service pump.
WASM_RUNTIME = [
    "src/libsys/wasm/ipc_future_wasm.c",
    "src/libsys/wasm/service_runtime_wasm.c",
]


# The completion-channel client (the core shared with native libsys, its WASM
# glue and its loop form) and the libsys fs layer over it, which sends a
# module's file requests on its loop's fs channel
# (docs/architecture/33-completion-ports.md, "First User: fs-manager").
WASM_FS = [
    "src/libsys/common/chan.c",
    "src/libsys/wasm/chan_wasm.c",
    "src/libsys/wasm/chan_loop_wasm.c",
    "src/libsys/wasm/fs_wasm.c",
]


def wasm_fs(root):
    """The channel client and the fs layer (WASM_FS), part of libc.a and
    libc.wlp. A module that compiles wasm_runtime instead and makes file
    requests through the fs layer (wasmos_sys_wasm_fs_*, the coroutine
    bindings' fs operations) compiles these too, with WASM_DEFINE and an
    allocator: they call malloc and free (a Zig guest's c_alloc_shim.c)."""
    return [Path(root) / s for s in WASM_FS]


def wasm_runtime(root):
    """Every source of the WASM service runtime, for a module that compiles it
    instead of taking it from libc.a or libc.wlp (a Zig guest, or a C guest
    linked without libc): the WASM coroutine runtime, the event loop, the
    shared libsys sources and WASM_RUNTIME. A module builds them with
    WASM_DEFINE. libc.a and libc.wlp carry the same set, so a module whose link
    set loads libc.wlp compiles none of them (the SDK drivers refuse it)."""
    root = Path(root)
    return [
        *coroutines_sources.wasm(root),
        *event_loop(root),
        *svc_watch(root),
        *sysfs_owner(root),
        *(root / s for s in WASM_RUNTIME),
    ]


# The completion-channel core shared with the WASM libsys and its native glue:
# the kernel ops over the driver API, the loop-less initialisers and the loop
# form on the native event loop (wasmos/libsys_native.h, "completion
# channels"; docs/architecture/33-completion-ports.md).
NATIVE_CHAN = [
    "src/libsys/common/chan.c",
    "src/libsys/native/chan_native.c",
]


def native_chan(root):
    """The channel library for a native module (NATIVE_CHAN), compiled with
    NATIVE_DEFINE like the module's event loop. It calls malloc, calloc,
    realloc and free, which a native module has from
    src/libsys/native/heap_native.c, the memcpy/memset/strlen the module's
    own string sources supply, and the futures of the native coroutine
    runtime (coroutines_sources.native and its context switch)."""
    return [Path(root) / s for s in NATIVE_CHAN]
