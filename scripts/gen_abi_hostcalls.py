#!/usr/bin/env python3
"""Generate the WASM host-call ABI from abi/hostcalls.yaml.

Kernel-side surfaces (into abi/generated/c/):
  - wasmos_hostcall_ids.h    the kernel HC_* id enum
  - wasmos_symbols_warp.inc  the WARP WASMOS_SYMBOLS(LINK) table
  - wasmos_link_wasm3.inc    the wasm3 link X-macro WASMOS_WASM3_LINKS(X) (m3 sigs)
  - wasmos_symbols_aot.inc   the WARP AOT symbol table WASMOS_AOT_SYMBOLS(LINK)
  - wasmos_ring3_dispatch.inc  warp_ring3_dispatch_table() (arg-unpack switch)

These are all live in the kernel/AOT-tool now (link.cpp/link.c/warp_ring3.h/
warp_aot.cpp #include them); only the wrapper *bodies* stay hand-written.

Client-side guest import stubs (into abi/generated/<lang>/wasmos_imports.<ext>):
  - rust/wasmos_imports.rs            #[link(wasm_import_module="wasmos")] extern
  - go/wasmos_imports.go              //go:wasmimport wasmos <sym>
  - zig/wasmos_imports.zig            pub extern "wasmos" fn … callconv(.c)
  - assemblyscript/wasmos_imports.ts  @external("wasmos", …) declare function
Every "wasmos"-module host call (incl. aliases) as its raw wasm ABI signature
(all params i32, i32 return). These are authoritative bindings a guest app opts
into per symbol; the wasi/env-module calls are toolchain-provided and are not
declared here. C is deliberately NOT regenerated: src/libc/include/wasmos/api.h is a
hand-ergonomic surface (typed pointers, struct params, doc comments) that would
lose those types under codegen — instead --verify-source guards it against drift.

See docs/architecture/34-abi-idl-and-error-model.md.

IDs are ASSIGNED FROM LIST ORDER, not written in the IDL: position is the
ring-3 syscall number and the AOT rebind index, so deriving it makes ids unique,
dense and ordered by construction. Adding is append-only; removing is just a
deletion (see the ID RULES in abi/hostcalls.yaml). HC symbols must be unique.

Usage:
    gen_abi_hostcalls.py [--check] [--verify-source]
      (no args)        regenerate all generated host-call files
      --check          fail (exit 2) if any on-disk file differs from the IDL
      --verify-source  fail (exit 3) if the IDL does not reproduce the live
                       hand-written sources. The kernel-table checks self-skip
                       once a surface is swapped to the generated include (all
                       are now), so the enduring job is the C client guard:
                       every WASMOS_WASM_IMPORT("wasmos", …) decl in src/libc +
                       src/libsys must name a real IDL host call with a matching
                       arity (so api.h can never silently drift from the IDL)
"""

import argparse
import os
import re
import sys

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
IDL_PATH = os.path.join(REPO_ROOT, "abi", "hostcalls.yaml")
GEN_DIR = os.path.join(REPO_ROOT, "abi", "generated", "c")
IDS_OUT = os.path.join(GEN_DIR, "wasmos_hostcall_ids.h")
WARP_OUT = os.path.join(GEN_DIR, "wasmos_symbols_warp.inc")
WASM3_OUT = os.path.join(GEN_DIR, "wasmos_link_wasm3.inc")
AOT_OUT = os.path.join(GEN_DIR, "wasmos_symbols_aot.inc")
RING3_OUT = os.path.join(GEN_DIR, "wasmos_ring3_dispatch.inc")
C_IMPORTS_OUT = os.path.join(GEN_DIR, "wasmos_imports.h")

GEN_ROOT = os.path.join(REPO_ROOT, "abi", "generated")
DOCS_OUT = os.path.join(GEN_ROOT, "docs", "hostcalls.md")
RUST_OUT = os.path.join(GEN_ROOT, "rust", "wasmos_imports.rs")
GO_OUT = os.path.join(GEN_ROOT, "go", "wasmos_imports.go")
ZIG_OUT = os.path.join(GEN_ROOT, "zig", "wasmos_imports.zig")
AS_OUT = os.path.join(GEN_ROOT, "assemblyscript", "wasmos_imports.ts")

# Where hand-written C client import decls live (guarded, not regenerated).
C_CLIENT_DIRS = [
    os.path.join(REPO_ROOT, "src", "libc"),
    os.path.join(REPO_ROOT, "src", "libsys"),
]
# WASM import names that api.h declares but that are NOT WASM host calls: they
# are native driver_api vtable entries (native_driver.c) reached only on the
# native build via the WASMOS_WASM_IMPORT no-op shim. Pending the futex-backed
# user-mutex migration (TODO(user-mutex-futex) in wasmos/mutex.h).
C_CLIENT_ALLOWLIST = {"mutex_try_lock", "mutex_unlock"}

WARP_RING3_H = os.path.join(REPO_ROOT, "src", "kernel", "include", "warp_ring3.h")
WARP_LINK_CPP = os.path.join(REPO_ROOT, "src", "kernel", "warp", "link.cpp")
WASM3_LINK_C = os.path.join(REPO_ROOT, "src", "kernel", "wasm3", "link.c")
WARP_AOT_CPP = os.path.join(REPO_ROOT, "src", "tools", "warp_aot", "warp_aot.cpp")

