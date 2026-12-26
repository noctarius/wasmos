/* warp_aot.cpp - WASMOS ahead-of-time WARP compiler host tool.
 *
 * Reads a .wasm file, compiles it with the WARP single-pass JIT, and writes
 * the resulting native binary blob to a .warpbin file. The code is for the
 * target architecture the tool was built for (JIT_TARGET_*, set per tree by
 * src/tools/warp_aot/BUILD.py), independent of the host's.  The kernel can
 * then load this blob via initFromCompiledBinary() instead of JIT-compiling
 * at boot time.
 *
 * Usage: warp_aot [--link-set-member] [--cpu-features <list>] <input.wasm> <output.warpbin>
 * It also writes <output.warpbin>.abi: the host-call table tag the binary was
 * compiled against (WASMOS_HOSTCALL_ABI_TAG), then the CPU features its code
 * requires (WASMOS_APP_CPU_*), which make_wasmos_app copies into the
 * package's AOT record.
 *
 * --cpu-features names the optional CPU features the code may use, comma
 * separated: "lse" (aarch64 FEAT_LSE, the LSE atomics for the wasm
 * read-modify-writes), or "none", the default, for the architecture's
 * baseline. The recorded set is what the code actually uses (WARP's
 * BinaryModule::getRequiredCpuFeatures), so a module without
 * read-modify-writes compiled with "lse" still requires nothing.
 *
 * A module with a dylink.0 section, or any module given --link-set-member (a
 * fixed-layout main module, whose NEEDED list the packer adds afterwards), is
 * compiled as a member of a link set (docs/architecture/41-dynamic-libraries.md,
 * "WARP: One Instance per Module"): its imported globals, its memory size and
 * its segment bases are bound at instantiation, and every function import the
 * host-call table does not name is a DYNAMIC V2 import bound by name at load,
 * to another module's export through a call stub. The binary holds no load
 * address, so one build serves every link set.
 *
 * The symbol table uses DYNAMIC_LINK stubs whose function-pointer types match
 * the exact signatures in src/kernel/warp/link.cpp.  WARP records the type
 * signature (arity + return type) in the compiled binary; at kernel load time
 * initFromCompiledBinary() re-resolves the pointers from the kernel's live
 * symbol table.  The actual stub values here are never called. */

#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "src/WasmModule/WasmModule.hpp"
#include "src/core/common/BinaryModule.hpp"
#include "src/core/common/CpuFeatures.hpp"
#include "src/core/common/NativeSymbol.hpp"
#include "src/core/common/Span.hpp"
#include "src/core/common/function_traits.hpp"
#include "src/core/common/ILogger.hpp"

extern "C" {
#include "dylink.h"
#include "wasmos_wap_format.h"
}

/* The record's feature bits are WARP's, bit for bit. */
static_assert(vb::CpuFeature::AARCH64_LSE == WASMOS_APP_CPU_AARCH64_LSE,
              "WARP's and the .wap record's LSE bits differ");

/* -----------------------------------------------------------------------
 * Stub functions — one per distinct (return-type, arg-count) combination.
 * Types must exactly match the corresponding kernel hostcall signatures so
 * DYNAMIC_LINK records the correct WARP type signature in the compiled blob.
 * ----------------------------------------------------------------------- */

/* void return, 0 args  (+ void *ctx) */
static void stub_v0(void*) {}
static void stub_v1(uint32_t, void*) {}
/* void return, 4 args  (+ void *ctx) — env.abort */
static void stub_v4(uint32_t, uint32_t, uint32_t, uint32_t, void*) {}

/* uint32_t return, N args (+ void *ctx) */
static uint32_t stub_i0(void*) {
    return 0;
}
static uint32_t stub_i1(uint32_t, void*) {
    return 0;
}
static uint32_t stub_i2(uint32_t, uint32_t, void*) {
    return 0;
}
static uint32_t stub_i3(uint32_t, uint32_t, uint32_t, void*) {
    return 0;
}
static uint32_t stub_i4(uint32_t, uint32_t, uint32_t, uint32_t, void*) {
    return 0;
}
static uint32_t stub_i5(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, void*) {
    return 0;
}
/* 8 i32 args (ipc_send: dest, src, type, req_id, a0, a1, a2, a3, ctx) */
static uint32_t stub_i8(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t,
                        uint32_t, void*) {
    return 0;
}

