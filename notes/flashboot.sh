#!/bin/bash
# Flash our boot image and get out of the way, in about a minute.
#
# capture.sh holds a process for 20-35 minutes while the phone boots, which
# makes it the first thing the machine reaps when memory is short -- it has
# been killed twice. Nothing about the waiting needs a live process: the phone
# falls into fastboot by itself, and waitlog.sh restores stock and reads the
# log whenever it turns up. So this does only the part that needs doing now.
set -u
U=~/Documents/pac/pac-os/firmware
LOG=~/Documents/pac/pac-os/notes/capture-result.txt
: > $LOG
say(){ echo "$@" | tee -a $LOG; }
fb(){ pkill -9 -f "^fastboot" 2>/dev/null; sleep 1; timeout "$1" fastboot "${@:2}"; }

say "=== getting to fastboot ==="
if adb devices 2>/dev/null | grep -qw device; then timeout 20 adb reboot bootloader >/dev/null 2>&1; fi
for i in $(seq 1 40); do
  sleep 3; pkill -9 -f "^fastboot" 2>/dev/null; sleep 1
  timeout 15 fastboot getvar current-slot >/tmp/cs.txt 2>&1
  grep -qE "current-slot: *[ab]" /tmp/cs.txt && break
done
grep -qE "current-slot: *[ab]" /tmp/cs.txt || { say "could not reach fastboot"; exit 1; }

say "=== flashing ==="
fb 90 flash boot $U/Mu-stallion.img >>$LOG 2>&1 || { say "flash failed"; exit 1; }
fb 20 reboot >/dev/null 2>&1
pkill -9 -f "^fastboot" 2>/dev/null
say "flashed and booting; waitlog.sh will recover it and read the log"
