#!/bin/bash
# =============================================================================
# linux_kit.sh -- everything a Linux PC needs to build the game, in one folder
# =============================================================================
#
# The game has to be built on the player's PC (that needs default.xex, which
# never goes online). This makes the BUILD KIT the AppImage carries
# (launcher/setup.cpp "THE BUILD KIT"), so the player installs nothing:
#
#   <out>/rexglue-install/       the ReXGlue SDK, built with our patches
#   <out>/buildtools/llvm/       clang + lld (from apt.llvm.org) and the
#                                libraries they need
#   <out>/buildtools/sysroot/    the C and C++ headers and start files the
#                                compiler builds against (glibc 2.35, GCC 14's
#                                libstdc++). clang finds them by itself:
#                                llvm/bin/clang.cfg. What the PC has installed
#                                doesn't matter then, not even its headers.
#   <out>/buildtools/cmake ninja glslc python
#   <out>/buildtools/runtime/    libstdc++ + libgcc_s, for PCs whose own are
#                                older than the game needs (Debian 12, Ubuntu
#                                22.04; launcher/game_process.cpp)
#
# WHERE IT RUNS: in Ubuntu 22.04 (a container), as root. A program runs on its
# own glibc or newer, so an old system reaches the most PCs: glibc 2.35 =
# early 2022.
#   podman run --rm -v $PWD:/repo -v <sdk copy>:/sdk -v <out>:/kit \
#     --entrypoint /repo/tools/linux_kit.sh ubuntu:22.04 all
# /sdk = the SDK's source with our patches applied and all its libraries.
#
#   linux_kit.sh packages   the packages the steps below need
#   linux_kit.sh sdk        build the SDK            (JOBS=<n>, default: all cores)
#   linux_kit.sh tools      collect the tools        (doesn't need the SDK)
#   linux_kit.sh all        the three in a row
#   linux_kit.sh launcher   the launcher -> <out>/launcher (not part of the kit:
#                           it changes with every build; it's made here so it
#                           starts on old systems too; VERSION=<n> = an
#                           experimental build's number)
# =============================================================================
set -euo pipefail

# Pinned (bump on purpose, never "latest"); the hashes are the publishers'.
LLVM=23
GCC=14
CMAKE_VERSION=4.4.5
CMAKE_SHA=ed85135c5a5135b45e50423cb406dea04ca3338da0b8ef3c9ede963559680be0
NINJA_VERSION=1.13.2
NINJA_SHA=5749cbc4e668273514150a80e387a957f933c6ed3f5f11e03fb30955e2bbead6
PYTHON_RELEASE=20261215
PYTHON_VERSION=3.12.16
PYTHON_SHA=482ab7e324d42b0701f9ae88a8a86e9591b84a9a89d69e91d760796474609aad
VULKAN_SDK_VERSION=1.4.363.0   # only its glslc

# (Absolute: the steps change folders, and the script may be called as
# "tools/linux_kit.sh".)
HERE=$(cd "$(dirname "$0")" && pwd)
SDK=${SDK:-/sdk}
KIT=${KIT:-/kit}
T=$KIT/buildtools
TRIPLE=x86_64-linux-gnu

fetch() {  # <url> <file> [sha256]
  curl -fsSL --retry 5 --retry-all-errors -o "$2" "$1"
  [ -z "${3:-}" ] || echo "$3  $2" | sha256sum -c - >/dev/null
}

