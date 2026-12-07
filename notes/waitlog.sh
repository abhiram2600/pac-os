#!/bin/bash
# Wait for the phone however long it takes, then read our log out of pstore.
# The phone falls into fastboot or Android by itself; waiting is correct.
N=~/Documents/pac/pac-os/notes
STOCK=~/Documents/pac/stallion-factory/stallion-cp1a.260505.005/extracted/boot.img
while true; do
  if adb devices 2>/dev/null | grep -qw device; then
    sleep 8
    adb shell "su -c 'cat /sys/fs/pstore/pmsg-ramoops-0 2>/dev/null'" > $N/uefi-debug-log.txt 2>/dev/null
    adb shell "su -c 'cat /sys/fs/pstore/console-ramoops-0 2>/dev/null'" > $N/bootloader-log.txt 2>/dev/null
    echo "android up, firmware log $(wc -c < $N/uefi-debug-log.txt) bytes"
    exit 0
  fi
  # If it sat down in fastboot instead, put stock back and let it boot.
  if timeout 10 fastboot getvar current-slot 2>&1 | grep -qE "current-slot: *[ab]"; then
    echo "found fastboot; restoring stock"
    timeout 120 fastboot flash boot $STOCK >/dev/null 2>&1
    timeout 20 fastboot reboot >/dev/null 2>&1
  fi
  pkill -9 -f "^fastboot" 2>/dev/null
  sleep 10
done