/* Symbol table generated from abi/hostcalls.yaml (scripts/gen_abi_hostcalls.py);
 * mirrors the kernel WASMOS_SYMBOLS table so initFromCompiledBinary() can rebind
 * by position at load. Stubs (stub_i<N>/stub_v<N>) are defined above. */
#include "wasmos_symbols_aot.inc"
#include "wasmos_hostcall_ids.h"

/* The symbol table WARP links the module against. Position is the contract: the
 * kernel's initFromCompiledBinary() rebinds each entry by its index in this
 * array, so an entry added, removed or reordered here without the same change in
 * the kernel's WASMOS_SYMBOLS table silently binds a guest import to the wrong
 * host function. The returned span borrows a function-local static that lives
 * for the process's lifetime. */
static vb::Span<vb::NativeSymbol const> aot_symbols() {
    static vb::NativeSymbol syms[] = {WASMOS_AOT_SYMBOLS(DYNAMIC_LINK)};
    return vb::Span<vb::NativeSymbol const>(syms, sizeof(syms) / sizeof(syms[0]));
}

/* The placeholder every late-bound function import of a link-set member is
 * compiled against: DYNAMIC, so the binary records the import by its names and
 * signature and the kernel binds it at load. Never called. */
static void late_bound_placeholder(uint8_t const*, uint8_t*, void*) {}

/* WARP's signature string ("(ii)i", vb::SignatureType) for the function type
 * encoding `type` (dylink_type_signature), as the kernel's link-set loader
 * spells it (warp_link_signature); empty for a value type WARP has no letter
 * for. */
static std::string warp_signature(dylink_str_t type) {
    std::string out = "(";
    uint32_t i = 0;
    for (int vec = 0; vec < 2; ++vec) {
        if (i >= type.len || type.bytes[i] >= 0x80u || type.bytes[i] + i + 1u > type.len) {
            return std::string();
        }
        uint32_t count = type.bytes[i++];
        for (uint32_t k = 0; k < count; ++k) {
            switch (type.bytes[i++]) {
            case 0x7F:
                out += 'i';
                break;
            case 0x7E:
                out += 'I';
                break;
            case 0x7D:
                out += 'f';
                break;
            case 0x7C:
                out += 'F';
                break;
            default:
                return std::string();
            }
        }
        if (vec == 0) {
            out += ')';
        }
    }
    return out;
}

/* Whether the host-call table names `module`.`name`: the kernel binds such an
 * import to the host call unless another module of the link set defines it. */
static bool host_names(vb::Span<vb::NativeSymbol const> host, dylink_str_t module,
                       dylink_str_t name) {
    for (size_t i = 0; i < host.size(); ++i) {
        if (std::strlen(host[i].moduleName) == module.len &&
            std::memcmp(host[i].moduleName, module.bytes, module.len) == 0 &&
            std::strlen(host[i].symbol) == name.len &&
            std::memcmp(host[i].symbol, name.bytes, name.len) == 0) {
            return true;
        }
    }
    return false;
}

/* The symbols a link-set member is compiled against: the host-call table, then
 * a late-bound placeholder for every other function import. `names` keeps the
 * strings the placeholders point at. Returns false for an unreadable module or
 * a function type WARP cannot express. */
static bool member_symbols(const dylink_module_t& module, std::vector<vb::NativeSymbol>& out,
                           std::vector<std::string>& names) {
    vb::Span<vb::NativeSymbol const> host = aot_symbols();
    out.assign(host.data(), host.data() + host.size());
    dylink_iter_t it;
    dylink_import_t imp;
    std::memset(&it, 0, sizeof(it));
    names.reserve(3u * module.import_count + 1u); /* c_str()s stay valid */
    while (dylink_import_next(&module, &it, &imp)) {
        if (imp.kind != DYLINK_KIND_FUNC || host_names(host, imp.module, imp.name)) {
            continue;
        }
        dylink_str_t type;
        if (!dylink_type_signature(&module, imp.type_index, &type)) {
            return false;
        }
        std::string sig = warp_signature(type);
        if (sig.empty()) {
            return false;
        }
        names.emplace_back(reinterpret_cast<const char*>(imp.module.bytes), imp.module.len);
        const char* mod = names.back().c_str();
        names.emplace_back(reinterpret_cast<const char*>(imp.name.bytes), imp.name.len);
        const char* sym = names.back().c_str();
        names.push_back(sig);
        vb::NativeSymbol s;
        s.linkage = vb::NativeSymbol::Linkage::DYNAMIC;
        s.moduleName = mod;
        s.symbol = sym;
        s.signature = names.back().c_str();
        s.ptr = reinterpret_cast<void const*>(&late_bound_placeholder);
        s.importVersion = vb::NativeSymbol::ImportFnVersion::V2;
        out.push_back(s);
    }
    return true;
}

