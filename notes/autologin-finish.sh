#!/bin/bash
# cont30n step 2 -- run AFTER the user builds the auto-login seed (data-seed-role.img.new).
# Swaps in the new seed, rebuilds the payload, RESETS the persistence marker so persistInit
# re-seeds from the new auto-login install (instead of replaying the old non-auto-login one),
# flashes+verifies the payload, then boots. Launch waitlog.sh separately after this returns.
#
# Guarded: refuses to run unless the .new seed exists. Only touches macosroot (payload region
# 0..192MB + the persistence marker at 20GiB) -- never Android, never the laptop's own disk.
set -euo pipefail
OUT=/Users/abhiram/Documents/pac/UniXNU/out/stallion/macos-27.3-26C5035r/stallion_macos
SEED=$OUT/data-seed-role.img
NEW=$SEED.new
PL=$OUT/payload/payload.img
MARKER_PAGE=5242880   # macosroot-relative 20 GiB / 4096 = persistence marker LBA (4096-byte blocks)

[ -f "$NEW" ] || { echo "ABORT: $NEW does not exist -- user has not built the auto-login seed yet."; exit 1; }
adb get-state 2>/dev/null | grep -qw device || { echo "ABORT: phone not on Android (adb)."; exit 1; }

echo "=== 1. back up + swap in the new auto-login seed ==="
cp -n "$SEED" "$SEED.prewdata-bak" 2>/dev/null || true
cp "$NEW" "$SEED"
echo "swapped; seed now $(stat -f%z "$SEED") bytes"

echo "=== 2. rebuild payload (bakes in the new seed) ==="
bash ~/Documents/pac/pac-os/notes/rebuild.sh >/tmp/alrebuild.log 2>&1 || { echo "rebuild failed; see /tmp/alrebuild.log"; tail -5 /tmp/alrebuild.log; exit 1; }
LSHA=$(shasum -a 256 "$PL" | awk '{print $1}'); SZ=$(stat -f%z "$PL")
echo "payload $SZ bytes sha $LSHA"

echo "=== 3. RESET persistence marker (zero 4KiB at page $MARKER_PAGE) so persistInit re-seeds with the NEW install ==="
adb shell "su -c 'dd if=/dev/zero of=/dev/block/by-name/macosroot bs=4096 seek=$MARKER_PAGE count=1 conv=fsync 2>&1 | tail -1'"
# verify the marker is gone (first 4 bytes should no longer be 'STLN')
MK=$(adb shell "su -c 'dd if=/dev/block/by-name/macosroot bs=4096 skip=$MARKER_PAGE count=1 2>/dev/null | head -c4'" )
[ "$MK" = "STLN" ] && { echo "ABORT: marker still present after reset"; exit 1; } || echo "marker cleared (persistInit will re-seed)"

echo "=== 4. flash payload to macosroot[0..$SZ] + read-back verify ==="
adb push "$PL" /data/local/tmp/payload.img >/dev/null
adb shell "su -c 'dd if=/data/local/tmp/payload.img of=/dev/block/by-name/macosroot bs=4M conv=fsync 2>&1 | tail -1'"
CNT=$(( (SZ + 4194303) / 4194304 ))
RSHA=$(adb shell "su -c 'dd if=/dev/block/by-name/macosroot bs=4M count=$CNT 2>/dev/null | sha256sum'" | awk '{print $1}')
[ "$LSHA" = "$RSHA" ] && echo "VERIFY OK" || { echo "ABORT: payload readback mismatch ($RSHA)"; exit 1; }

echo "=== 5. boot (Mu bootloader) ==="
bash ~/Documents/pac/pac-os/notes/flashboot.sh
echo
echo "DONE. Now launch the poller:  bash ~/Documents/pac/pac-os/notes/waitlog.sh"
echo "Then offline-capture the Data and check: panel pixels CHANGING + richer content = auto-login DESKTOP."
