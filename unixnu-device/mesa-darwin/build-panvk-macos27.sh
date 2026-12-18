#!/bin/bash
# Build libvulkan_panfrost.dylib (PanVK Vulkan ICD) for arm64e-apple-macos27 -- the DEVICE target.
# Self-contained: SPIRV-Tools static-linked, zstd off, LLVM build-time only; runtime deps = system frameworks.
# Prereqs (one-time, outside the repo):
#  * rustup toolchain 1.98.0 + rust-src; nightly-2026-11-03 (for metal2vulkan bridge).
#  * arm64e Rust std staged into the sysroot:
#      cargo +1.98.0 build --release -Zbuild-std=std,panic_unwind,core,alloc (RUSTC_BOOTSTRAP=1,
#      CARGO_BUILD_TARGET=arm64e-apple-darwin) on a throwaway crate, then copy target/arm64e-apple-darwin/
#      release/deps/*.rlib,*.rmeta -> ~/.rustup/toolchains/1.98.0-aarch64-apple-darwin/lib/rustlib/arm64e-apple-darwin/lib/
#  * arm64e SPIRV-Tools static libs (CMake, -DCMAKE_OSX_ARCHITECTURES=arm64e, tag vulkan-sdk-1.4.363.0) ->
#      cross/arm64e-pkgconfig/lib/libSPIRV-Tools{,-opt,-link}.a (referenced by the .pc files here).
#  * native (host arm64) mesa_clc, vtn_bindgen2, panfrost_compile from a host Mesa build, on PATH (NATIVEBIN).
#  * Homebrew llvm (build-time, dead-stripped) + the panvk-darwin-build.patch + shim/ applied to the Mesa tree.
set -e
MESA=${1:?usage: build-panvk-macos27.sh /path/to/mesa-tree /path/to/native-bin /path/to/arm64e-pkgconfig}
NATIVEBIN=${2:?native bin dir with mesa_clc/vtn_bindgen2/panfrost_compile}
PCDIR=${3:?arm64e pkg-config dir (SPIRV-Tools.pc etc.)}
HERE="$(cd "$(dirname "$0")" && pwd)"
export RUSTUP_HOME=$HOME/.rustup CARGO_HOME=$HOME/.cargo
export PATH="$NATIVEBIN:$HOME/mesa-venv/bin:/opt/homebrew/opt/bison/bin:/usr/bin:/bin:/opt/homebrew/bin:/opt/homebrew/opt/llvm/bin:$HOME/.cargo/bin"
export CMAKE_PREFIX_PATH=/opt/homebrew/opt/llvm
export PKG_CONFIG_LIBDIR="$PCDIR"
cd "$MESA"
meson setup build-panvk-macos27 --cross-file "$HERE/cross/pacos-macos27.cross" --native-file "$HERE/cross/pacos-native.ini" \
  -Dvulkan-drivers=panfrost -Dgallium-drivers= -Dplatforms=macos \
  -Dglx=disabled -Degl=disabled -Dgbm=disabled -Dopengl=false \
  -Dgles1=disabled -Dgles2=disabled -Dxmlconfig=disabled \
  -Dtools= -Dbuild-tests=false -Dvulkan-layers= -Dvideo-codecs= -Dzstd=disabled \
  -Dmesa-clc=system -Dprecomp-compiler=system
ninja -C build-panvk-macos27 src/panfrost/vulkan/libvulkan_panfrost.dylib
echo "built: build-panvk-macos27/src/panfrost/vulkan/libvulkan_panfrost.dylib (arm64e)"