# HC_* symbol prefix and warp_/wasmos_ fn prefix, keyed by module.
SYM_PREFIX = {"wasmos": "", "env": "ENV_", "wasi_snapshot_preview1": "WASI_"}
FN_PREFIX = {"wasmos": "", "env": "env_", "wasi_snapshot_preview1": "wasi_"}


def die(msg, code=1):
    print(f"gen_abi_hostcalls: {msg}", file=sys.stderr)
    sys.exit(code)


class YamlUnavailable(RuntimeError):
    pass


def load_idl():
    try:
        import yaml
    except ImportError as exc:
        raise YamlUnavailable(
            "PyYAML is required to regenerate the host-call ABI (pip install pyyaml); "
            "the checked-in generated files are used for normal builds."
        ) from exc
    with open(IDL_PATH, "r", encoding="utf-8") as f:
        return yaml.safe_load(f)


def hc_symbol(entry):
    module = entry.get("module", "wasmos")
    if module not in SYM_PREFIX:
        die(f"unknown module '{module}' for host call '{entry.get('name')}'")
    return "HC_" + SYM_PREFIX[module] + entry["name"].upper()


class Model:
    def __init__(self, idl):
        self.version = int(idl["abi_version"])
        self.hostcalls = idl["hostcalls"]
        self.extra = idl.get("extra", []) or []

        # The id IS the position: it is the ring-3 syscall number (RAX = 0x100 +
        # id) and the AOT rebind index, and both of those tables are
        # position-coupled to this list. Deriving it from the order makes that
        # coupling structural instead of clerical -- ids cannot collide, cannot
        # gap, and cannot disagree with the order, so removing an entry is just
        # deleting it. A hand-written id could only ever restate the position or
        # be wrong.
        for e in self.hostcalls:
            if "id" in e:
                die(
                    f"host call '{e.get('name')}' carries an explicit id; ids are "
                    f"assigned from list order. Delete the id: line."
                )
        self.ordered = list(self.hostcalls)
        for i, e in enumerate(self.ordered):
            e["id"] = i
        self.count = len(self.ordered)

        syms = {}
        for e in self.ordered:
            s = hc_symbol(e)
            if s in syms:
                die(f"duplicate HC symbol {s} (ids {syms[s]} and {e['id']})")
            syms[s] = e["id"]
        self.symbols = syms

        # Every guest range a host call WRITES must have a known extent, so the
        # kernel can refuse one that overlaps a read-only window before the body
        # runs (docs/architecture/12, "CPU windows"): `len` names the scalar
        # param holding its size in bytes, or `bytes` gives a fixed size.
        for e in self.hostcalls:
            names = [p["name"] for p in (e.get("params") or [])]
            for p in e.get("params") or []:
                if p.get("kind") != "out":
                    continue
                has_len, has_bytes = "len" in p, "bytes" in p
                if has_len == has_bytes:
                    die(
                        f"host call '{e['name']}' out param '{p['name']}' needs exactly "
                        f"one of len: (a param name) or bytes: (a fixed size)"
                    )
                if has_len and p["len"] not in names:
                    die(
                        f"host call '{e['name']}' out param '{p['name']}': no param '{p['len']}'"
                    )
                if has_bytes and (not isinstance(p["bytes"], int) or p["bytes"] <= 0):
                    die(
                        f"host call '{e['name']}' out param '{p['name']}': bytes must be > 0"
                    )

        # alias resolution is by name within the wasmos module
        self.by_name = {
            e["name"]: e
            for e in self.hostcalls
            if e.get("module", "wasmos") == "wasmos"
        }

    # --- derivations --------------------------------------------------------
    def _target(self, e):
        return self.by_name[e["alias_of"]] if "alias_of" in e else e

    def module(self, e):
        return e.get("module", "wasmos")

    def runtimes(self, e):
        return e.get("runtimes", ["warp", "wasm3"])

    def warp_fn(self, e):
        if "alias_of" in e:
            return "warp_" + FN_PREFIX["wasmos"] + e["alias_of"]
        return "warp_" + FN_PREFIX[self.module(e)] + e["name"]

    def wasm3_fn(self, e):
        if "alias_of" in e:
            return self.wasm3_fn(self.by_name[e["alias_of"]])
        if "wasm3_fn" in e:
            return e["wasm3_fn"]
        return "wasmos_" + e["name"]

    def wasm3_sig(self, e):
        t = self._target(e)
        ret = "v" if t.get("returns") == "void" else "i"
        chars = "".join(self._sig_char(p) for p in (t.get("params") or []))
        return f"{ret}({chars})"

    def arity(self, e):
        """Number of wasm u32 params (excludes the trailing ctx)."""
        return len(self._target(e).get("params") or [])

    def returns(self, e):
        return self._target(e).get("returns")

    def out_ranges(self, e):
        """(ptr_index, len_index or None, bytes) for every `out` param, in
        param order. Indices are wasm param positions (ctx excluded)."""
        params = self._target(e).get("params") or []
        index = {p["name"]: i for i, p in enumerate(params)}
        out = []
        for i, p in enumerate(params):
            if p.get("kind") == "out":
                out.append(
                    (i, index[p["len"]] if "len" in p else None, p.get("bytes", 0))
                )
        return out

    def wasm3_outs_name(self, e):
        return "wasmos_w3_outs_" + self._target(e)["name"]

    def ring3_call(self, e):
        """C++ call expr for a ring-3 dispatch case. The wrapper takes N u32
        params + a trailing void* ctx; ring-3 supplies ctx as the (N+1)-th arg.
        Every argument is read through arg(i), which is
        arch_warp_r3_hostcall_arg: where argument i lives (a register or the
        user stack) is the architecture's calling convention, not the IDL's."""
        fn = self.warp_fn(e)
        n = self.arity(e)
        args = [f"(uint32_t)arg({i})" for i in range(n)]
        args.append(f"reinterpret_cast<void*>(arg({n}))")
        return f"{fn}({', '.join(args)})"

    @staticmethod
    def _sig_char(p):
        if p.get("wasm3") == "i32":
            return "i"
        return "*" if p["kind"] in ("ptr", "buf", "out") else "i"

    def alias_comment(self, e):
        if "alias_of" in e:
            return f" /* alias: {e['name']} → warp_{e['alias_of']} */"
        return ""

    def client_hostcalls(self):
        """The guest-importable "wasmos"-module host calls (incl. aliases), in id
        order. wasi/env-module calls are toolchain-provided and excluded."""
        return [e for e in self.ordered if self.module(e) == "wasmos"]

    def client_note(self, e):
        """A trailing per-symbol note for a client binding: alias target and/or a
        runtime restriction (a call linked in only one runtime is unresolved if a
        guest on the other runtime imports it)."""
        bits = []
        if "alias_of" in e:
            bits.append(f"alias of {e['alias_of']}")
        rt = self.runtimes(e)
        if set(rt) != {"warp", "wasm3"}:
            bits.append(f"{'/'.join(rt)}-only")
        return f"  // {'; '.join(bits)}" if bits else ""


