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

**And a changed `payload_sha256` does not mean your change is in the payload.**
Three inputs are prebuilt files that `rebuild.sh` passes straight through and
never regenerates from source:

- `notes/addon-gpu.bin` -- the `libexecshim/` and `bootshim/` programs
  (including the binary of `shims/watchdogd.c`) and the Metal bundle. **Nothing
  in the build compiles `shims/*.c`.** Rebuild with `clang -arch arm64
  -framework IOKit -framework CoreFoundation`, then `codesign -s - --force`,
  then `scripts/make-addon.py out.bin --from notes/addon-gpu.bin
  libexecshim/watchdogd=watchdogd`.
- `notes/stallion-gpu.trustcache` -- an untrusted binary in the addon does not
  run, so a replaced one needs its new cdhash appended with
  `UniXNU/scripts/trust-append-module.py`.
- `$OUT/data-seed-role.img` -- the Data ramdisk.

Check `gpu_addon_sha256`, `trust_cache_sha256` and `data_ramdisk_sha256` in
`payload.json`, not only `payload_sha256`. A shim edit cost four boots because
the payload digest moved for unrelated reasons each time and looked like proof.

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

**Display: WindowServer touches neither device. That is the whole problem.**
Measured by counting property reads per process: 49 from `watchdogd`, 6 from
`kernel_task`, none from anything else. **`watchdogd` is our own probe** --
`shims/watchdogd.c` calls `MTLCreateSystemDefaultDevice`, which loads the Metal
plugin, which opens the accelerator. So every `plugin:` line in every log is
the probe talking to itself, and "WindowServer fails at Metal" was never true.

WindowServer starts once, keeps one pid, takes no exception in 330 s, and opens
**neither the framebuffer nor the accelerator**. It is not failing at a device;
it never asks for one. `-disable_ws_acceleration` is in the boot args twice,
which is consistent -- it has no reason to open an accelerator at all.

So the framebuffer side is the open question, and ForSheng's
`NativeLegacyDisplay.cpp` is the best-informed guess about what a compositor
looks for first: `NativeDisplayEDID`, `IODisplayEDID`, `IOMFBNumLayers`,
`IOMFBUUID` and an attached display child. Ours publishes `DisplayAttributes`,
`Transport`, `ColorElements`, `TimingElements` and `IOMFBUUID`, and now an
EDID, but has no attached `IODisplay`.

**When reading any log here, read the process name on the line.** Three times
now an instrument has been taken as measuring the compositor when it was
measuring us; `renderer: <name> read <property>` has carried the name all
along.

*The accelerator work stands on its own and is not the blocker.* Metal does now
build a device (selectors 2, 0, 5 answered with zeros instead of refused), and
it aborts past construction because `s_get_device_info` must return the global
comm page mapped into the calling task plus the client shared machine's address
-- real shared memory, not zeros. That is Metal-compositing scale work.

**Two tools make this tractable; use them before guessing.**
`scripts/dump-dispatch.py` prints a user client's method table (selector,
handler, the four enforced argument counts). `scripts/disas.py` disassembles one
function out of the kernel, so Apple's own handler shows what a structure must
contain. Both want `kernel/kernel.macho`, not the installer kernelcache, and
Mach-O symbol names carry a **leading underscore**.

Corrections kept so they are not repeated: `no-accel=1` eliminated the
accelerator's *absence*, not its hollowness. `prepare()` does not make a class
name allocatable -- `enrol()` does, inserting name and metaclass into libkern's
`sAllClassesDict`. `build()` does run the real constructor, but stubs
pure-virtual slots to answer zero, which is why handing an abstract `IODisplay`
to IOKit aborts inside the kext.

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
