#!/usr/bin/env bash
set -euo pipefail

repo_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$repo_root"

mode="${1:-}"
shift || true

check_mode=0
build_dir="${QUALITY_BUILD_DIR:-out/default}"

# Adopt the toolchain the build directory already resolved, when the caller did
# not supply one.
#
# The fmt/lint targets pass every tool path and the clang-tidy plugin through the
# environment, so running this script through them and running it directly used
# to be two different gates: a bare run fell back to PATH and, worse, loaded no
# plugin -- which silently drops every wasmos-* check and reports success for a
# weaker lint than CI runs. Reading the same values out of the build directory's
# buildgen-tools.json (written by ./configure) makes the two equivalent,
# whichever way the script is invoked. An explicit environment override still
# wins; this only fills in blanks.
tool_value() {
    local name="$1"
    local tools="${build_dir}/buildgen-tools.json"
    [[ -f "$tools" ]] || return 1
    python3 -c 'import json, sys; print(json.load(open(sys.argv[1])).get(sys.argv[2], ""))' \
        "$tools" "$name" 2>/dev/null
}

adopt_tool() {
    local env_name="$1"
    local tool_name="$2"
    [[ -z "${!env_name:-}" ]] || return 0
    local value
    value="$(tool_value "$tool_name")" || return 0
    [[ -n "$value" ]] || return 0
    export "${env_name}=${value}"
}

adopt_tool CLANG_FORMAT clang-format
adopt_tool CLANG_TIDY clang-tidy
adopt_tool ZIG zig
adopt_tool GOFMT gofmt
adopt_tool GO go
adopt_tool RUSTFMT rustfmt
adopt_tool RUSTC rustc
adopt_tool CARGO cargo
adopt_tool CARGO_VENDOR_DIR cargo-vendor
adopt_tool ASC asc
adopt_tool BLACK black
adopt_tool RUFF ruff

# The plugin is a build artifact rather than a configured tool, so find it by name.
if [[ -z "${QUALITY_TIDY_PLUGIN:-}" ]]; then
    for _candidate in "${build_dir}/wasmos_tidy_plugin.dylib" \
                      "${build_dir}/wasmos_tidy_plugin.so"; do
        if [[ -f "$_candidate" ]]; then
            export QUALITY_TIDY_PLUGIN="$_candidate"
            break
        fi
    done
fi

# Allowlist of top-level directories that hold first-party source. Only files
# under these roots are formatted/linted; everything else is excluded by
# omission: vendored subtrees (libs/), others/, dot folders (.claude/, .github
# is intentionally not listed), build trees, node_modules, and top-level files.
# Edit this list to widen or narrow the scope.
allowed_roots=(src tests examples scripts)

usage() {
    cat <<'EOF'
Usage:
  ./scripts/quality.sh format [--check]
  ./scripts/quality.sh lint

Tool paths and the clang-tidy plugin are taken from QUALITY_BUILD_DIR's
buildgen-tools.json when not set explicitly, so a direct run matches the
`fmt-check` / `lint` / `quality` ninja targets AS LONG AS that directory is
configured and its plugin built. Where the plugin is missing this warns and lints without the
wasmos-* checks; the targets build it first, which is why they are the safer
way in.

Environment overrides:
  QUALITY_BUILD_DIR   Build directory used for clang-tidy and for tool
                      discovery (default: out/default)
  CLANG_FORMAT        Path to clang-format
  CLANG_TIDY          Path to clang-tidy
  RUN_CLANG_TIDY      Path to run-clang-tidy (default: beside clang-tidy)
  GO                  Path to go
  GOFMT               Path to gofmt
  ZIG                 Path to zig
  RUSTFMT             Path to rustfmt
  RUSTC               Path to rustc
  CARGO               Path to cargo of the pinned Rust release
                      (RUST_LIBRARY_TOOLCHAIN, scripts/buildgen/toolchains.py),
                      which formats and lints the Cargo crates
  CARGO_VENDOR_DIR    The vendored crates.io sources clippy reads offline
                      (ninja -C <build-dir> cargo-vendor fills it)
  ASC                 Path to the AssemblyScript compiler
  BLACK               Path to black (Python formatter)
  RUFF                Path to ruff (Python linter)
EOF
}

if [[ -z "$mode" ]]; then
    usage
    exit 1
fi

while [[ $# -gt 0 ]]; do
    case "$1" in
        --check)
            check_mode=1
            ;;
        *)
            echo "error: unknown argument: $1" >&2
            usage >&2
            exit 1
            ;;
    esac
    shift
done

declare -a c_format_files=()
declare -a c_tidy_files=()
declare -a go_files=()
declare -a zig_files=()
declare -a rust_format_files=()
declare -a rust_lint_files=()
declare -a cargo_crates=()
declare -a as_files=()
declare -a as_lint_files=()
declare -a py_files=()

# Announce the start of a per-language step (only emitted when it has work).
step() {
    printf '==> %s\n' "$*"
}

