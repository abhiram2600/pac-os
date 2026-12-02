#!/bin/bash
# Flash our firmware, let it fail, restore stock Android, then read the logs back.
set -u
U=~/Documents/pac/pac-os/firmware
STOCK=~/Documents/pac/stallion-factory/stallion-cp1a.260505.005/extracted/boot.img
N=~/Documents/pac/pac-os/notes
LOG=$N/capture-result.txt
: > $LOG
say(){ echo "$@" | tee -a $LOG; }
fb(){ pkill -9 -f "^fastboot" 2>/dev/null; sleep 1; timeout "$1" fastboot "${@:2}"; }

# If this script is interrupted — and it has been, twice, by the machine
# running low on memory and killing it — the phone must not be left in
# fastboot with our firmware still in the boot partition. Restore stock on
# the way out. A SIGKILL cannot be caught, but everything else can.
restore(){
  say "=== interrupted: restoring stock ==="
  # The phone may still be running our firmware and may take minutes to give
  # up and fall back to fastboot. Wait for it rather than flashing into the
  # void: the first version of this gave up immediately and left our boot
  # image in place.
  for i in $(seq 1 70); do
    pkill -9 -f "^fastboot" 2>/dev/null; sleep 1
    if adb devices 2>/dev/null | grep -qw device; then say "already on Android"; exit 1; fi
    if timeout 10 fastboot getvar current-slot 2>&1 | grep -qE "current-slot: *[ab]"; then
      timeout 120 fastboot flash boot $STOCK >>$LOG 2>&1 && say "stock restored"
      timeout 20 fastboot reboot >/dev/null 2>&1
      exit 1
    fi
    sleep 4
  done
  say "could not reach the phone to restore it"
  exit 1
}
trap restore INT TERM HUP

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

START=$(date +%s); fb 20 reboot >/dev/null 2>&1; pkill -9 -f "^fastboot" 2>/dev/null
OUT=""
# Long enough for a boot that works. The kernel now feeds the firmware's
# watchdog for five minutes before letting go, and the bootloader takes its
# own time to give up afterwards, so a healthy boot can take well past ten
# minutes to land anywhere this can see. The earlier limit of 640 seconds
# expired first and left the phone in fastboot with nothing restored.
for i in $(seq 1 600); do
  sleep 4
  if adb devices 2>/dev/null | grep -qw device; then OUT="android:$(( $(date +%s)-START ))"; break; fi
  if timeout 8 fastboot devices 2>/dev/null | grep -q fastboot; then OUT="fastboot:$(( $(date +%s)-START ))"; break; fi
done
say "outcome: ${OUT:-nothing within 2400s}"

say "=== recovering to stock Android ==="
# A boot that outlives the window above is the good case now, and it leaves
# the phone running our firmware with no way to see it. Wait for it to give up
# -- the kernel lets the watchdog have it eventually -- rather than declaring
# the run lost, which is what this did and what then needed doing by hand.
if [ -z "$OUT" ]; then
  for i in $(seq 1 140); do
    pkill -9 -f "^fastboot" 2>/dev/null; sleep 1
    if adb devices 2>/dev/null | grep -qw device; then OUT="android:late"; break; fi
    if timeout 10 fastboot getvar current-slot 2>&1 | grep -qE "current-slot: *[ab]"; then OUT="fastboot:late"; break; fi
    sleep 5
  done
  say "late outcome: ${OUT:-still gone}"
fi
if [ "${OUT%%:*}" = "fastboot" ]; then
  fb 120 flash boot $STOCK >>$LOG 2>&1 && say "stock restored"
  fb 20 reboot >/dev/null 2>&1; pkill -9 -f "^fastboot" 2>/dev/null
fi
for i in $(seq 1 60); do sleep 3; adb devices 2>/dev/null | grep -qw device && break; done
adb devices 2>/dev/null | grep -qw device || { say "did not reach Android"; exit 1; }
sleep 10; say "android up"

adb shell "su -c 'cat /sys/fs/pstore/pmsg-ramoops-0 2>/dev/null'" > $N/uefi-debug-log.txt 2>/dev/null
say "firmware log: $(wc -c < $N/uefi-debug-log.txt) bytes"
adb shell "su -c 'cat /sys/fs/pstore/console-ramoops-0 2>/dev/null'" > $N/bootloader-log.txt 2>/dev/null
say ""
say "done. $LOG"
