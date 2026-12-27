#!/bin/bash
# Rebuilds the fixtures of test_warp_interleave with LLVM 20 and the SDK's
# wasm32 code-generation flags plus -fPIC/-fvisibility=default
# (docs/architecture/41-dynamic-libraries.md):
#   solo.wasm   a position-independent main module alone (a link set of one)
#   main2.wasm  NEEDS libb.wlp
#   main3.wasm  NEEDS liba.wlp, which NEEDS libb.wlp
# -mno-bulk-memory keeps wasm-ld from clearing bss with memory.fill in a start
# function, which the link-set profile does not need (every module's data range
# is zero when the loader hands it over). The outputs are checked in; rerun this
# only when a source changes.
#   LLVM_BIN=<dir with clang>  LLD_BIN=<dir with wasm-ld>  ./build.sh
set -euo pipefail
cd "$(dirname "$0")"
CC="${LLVM_BIN:-/opt/homebrew/opt/llvm@20/bin}/clang"
LD="${LLD_BIN:-/opt/homebrew/opt/lld@20/bin}/wasm-ld"
CFLAGS=(--target=wasm32-unknown-unknown -O2 -matomics -mno-nontrapping-fptoint -nostdlib
        -fno-builtin -mno-bulk-memory -fPIC -fvisibility=default)
LIB=(-shared --strip-debug --experimental-pic --unresolved-symbols=import-dynamic)
MAIN=(-pie --strip-debug --experimental-pic --import-memory --no-entry --export-dynamic
      --unresolved-symbols=import-dynamic)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
"$CC" "${CFLAGS[@]}" -c libb.c -o "$tmp/libb.o"
"$LD" "${LIB[@]}" "$tmp/libb.o" -o libb.wlp
"$CC" "${CFLAGS[@]}" -c liba.c -o "$tmp/liba.o"
"$LD" "${LIB[@]}" "$tmp/liba.o" libb.wlp -o liba.wlp
"$CC" "${CFLAGS[@]}" -c main.c -o "$tmp/main2.o"
"$LD" "${MAIN[@]}" "$tmp/main2.o" libb.wlp -o main2.wasm
"$CC" "${CFLAGS[@]}" -DINTERLEAVE_VIA_LIBA -c main.c -o "$tmp/main3.o"
"$LD" "${MAIN[@]}" "$tmp/main3.o" liba.wlp -o main3.wasm
"$CC" "${CFLAGS[@]}" -c solo.c -o "$tmp/solo.o"
"$LD" "${MAIN[@]}" "$tmp/solo.o" -o solo.wasm