BANNER = [
    "/*",
    " * GENERATED by scripts/gen_abi_hostcalls.py from abi/hostcalls.yaml — DO NOT EDIT.",
    " * See docs/architecture/34-abi-idl-and-error-model.md.",
    " */",
]


def aot_stub(m, e):
    """The AOT stub an entry binds: stub_v<N> for a void return, else stub_i<N>."""
    return f'stub_{"v" if m.returns(e) == "void" else "i"}{m.arity(e)}'


def hostcall_abi_tag(m):
    """32-bit FNV-1a over the AOT symbol table in id order: each entry's module,
    name and stub signature. An AOT binary rebinds its imports by position in that
    table, so two tables with the same tag bind every import to the same host
    function. Never 0, which a .wap record cannot carry."""
    h = 0x811C9DC5
    for e in m.ordered:
        for byte in f"{m.module(e)}\0{e['name']}\0{aot_stub(m, e)}\n".encode():
            h = ((h ^ byte) * 0x01000193) & 0xFFFFFFFF
    return h or 1


def emit_hostcall_ids(m):
    o = list(BANNER)
    w = o.append
    w("#ifndef WASMOS_HOSTCALL_IDS_H")
    w("#define WASMOS_HOSTCALL_IDS_H")
    w("")
    w("/* The identity of the AOT symbol table (wasmos_symbols_aot.inc): a hash of")
    w(" * every entry's module, name and stub signature in id order. A .wap records")
    w(" * it per AOT binary, and a kernel runs only a binary compiled against its")
    w(" * own table: an AOT binary rebinds imports by POSITION, so one compiled")
    w(" * against another table would call the wrong host functions. */")
    w(f"#define WASMOS_HOSTCALL_ABI_TAG 0x{hostcall_abi_tag(m):08X}u")
    w("")
    w("/* Ordered hostcall IDs — must match WASMOS_SYMBOLS expansion order. */")
    w("typedef enum {")
    for e in m.ordered:
        w(f"    {hc_symbol(e)} = {e['id']},{m.alias_comment(e)}")
    w(f"    HC_COUNT = {m.count},")
    w("} warp_hostcall_id_t;")
    w("")
    w("#endif /* WASMOS_HOSTCALL_IDS_H */")
    w("")
    return "\n".join(o)


def emit_warp_symbols(m):
    """WARP WASMOS_SYMBOLS(LINK) — every host call in id order (position == id)."""
    o = list(BANNER)
    w = o.append
    w("/* WARP native-symbol table; expanded 3 ways (STATIC/JIT, DYNAMIC/AOT,")
    w(" * ring-3). Order is id order — table position IS the ring-3 hostcall id. */")
    w("#define WASMOS_SYMBOLS(LINK) \\")
    lines = []
    for e in m.ordered:
        mod = m.module(e)
        lines.append(f'    LINK("{mod}", "{e["name"]}", {m.warp_fn(e)})')
    w(" , \\\n".join(lines))
    w("")
    return "\n".join(o)


