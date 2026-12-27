"""The libsys sources of src/shared/libsys, shared by the WASM and the native
runtime (docs/architecture/14-libsys-and-service-runtime.md, "Shared
Sources"). Each is compiled once per runtime, with that runtime's define: the
coroutine runtime's (coroutines_sources.py), re-exported here, because a shared
libsys source settles futures of the coroutine core built for the same
runtime. A consumer links the coroutine runtime as well."""

from pathlib import Path

import coroutines_sources

DIR = "src/shared/libsys"

WASM_DEFINE = coroutines_sources.WASM_DEFINE
NATIVE_DEFINE = coroutines_sources.NATIVE_DEFINE


def svc_watch(root):
    """Service-name watches and awaits (wasmos_sys_svc_watch_* and
    wasmos_sys_native_svc_watch_*): one source for either runtime."""
    return [Path(root) / DIR / "svc_watch.c"]