packages() {
  export DEBIAN_FRONTEND=noninteractive
  apt-get update -q
  apt-get install -y -q --no-install-recommends \
    ca-certificates curl gnupg git python3 pkg-config unzip xz-utils patchelf software-properties-common \
    libx11-dev libx11-xcb-dev libxext-dev libxrandr-dev libxcursor-dev libxi-dev libxss-dev libxfixes-dev \
    libxtst-dev libxkbcommon-dev libwayland-dev wayland-protocols libdecor-0-dev libegl-dev libgl-dev \
    libasound2-dev libpulse-dev libpipewire-0.3-dev libdbus-1-dev libudev-dev libdrm-dev libgbm-dev \
    libusb-1.0-0-dev
  add-apt-repository -y ppa:ubuntu-toolchain-r/test
  curl -fsSL https://apt.llvm.org/llvm-snapshot.gpg.key -o /etc/apt/trusted.gpg.d/apt.llvm.org.asc
  . /etc/os-release
  # (The newest LLVM lives in the repository without a number until the next
  # one starts: both are listed, whichever has it wins.)
  for suite in "llvm-toolchain-$VERSION_CODENAME-$LLVM" "llvm-toolchain-$VERSION_CODENAME"; do
    if curl -fsIL "https://apt.llvm.org/$VERSION_CODENAME/dists/$suite/Release" >/dev/null; then
      echo "deb http://apt.llvm.org/$VERSION_CODENAME/ $suite main" >> /etc/apt/sources.list.d/llvm.list
    fi
  done
  apt-get update -q
  apt-get install -y -q --no-install-recommends clang-$LLVM lld-$LLVM llvm-$LLVM gcc-$GCC g++-$GCC
}

# cmake + ninja: downloaded once, used here and shipped.
cmake_and_ninja() {
  mkdir -p "$T"
  if [ ! -x "$T/cmake/bin/cmake" ]; then
    fetch "https://github.com/Kitware/CMake/releases/download/v$CMAKE_VERSION/cmake-$CMAKE_VERSION-linux-x86_64.tar.gz" /tmp/cmake.tgz $CMAKE_SHA
    rm -rf "$T/cmake"; mkdir -p "$T/cmake"
    tar -xzf /tmp/cmake.tgz -C "$T/cmake" --strip-components=1
    rm -rf "$T/cmake/doc" "$T/cmake/man" "$T/cmake/bin/cmake-gui" "$T/cmake/bin/ccmake" "$T/cmake/share/cmake"*/Help
  fi
  if [ ! -x "$T/ninja/ninja" ]; then
    fetch "https://github.com/ninja-build/ninja/releases/download/v$NINJA_VERSION/ninja-linux.zip" /tmp/ninja.zip $NINJA_SHA
    mkdir -p "$T/ninja"; unzip -qo /tmp/ninja.zip -d "$T/ninja"
  fi
}

sdk() {
  cmake_and_ninja
  export PATH=$T/cmake/bin:$T/ninja:/usr/lib/llvm-$LLVM/bin:$PATH
  cd $SDK
  # The options of launcher/setup.cpp SdkJob: one RelWithDebInfo build (SDK
  # patch 0019: the recompiler is in it); no Tracy (a profiler).
  cmake --preset linux-amd64 -DCMAKE_INSTALL_PREFIX=$KIT/rexglue-install \
    -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ \
    -DCMAKE_EXPORT_PACKAGE_REGISTRY=OFF -DREXGLUE_ENABLE_TRACY=OFF
  cmake --build out/build/linux-amd64 --config RelWithDebInfo --target install -j "${JOBS:-$(nproc)}"

  local i=$KIT/rexglue-install
  # Debug information: three quarters of the size, and only of use with the
  # SDK's source at hand. (The names stay: crash reports show them.)
  find "$i" \( -name '*.a' -o -name '*.so*' -o -path '*/bin/*' \) -type f -exec strip --strip-debug {} \;
  # The recompiler runs on the player's PC with OUR C++ library.
  mkdir -p "$i/lib/runtime"
  runtime_libraries "$i/lib/runtime"
  for tool in "$i"/bin/rexglue*; do patchelf --set-rpath '$ORIGIN/../lib:$ORIGIN/../lib/runtime' "$tool"; done
  # The header folders the game reads from the SDK's source (CMakeLists.txt
  # CRASHMOM_SDK_HEADERS); FFmpeg: its headers only.
  local h=$i/share/mindoverrecomp/sdk-headers
  rm -rf "$h"; mkdir -p "$h/imgui/backends"
  cp -r thirdparty/renderdoc thirdparty/stb "$h/"
  cp thirdparty/imgui/backends/imgui_impl_sdl3.* thirdparty/imgui/backends/imgui_impl_sdlgpu3* "$h/imgui/backends/"
  (cd thirdparty && find FFmpeg -name '*.h' | tar -cf - -T -) | tar -xf - -C "$h"
  find "$h" -name '.git*' -exec rm -rf {} +
  {
    echo "ReXGlue SDK $(git -c safe.directory='*' -C $SDK rev-parse HEAD 2>/dev/null || true), built by tools/linux_kit.sh with:"
    (cd "$HERE/../patches/rexglue-sdk" && ls *.patch | sed 's/^/  /')
  } > "$i/share/mindoverrecomp/prebuilt.txt"
}