def emit_wasm3_links(m):
    """wasm3 host-call links for module "wasmos" as an X-macro.

    Pure data — no `rc`/`module` in scope, no accumulation policy baked in
    (mirroring WARP's WASMOS_SYMBOLS(LINK)). The hand-written linker owns the
    mechanism, e.g.:
        int rc = 0;
        #define X(mod, name, sig, fn) rc |= wasm3_link_raw(module, mod, name, sig, fn);
        WASMOS_WASM3_LINKS(X)
        #undef X
        if (rc != 0) { ... }
    env/wasi links live in separate tables.
    """
    o = list(BANNER)
    w = o.append
    w('/* wasm3 host-call links for module "wasmos", as an X-macro so the linking')
    w(" * mechanism (rc accumulation, error check) stays in the hand-written caller:")
    w(" *   #define X(mod, name, sig, fn, outs, nouts) ...")
    w(" *   WASMOS_WASM3_LINKS(X)  #undef X")
    w(" * m3 sig: `*` = m3-translated guest pointer, `i` = raw i32 (incl. wasm3:i32).")
    w(" * outs/nouts: the guest ranges the call writes (`out` params), which the")
    w(" * caller checks before the body runs; NULL/0 for a call that writes none.")
    w(" * Argument i of a raw call is _sp[i + 1] when it returns a value, _sp[i]")
    w(" * when it returns void (sig[0] == 'v'). */")
    w("typedef struct {")
    w("    unsigned char ptr_arg; /* index of the guest offset argument */")
    w(
        "    unsigned char len_arg; /* index of its byte length, or WASMOS_W3_FIXED_LEN */"
    )
    w("    unsigned int bytes;    /* the length when len_arg is WASMOS_W3_FIXED_LEN */")
    w("} wasmos_w3_out_range_t;")
    w("#define WASMOS_W3_FIXED_LEN 0xFFu")
    selected = [
        e for e in m.ordered if m.module(e) == "wasmos" and "wasm3" in m.runtimes(e)
    ]
    emitted = set()
    for e in selected:
        name = m.wasm3_outs_name(e)
        ranges = m.out_ranges(e)
        if not ranges or name in emitted:
            continue
        emitted.add(name)
        body = ", ".join(
            "{%du, %s, %du}"
            % (
                ptr_arg,
                f"{len_arg}u" if len_arg is not None else "WASMOS_W3_FIXED_LEN",
                fixed,
            )
            for ptr_arg, len_arg, fixed in ranges
        )
        w(f"static const wasmos_w3_out_range_t {name}[] = {{{body}}};")
    w("#define WASMOS_WASM3_LINKS(X) \\")
    lines = []
    for e in selected:
        ranges = m.out_ranges(e)
        outs = m.wasm3_outs_name(e) if ranges else "0"
        lines.append(
            f'    X("wasmos", "{e["name"]}", "{m.wasm3_sig(e)}", {m.wasm3_fn(e)}, '
            f"{outs}, {len(ranges)}u)"
        )
    w(" \\\n".join(lines))
    w("")
    return "\n".join(o)


def emit_aot_symbols(m):
    """WARP AOT symbol table — mirrors WASMOS_SYMBOLS in id order (position == id;
    rebind is positional). Each entry binds an arity- AND return-matched stub so
    its type signature matches the kernel wrapper: stub_i<N> for a uint32_t
    return, stub_v<N> for void (N = wasm param count). initFromCompiledBinary()
    rebinds the stub to the live kernel fn. Emitted as a macro the AOT tool
    expands into its NativeSymbol[] initializer."""
    o = list(BANNER)
    w = o.append
    w("/* WARP AOT symbol table — mirrors WASMOS_SYMBOLS in id order (position ==")
    w(" * id; rebind is positional). Each entry binds an arity- AND return-matched")
    w(" * stub so the type signature matches the kernel wrapper: stub_i<N> for a")
    w(" * uint32_t return, stub_v<N> for void; N = wasm param count (ctx excluded).")
    w(" * initFromCompiledBinary() rebinds the stub to the live kernel fn. Expand:")
    w(" *   static vb::NativeSymbol syms[] = { WASMOS_AOT_SYMBOLS(DYNAMIC_LINK) }; */")
    w("#define WASMOS_AOT_SYMBOLS(LINK) \\")
    lines = [
        f'    LINK("{m.module(e)}", "{e["name"]}", {aot_stub(m, e)})' for e in m.ordered
    ]
    w(" , \\\n".join(lines))
    w("")
    return "\n".join(o)


