# PAC-OS — read this first, every session

macOS 27.3 on a Google Pixel 10a (`stallion`, Tensor G4 / `zumapro`).
Boot chain: Google bootloader (ABL) → our UEFI firmware → UniXNU → DarwinBoot →
XNU → macOS. Repo pushed to `abhiram2600/pac-os`.

## Standing instructions from the user

- **Never stop.** Work continuously. Only a physical need with the phone
  (cable, power button) is a real blocker, and even then poll indefinitely in a
  harness background task -- the phone falls into fastboot by itself.
- **Commit and push to `abhiram2600/pac-os`, user as sole author, no Claude
  attribution.** Use `git -c status.submodulesummary=0 commit --no-verify` and
  name paths explicitly; a bare `git add -A` fails on broken submodules.
- Explanations brief and plain. Lead with what is visible on the phone's
  screen, not register detail.
- Be extremely careful with deletions: exact paths, one at a time, stop and ask
  on any surprise. A previous session caused a factory reset.
- This is one of the most important projects of the user's career. Treat
  continuity as part of the work.

## **ALWAYS consult the Snapdragon port first**

`~/Documents/pac/macOS-ForSheng` is the macOS-on-Snapdragon port this project
is derived from, checked out locally. **Our board package symlinks into its
tree as `kits/sheng`.** The user has had to ask more than four times for it to
be read, because no session wrote it down. It is the single best reference and
it is ahead of us on some questions.

Start with `docs/status.md`, `docs/debugging.md`, `docs/bringup.md`,
`docs/history/`. Written in Chinese.

Known relevant content:
- stage markers `WindowServer exec` → `Display on` → `First swap` → `First frame`
- **they have our exact display symptom**: reach `WindowServer exec`, never
  `Display on`, screen shows diagnostic text
- `sheng-windowserver-stop=1` panics at WindowServer's first exception for
  forensics, with QR-code panic output
- they captured **`EXC_ARM_DA_ALIGN`** -- an unaligned data abort in
  WindowServer at EL0 -- and log `SCTLR_EL1` bit 1 (alignment check A),
  `PAR_EL1` via `AT S1E0W`, the faulting instruction, and the shared-region
  slide

Other local references: `~/Documents/pac/UniXNU`, `uefi-uke`,
`zumapro-kernel` (Arm `mali_kbase` reference driver), `stallion-factory`.

## Where the work actually is

`unixnu-device/package/StallionMobileDisplay.cpp` -- display, GPU and
accelerator all live in this one file. `unixnu-device/board.toml` -- kernel
args. `unixnu-device/dts/stallion.dts` -- device tree, incl. reserved memory.

`notes/GPU-MALI-BRINGUP.md` is the running record: every hypothesis, its
evidence, and every retraction. Append to it; do not rewrite history.

## Build, flash, boot

    bash notes/rebuild.sh                     # kernel AND payload
    # compare payload.json's payload_sha256 against the LAST flash before
    # writing -- unchanged means your change is not in the image
    adb push .../payload.img /data/local/tmp/payload.img
    adb shell "su -c 'dd if=/data/local/tmp/payload.img \
        of=/dev/block/by-name/macosroot bs=4M conv=fsync'"
    # verify the digest read back, then:
    bash <scratchpad>/flashboot.sh            # flashes, exits in ~1 min
    bash <scratchpad>/waitlog.sh              # harness background task only

`build-stallion-hooks.py` only checks that it compiles -- it does **not** build
the payload.

**XNU patches** go in `unixnu-device/patches/xnu/` *and* must be added to
`unixnu-device/patches/xnu/series` (prefix `device:`), or they are silently
ignored. They must be **bare diffs** starting at `--- a/...`; a prose preamble
is not recognised. The build prints `== kernel: patch <name>` for each one it
applies -- grep the build output for the filename to confirm, and check the
source in `.cache/xnu-work/` rather than trusting a shell `&&`. `wdfeed=<minutes>` sets the boot's lifetime before the watchdog
returns the phone to fastboot; 6 is plenty. Logs come back in
`notes/uefi-debug-log.txt` from pstore.

## State, as of 2026-12-08

**GPU firmware runs.** Was stuck a fortnight on "the coprocessor never fetches
an instruction". Two causes, both found by reading the machine:
1. `NOCD`, the network-on-chip **data** clock, was selecting the oscillator.
   The three user muxes at CMU_G3D `0x600`/`0x610`/`0x620` need `MUX_SEL`.
   CMU_TOP is at `0x26040000` and had never been read.
2. Page tables and firmware must be **below 4 GB**. Reserved as `gpu@fb600000`
   in the device tree. That region is **Device memory**: no `bzero`, no
   `memcpy`, no compiler-fused stores -- use fixed-width aligned writes.

