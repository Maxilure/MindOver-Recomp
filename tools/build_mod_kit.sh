#!/bin/bash
# =============================================================================
# build_mod_kit.sh -- the Mod Kit for the Linux downloads
# =============================================================================
#
# Run it inside ubuntu:22.04 after `tools/linux_kit.sh packages` (like the
# launcher: a program built there runs on every system from 2022 on):
#   tools/build_mod_kit.sh <SDK install folder> <output file>
# The SDK install is the build kit's rexglue-install: the kit's sound decoder
# comes from its FFmpeg libraries. Needs the SDK submodule (SDL3, ImGui).
#
# (A script of its own, not a part of linux_kit.sh: that file's contents are
# in the build kit's cache key, and a new kit makes every player's next update
# compile the whole game again.)
# =============================================================================
set -euo pipefail
here=$(cd "$(dirname "$0")/.." && pwd)
sdk=$(cd "$1" && pwd)
out=$2
build=$(mktemp -d)
trap 'rm -rf "$build"' EXIT
clang=$(ls -d /usr/lib/llvm-*/bin | sort -V | tail -1)
cmake=$(command -v cmake || echo "$sdk/../buildtools/cmake/bin/cmake")
ninja=$(command -v ninja || echo "$sdk/../buildtools/ninja/ninja")
"$cmake" -S "$here/tools/mod_kit" -B "$build" -G Ninja -DCMAKE_BUILD_TYPE=Release "-DCMAKE_MAKE_PROGRAM=$ninja" \
  "-DCMAKE_C_COMPILER=$clang/clang" "-DCMAKE_CXX_COMPILER=$clang/clang++" \
  "-DCMAKE_EXE_LINKER_FLAGS=-static-libstdc++ -static-libgcc" "-DREXGLUE_INSTALL=$sdk" > "$build/log.txt" 2>&1 &&
  "$cmake" --build "$build" --target mod_kit -j "${JOBS:-$(nproc)}" >> "$build/log.txt" 2>&1 ||
  { grep -A8 'error' "$build/log.txt" | head -80; tail -20 "$build/log.txt"; exit 1; }
strip -o "$out" "$build/mod_kit"
echo "The Mod Kit needs: $(objdump -T "$out" | grep -o 'GLIBC_[0-9.]*' | sort -uV | tail -1), $(du -h "$out" | cut -f1)"