def emit_ring3_dispatch(m):
    """Ring-3 hostcall dispatch as a self-contained inline function.

    warp_ring3_dispatch passes the syscall frame; the arg-unpacking switch is
    generated, and where each argument lives is arch_warp_r3_hostcall_arg's.
    Needs the HC_* enum, the warp_* wrapper declarations and
    arch/warp_ring3_arch.h in scope. ctx is the computed (arity+1)-th arg.
    """
    o = list(BANNER)
    w = o.append
    max_args = 0
    for e in m.ordered:
        for i in re.findall(r"\barg\((\d+)\)", m.ring3_call(e)):
            max_args = max(max_args, int(i) + 1)
    w("/* Generated ring-3 hostcall dispatch. Call from warp_ring3_dispatch with")
    w(" * the frame of the syscall the host-call stub raised:")
    w(" *   return warp_ring3_dispatch_table(hc_id, frame);")
    w(" * Argument i of the call is arch_warp_r3_hostcall_arg(frame, i)")
    w(" * (arch/warp_ring3_arch.h); it is read only for the case that uses it.")
    w(" * Arguments past the registers come from the guest's stack, so the stack")
    w(
        " * pointer is checked first against the widest call, WASMOS_RING3_HOSTCALL_MAX_ARGS"
    )
    w(" * arguments: a guest that traps with it outside its ring-3 stack is refused")
    w(" * rather than having the kernel read wherever it points. A call that writes")
    w(" * guest memory (`out` params) is refused with BAD_POINTER when a range it")
    w(" * would write overlaps a read-only window (warp_guest_out_writable). */")
    w(f"#define WASMOS_RING3_HOSTCALL_MAX_ARGS {max_args}u")
    w("static inline uint32_t warp_ring3_dispatch_table(uint32_t hc_id,")
    w("        const syscall_frame_t* frame) {")
    w(
        "    if (!arch_warp_r3_hostcall_stack_ok(frame, WASMOS_RING3_HOSTCALL_MAX_ARGS)) {"
    )
    w("        return (uint32_t)WASMOS_ERR_KERNEL_BAD_POINTER;")
    w("    }")
    w("    auto arg = [frame](unsigned i) -> uint64_t {")
    w("        return arch_warp_r3_hostcall_arg(frame, i);")
    w("    };")
    w("    switch (hc_id) {")
    for e in m.ordered:
        w(f"    case {hc_symbol(e)}:")
        n = m.arity(e)
        for ptr_arg, len_arg, fixed in m.out_ranges(e):
            length = f"(uint32_t)arg({len_arg})" if len_arg is not None else f"{fixed}u"
            w(
                f"        if (!warp_guest_out_writable(reinterpret_cast<void*>(arg({n})), "
                f"(uint32_t)arg({ptr_arg}), {length})) {{"
            )
            w("            return (uint32_t)WASMOS_ERR_KERNEL_BAD_POINTER;")
            w("        }")
        call = m.ring3_call(e)
        if m.returns(e) == "void":
            w(f"        {call};")
            w("        return 0;")
        else:
            w(f"        return {call};")
    w("    default:")
    w("        return (uint32_t)WASMOS_ERR_KERNEL_UNKNOWN_HOSTCALL;")
    w("    }")
    w("}")
    w("")
    return "\n".join(o)


# --------------------------------------------------------------------------- client stubs

_GEN_LINE = (
    "GENERATED by scripts/gen_abi_hostcalls.py from abi/hostcalls.yaml — DO NOT EDIT."
)
_REF_LINE = "See docs/architecture/34-abi-idl-and-error-model.md."


def _line_banner():
    return [f"// {_GEN_LINE}", f"// {_REF_LINE}"]


def _pascal(name):
    return "".join(p.capitalize() for p in name.split("_"))


def _doc_block_c(text, indent=""):
    """A `doc:` string as a C block comment (empty list if no doc)."""
    if not text:
        return []
    lines = text.rstrip("\n").split("\n")
    if len(lines) == 1:
        return [f"{indent}/* {lines[0]} */"]
    out = [f"{indent}/* {lines[0]}"]
    out += [f"{indent} * {ln}".rstrip() for ln in lines[1:]]
    out.append(f"{indent} */")
    return out


def _doc_lines(text, prefix):
    """A `doc:` string as line comments with the given prefix (e.g. `///`, `//`)."""
    if not text:
        return []
    return [f"{prefix} {ln}".rstrip() for ln in text.rstrip("\n").split("\n")]


def emit_c_client(m):
    """C guest import decls for the "wasmos" module. api.h #includes this after its
    struct typedefs + the WASMOS_WASM_IMPORT duality macro. Param C types default
    to int32_t (a wasm32 pointer crosses as an i32 offset); a param may override
    with `c_type` to keep an ergonomic typed signature (const char*, a struct*,
    uint64_t*). The native-only mutex_* pair and the toolchain-provided wasi/env
    imports are declared elsewhere, not here."""
    o = list(BANNER)
    w = o.append
    w("#ifndef WASMOS_GENERATED_CLIENT_IMPORTS_H")
    w("#define WASMOS_GENERATED_CLIENT_IMPORTS_H")
    w("/* Included by src/libc/include/wasmos/api.h AFTER <stdint.h>, the")
    w(" * WASMOS_WASM_IMPORT macro (wasmos/imports.h), and the struct typedefs")
    w(" * referenced below (wasmos_physmem_stats_t, wasmos_framebuffer_info_t). */")
    w("")
    for e in m.client_hostcalls():
        o.extend(_doc_block_c(e.get("doc", "")))
        ret = "void" if m.returns(e) == "void" else "int32_t"
        t = m._target(e)
        ps = t.get("params") or []
        params = (
            "void"
            if not ps
            else ", ".join(f"{p.get('c_type', 'int32_t')} {p['name']}" for p in ps)
        )
        w(
            f'extern {ret} wasmos_{e["name"]}({params}) '
            f'WASMOS_WASM_IMPORT("wasmos", "{e["name"]}");'
        )
    # A fixed `bytes:` extent the kernel checks must be the size of what the
    # call writes: tie it to the guest type, so changing a struct without the
    # IDL fails the guest build instead of shrinking the read-only check.
    sized = []
    for e in m.client_hostcalls():
        if "alias_of" in e:
            continue
        for p in m._target(e).get("params") or []:
            ctype = p.get("c_type", "")
            if p.get("kind") == "out" and "bytes" in p and ctype.endswith("*"):
                base = ctype[:-1].strip()
                sized.append((e["name"], p["name"], base, p["bytes"]))
    if sized:
        w("")
        w("/* Each fixed `bytes:` extent in abi/hostcalls.yaml is the wasm32 size of")
        w(" * the type the call writes (the read-only window check relies on it). */")
        w("#if defined(__wasm32__)")
        w("#ifdef __cplusplus")
        w("#define WASMOS_IMPORT_EXTENT(c, m) static_assert(c, m)")
        w("#else")
        w("#define WASMOS_IMPORT_EXTENT(c, m) _Static_assert(c, m)")
        w("#endif")
        for name, param, base, n in sized:
            w(
                f"WASMOS_IMPORT_EXTENT(sizeof({base}) == {n}, "
                f'"hostcalls.yaml {name}.{param} bytes: {n}");'
            )
        w("#undef WASMOS_IMPORT_EXTENT")
        w("#endif")
    w("")
    w("#endif /* WASMOS_GENERATED_CLIENT_IMPORTS_H */")
    w("")
    return "\n".join(o)


