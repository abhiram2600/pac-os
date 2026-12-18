#!/bin/bash
# Rebuild the kernel and the payload with the inputs this board actually needs.
#
# Every argument below had to be recovered from a payload manifest once,
# because none of them are remembered between runs and all of them are
# required: a payload built without the trust cache gets as far as launchd,
# one built without the addon aborts in the mount phase, and one built
# without the data ramdisk has no Data volume to shim. So they live here.
set -euo pipefail
P=~/Documents/pac
U=$P/UniXNU
OUT=$U/out/stallion/macos-27.3-26C5035r/stallion_macos
PY=python3.11
# The build's own sub-scripts run "python3", and the system one is 3.9, which
# has no tomllib: it fails at import and reads as a broken checkout. So 3.11
# has to be what "python3" means for the whole run, not just the top level.
BIN=$(mktemp -d); ln -s "$(which python3.11)" $BIN/python3; export PATH="$BIN:$PATH"
export PYTHON_COMMAND=$BIN/python3

cd $U
env -u GITHUB_TOKEN -u GH_TOKEN $PY unixnu kernel -D $P/pac-os/unixnu-device "$@"
# MANDATORY: defeat the APFS sealed-node hash check so the kernel accepts the
# modified SystemOS (cache-injected dyld cache + re-sealed vroot). Without this
# the cryptex dyld cache fails authapfs validation -> "dyld cache not loaded" ->
# launchd can't find libSystem.B.dylib -> initproc panic, long before the GPU
# path. The build order is kernel -> authapfs_patch -> payload (iosurf hook is
# optional, display-only). The patcher verifies the CBZ site before writing.
$PY $P/pac-os/unixnu-device/scripts/authapfs_patch.py $OUT/kernel/kernel.macho
env -u GITHUB_TOKEN -u GH_TOKEN $PY unixnu payload -D $P/pac-os/unixnu-device \
    --unique-chip-id "$(cat $P/pac-os/unixnu-device/unique-chip-id)" \
    --trust-cache $P/pac-os/notes/stallion-gpu.trustcache \
    --data-ramdisk $OUT/data-seed-role.img \
    --gpu-addon $P/pac-os/notes/addon-gpu.bin \
    "$@"
echo "payload: $OUT/payload/payload.img"