/* -----------------------------------------------------------------------
 * Minimal no-op logger
 * ----------------------------------------------------------------------- */

/* Discards everything WARP logs. The tool reports failures through the exception
 * text instead, so the compiler's running commentary would only be noise. */
struct NullLogger final : vb::ILogger {
    NullLogger& operator<<(char const*) override {
        return *this;
    }
    NullLogger& operator<<(vb::Span<char const> const&) override {
        return *this;
    }
    NullLogger& operator<<(uint32_t) override {
        return *this;
    }
};

/* -----------------------------------------------------------------------
 * main
 * ----------------------------------------------------------------------- */

/* Compile one .wasm to a .warpbin blob. argv[1] is the input path, argv[2] the
 * output; extra arguments are ignored. Returns 0 on success and 1 on any failure
 * — missing arguments, an empty or unreadable input, a WARP compilation error
 * (including an import the symbol table above does not provide), an empty
 * compiled span, or a write error. Progress and errors go to stderr, so stdout
 * stays clean.
 *
 * The output is raw WARP compiled-binary bytes with no container of its own; the
 * app packer appends it to a .wap. It is code for the tool's target
 * architecture, not necessarily the host's, which is why the WASM start
 * function is deliberately not run.
 * A failed write may leave a partial output file behind. */
/* The WASMOS_APP_CPU_* set a --cpu-features list names: "none", or feature
 * names separated by commas, each valid for the tool's target architecture.
 * Returns false for an unknown name or one of another architecture. */
static bool parse_cpu_features(const char* list, uint32_t* out) {
    *out = 0;
    if (strcmp(list, "none") == 0) {
        return true;
    }
    std::string names(list);
    size_t at = 0;
    while (at <= names.size()) {
        size_t comma = names.find(',', at);
        std::string name =
            names.substr(at, comma == std::string::npos ? std::string::npos : comma - at);
#if defined(JIT_TARGET_AARCH64)
        if (name == "lse") {
            *out |= WASMOS_APP_CPU_AARCH64_LSE;
        } else {
            return false;
        }
#else
        static_cast<void>(name);
        return false;
#endif
        if (comma == std::string::npos) {
            break;
        }
        at = comma + 1;
    }
    return true;
}

