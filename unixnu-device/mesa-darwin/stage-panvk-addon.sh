#!/bin/bash
# Stage the PanVK NativeMaliMetal.bundle into the GPU addon + trust cache (host-side; no device).
# Produces: <out>/addon-gpu-panvk.bin and <out>/stallion-gpu-panvk.trustcache for `unixnu payload`.
# Prereq: the signed bundle from build-panfrost-metal-plugin.sh.
set -e
U=${1:?UniXNU root}; BUNDLE=${2:?path to signed NativeMaliMetal.bundle}; OUT=${3:?output dir}
REPO="$(cd "$(dirname "$0")/../.." && pwd)"
export PATH="/opt/homebrew/bin:/usr/bin:/bin"
mkdir -p "$OUT"
# fold the bundle into GPUBundles/ AND addons/ (union-mount source), carrying over the baseline addon
python3.11 "$REPO/unixnu-device/scripts/make-addon.py" "$OUT/addon-gpu-panvk.bin" \
  --from "$REPO/notes/addon-gpu.bin" \
  "GPUBundles/NativeMaliMetal.bundle=$BUNDLE" \
  "addons/NativeMaliMetal.bundle=$BUNDLE"
# trust the bundle/exe + dylib cdhashes (extract live so a rebuild stays correct)
EXE_CD=$(codesign -dvvv "$BUNDLE" 2>&1 | awk -F= '/^CDHash=/{print $2; exit}')
DY_CD=$(codesign -dvvv "$BUNDLE/Contents/MacOS/libvulkan_freedreno.dylib" 2>&1 | awk -F= '/^CDHash=/{print $2; exit}')
echo "exe/bundle cdhash=$EXE_CD  dylib cdhash=$DY_CD"
python3.11 "$U/scripts/trust-append-module.py" "$REPO/notes/stallion-gpu.trustcache" \
  "$OUT/stallion-gpu-panvk.trustcache" "$EXE_CD" "$DY_CD"
echo "staged: $OUT/addon-gpu-panvk.bin + $OUT/stallion-gpu-panvk.trustcache"