def emit_rust(m):
    """Rust guest bindings — one extern block linking the "wasmos" import module.
    The fn name is the import name, so it must equal the host-call symbol."""
    o = _line_banner()
    o += [
        "",
        "#![allow(dead_code)]",
        "",
        '#[link(wasm_import_module = "wasmos")]',
        'unsafe extern "C" {',
    ]
    for e in m.client_hostcalls():
        o.extend(_doc_lines(e.get("doc", ""), "    ///"))
        params = ", ".join(f"a{i}: i32" for i in range(m.arity(e)))
        ret = "" if m.returns(e) == "void" else " -> i32"
        o.append(f"    pub fn {e['name']}({params}){ret};{m.client_note(e)}")
    o += ["}", ""]
    return "\n".join(o)


def emit_go(m):
    """Go/TinyGo guest bindings. //go:wasmimport carries the import name, so the
    exported PascalCase func name is free-form; the file imports unsafe as the
    directive requires."""
    o = _line_banner()
    o += [
        "",
        "package wasmos",
        "",
        'import _ "unsafe" // required by //go:wasmimport',
        "",
    ]
    for e in m.client_hostcalls():
        params = ", ".join(f"a{i} int32" for i in range(m.arity(e)))
        ret = "" if m.returns(e) == "void" else " int32"
        o.extend(_doc_lines(e.get("doc", ""), "//"))
        note = m.client_note(e)
        if note:
            o.append(note.strip())  # a clean "// …" line; keep //go: directive bare
        o.append(f"//go:wasmimport wasmos {e['name']}")
        o.append(f"func {_pascal(e['name'])}({params}){ret}")
        o.append("")
    return "\n".join(o)


def emit_zig(m):
    """Zig guest bindings — the extern module string is the import module and the
    fn name is the import name."""
    o = _line_banner()
    o += [""]
    for e in m.client_hostcalls():
        o.extend(_doc_lines(e.get("doc", ""), "///"))
        params = ", ".join(f"a{i}: i32" for i in range(m.arity(e)))
        ret = "void" if m.returns(e) == "void" else "i32"
        o.append(
            f'pub extern "wasmos" fn {e["name"]}({params}) callconv(.c) {ret};'
            f"{m.client_note(e)}"
        )
    o += [""]
    return "\n".join(o)


def emit_as(m):
    """AssemblyScript guest bindings — @external names the (module, import)."""
    o = _line_banner()
    o += [""]
    for e in m.client_hostcalls():
        o.extend(_doc_lines(e.get("doc", ""), "//"))
        params = ", ".join(f"a{i}: i32" for i in range(m.arity(e)))
        ret = "void" if m.returns(e) == "void" else "i32"
        o.append(f'@external("wasmos", "{e["name"]}")')
        o.append(
            f"export declare function {e['name']}({params}): {ret};{m.client_note(e)}"
        )
    o += [""]
    return "\n".join(o)


def emit_docs(m):
    """Markdown host-call reference, grouped by module."""
    o = [
        "<!-- GENERATED by scripts/gen_abi_hostcalls.py from abi/hostcalls.yaml — DO NOT EDIT. -->",
        "# WASMOS Host Calls",
        "",
        f"{m.count} host calls (ids 0..{m.count - 1}). Guests reach these as `wasmos.*` /",
        "`wasi_snapshot_preview1` / `env` imports; the C client is `wasmos_<name>`.",
        "",
    ]
    modules = ["wasmos", "wasi_snapshot_preview1", "env"]
    for mod in modules:
        entries = [e for e in m.ordered if m.module(e) == mod]
        if not entries:
            continue
        o.append(f"## `{mod}`")
        o.append("")
        o.append("| id | name | params | returns | description |")
        o.append("|---|---|---|---|---|")
        for e in entries:
            t = m._target(e)
            params = (
                ", ".join(f"{p['name']}:{p['kind']}" for p in (t.get("params") or []))
                or "—"
            )
            doc = e.get("doc") or ""
            doc = " ".join(doc.split()).replace("|", "\\|")
            alias = f" (alias of {e['alias_of']})" if "alias_of" in e else ""
            o.append(
                f"| {e['id']} | `{e['name']}`{alias} | {params} | {m.returns(e) or '—'} | {doc} |"
            )
        o.append("")
    return "\n".join(o)


