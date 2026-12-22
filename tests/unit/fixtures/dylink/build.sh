#!/bin/bash
# Rebuilds the dylink.0 fixtures of test_dylink from liba.c, libb.c and main.c
# with LLVM 20 (identical output to the LLVM 22 CI toolchain) and the SDK's wasm32 code-generation flags,
# plus -fPIC/-fvisibility=default (docs/architecture/41-dynamic-libraries.md):
# libb.wlp, liba.wlp (NEEDS libb.wlp) and the position-independent main module
# main.wasm (NEEDS liba.wlp). The outputs are checked in; rerun this only when
# a source changes, and update test_dylink.c's expectations with it.
#   LLVM_BIN=<dir with clang>  LLD_BIN=<dir with wasm-ld>  ./build.sh
set -euo pipefail
cd "$(dirname "$0")"
CC="${LLVM_BIN:-/opt/homebrew/opt/llvm@20/bin}/clang"
LD="${LLD_BIN:-/opt/homebrew/opt/lld@20/bin}/wasm-ld"
CFLAGS=(--target=wasm32-unknown-unknown -Oz -matomics -mno-nontrapping-fptoint -nostdlib
        -fno-builtin -fPIC -fvisibility=default)
LIB=(-shared --experimental-pic --unresolved-symbols=import-dynamic)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
"$CC" "${CFLAGS[@]}" -c libb.c -o "$tmp/libb.o"
"$LD" "${LIB[@]}" "$tmp/libb.o" -o libb.wlp
"$CC" "${CFLAGS[@]}" -c liba.c -o "$tmp/liba.o"
"$LD" "${LIB[@]}" "$tmp/liba.o" libb.wlp -o liba.wlp
"$CC" "${CFLAGS[@]}" -c main.c -o "$tmp/main.o"
"$LD" -pie --experimental-pic --import-memory --no-entry --export=wasmos_main --export-dynamic \
      --unresolved-symbols=import-dynamic "$tmp/main.o" liba.wlp -o main.wasm