# Refuse a clang-format whose major version is not the pinned one.
#
# clang-format is not stable across major versions, and the disagreements are
# silent: 20 bin-packs a short braced initialiser list where 22 keeps one
# element per line. A developer formatting with a different major than CI
# therefore produces a tree that passes locally and fails the Quality gate with
# a diff nobody can reproduce -- which is exactly how it happened. The pin lives
# in .clang-format-version so this script and the workflow read one value.
require_clang_format_version() {
    local tool="$1"
    local pinned_file="${repo_root}/.clang-format-version"
    local pinned actual

    if [[ ! -f "$pinned_file" ]]; then
        return 0
    fi
    pinned="$(tr -d '[:space:]' <"$pinned_file")"
    actual="$("$tool" --version 2>/dev/null | grep -oE '[0-9]+\.[0-9]+\.[0-9]+' | head -1)"
    if [[ -z "$actual" ]]; then
        echo "error: could not read a version from '$tool'." >&2
        exit 1
    fi
    if [[ "${actual%%.*}" != "${pinned%%.*}" ]]; then
        echo "error: clang-format ${actual} does not match the pinned major from" >&2
        echo "       .clang-format-version (${pinned}). Formatting differs between" >&2
        echo "       majors, so this would disagree with CI." >&2
        echo "       Install it and point CLANG_FORMAT at it, e.g.:" >&2
        echo "         pip install 'clang-format==${pinned}'" >&2
        echo "         CLANG_FORMAT=\"\$(command -v clang-format)\" scripts/quality.sh format" >&2
        exit 1
    fi
}

find_tool() {
    local env_name="$1"
    shift
    local candidates=()
    local override="${!env_name:-}"
    if [[ -n "$override" ]]; then
        # An explicit override that does not resolve is an error, not a hint.
        # Falling through to the search list means the caller asked for a
        # specific tool and silently got a different one -- which is how CI ran
        # the LLVM toolchain's clang-format while believing it had the pinned
        # version, and reported the mismatch as if the pin itself were wrong.
        if [[ ! -x "$override" ]] && ! command -v "$override" >/dev/null 2>&1; then
            echo "error: ${env_name}='${override}' is not an executable." >&2
            exit 1
        fi
        candidates+=("$override")
    fi
    candidates+=("$@")

    local candidate
    for candidate in "${candidates[@]}"; do
        if [[ -x "$candidate" ]]; then
            printf '%s\n' "$candidate"
            return 0
        fi
        if command -v "$candidate" >/dev/null 2>&1; then
            command -v "$candidate"
            return 0
        fi
    done
    return 1
}

require_tool() {
    local env_name="$1"
    local help_message="$2"
    shift 2
    local tool
    if ! tool="$(find_tool "$env_name" "$@")"; then
        echo "error: ${help_message}" >&2
        exit 1
    fi
    printf '%s\n' "$tool"
}

# The directory of the Cargo crate file $1 belongs to: its nearest ancestor
# holding a Cargo.toml. Fails for a file in no crate.
cargo_crate_of() {
    local dir
    dir="$(dirname "$1")"
    while [[ "$dir" != "." && "$dir" != "/" ]]; do
        if [[ -f "$dir/Cargo.toml" ]]; then
            printf '%s\n' "$dir"
            return 0
        fi
        dir="$(dirname "$dir")"
    done
    return 1
}

add_cargo_crate() {
    local known
    for known in "${cargo_crates[@]}"; do
        [[ "$known" == "$1" ]] && return 0
    done
    cargo_crates+=("$1")
}

# True if $1 lives under one of the allowed top-level roots.
is_allowed_path() {
    local top="${1%%/*}"
    local root
    [[ "$top" == "$1" ]] && return 1 # top-level file (no directory): excluded
    for root in "${allowed_roots[@]}"; do
        [[ "$top" == "$root" ]] && return 0
    done
    return 1
}