OUTPUTS = [
    (IDS_OUT, emit_hostcall_ids),
    (WARP_OUT, emit_warp_symbols),
    (WASM3_OUT, emit_wasm3_links),
    (AOT_OUT, emit_aot_symbols),
    (RING3_OUT, emit_ring3_dispatch),
    (C_IMPORTS_OUT, emit_c_client),
    (DOCS_OUT, emit_docs),
    (RUST_OUT, emit_rust),
    (GO_OUT, emit_go),
    (ZIG_OUT, emit_zig),
    (AS_OUT, emit_as),
]


# --------------------------------------------------------------------------- verify


def _read(path):
    with open(path, "r", encoding="utf-8") as f:
        return f.read()


def verify_enum(m):
    text = _read(WARP_RING3_H)
    src = {s: int(v) for s, v in re.findall(r"\b(HC_[A-Z0-9_]+)\s*=\s*(\d+)", text)}
    if not src:
        return []  # enum already swapped to the generated header; --check guards it
    src_count = src.pop("HC_COUNT", None)
    problems = []
    if set(src) != set(m.symbols):
        problems.append(
            f"enum symbol set differs: only-src={sorted(set(src) - set(m.symbols))} "
            f"only-idl={sorted(set(m.symbols) - set(src))}"
        )
    for s in set(src) & set(m.symbols):
        if src[s] != m.symbols[s]:
            problems.append(f"enum id mismatch {s}: src={src[s]} idl={m.symbols[s]}")
    if src_count != m.count:
        problems.append(f"HC_COUNT mismatch: src={src_count} idl={m.count}")
    return problems


def verify_warp(m):
    text = _read(WARP_LINK_CPP)
    if "#define WASMOS_SYMBOLS(LINK)" not in text:
        return []  # WASMOS_SYMBOLS already swapped to the generated include
    region = text.split("#define WASMOS_SYMBOLS(LINK)", 1)[1]
    region = region.split("warp_wasmos_symbols", 1)[0]
    # The macro uses C block comments and `\` line-continuations, some splitting
    # a LINK entry mid-arguments; strip both so entries parse regardless of wrap.
    region = re.sub(r"/\*.*?\*/", " ", region, flags=re.S)
    region = region.replace("\\", " ")
    src = re.findall(r'LINK\(\s*"([^"]+)"\s*,\s*"([^"]+)"\s*,\s*(\w+)\s*\)', region)
    gen = [(m.module(e), e["name"], m.warp_fn(e)) for e in m.ordered]
    problems = []
    if len(src) != len(gen):
        problems.append(f"WARP table length differs: src={len(src)} idl={len(gen)}")
    for i, (s, g) in enumerate(zip(src, gen)):
        if s != g:
            problems.append(f"WARP entry {i} differs: src={s} idl={g}")
    return problems


def verify_wasm3(m):
    text = _read(WASM3_LINK_C)
    src = {
        name: (sig, fn)
        for name, sig, fn in re.findall(
            r'wasm3_link_raw\(\s*module\s*,\s*"wasmos"\s*,\s*"([^"]+)"\s*,\s*"([^"]+)"\s*,\s*(\w+)\s*\)',
            text,
        )
    }
    if not src:
        return []  # wasm3 link table already swapped to the generated include
    gen = {
        e["name"]: (m.wasm3_sig(e), m.wasm3_fn(e))
        for e in m.ordered
        if m.module(e) == "wasmos" and "wasm3" in m.runtimes(e)
    }
    problems = []
    if set(src) != set(gen):
        problems.append(
            f"wasm3 name set differs: only-src={sorted(set(src) - set(gen))} "
            f"only-idl={sorted(set(gen) - set(src))}"
        )
    for name in set(src) & set(gen):
        if src[name] != gen[name]:
            problems.append(f"wasm3 {name} differs: src={src[name]} idl={gen[name]}")
    return problems


def verify_aot(m):
    text = _read(WARP_AOT_CPP)
    if "WASMOS_AOT_SYMBOLS(" in text:
        return []  # AOT table already swapped to the generated macro; --check guards it
    region = text.split("aot_symbols", 1)[1]
    region = re.sub(r"/\*.*?\*/", " ", region, flags=re.S)
    region = region.replace("\\", " ")
    # Match both stub_i<N> (uint32_t return) and stub_v<N> (void return).
    src = re.findall(
        r'DYNAMIC_LINK\(\s*"([^"]+)"\s*,\s*"([^"]+)"\s*,\s*(stub_[iv]\d+)\s*\)', region
    )
    gen = [
        (
            m.module(e),
            e["name"],
            f'stub_{"v" if m.returns(e) == "void" else "i"}{m.arity(e)}',
        )
        for e in m.ordered
    ]
    problems = []
    if len(src) != len(gen):
        problems.append(f"AOT table length differs: src={len(src)} idl={len(gen)}")
    for i, (s, g) in enumerate(zip(src, gen)):
        if s != g:
            problems.append(f"AOT entry {i} differs: src={s} idl={g}")
    return problems


