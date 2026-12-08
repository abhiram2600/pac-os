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

**Open: the queue accepts work and never starts it.** `extract` stays 0,
program counter 0, nothing faults. Eight NOPs submitted (NOP really is a 64-bit
zero). `regs_history` cannot see shared memory and `fwlog` has never produced a
byte, so this part is blind.

**Display: we are not building the display driver we have.**
`~/Documents/pac/UniXNU/drivers/GopFramebuffer/NativeLegacyDisplay.cpp` is a
full `IOMobileFramebufferLegacy` subclass, verified on `sheng`, that
synthesises an EDID, sets `IOMFBUUID`, `IOMFBNumLayers`, `DisplayAttributes`,
`TimingElements` and the rest, and attaches an **`IODisplay` child**. Ours sets
`DisplayWidth`/`DisplayHeight` only, and every boot logs `IODisplayConnect is
not in the registry`. WindowServer drives a display, not a framebuffer.
`board.toml` lists `GopFramebuffer` in `include` but the build never compiles
it -- no archive, no symbol, not named in the build log, `drivers/` not linked
into the tree. **Finding what selects kernel components and getting it built is
the live task.**

**Also measured: the panel shows the boot log, not macOS.** Measured, not inferred:
239 framebuffer samples across an hour, all identical; every swap counter zero;
WindowServer alive and stable on pid 111 but opens no display. It fails at
creating a Metal device (`plugin: super gave nothing`), so the GPU is a
prerequisite rather than an optimisation. ForSheng's `EXC_ARM_DA_ALIGN` is **not** our bug: patch 0033 arms a
first-exception trap via `wsstop=WindowServer`, and across 330 seconds
WindowServer took no exception at all. It starts once at one pid and never
dies. Patch 0032 (write-combine) stays as a correctness fix but changed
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