Now verified: `GLB_VERSION 0x2080000` written by the firmware; every global
request answered in 10-20 us (ping, core allocation, config update, timers);
a command stream group bound with 7 cores; a queue bound with a ring buffer and
both cursors; doorbell chain works at every level; no fault anywhere.

**Open: the queue accepts work and never starts it** -- but one cause is found
and untested as of this writing. `GLB_PWROFF_TIMER` was written as `1u << 31`,
which the register header shows is a *timeout of zero* with the source set to
the GPU counter; `SYSTEM_TIMESTAMP` is `0x0`, so the reference's disable value
is plain zero. And a zero timeout means, in the reference's own comment, that
the **host** takes over shader-core power management -- which this driver never
did. That accounts for every symptom at once: `cores ready 0 of 0x1110055`, the
level 2 cache ready at 40 us and back to zero by the end, group and queue both
binding, work accepted, doorbells acknowledged, no fault, nothing executing.
Now written as the reference's own 800 us default (about 20000 ticks of a
~25 MHz system timestamp, bit 31 clear) plus `GLB_PWROFF_TIMER_CONFIG` at
`0x88` with `NO_MODIFIER`, which had never been written at all.

`fwlog` is wired correctly now (16 KB at `0x5000000`, cursors at `0x5100000`)
and has still never produced a byte.

**Display: Metal now makes a device; the accelerator's protocol is the work.**
Supersedes everything earlier about `IODisplay` and EDID -- WindowServer never
opens the framebuffer at all, it fails further back building a Metal device, so
**do not spend boots on display properties until that device is solid.**

The accelerator's external methods used to all return `kIOReturnUnsupported`.
They now answer with zeroed scalars and a zeroed structure output, and that was
enough: Metal asks selector 2, then 0, then 5 and `super gave a device`, which
answers `MTLDevice` as well as `MTLDeviceSPI`.

**`scripts/dump-dispatch.py` is how to work on this.** It prints a user
client's `IOExternalMethodDispatch` table -- selector, handler name, and the
four argument counts the dispatcher enforces -- so every call's shape is known
before a boot. Run it on `kernel/kernel.macho` (not the installer kernelcache),
and remember Mach-O symbol names carry a **leading underscore**, so
`__ZN21IOGPUDeviceUserClient14sDeviceMethodsE`. The forty selectors are written
out in the notes; the ones Metal asks for first are `s_get_event_machine` (536
bytes out), `s_get_config` (64) and `s_get_device_info` (32).

Past construction the zeros run out and Metal aborts. That used to end the boot
at two minutes, because the abort happened inside `shims/watchdogd.c` -- which
probes Metal as a passenger -- and watchdogd dying other than cleanly is a
kernel panic by Apple's policy. The probe now runs in a forked child and
reports `0x53` when the child dies on a signal, so the boot survives it.

Corrections to older entries, so they are not repeated: `no-accel=1` not
painting the panel eliminated the accelerator's *absence*, not its hollowness.
`prepare()` does not make a class name allocatable -- `enrol()` does, by
inserting name and metaclass into libkern's `sAllClassesDict`. `build()` does
run the class's real constructor, but stubs pure-virtual slots to answer zero,
which is why handing an abstract class like `IODisplay` to IOKit aborts inside
the kext.

The shared `NativeLegacyDisplay.cpp` is still worth building eventually, but it
is not on the critical path.

**Also measured: the panel shows the boot log, not macOS.** Measured, not
inferred: every framebuffer sample identical, every swap counter zero,
WindowServer alive and stable on one pid. ForSheng's `EXC_ARM_DA_ALIGN` is
**not** our bug: patch 0033 arms a first-exception trap via
`wsstop=WindowServer`, and WindowServer took no exception at all in 330
seconds. Patch 0032 (write-combine) stays as a correctness fix but changed
nothing.

## How this project goes wrong

Written down because it has happened repeatedly:
- **An instrument measuring the wrong thing, or at the wrong moment**, has been
  the cause more often than the hardware. A registry count taken before
  `registerService`; a dump read past the end of a register block; a toggle
  read once at the end instead of after each toggle. **Check where in the
  sequence a measurement runs before believing it.**
- **Read before writing.** It has caught a wrong base, an occupied page and an
  already-correct field. Writing to a guessed offset nearly cost the one
  working part of the GPU.
- **One field per boot is a trap.** Seven such changes moved nothing and three
  broke working behaviour -- including the one argued for most confidently. A
  six-minute boot makes guessing feel free. Make the whole difference zero in
  one measured pass instead.
- Confidence in local reasoning about *purpose* -- what a field is for, what a
  doorbell means -- has been wrong more often than the hardware.
