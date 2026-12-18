#!/bin/bash
# Build + sign NativeMaliMetal.bundle: the panfrost Metal plugin (option A -- reuses ForSheng's Adreno plugin
# sources via -I, with ONLY the load-bearing bundle/class/publish names renamed in NativeMaliMetalPlugin.mm).
# Discovery: our StallionAccelerator sets MetalPluginName="NativeMaliMetal"; Metal loads this bundle, whose
# principal NativeMaliMetalDevice (subclass of IOGPUMetalDevice) opens the ICD via native_bridge_metal_open().
# The ICD is our arm64e libvulkan_panfrost.dylib, dropped in as libvulkan_freedreno.dylib (the name
# turnip::libraryPath hardcodes). Prereqs: arm64e dylib (build-panvk-macos27.sh), arm64e bridge .a
# (build-adreno-metal-bridge.py --target macos27), glslc (brew install shaderc), gen-turnip-smoke-shaders.py run.
set -e
U=${1:?UniXNU root}; MESA=${2:?mesa tree with build-panvk-macos27}; OUT=${3:?output dir}
HERE="$(cd "$(dirname "$0")" && pwd)"
export PATH="/opt/homebrew/bin:/usr/bin:/bin"
SDK=$(xcrun --sdk macosx --show-sdk-path)
BRIDGE="$U/build/adreno-metal-bridge/macos27/libadreno_metal_bridge.a"
VKINC="$MESA/include"
DYLIB="$MESA/build-panvk-macos27/src/panfrost/vulkan/libvulkan_panfrost.dylib"
mkdir -p "$OUT"
base=(-target arm64e-apple-macos27.0 -isysroot "$SDK" -O2 -g -fstack-protector-strong '-DNATIVE_METAL_BUILD_ID="pacos"')
xcrun clang "${base[@]}" -std=c11 -c "$U/kits/AdrenoPM4/AdrenoPM4.c" -o "$OUT/AdrenoPM4.o"
xcrun clang++ "${base[@]}" -std=c++17 -fobjc-arc -Wno-deprecated-declarations -bundle \
  -I "$U/drivers/Adreno740" -I "$U/kits/AdrenoPM4" -I "$VKINC" -I "$U/build/turnip-smoke" -I "$U/drivers/AdrenoMetal" \
  -x objective-c++ "$HERE/plugin/NativeMaliMetalPlugin.mm" "$U/drivers/AdrenoMetal/NativeBridgeMetalFrontend.mm" \
  -x none "$OUT/AdrenoPM4.o" "$BRIDGE" -Wl,-dead_strip -lobjc \
  -framework Foundation -framework Metal -framework IOSurface \
  -F "$SDK/System/Library/PrivateFrameworks" -framework IOGPU -framework IOKit \
  -Wl,-undefined,dynamic_lookup -o "$OUT/NativeMaliMetal"
B="$OUT/NativeMaliMetal.bundle"; rm -rf "$B"; mkdir -p "$B/Contents/MacOS" "$B/Contents/Resources"
cp "$OUT/NativeMaliMetal" "$B/Contents/MacOS/NativeMaliMetal"
cp "$DYLIB" "$B/Contents/MacOS/libvulkan_freedreno.dylib"; strip -x "$B/Contents/MacOS/libvulkan_freedreno.dylib"
python3.11 "$U/scripts/macho-self-bind-weak-imports.py" "$B/Contents/MacOS/libvulkan_freedreno.dylib"
echo '{"metal_source_sha256":"pacos","target":"macos27"}' > "$B/Contents/Resources/gpu-build.json"
python3.11 - "$B/Contents/Info.plist" <<'PL'
import plistlib,sys
open(sys.argv[1],'wb').write(plistlib.dumps(dict(CFBundleIdentifier='org.pac-os.NativeMaliMetal',CFBundleExecutable='NativeMaliMetal',CFBundlePackageType='BNDL',CFBundleVersion='1',CFBundleShortVersionString='1',NSPrincipalClass='NativeMaliMetalDevice',LSMinimumSystemVersion='27.0'),fmt=plistlib.FMT_XML))
PL
codesign --force --sign - --pagesize 4096 --identifier org.blu-sharky.turnip "$B/Contents/MacOS/libvulkan_freedreno.dylib"
codesign --force --sign - --pagesize 4096 --identifier org.pac-os.NativeMaliMetal "$B"
codesign --verify --strict "$B"
echo "built+signed: $B"