collect_files() {
    local file
    while IFS= read -r -d '' file; do
        is_allowed_path "$file" || continue
        case "$file" in
            *.c|*.cc|*.cpp|*.cxx|*.h|*.hh|*.hpp)
                c_format_files+=("$file")
                # clang-tidy is scoped to C only. The freestanding C++ TUs
                # (kernel/warp glue, warp_aot host tools) compile with -std=gnu++17
                # against libc++ headers but no matching hosted C library, so
                # clang-tidy's standalone parse chokes on libc++ <wchar.h> even
                # though the real build compiles them. clang-format still covers
                # C++ above. TODO: add the right --extra-arg flags to lint C++.
                case "$file" in
                    *.c)
                        c_tidy_files+=("$file")
                        ;;
                esac
                ;;
            *.go)
                go_files+=("$file")
                ;;
            *.zig)
                zig_files+=("$file")
                ;;
            *.py)
                py_files+=("$file")
                ;;
            *.rs)
                # A Cargo crate's sources compile only with the crates its
                # Cargo.toml names and in the edition it states, which a lone
                # rustc or rustfmt does not know: cargo formats and lints them
                # (run_cargo_fmt, run_cargo_clippy).
                local crate
                if crate="$(cargo_crate_of "$file")"; then
                    add_cargo_crate "$crate"
                    continue
                fi
                rust_format_files+=("$file")
                case "$file" in
                    examples/rust/*)
                        rust_lint_files+=("$file")
                        ;;
                esac
                ;;
            *.ts)
                # Every .ts in this tree is AssemblyScript, generated bindings
                # aside -- those are rewritten by scripts/gen_abi_*.py.
                case "$file" in
                    abi/generated/*) ;;
                    tests/*)
                        # Formatted, but not linted standalone: the AS lint
                        # stage compiles each file alone in a temp directory,
                        # and these are staged and compiled for real by
                        # run-kernel-unit-tests, which is the stronger check.
                        as_files+=("$file")
                        ;;
                    *)
                        as_files+=("$file")
                        as_lint_files+=("$file")
                        ;;
                esac
                ;;
        esac
    # Tracked files AND untracked-but-not-ignored ones. The second list is not
    # optional: a file that has never been committed is invisible to
    # `git ls-files`, so the very commit that introduces a source file could not
    # have that file checked locally -- the gate passed, `git add` then made it
    # tracked, and CI (which checks out a tree where it IS tracked) formatted it
    # and failed. The two lists are disjoint by construction, so no dedup.
    done < <(
        git ls-files -z
        git ls-files -z --others --exclude-standard
    )
}

collect_files

run_clang_format() {
    local -a format_targets=("${c_format_files[@]}")
    if [[ ${#format_targets[@]} -eq 0 ]]; then
        return 0
    fi
    local clang_format
    clang_format="$(require_tool CLANG_FORMAT \
        "clang-format is required. Set CLANG_FORMAT or install LLVM clang-format." \
        clang-format /opt/homebrew/opt/llvm/bin/clang-format /usr/local/opt/llvm/bin/clang-format)"
    require_clang_format_version "$clang_format"

    if [[ "$check_mode" -eq 1 ]]; then
        step "Checking C/C++ formatting (clang-format)..."
        "$clang_format" --style=file --dry-run --Werror "${format_targets[@]}"
    else
        step "Formatting C/C++ sources (clang-format)..."
        "$clang_format" --style=file -i "${format_targets[@]}"
    fi
}

# AssemblyScript is formatted by prettier with the assemblyscript-prettier
# plugin, which parses with asc's own parser. clang-format used to do it, but it
# classifies .ts as C++ whatever the config says and mangles a decorated
# function's return type onto its own line; and stock prettier cannot parse this
# tree at all, because AssemblyScript puts decorators on plain functions
# (@external, @coroutine, @suspend) where the TypeScript spec allows them only
# on classes and their members.
run_prettier_assemblyscript() {
    if [[ ${#as_files[@]} -eq 0 ]]; then
        return 0
    fi
    local prettier="$repo_root/node_modules/.bin/prettier"
    if [[ ! -x "$prettier" ]]; then
        echo "prettier is required for AssemblyScript formatting. Run: npm install" >&2
        return 1
    fi
    if [[ "$check_mode" -eq 1 ]]; then
        step "Checking AssemblyScript formatting (prettier)..."
        "$prettier" --check "${as_files[@]}"
    else
        step "Formatting AssemblyScript sources (prettier)..."
        # Twice, deliberately. The plugin is not idempotent on input it has not
        # seen before: the first pass restructures, the second settles blank
        # lines between decorated declarations. It converges after two and is
        # stable from then on, so a single pass would leave a file that the
        # very next --check rejects.
        "$prettier" --write --log-level warn "${as_files[@]}"
        "$prettier" --write --log-level warn "${as_files[@]}"
    fi
}

run_gofmt() {
    if [[ ${#go_files[@]} -eq 0 ]]; then
        return 0
    fi
    local gofmt
    gofmt="$(require_tool GOFMT "gofmt is required. Set GOFMT or install Go." gofmt /usr/local/go/bin/gofmt)"

    if [[ "$check_mode" -eq 1 ]]; then
        step "Checking Go formatting (gofmt)..."
        local diff_output
        diff_output="$("$gofmt" -d "${go_files[@]}")"
        if [[ -n "$diff_output" ]]; then
            printf '%s\n' "$diff_output"
            echo "error: gofmt reported formatting changes" >&2
            exit 1
        fi
    else
        step "Formatting Go sources (gofmt)..."
        "$gofmt" -w "${go_files[@]}"
    fi
}

run_zig_fmt() {
    if [[ ${#zig_files[@]} -eq 0 ]]; then
        return 0
    fi
    local zig
    zig="$(require_tool ZIG "zig is required. Set ZIG or install Zig." zig)"

    if [[ "$check_mode" -eq 1 ]]; then
        step "Checking Zig formatting (zig fmt)..."
        "$zig" fmt --check "${zig_files[@]}"
    else
        step "Formatting Zig sources (zig fmt)..."
        "$zig" fmt "${zig_files[@]}"
    fi
}

run_rustfmt() {
    if [[ ${#rust_format_files[@]} -eq 0 ]]; then
        return 0
    fi
    local rustfmt
    rustfmt="$(require_tool RUSTFMT "rustfmt is required. Set RUSTFMT or install Rustfmt." rustfmt)"

    # skip_children stops rustfmt descending into `mod` declarations. An app
    # declares the WASMOS binding as a plain sibling module (`mod wasmos;`), which
    # resolves only in the layout wasmos-rustc stages, so descending would fail on
    # a module that is not there. Nothing is lost: every .rs file in the tree is
    # collected here as its own entry, the binding included, and a diff inside the
    # file being checked is still reported.
    if [[ "$check_mode" -eq 1 ]]; then
        step "Checking Rust formatting (rustfmt)..."
        "$rustfmt" --edition 2021 --config skip_children=true --check \
            "${rust_format_files[@]}"
    else
        step "Formatting Rust sources (rustfmt)..."
        "$rustfmt" --edition 2021 --config skip_children=true \
            "${rust_format_files[@]}"
    fi
}

# cargo of the pinned release, for the Cargo crates.
require_cargo() {
    require_tool CARGO "cargo of Rust RUST_LIBRARY_TOOLCHAIN (scripts/buildgen/toolchains.py) is required for the Cargo crates (${cargo_crates[*]}). Install it (rustup toolchain install <release> --component rust-src,clippy,rustfmt --target wasm32-unknown-unknown) and re-run ./configure, or set CARGO."
}

run_cargo_fmt() {
    if [[ ${#cargo_crates[@]} -eq 0 ]]; then
        return 0
    fi
    local cargo bin crate
    cargo="$(require_cargo)"
    # cargo fmt runs the rustfmt beside it: the pinned release's.
    bin="$(dirname "$cargo")"
    if [[ "$check_mode" -eq 1 ]]; then
        step "Checking Rust formatting of Cargo crates (cargo fmt)..."
        for crate in "${cargo_crates[@]}"; do
            PATH="$bin:$PATH" "$cargo" fmt --manifest-path "$crate/Cargo.toml" -- --check
        done
    else
        step "Formatting Rust sources of Cargo crates (cargo fmt)..."
        for crate in "${cargo_crates[@]}"; do
            PATH="$bin:$PATH" "$cargo" fmt --manifest-path "$crate/Cargo.toml"
        done
    fi
}

run_python_format() {
    if [[ ${#py_files[@]} -eq 0 ]]; then
        return 0
    fi
    local black
    black="$(require_tool BLACK \
        "black is required for Python formatting. Set BLACK or 'pip install black'." \
        black)"

    if [[ "$check_mode" -eq 1 ]]; then
        step "Checking Python formatting (black)..."
        "$black" --quiet --check "${py_files[@]}"
    else
        step "Formatting Python sources (black)..."
        "$black" --quiet "${py_files[@]}"
    fi
}

run_clang_tidy() {
    if [[ ${#c_tidy_files[@]} -eq 0 ]]; then
        return 0
    fi
    local clang_tidy
    clang_tidy="$(require_tool CLANG_TIDY \
        "clang-tidy is required. Set CLANG_TIDY or install LLVM clang-tidy." \
        clang-tidy /opt/homebrew/opt/llvm/bin/clang-tidy /usr/local/opt/llvm/bin/clang-tidy)"

    if [[ ! -f "$build_dir/compile_commands.json" ]]; then
        printf 'error: %q/compile_commands.json is missing. Configure it: ./configure %q\n' \
            "$build_dir" "$build_dir" >&2
        exit 1
    fi

    step "Linting C sources (clang-tidy)..."

    # The compile DB holds every first-party source with the flags of the
    # build step that compiles it (guest modules with the SDK driver's expanded
    # flags, unit tests with their test's flags, the other architecture's kernel
    # sources as index-only entries). A command that selects the host arch with
    # "-arch <x>" would make clang-tidy analyze the x86_64 kernel (and its
    # inline asm) as that arch and reject it, and "-arch" conflicts with any
    # injected --target off Darwin. So write a sanitized DB into a temp dir:
    # drop "-arch <x>" and inject the real per-file target derived from the
    # component's linker.metadata. native=true (kernel-
    # native services/drivers) and sources with no linker.metadata (kernel, boot,
    # tools) are x86_64; everything else (WASM userland) is wasm32.
    local tidy_db
    tidy_db="$(mktemp -d "${TMPDIR:-/tmp}/wasmos-tidy-db.XXXXXX")"
    trap 'rm -rf "$tidy_db"' RETURN

    # Freestanding targets must not pick up the macOS SDK, so the build passes
    # none. The host-built unit tests do need it (they use <pthread.h>,
    # <stdio.h>, ...), so pass it in for those entries only.
    local host_sysroot=""
    if [[ "$(uname -s)" == "Darwin" ]]; then
        host_sysroot="$(xcrun --sdk macosx --show-sdk-path 2>/dev/null || true)"
    fi

    python3 - "$build_dir/compile_commands.json" "$tidy_db/compile_commands.json" \
        "$repo_root" "$host_sysroot" <<'PY'
import json, os, shlex, sys

src_db, out_db, root = sys.argv[1], sys.argv[2], os.path.abspath(sys.argv[3])
host_sysroot = sys.argv[4] if len(sys.argv) > 4 else ""

# Host build tools are build-time tooling with little lint value, so exclude
# them from clang-tidy entirely (dropped from the sanitized DB below).
HOST_TOOLS = ("scripts/", "src/tools/")

# Translation units that only instantiate a vendored header-only library
# (NANOSVG_IMPLEMENTATION): their code is the subtree's, which lint skips like
# the rest of libs/, and they are built for host and wasm32 alike, so neither
# lint target fits them.
VENDORED_IMPL = ("src/shared/nanosvg/",)

# WASM userland with no linker.metadata of its own: the freestanding libc, the
# wasm libsys variant and libui are all compiled for wasm32 by the real build and
# use __builtin_wasm_*, so they must not be linted as x86.
WASM_TREES = ("src/libc/", "src/libsys/wasm/", "src/libui/")

# First-party code built both into an SDK library for wasm32, against the
# freestanding libc, and into a host tool (the packer): linted once, as the
# wasm32 compile; the host compile line is dropped.
DUAL_BUILT = ("src/shared/tinyvg/",)

def decide(path):
    """Return (kind, extra_flags). kind: None=skip, 'wasm', 'x86', or 'host'."""
    rel = os.path.relpath(os.path.abspath(path), root)
    if rel.startswith(HOST_TOOLS) or rel.startswith(VENDORED_IMPL):
        return None, []
    # Unit tests are built and run on the host against the host libc, not
    # freestanding: they must keep the host target and host header resolution.
    if rel.startswith("tests/"):
        return "host", []
    if rel.startswith(WASM_TREES) or rel.startswith(DUAL_BUILT):
        return "wasm", []
    if rel.startswith("src/boot/"):
        # UEFI: 16-bit wchar_t, so L"" literals need -fshort-wchar to parse.
        return "x86", ["-fshort-wchar"]
    d = os.path.dirname(os.path.abspath(path))
    while True:
        meta = os.path.join(d, "linker.metadata")
        if os.path.isfile(meta):
            native = False
            for line in open(meta):
                s = line.split("#", 1)[0].replace(" ", "").strip()
                if s.startswith("native=true"):
                    native = True
                    break
                if s.startswith("native=false"):
                    native = False
                    break
            return ("x86" if native else "wasm"), []
        if d == root or d == os.path.dirname(d):
            # No component metadata up to the repo root: kernel core.
            return "x86", []
        d = os.path.dirname(d)

out = []
for e in json.load(open(src_db)):
    kind, extra = decide(e["file"])
    if kind is None:
        continue  # excluded from linting (see HOST_TOOLS, VENDORED_IMPL)
    # Arguments stay a list end to end: re-joining and splitting on whitespace
    # strips the quotes from values such as -DMBEDTLS_CONFIG_FILE="cfg.h".
    toks = list(e["arguments"]) if "arguments" in e else shlex.split(e.get("command", ""))
    rel = os.path.relpath(os.path.abspath(e["file"]), root)
    if rel.startswith(DUAL_BUILT) and "--target=wasm32-unknown-unknown" not in toks:
        continue  # the host build of DUAL_BUILT code; its wasm32 entry is linted
    had_arch = "-arch" in toks
    res, i = [], 0
    while i < len(toks):
        if toks[i] == "-arch":  # strip host-arch selector (Apple driver)
            i += 2
            continue
        # The build's -Werror gates compile warnings; under clang-tidy it would
        # turn a warning in a filtered-out header into a silent per-file failure.
        # Lint failures come from .clang-tidy's WarningsAsErrors instead.
        if toks[i] == "-Werror" or toks[i].startswith("-Werror="):
            i += 1
            continue
        res.append(toks[i])
        i += 1
    if kind == "host":
        # Host-built unit tests. Exactly one libc may be visible in a TU: our
        # headers redeclare strcpy/memcpy/..., which does not parse once the
        # host's <string.h> has defined those names as _FORTIFY_SOURCE macros
        # (macOS SDK). Which libc wins is a per-test property and each test's
        # own flags encode it — -I for the tests that compile against our
        # libc, -iquote for the ones that take the host's — so the command is
        # used as-is. Only the sysroot is added, and no target is injected: a
        # freestanding one hides <pthread.h> and <sched.h>, so the host arch and
        # sysroot stand.
        if host_sysroot:
            res[1:1] = ["-isysroot", host_sysroot]
    elif kind == "wasm":
        # WASM userland uses __builtin_wasm_*; force the wasm32 target on every
        # platform, whatever the entry's command selected.
        res[1:1] = ["--target=wasm32-unknown-unknown"]
    else:
        # Retarget only when the command selected the host arch via -arch
        # (macOS: arm64), which can't parse x86_64 inline asm. Where the command
        # already targets the host correctly (no -arch, e.g. Linux x86_64),
        # leave the target alone so host header resolution keeps working (a bare
        # -none-elf there breaks <stdint.h>). But extra flags (e.g. -fshort-wchar
        # for boot's CHAR16 literals) are needed to parse on every platform, so
        # always apply them.
        inject = (["--target=x86_64-unknown-none-elf"] if had_arch else []) + extra
        if inject:
            res[1:1] = inject
    e["arguments"] = res
    e.pop("command", None)
    out.append(e)
json.dump(out, open(out_db, "w"))
PY

    # clang-tidy can only analyze files that have an entry in the compile DB
    # (sources nothing compiles, such as a file excluded from every build).
    # Skip the rest silently.
    local -a tidy=()
    local f
    for f in "${c_tidy_files[@]}"; do
        if grep -Fq "\"$repo_root/$f\"" "$tidy_db/compile_commands.json"; then
            tidy+=("$f")
        fi
    done
    if [[ ${#tidy[@]} -eq 0 ]]; then
        return 0
    fi

    # Load the wasmos clang-tidy plugin so the wasmos-* checks run. Its absence
    # is reported rather than passed over: clang-tidy would simply not run those
    # checks and the gate would report success for a lint CI does not consider
    # sufficient. `ninja -C <dir> lint` builds it as a dependency.
    local -a load_args=()
    if [[ -n "${QUALITY_TIDY_PLUGIN:-}" && -f "$QUALITY_TIDY_PLUGIN" ]]; then
        load_args+=(-load "$QUALITY_TIDY_PLUGIN")
    else
        echo "warning: wasmos clang-tidy plugin not found under '${build_dir}';" >&2
        echo "         the wasmos-* checks are NOT running. Build it with:" >&2
        printf '           ninja -C %q wasmos_tidy_plugin\n' "$build_dir" >&2
    fi

    # Diagnose headers under the SAME roots the file allowlist uses, anchored at
    # the repository root so the two cannot disagree.
    #
    # .clang-tidy's HeaderFilterRegex is unanchored and cannot be otherwise --
    # it has no repository root to anchor to, and clang-tidy's regex engine is
    # POSIX ERE with no negative lookahead to exclude a subtree with. Unanchored,
    # "/(src|tests|...)/"  matches any vendored path that happens to contain such
    # a component, and libs/lwip/src/include/... does: lwip's headers were being
    # diagnosed through every first-party translation unit that includes them.
    # Computing the filter here is what makes "only these roots" true rather than
    # approximately true.
    local header_filter
    header_filter="^$(printf '%s' "$repo_root" | sed 's/[][\\.*^$+?(){}|]/\\&/g')/($(
        IFS='|'
        printf '%s' "${allowed_roots[*]}"
    ))/"

    # run-clang-tidy runs one clang-tidy per translation unit, in parallel
    # across every core, over each file of the compile DB it is given; it exits
    # non-zero when any instance does. Its positional arguments are regexes
    # matched anywhere in a path (foo.c would also select foo.cc), so the file
    # set is passed as the DB itself, cut down to exactly the files above. The
    # script ships with LLVM beside clang-tidy. It is looked up beside the real
    # clang-tidy binary after symlinks are resolved, so a versioned name such as
    # /usr/bin/clang-tidy-22 finds /usr/lib/llvm-22/bin/run-clang-tidy from the
    # same release.
    python3 - "$tidy_db/compile_commands.json" "$repo_root" "${tidy[@]}" <<'PY'
import json, os, sys

db_path, root, files = sys.argv[1], sys.argv[2], sys.argv[3:]
wanted = {os.path.join(root, f) for f in files}
db = json.load(open(db_path))
kept = [e for e in db if os.path.join(e["directory"], e["file"]) in wanted]
json.dump(kept, open(db_path, "w"))
PY
    local run_clang_tidy
    run_clang_tidy="$(require_tool RUN_CLANG_TIDY \
        "run-clang-tidy is required. Set RUN_CLANG_TIDY or install LLVM clang-tidy." \
        "$(dirname "$(python3 -c 'import os, sys; print(os.path.realpath(sys.argv[1]))' \
            "$(command -v "$clang_tidy")")")/run-clang-tidy" run-clang-tidy)"

    # -hide-progress exists from LLVM 21 on; older run-clang-tidy rejects it.
    local progress_args=()
    if "$run_clang_tidy" -h 2>/dev/null | grep -q -- '-hide-progress'; then
        progress_args=(-hide-progress)
    fi

    "$run_clang_tidy" -clang-tidy-binary "$clang_tidy" "${load_args[@]}" -p "$tidy_db" -quiet \
        "${progress_args[@]}" -header-filter="$header_filter"
}

run_go_lint() {
    if [[ ! -f "examples/go/hello/hello_go.go" ]]; then
        return 0
    fi
    local go
    go="$(require_tool GO "go is required. Set GO or install Go." go /usr/local/go/bin/go)"

    step "Linting Go sources (go vet)..."
    local stage_dir
    stage_dir="$(mktemp -d "${TMPDIR:-/tmp}/wasmos-go-lint.XXXXXX")"
    trap 'rm -rf "$stage_dir"' RETURN

    cp "examples/go/hello/hello_go.go" "$stage_dir/hello_go.go"
    cp "src/libc/go/wasmos.go" "$stage_dir/wasmos.go"
    cp "src/libc/go/coroutine.go" "$stage_dir/coroutine.go"
    # wasmos.go uses the generated error constants, staged beside it as in the SDK.
    cp "abi/generated/go/wasmos_status.go" "$stage_dir/wasmos_status.go"

    (
        cd "$stage_dir"
        GO111MODULE=off "$go" vet .
    )
}

run_zig_lint() {
    if [[ ${#zig_files[@]} -eq 0 ]]; then
        return 0
    fi
    local zig
    zig="$(require_tool ZIG "zig is required. Set ZIG or install Zig." zig)"
    step "Linting Zig sources (zig ast-check)..."
    # zig ast-check accepts a single file per invocation.
    local f
    for f in "${zig_files[@]}"; do
        "$zig" ast-check "$f"
    done
}

run_rust_lint() {
    if [[ ${#rust_lint_files[@]} -eq 0 ]]; then
        return 0
    fi
    local rustc
    rustc="$(require_tool RUSTC "rustc is required. Set RUSTC or install Rust." rustc)"

    step "Linting Rust sources (rustc -Dwarnings)..."

    # An app declares the WASMOS binding as a plain sibling module (`mod wasmos;`),
    # which is what an out-of-tree app can write, so the module does not resolve
    # where the source sits. wasmos-rustc builds the layout that makes it resolve;
    # this stage reproduces it, so a file is linted in the same shape it is
    # compiled in. coroutine.rs and the library bindings go under wasmos/
    # because wasmos.rs declares them as child modules (`pub mod coroutine;`);
    # the bindings of the Kconfig-switched libraries (libz.rs, libzstd.rs,
    # libbz2.rs, liblzma.rs, libcompress.rs) are sibling modules an app declares itself
    # (`mod libz;`), staged beside it below.
    local stage
    stage="$(mktemp -d "${TMPDIR:-/tmp}/wasmos-rust-lint.XXXXXX")"
    trap 'rm -rf "$stage"' RETURN
    cp "$repo_root/src/libc/rust/wasmos.rs" "$stage/"
    mkdir -p "$stage/wasmos"
    cp "$repo_root/src/libc/rust/coroutine.rs" "$repo_root/src/libc/rust/libcbor.rs" \
        "$repo_root/src/libc/rust/libvg.rs" "$repo_root/src/libc/rust/libtls.rs" "$stage/wasmos/"

    local file
    for file in "${rust_lint_files[@]}"; do
        local out_file rc staged
        # The Xs must be the LAST characters of the template: BSD/macOS mktemp
        # substitutes only a trailing run of them, so a template ending in an
        # extension is taken literally and every run gets the SAME path. Combined
        # with `set -e` skipping a cleanup line after a failing rustc, that turned
        # one legitimate lint failure into a gate that stayed red on every later
        # run with "mkstemp failed: File exists" -- a message about nothing in the
        # code. The file is removed whether rustc succeeds or not, and rustc does
        # not care that the name has no .rmeta suffix.
        out_file="$(mktemp "${TMPDIR:-/tmp}/wasmos-rust-lint-out.XXXXXX")"
        staged="$stage/$(basename "$file")"
        # Restaged for each file: linting libz.rs itself stages it at, and
        # then removes it from, the same path.
        cp "$repo_root/src/libc/rust/libz.rs" "$repo_root/src/libc/rust/libzstd.rs" \
            "$repo_root/src/libc/rust/libbz2.rs" "$repo_root/src/libc/rust/liblzma.rs" \
            "$repo_root/src/libc/rust/libcompress.rs" "$stage/"
        cp "$file" "$staged"
        rc=0
        "$rustc" \
            --edition=2021 \
            --emit metadata \
            --crate-type cdylib \
            --target wasm32-unknown-unknown \
            -Dwarnings \
            "$staged" \
            -o "$out_file" || rc=$?
        rm -f "$out_file" "$staged"
        if [[ $rc -ne 0 ]]; then
            return "$rc"
        fi
    done
}

# clippy over every Cargo crate for the target it is built for, offline and
# --locked against the vendored crates.io sources, every warning an error. The
# check build uses rustup's prebuilt wasm32 core; position independence is a
# matter of the real build (cargo_wasm_module), not of the lint.
run_cargo_clippy() {
    if [[ ${#cargo_crates[@]} -eq 0 ]]; then
        return 0
    fi
    local cargo bin crate vendor
    cargo="$(require_cargo)"
    bin="$(dirname "$cargo")"
    vendor="${CARGO_VENDOR_DIR:-}"
    if [[ -z "$vendor" || ! -d "$vendor" ]]; then
        echo "error: the vendored crates.io sources (${vendor:-CARGO_VENDOR_DIR unset}) are missing; fill them with: ninja -C ${build_dir} cargo-vendor" >&2
        exit 1
    fi
    step "Linting Cargo crates (cargo clippy -Dwarnings)..."
    for crate in "${cargo_crates[@]}"; do
        PATH="$bin:$PATH" "$cargo" clippy --quiet --offline --locked \
            --manifest-path "$crate/Cargo.toml" \
            --target wasm32-unknown-unknown \
            --target-dir "${build_dir}/cargo-clippy" \
            --config 'source.crates-io.replace-with="wasmos-vendor"' \
            --config "source.wasmos-vendor.directory=\"${vendor}\"" \
            -- -Dwarnings
    done
}

copy_if_needed() {
    local source_file="$1"
    local dest_file="$2"
    if [[ -f "$source_file" ]]; then
        cp "$source_file" "$dest_file"
    fi
}

run_assemblyscript_lint() {
    if [[ ${#as_files[@]} -eq 0 ]]; then
        return 0
    fi
    local asc
    asc="$(require_tool ASC \
        "AssemblyScript compiler 'asc' is required. Run npm install or set ASC." \
        "$repo_root/node_modules/.bin/asc" asc)"

    step "Linting AssemblyScript sources (asc)..."
    local file
    for file in "${as_lint_files[@]}"; do
        local stage_dir entry_file out_file
        stage_dir="$(mktemp -d "${TMPDIR:-/tmp}/wasmos-asc-lint.XXXXXX")"
        entry_file="$stage_dir/$(basename "$file")"
        out_file="$stage_dir/out.wasm"

        cp "$file" "$entry_file"

        # Stage the whole AS libc, exactly as the SDK's wasmos-asc does for the
        # real builds. asc compiles only what the entry
        # transitively imports, so an unreferenced file costs nothing -- and
        # the alternative, a condition per module, means every new libc module
        # has to be remembered here as well as in the build.
        local libc_module
        for libc_module in \
            src/libc/assemblyscript/wasmos.ts \
            src/libc/assemblyscript/coroutine.ts \
            src/libc/assemblyscript/eventloop.ts \
            src/libc/assemblyscript/chan.ts \
            abi/generated/assemblyscript/wasmos_imports.ts \
            abi/generated/assemblyscript/wasmos_status.ts; do
            copy_if_needed "$libc_module" "$stage_dir/$(basename "$libc_module")"
        done
        # The library-mode modules wasmos-asc stages for a main module that
        # names shared libraries (the libcbor.wlp, libvg.wlp, libtls.wlp,
        # libz.wlp, libzstd.wlp, libbz2.wlp, liblzma.wlp and libcompress.wlp
        # bindings).
        for libc_module in src/libc/assemblyscript/library/*.ts; do
            copy_if_needed "$libc_module" "$stage_dir/$(basename "$libc_module")"
        done

        # The module's own siblings: a driver split across files imports them as
        # "./name", and the build stages them beside it (scripts/sdk/wasmos-asc).
        # Unreferenced ones cost nothing.
        local sibling
        for sibling in "$(dirname "$file")"/*.ts; do
            if [[ "$sibling" != "$file" ]]; then
                copy_if_needed "$sibling" "$stage_dir/$(basename "$sibling")"
            fi
        done

        # Source directories several modules share: a module's BUILD.py lists
        # them beside its own files (the UART backends link
        # src/drivers/tty/serial/serial_core.ts, the clock backends
        # src/drivers/rtc/core/rtc_core.ts), and the build stages them the same way,
        # so the lint must too.
        local shared_dir shared
        for shared_dir in src/drivers/tty/serial src/drivers/rtc/core; do
            for shared in "$shared_dir"/*.ts; do
                if [[ "$shared" != "$file" ]]; then
                    copy_if_needed "$shared" "$stage_dir/$(basename "$shared")"
                fi
            done
        done

        if grep -q '"\./libui"' "$file"; then
            copy_if_needed "src/libui/assemblyscript/libui.ts" "$stage_dir/libui.ts"
        fi

        if [[ "$file" == "src/libc/assemblyscript/runtime.ts" ]]; then
            # runtime.ts imports main from ./app and hands it to runMain, whose
            # parameter type is (Array<string>) => i32. Match that signature (and
            # the real apps') or asc rejects the stub with TS2322.
            cat > "$stage_dir/app.ts" <<'EOF'
export function main(_args: Array<string>): i32 {
    return 0;
}
EOF
        fi

        # Same transform and features the real build applies (see
        # scripts/sdk/wasmos-asc): without the transform a @coroutine function
        # is compiled raw and the gate fails on generated-code that was never
        # meant to exist; without threads the channel client's atomics
        # (chan.ts) do not compile.
        "$asc" "$entry_file" \
            --transform "$repo_root/tools/as_coroutine_transform.mjs" \
            --target release -Osize --runtime minimal --enable threads --noAssert \
            --outFile "$out_file"
        rm -rf "$stage_dir"
    done
}

run_python_lint() {
    if [[ ${#py_files[@]} -eq 0 ]]; then
        return 0
    fi
    local ruff
    ruff="$(require_tool RUFF \
        "ruff is required for Python linting. Set RUFF or 'pip install ruff'." \
        ruff)"
    step "Linting Python sources (ruff)..."
    "$ruff" check "${py_files[@]}"
}

# Advisory: report bare `return -1;` in first-party service/driver code. Distinct
# named/packed errors are required (see docs/architecture/34 + the named-error
# rule); this inventories the remaining offenders. Non-fatal until the backlog is
# cleared, then it should be flipped to a hard failure.
run_error_code_lint() {
    step "Scanning for bare 'return -1' in services/drivers (advisory)..."
    local -a hits=()
    local f
    for f in "${c_format_files[@]}" "${as_files[@]}" "${zig_files[@]}"; do
        case "$f" in
            src/services/*|src/drivers/*) ;;
            *) continue ;;
        esac
        case "$f" in *.h|*.hh|*.hpp) continue ;; esac
        while IFS= read -r line; do
            hits+=("$f:$line")
        done < <(grep -nE 'return[[:space:]]*\(?-1\)?[[:space:]]*;' "$f" 2>/dev/null | cut -d: -f1)
    done
    if [[ ${#hits[@]} -eq 0 ]]; then
        echo "  none"
        return 0
    fi
    echo "  ${#hits[@]} occurrence(s) of bare 'return -1;' (advisory, not a failure):"
    printf '    %s\n' "${hits[@]}"
}

# Verify every generated ABI artefact matches its IDL (errors, host calls,
# opcodes, value constants, native system calls). Skips (does not fail) when PyYAML is unavailable,
# since the checked-in generated files drive normal builds.
run_abi_gen_check() {
    local py="${PYTHON:-python3}"
    command -v "$py" >/dev/null 2>&1 || { echo "abi gen check: no python3, skipping"; return 0; }
    step "Checking generated ABI is in sync with abi/errors.yaml..."
    "$py" "$repo_root/scripts/gen_abi_errors.py" --check
    step "Checking generated host-call ABI is in sync with abi/hostcalls.yaml..."
    "$py" "$repo_root/scripts/gen_abi_hostcalls.py" --check
    step "Verifying host-call ids match warp_ring3.h..."
    "$py" "$repo_root/scripts/gen_abi_hostcalls.py" --verify-source
    step "Checking generated opcode ABI is in sync with abi/opcodes.yaml..."
    "$py" "$repo_root/scripts/gen_abi_opcodes.py" --check
    step "Verifying opcodes match wasmos_driver_abi.h..."
    "$py" "$repo_root/scripts/gen_abi_opcodes.py" --verify-source
    step "Checking generated constant ABI is in sync with abi/constants.yaml..."
    "$py" "$repo_root/scripts/gen_abi_constants.py" --check
    step "Verifying constants match wasmos_driver_abi.h..."
    "$py" "$repo_root/scripts/gen_abi_constants.py" --verify-source
    step "Checking generated system-call ABI is in sync with abi/syscalls.yaml..."
    "$py" "$repo_root/scripts/gen_abi_syscalls.py" --check
    step "Checking generated native-library bridges are in sync with their *.nlib.yaml..."
    "$py" "$repo_root/scripts/gen_native_lib.py" --check
    # Boots nothing, so it belongs here rather than in the QEMU suite: a test
    # file in no battery would never run, and only this catches it.
    step "Verifying every test file belongs to exactly one battery..."
    "$py" "$repo_root/scripts/run_unittest_suite.py" --verify-batteries
}

case "$mode" in
    format)
        run_clang_format
        run_prettier_assemblyscript
        run_gofmt
        run_zig_fmt
        run_rustfmt
        run_cargo_fmt
        run_python_format
        ;;
    lint)
        run_clang_tidy
        run_go_lint
        run_zig_lint
        run_rust_lint
        run_cargo_clippy
        run_assemblyscript_lint
        run_python_lint
        run_abi_gen_check
        run_error_code_lint
        ;;
    *)
        echo "error: unknown mode: $mode" >&2
        usage >&2
        exit 1
        ;;
esac