launcher() {
  cmake_and_ninja
  export PATH=$T/cmake/bin:$T/ninja:/usr/lib/llvm-$LLVM/bin:$PATH
  cmake -S "$HERE/../launcher" -B /tmp/launcher -G Ninja -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ \
    -DCMAKE_EXE_LINKER_FLAGS="-static-libstdc++ -static-libgcc" \
    "-DMOR_VERSION_OVERRIDE=${VERSION:-}" > /dev/null
  cmake --build /tmp/launcher --target crash_mom_launcher -j "${JOBS:-$(nproc)}"
  strip -o $KIT/launcher /tmp/launcher/crash_mom_launcher
  echo "The launcher needs: $(objdump -T $KIT/launcher | grep -o 'GLIBC_[0-9.]*' | sort -uV | tail -1)"
}

runtime_libraries() {  # <folder>: the C++ runtime of the compiler above
  cp -L /usr/lib/$TRIPLE/libstdc++.so.6 /usr/lib/$TRIPLE/libgcc_s.so.1 "$1/"
}

tools() {
  cmake_and_ninja

  # glslc (the shaders): one file out of LunarG's SDK.
  if [ ! -x "$T/glslc/glslc" ]; then
    mkdir -p "$T/glslc"
    curl -fsSL --retry 3 "https://sdk.lunarg.com/sdk/download/$VULKAN_SDK_VERSION/linux/vulkansdk-linux-x86_64-$VULKAN_SDK_VERSION.tar.xz" \
      | tar -xJf - -C "$T/glslc" --strip-components=3 "$VULKAN_SDK_VERSION/x86_64/bin/glslc"
  fi
  # Python (the disc tools): needs nothing from the PC.
  if [ ! -x "$T/python/bin/python3" ]; then
    fetch "https://github.com/astral-sh/python-build-standalone/releases/download/$PYTHON_RELEASE/cpython-$PYTHON_VERSION+$PYTHON_RELEASE-x86_64-unknown-linux-gnu-install_only_stripped.tar.gz" /tmp/python.tgz $PYTHON_SHA
    tar -xzf /tmp/python.tgz -C "$T"   # -> buildtools/python/
    rm -rf "$T"/python/{include,share} "$T"/python/lib/{tcl*,tk*,itcl*,thread*,pkgconfig} \
           "$T"/python/lib/python3.12/{test,idlelib,tkinter,ensurepip,site-packages,lib2to3,turtledemo}
  fi

  # The compiler, the linker and every library they load.
  local l=$T/llvm from=/usr/lib/llvm-$LLVM
  rm -rf "$l"; mkdir -p "$l/bin" "$l/lib/clang"
  cp -L $from/bin/clang $from/bin/lld $from/bin/llvm-ar "$l/bin/"
  ln -s clang "$l/bin/clang++"; ln -s lld "$l/bin/ld.lld"; ln -s llvm-ar "$l/bin/llvm-ranlib"
  mkdir -p "$l/lib/clang/$LLVM"
  cp -rL $from/lib/clang/$LLVM/include "$l/lib/clang/$LLVM/"
  for binary in clang lld llvm-ar; do
    ldd $from/bin/$binary | awk '$3 ~ /^\// {print $3}'
  done | sort -u | grep -vE '/(libc|libm|libdl|libpthread|librt|ld-linux[^/]*)\.so' | while read -r lib; do cp -L "$lib" "$l/lib/"; done
  find "$l/bin" "$l/lib" -maxdepth 1 -type f | while read -r f; do
    strip --strip-unneeded "$f" 2>/dev/null || true
    patchelf --set-rpath '$ORIGIN/../lib' "$f"
  done
  # Read by clang from its own folder: build against the sysroot, link with lld.
  cat > "$l/bin/clang.cfg" <<CFG
--sysroot=<CFGDIR>/../../sysroot
--gcc-install-dir=<CFGDIR>/../../sysroot/usr/lib/gcc/$TRIPLE/$GCC
-fuse-ld=lld
CFG
  cp "$l/bin/clang.cfg" "$l/bin/clang++.cfg"

  # The sysroot: the files of these packages, nothing else.
  local s=$T/sysroot
  rm -rf "$s"; mkdir -p "$s/usr/lib" "$s/usr/lib64"
  ln -s usr/lib "$s/lib"; ln -s usr/lib64 "$s/lib64"
  # (Second line: the window system's headers, which Vulkan's Linux headers and
  # so the SDK's include, with the libraries they belong to.)
  dpkg -L libc6 libc6-dev linux-libc-dev libcrypt-dev libcrypt1 libgcc-$GCC-dev libstdc++-$GCC-dev libgcc-s1 libstdc++6 \
    x11proto-dev libx11-dev libx11-xcb-dev libxcb1-dev libwayland-dev libx11-6 libx11-xcb1 libxcb1 libxau6 libxdmcp6 libwayland-client0 libffi8 \
    | grep -E '^/(usr/include|usr/lib|lib|lib64)/' | grep -vE '/(gconv|audit|locale|systemd)/|/lib(a|t|l|ub|hwa)san' \
    | sort -u | while read -r f; do
      if [ ! -d "$f" ]; then echo "$f"; fi
    done | tar -cf - -T - 2>/dev/null | tar -xf - -C "$s" --keep-directory-symlink
  # Links that name a place on the system ("/lib/...") lead to the sysroot's
  # own copy instead; the few whose file isn't part of it go.
  find "$s" -type l -lname '/*' | while read -r link; do
    target=$s$(readlink "$link")
    if [ -e "$target" ]; then ln -sfnr "$target" "$link"; else rm "$link"; fi
  done
  find "$s" -xtype l -delete
  # The game's own C++ runtime for older systems.
  mkdir -p "$T/runtime"; runtime_libraries "$T/runtime"

  # Proof that it stands on its own: compile, link and run with an empty PATH.
  cat > /tmp/proof.cpp <<'CPP'
#include <X11/Xlib-xcb.h>
#include <wayland-client.h>
#undef None
#include <cmath>
#include <expected>
#include <filesystem>
#include <iostream>
#include <string>
#include <thread>
int main(int argc, char**) {
  std::expected<std::string, int> text = "the kit's compiler works";
  std::thread([&] { std::cout << *text << ", " << std::fma(1.0 * argc, 2.0, 3.0) << "\n"; }).join();
  return std::filesystem::exists("/") ? 0 : 1;
}
CPP
  env -i PATH=/nowhere "$l/bin/clang++" -std=c++23 -O2 /tmp/proof.cpp -o /tmp/proof -lpthread -lX11-xcb -lwayland-client
  env -i LD_LIBRARY_PATH="$T/runtime" /tmp/proof
  for tool in cmake/bin/cmake ninja/ninja glslc/glslc python/bin/python3; do
    env -i "$T/$tool" --version | sed -n 1p
  done
  cp "$HERE/release/BUILDTOOLS_LICENSES.txt" "$T/LICENSES.txt"
  du -sh "$T"/* | sort -h
}

case "${1:-}" in
  packages) packages ;;
  sdk) sdk ;;
  tools) tools ;;
  launcher) launcher ;;
  all) packages; tools; sdk ;;
  *) sed -n '2,40p' "$0"; exit 1 ;;
esac
