#!/bin/bash
# Build the PanVK (Mesa panfrost CSF) Vulkan driver for Mali-G715 on macOS/arm64.
# Produces libvulkan_panfrost.dylib, a Vulkan ICD whose kernel calls route to the
# stallion Mali IOGPU user-client over IOKit (see shim/ + patches/panvk-darwin-build.patch).
# Prereqs (brew): meson(py3.11 venv ~/mesa-venv), bison, glslang, rust, bindgen, llvm, spirv-llvm-translator.
set -e
MESA=${1:?usage: build-panvk-darwin.sh /path/to/mesa-checkout}
SHIM="$(cd "$(dirname "$0")/shim" && pwd)"
export PATH="$HOME/mesa-venv/bin:/opt/homebrew/opt/bison/bin:/usr/bin:/bin:/opt/homebrew/bin:/opt/homebrew/opt/llvm/bin:$HOME/.cargo/bin"
export CC=/usr/bin/cc CXX=/usr/bin/c++ OBJC=/usr/bin/cc
export CMAKE_PREFIX_PATH=/opt/homebrew/opt/llvm:/opt/homebrew/opt/spirv-llvm-translator
cd "$MESA"
# apply patches/panvk-darwin-build.patch first; drop shim/* into src/panfrost/darwin/ + src/vulkan/wsi/wsi_darwin_stubs.c
meson setup build-panvk-host \
  -Dvulkan-drivers=panfrost -Dgallium-drivers= -Dplatforms=macos \
  -Dglx=disabled -Degl=disabled -Dgbm=disabled -Dopengl=false \
  -Dgles1=disabled -Dgles2=disabled -Dshared-glapi=disabled -Dxmlconfig=disabled \
  -Dtools= -Dbuild-tests=false -Dvulkan-layers= \
  -Dc_args="-I$SHIM" -Dcpp_args="-I$SHIM"
# NOTE: -Wl,-undefined,dynamic_lookup is applied ONLY to the dylib target (in the patch),
# never globally -- global link args poison meson's has_function detection.
ninja -C build-panvk-host src/panfrost/vulkan/libvulkan_panfrost.dylib
echo "built: build-panvk-host/src/panfrost/vulkan/libvulkan_panfrost.dylib"