def verify_ring3(m):
    """Verify each hc_id in the live warp_ring3_dispatch switch calls the same
    warp_* wrapper the IDL derives. (Per-arg register placement is validated
    behaviorally by run-qemu-test at swap time; the generator fixes the known
    proc_info_stats ctx-register bug, so that case is expected to differ.)"""
    text = _read(WARP_LINK_CPP)
    if "switch (hc_id)" not in text:
        return []  # ring-3 dispatch already swapped to warp_ring3_dispatch_table
    region = text.split("switch (hc_id)", 1)[1].split("\n    default:", 1)[0]
    region = re.sub(r"/\*.*?\*/", " ", region, flags=re.S)
    # Associate each warp_* call with the case labels that precede it (handles
    # fall-through: multiple labels share one call).
    src, pending = {}, []
    for label, fn in re.findall(r"case\s+(HC_[A-Z0-9_]+)\s*:|(warp_\w+)\s*\(", region):
        if label:
            pending.append(label)
        elif fn:
            for lbl in pending:
                src[lbl] = fn
            pending = []
    problems = []
    for e in m.ordered:
        sym = hc_symbol(e)
        want = m.warp_fn(e)
        got = src.get(sym)
        if got is None:
            problems.append(f"ring-3 dispatch: no case for {sym}")
        elif got != want:
            problems.append(f"ring-3 dispatch {sym}: calls {got}, IDL derives {want}")
    return problems


_C_IMPORT_RE = re.compile(
    r'([A-Za-z_]\w*)\s*\(([^;{}()]*)\)\s*WASMOS_WASM_IMPORT\(\s*"wasmos"\s*,\s*"([^"]+)"\s*\)',
    re.S,
)


def _c_client_imports():
    """Every `<fn>(<params>) WASMOS_WASM_IMPORT("wasmos", "<sym>")` decl in the
    hand-written libc/libsys headers, as (sym, arity, relpath). Params here are
    flat (scalars + one-level pointers, no function-pointer params), so a
    top-level comma count is the arity; `(void)`/empty is zero."""
    out = []
    for base in C_CLIENT_DIRS:
        for dp, _dirs, files in os.walk(base):
            for f in files:
                if not f.endswith((".h", ".hpp", ".c", ".cpp")):
                    continue
                path = os.path.join(dp, f)
                for fn, params, sym in _C_IMPORT_RE.findall(_read(path)):
                    p = params.strip()
                    arity = 0 if p in ("", "void") else p.count(",") + 1
                    out.append((sym, arity, os.path.relpath(path, REPO_ROOT), fn))
    return out


def verify_c_client(m):
    """Guard the hand-written C client (api.h et al.) against IDL drift: every
    WASM import it declares must name a real host call with a matching arity.
    The C client is a *subset* (native-only / toolchain-provided calls have no
    libc decl), so missing coverage is fine — only wrong or stale decls fail."""
    idl = {e["name"]: m.arity(e) for e in m.ordered if m.module(e) == "wasmos"}
    problems = []
    for sym, arity, rel, fn in _c_client_imports():
        if sym in C_CLIENT_ALLOWLIST:
            continue
        if sym not in idl:
            problems.append(
                f"C client declares WASM import '{sym}' ({fn}, {rel}) that is not "
                f"an IDL host call (stale/typo, or add it to the IDL)"
            )
        elif arity != idl[sym]:
            problems.append(
                f"C client '{sym}' arity {arity} != IDL {idl[sym]} ({fn}, {rel})"
            )
    return problems


def verify_source(m):
    problems = (
        verify_enum(m)
        + verify_warp(m)
        + verify_wasm3(m)
        + verify_aot(m)
        + verify_ring3(m)
        + verify_c_client(m)
    )
    if problems:
        for p in problems:
            print(f"gen_abi_hostcalls: {p}", file=sys.stderr)
        die("IDL does not match the live sources — reconcile before generating", code=3)
    print(
        f"gen_abi_hostcalls: IDL verified against the hand-written host-call sources "
        f"(swapped-in kernel tables self-skip; C client decls guarded against drift; "
        f"{m.count} host calls, ids 0..{m.count - 1})"
    )


def main():
    ap = argparse.ArgumentParser(description="Generate the WASM host-call ABI.")
    ap.add_argument(
        "--check",
        action="store_true",
        help="fail if any on-disk generated file differs from the IDL",
    )
    ap.add_argument(
        "--verify-source",
        action="store_true",
        help="fail if the IDL does not reproduce the live kernel tables",
    )
    args = ap.parse_args()

    try:
        model = Model(load_idl())
    except YamlUnavailable as exc:
        if args.check or args.verify_source:
            print(f"gen_abi_hostcalls: skipping ({exc})", file=sys.stderr)
            return
        die(str(exc))

    if args.verify_source:
        verify_source(model)
        return

    if args.check:
        stale = False
        for path, emit in OUTPUTS:
            want = emit(model)
            have = _read(path) if os.path.exists(path) else None
            if have != want:
                print(
                    f"gen_abi_hostcalls: {os.path.relpath(path, REPO_ROOT)} is stale",
                    file=sys.stderr,
                )
                stale = True
        if stale:
            die("run scripts/gen_abi_hostcalls.py to regenerate", code=2)
        print("gen_abi_hostcalls: all generated host-call files are up to date")
        return

    for path, emit in OUTPUTS:
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "w", encoding="utf-8") as f:
            f.write(emit(model))
        print(f"gen_abi_hostcalls: wrote {os.path.relpath(path, REPO_ROOT)}")


if __name__ == "__main__":
    main()
