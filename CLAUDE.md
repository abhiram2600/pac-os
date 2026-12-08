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

**Open: the queue accepts work and never starts it.** `extract` stays 0,
program counter 0, nothing faults, `cores ready 0 of 0x1110055`, level 2 cache
ready at 40 us and 0 by the end.

`GLB_PWROFF_TIMER` *was* being written wrong -- `1u << 31` is a timeout of zero
with the source set to the GPU counter, where `SYSTEM_TIMESTAMP` is `0x0` and a
zero timeout means (in the reference's own comment) that the **host** takes over
shader-core power. It is now the reference's 800 us default with bit 31 clear,
plus `GLB_PWROFF_TIMER_CONFIG` at `0x88`. **The firmware acknowledged the new
value and nothing changed** -- cores still 0. So the field was wrong and fixing
it is not the cause; cores reading 0 may simply be normal until the firmware has
work it will run. Not evidence either way any more.

`fwlog` is wired correctly now (16 KB at `0x5000000`, cursors at `0x5100000`)
and has still never produced a byte.

**Display: WindowServer wants `AppleDisplayManager`, and it was not in the
kernel.** Measured by patch 0034, which logs what each process asks the
registry for. WindowServer's entire conversation over 330 s is two lines:

    match: WindowServer asked for every match for provider IOHIDSystem -- asked
    match: WindowServer asked for one match for provider AppleDisplayManager -- NOT FOUND

Then nothing. No framebuffer, no accelerator, no exception, one pid. It is the
mobile display manager that pairs `IOMobileFramebufferShim` with
`IOAVDisplayConnection` (`match_shims`, `disp_matches_shim`,
`match_disp_con_mngr`), and it is concrete.

It had **132 symbols in Apple's kernelcache and zero in ours** -- its own kext,
`com.apple.driver.AppleDisplayManager`, was never in the prelink root list. It
is in now, with vtable, metaclass, `start`, and its personality kept.

**Having the class was not having the service.** The next boot reported the
identical `NOT FOUND`, and no notification lines at all -- so WindowServer does
not register and wait, it asks once and stops. The personality needs exactly
one thing:

    IOClass  AppleDisplayManager   IOProviderClass  AppleARMIODevice
    IONameMatch  dispmgr

An `AppleARMIODevice` **named `dispmgr`**, which this board never had: on a
stock phone that node comes from the Apple device tree and we write our own. The
driver now publishes a second nub called `dispmgr` below the platform, built the
same way as the existing `disp0,t605x` one. Below the platform deliberately --
the manager pairs shims with connections machine-wide and is not a child of any
display.

**That still said `NOT FOUND`, because prelinked is not loaded.** A personality
is only a candidate once its kext has handed the catalogue its personalities.
This driver already loads five kexts by hand for that reason (`IOSurface`,
`IOAVFamily`, `IOMobileGraphicsFamily`, `IOGPUFamily`, `IOGraphicsFamily`, all
prelinked, all answering zero); `com.apple.driver.AppleDisplayManager` was not
in the list and now is.

**The general rule, which will recur: for IOKit to instantiate an Apple driver
here, its kext must be prelinked, loaded, *enrolled*, and given a provider its
personality matches.** Four conditions. Check all four at once -- this service
cost six boots, one per condition plus a measurement artefact.

Enrolment is the one that is invisible when missing: `probeCandidates` calls
`allocClassWithName` on the personality's `IOClass`, which needs the name in
libkern's own dictionary, and a kext prelinked into this kernel and loaded by
hand never puts it there. It fails silently -- no probe, no log, nothing. That
is what `enrol()` in the driver is for, and `AppleDisplayManager` is now in that
list (ten classes). Only enrol **concrete** classes: enrolling abstract `IOGPU`
killed a boot in `__cxa_pure_virtual`. A class with its own `operator new` is
concrete.

The measured chain for this service, all confirmed: kext prelinked; `kext: ...
load answered 0`; `1 named dispmgr` and `3 matching AppleARMIODevice`;
**Apple's own personality selects the nub at every sample for five minutes**.
Matching was never the problem. Apple's `probe` -- a call-through plus a log --
has never run.

**Those two edits are in UniXNU, not here** --
`profiles/os/macos-27.3-26C5035r/profile.toml`: the kext added to `roots` after
`IOMobileGraphicsFamily`, and `"extra_args" = ["--allow-missing"]` added, which
stubs one `AppleFirmwareKit` symbol with a panic stub that names its site
rather than pulling SEP in as a root. **If a clean UniXNU checkout stops
finding `AppleDisplayManager`, this is why.**

To find a class's owning kext: enumerate every symbol, keep those whose name
contains the class, and map one value through the fileset entries' segment
ranges. Searching for mangled strings proves nothing -- a fileset's string
tables are shared.

**When reading any log here, read the process name on the line.** Three times
an instrument was taken as measuring the compositor when it was measuring us;
`renderer: <name> read <property>` has carried the name all along.

*The accelerator is not the blocker and never was.* Metal does now build a
device (selectors 2, 0, 5 answered with zeros instead of refused) and aborts
past construction, because `s_get_device_info` must return the global comm page
mapped into the calling task plus the client shared machine's address -- real
shared memory. The probe that finds this runs forked, reporting `0x53`, so it
cannot panic the boot. `-disable_ws_acceleration` is in the boot args twice.

**Two tools make this tractable; use them before guessing.**
`scripts/dump-dispatch.py` prints a user client's method table (selector,
handler, enforced argument counts). `scripts/disas.py` disassembles one
function, so Apple's own handler shows what a structure must contain. Both want
`kernel/kernel.macho`, not the installer kernelcache, and Mach-O symbol names
carry a **leading underscore**.

Corrections kept so they are not repeated: `no-accel=1` eliminated the
accelerator's *absence*, not its hollowness. `prepare()` does not make a class
name allocatable -- `enrol()` does. `build()` runs the real constructor but
stubs pure-virtual slots to answer zero, which is why an abstract `IODisplay`
aborted inside the kext; `AppleDisplay` is the concrete one.
`IODisplayConnect`'s absence was never a symptom -- it is IOGraphics' child of
an `IOFramebuffer`, and we publish an `IOMobileFramebuffer`.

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