int main(int argc, char* argv[]) {
    bool member = false;
    uint32_t cpu_features = 0;
    int arg = 1;
    while (arg < argc && strncmp(argv[arg], "--", 2) == 0) {
        if (strcmp(argv[arg], "--link-set-member") == 0) {
            member = true;
            ++arg;
        } else if (strcmp(argv[arg], "--cpu-features") == 0 && arg + 1 < argc) {
            if (!parse_cpu_features(argv[arg + 1], &cpu_features)) {
                fprintf(stderr,
                        "warp_aot: --cpu-features %s: not a feature of this target "
                        "(aarch64: lse; or none)\n",
                        argv[arg + 1]);
                return 1;
            }
            arg += 2;
        } else {
            break;
        }
    }
    if (argc - arg < 2) {
        fprintf(stderr,
                "usage: warp_aot [--link-set-member] [--cpu-features <list>] <input.wasm> "
                "<output.warpbin>\n");
        return 1;
    }

    const char* in_path = argv[arg];
    const char* out_path = argv[arg + 1];

    /* Read WASM input. */
    FILE* fin = fopen(in_path, "rb");
    if (!fin) {
        perror(in_path);
        return 1;
    }
    fseek(fin, 0, SEEK_END);
    long wsz = ftell(fin);
    fseek(fin, 0, SEEK_SET);
    if (wsz <= 0) {
        fprintf(stderr, "warp_aot: empty or unreadable input: %s\n", in_path);
        fclose(fin);
        return 1;
    }
    std::vector<uint8_t> wasm((size_t)wsz);
    if (fread(wasm.data(), 1, (size_t)wsz, fin) != (size_t)wsz) {
        perror("fread");
        fclose(fin);
        return 1;
    }
    fclose(fin);

    /* WARP allocates through the hooks installed here; on the host these are the
     * C library's, not the kernel slab the in-kernel runtime installs. */
    vb::WasmModule::initEnvironment(malloc, realloc, free);

    NullLogger logger;
    /* maxRam unbounded, no debug build, no host ctx, 10 stack records -- the
     * same values vb::WasmModule's logger-only convenience constructor uses. */
    vb::WasmModule mod(UINT64_MAX, logger, false, nullptr, 10U);
    mod.setCpuFeatures(cpu_features);

    vb::Span<uint8_t const> bc(wasm.data(), wasm.size());
    /* The kernel's dylink.0 reader decides membership and the import list, as
     * in wasm_driver_start: a module it does not accept is loaded as a single
     * module there, so it is an error here only with --link-set-member. */
    dylink_module_t module;
    if (dylink_module_parse(wasm.data(), static_cast<uint32_t>(wasm.size()), &module) != 0) {
        if (member) {
            fprintf(stderr, "warp_aot: %s: malformed link-set member\n", in_path);
            return 1;
        }
    } else {
        member = member || module.has_dylink;
    }
    std::vector<vb::NativeSymbol> member_syms;
    std::vector<std::string> member_names;
    if (member && !member_symbols(module, member_syms, member_names)) {
        fprintf(stderr, "warp_aot: %s: a function import WARP cannot express\n", in_path);
        return 1;
    }
    /* A link-set member is compiled only: it is instantiated with its link
     * set's values, which exist only at load. */
    vb::WasmModule::CompileResult member_result;
    try {
        if (member) {
            mod.setLinkSetMember(true);
            member_result = mod.compile(
                bc, vb::Span<vb::NativeSymbol const>(member_syms.data(), member_syms.size()));
        } else {
            /* runStart=false: do not execute the WASM start function.
             * The tool only compiles WASM to native code; it does not run it.
             * Running would fail whenever the target is not the host's
             * architecture and is not needed for AOT binary extraction. */
            mod.initFromBytecode(bc, aot_symbols(), /*runStart=*/false);
        }
    } catch (std::exception& e) {
        fprintf(stderr, "warp_aot: WARP compilation failed: %s\n", e.what());
        return 1;
    } catch (...) {
        fprintf(stderr, "warp_aot: WARP compilation failed (unknown exception)\n");
        return 1;
    }

    vb::Span<uint8_t const> compiled =
        member ? member_result.getModule().span() : mod.getCompiledBinary();
    if (compiled.size() == 0) {
        fprintf(stderr, "warp_aot: getCompiledBinary() returned empty span\n");
        return 1;
    }

    FILE* fout = fopen(out_path, "wb");
    if (!fout) {
        perror(out_path);
        return 1;
    }
    if (fwrite(compiled.data(), 1, compiled.size(), fout) != compiled.size()) {
        perror("fwrite");
        fclose(fout);
        return 1;
    }
    fclose(fout);

    /* The CPU features the code executes instructions of, as the binary
     * records them (OPBVMET10). The binary is aligned as WARP allocated it. */
    vb::BinaryModule binary;
    try {
        binary.init(compiled);
    } catch (...) {
        fprintf(stderr, "warp_aot: the compiled binary does not parse\n");
        return 1;
    }
    uint32_t required = binary.getRequiredCpuFeatures();

    /* The table the binary's imports were bound against and the CPU features
     * it requires, beside it as `<output>.abi`: the packer copies both into
     * the .wap record, so a binary keeps its compiler's table and features
     * wherever it is packed. */
    std::string abi_path = std::string(out_path) + ".abi";
    FILE* fabi = fopen(abi_path.c_str(), "w");
    if (!fabi ||
        fprintf(fabi, "0x%08X\n0x%08X\n", (unsigned)WASMOS_HOSTCALL_ABI_TAG, (unsigned)required) <
            0) {
        perror(abi_path.c_str());
        if (fabi) {
            fclose(fabi);
        }
        return 1;
    }
    fclose(fabi);

    fprintf(stderr,
            "warp_aot: %s -> %s (%zu bytes%s)\n",
            in_path,
            out_path,
            compiled.size(),
            (required & WASMOS_APP_CPU_AARCH64_LSE) != 0u ? ", requires lse" : "");
    return 0;
}
