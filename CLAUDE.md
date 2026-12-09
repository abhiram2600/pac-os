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

**Open: the firmware will not activate a command stream.** `CS_ACTIVE 0`,
`extract 0`, program counter 0, no fault -- **and `CS_ACTIVE` stays 0 with an
empty ring**, which closed the NOP-encoding question (it never mattered).

**The host side of the interface is now complete and verified.** The method that
worked, after many boots of single-field guessing found nothing: **enumerate
every register the reference writes in a block, diff against ours, examine the
remainder.** Three passes (group, global, stream) plus the global-request list
found five real defects:

1. `CS_REQ`'s state field was **toggled**; it is a value (`START 0x1`) written
   through `CS_REQ_STATE_MASK 0x7`. A running stream was being told to stop.
2. `CSG_REQ`'s state had the **identical** bug (`TERMINATE 0x0`).
3. `CSG_ACK_IRQ_MASK` was never written (reference: all ones). An earlier note
   claiming it "broke the bind" was from a boot confounded by 1 and 4 -- it does
   not.
4. `CSG_IRQ_ACK` was never written. `CSG_IRQ_REQ` (group **output** `0x0c`) has
   read 1 in every dump ever taken here, misread as a status field for weeks.
5. `GLB_ACK_IRQ_MASK` was never written -- every global acknowledge interrupt
   masked for the project's whole history.

Plus the **host power duties** the firmware never performs on this part:
`SHADER_PWRON 0x180` / `TILER_PWRON 0x190` at bring-up (all seven cores ready in
180 us, first ever) and re-powering L2 before submitting. *A real
`GLB_PWROFF_TIMER` duration hands core power to the firmware, which then does
not exercise it -- so the host must.*

And the **`GLB_ACK_IDLE_EVENT`** (bit 26) duty: the host **mirrors the ack into
`GLB_REQ`** (not a toggle). Enabling `GLB_REQ_IDLE_ENABLE` without this left the
firmware worse served than leaving it off -- **enabling a notification obliges
the host to answer it.**

Verified correct, do not re-examine: firmware healthy (`GLB_ACK` bit 27 clear,
`GLB_FATAL_STATUS` 0); `MCU_STATUS 0x1` = `ENABLED` (`HALT` is `0x2`, `FATAL`
`0x3`); doorbell 0 is right for kernel submission; `CS_SIZE` is bytes;
`CS_INSERT` is a 64-bit ring offset at input `0x0`; ring/insert/extract all
resolve to level 3 leaves with the ring executable (`ENTRY_NX_BIT` is bit 54)
and cursors not; host pages uncached; `mmu irq 0xff0000` is **not** bus errors
(CSF decodes only the low 16 bits as page faults and has no bus-error path).

**The tiler heap is NOT a gap -- retracted.** `CS_TILER_HEAP_START`/`END` appear
in an enumeration of all `.c` files, but the only writes are in
`kbase_csf_program_cs_oom_prepared_chunk` -- the tiler **out-of-memory** path.
`program_cs` never writes them, so leaving them zero is exactly what the
reference does. (Lesson: enumerate within the function that matters, not across
the tree.)

**So no identified gap remains on the host side of the interface.** Every
register the reference writes at programming time is written, every value's
semantics checked against the header, every event answered. The firmware is
healthy and declines to activate.

**Next source to use: `notes/mali-register-history.txt`** -- a capture of
Android's own kbase driving this exact GPU. It is MMIO only (it cannot see the
shared interface), but it gives the *order* of real operations and would show
any MMIO step this driver omits. That is ground truth rather than another read
of the source, and it has not been compared against yet.

`fwlog` is wired correctly now (16 KB at `0x5000000`, cursors at `0x5100000`)
and has still never produced a byte.

**Display: `AppleDisplayManager` exists and WindowServer finds it.** The one
service the compositor asks for by name:

    match: WindowServer asked for one match for provider AppleDisplayManager -- found

Nine boots to get there. The working recipe, after IOKit refused to do it
despite every condition being true, is to **run `probeCandidates` by hand** --
and every step succeeded first time:

    allocClassWithName("AppleDisplayManager")   // the kext load registers it
    init(Apple's personality from gIOCatalogue->findDrivers)
    attach(the dispmgr nub)
    probe()   -> an instance, score 0
    start()   -> true
    registerService()

It runs once from the fifteen-second sampler, not inline: `registerService`
queues matching on a config thread, so anything asked on the next instruction
is asked before the nub is matchable. **Measure from the sampler, never
inline.**

Supporting pieces, all needed: `com.apple.driver.AppleDisplayManager` added to
UniXNU's prelink roots with `extra_args = ["--allow-missing"]`; the kext in the
driver's hand-load list -- **the hand load is what registers its classes with
libkern, which is what `allocClassWithName` needs**; and a `dispmgr`
`AppleARMIODevice` nub below the platform, which its personality matches
(`IOProviderClass AppleARMIODevice`, `IONameMatch dispmgr`).

**Still no picture, and the reason is now named.** The manager's `start` is four
calls long: setup, `match_shims`, `match_disp_con_mngr`, return. Those register
matching notifications for exactly two class names (spelled out in their own
error strings) and then it waits:

    IOMobileFramebufferShim        IOAVDisplayConnectionManager

**Both are blocked, and not by anything we can patch.**

- The shim's kext (`AppleMobileDispT605X-DCP`) prelinks and hand-loads fine --
  one stubbed `AppleFirmwareKit` symbol, harmless, keep it. But **allocating a
  shim panics**: `UnifiedPipeline2::read_edt_string` via
  `IOMFB::UPPipeAP_H17GSCD::pipe_is_dispext`, dereferencing a kext global that
  is `0`. **A loaded kext is not a started one** -- loading registers classes
  (which is what makes `AppleDisplayManager` work) but its *globals* are only
  set when the driver actually starts, and nothing here matches it. The shim is
  a front end on Apple's display pipeline, which assumes its own coprocessor
  driver is running. `prepare_at` on its metaclass did not help. Gated off
  behind `fbshim=1`; do not re-enable without a new idea.
- `IOAVDisplayConnectionManager` enrols and reports `already known`, and
  `allocClassWithName` still returns null -- its metaclass cannot build an
  instance, and `prepare` on it changed nothing. (`repaired 3 of 219 classes`
  is the shape of this.)

This very likely explains ForSheng too: `WindowServer exec` reached, `Display
on` never, diagnostic text still on screen.

**`NativeLegacyDisplay.cpp` is not the easy fallback it looks like.** Its
component spec says `os_abi = ["ipados-17.7.11-21H461", "ipados-27.0.1-24A446"]`
and `verified_devices = ["sheng"]` -- neither is macOS 27.3 or stallion -- it is
`build_stage = "embedded"` with `build = []` so it needs a
`[kernel] embedded_components` mapping, and `build-arm-driver.py` passes it
`-I <out>` for a generated ABI header that must match this kernelcache's
483-slot `IOMobileFramebufferLegacy` (the checker's reference shape is 358).
And it subclasses `IOMobileFramebufferLegacy`, which this driver already
hand-builds and registers -- WindowServer still never opens it.

*The accelerator is not the blocker.* Metal builds a device (selectors 2, 0, 5
answered with zeros) and aborts past construction, because `s_get_device_info`
must return the global comm page mapped into the calling task plus the client
shared machine's address. The probe runs forked, reporting `0x53`, so it cannot
panic the boot. `-disable_ws_acceleration` is in the boot args twice.

**Three tools; use them before guessing.** `scripts/dump-dispatch.py` prints a
user client's method table. `scripts/disas.py` disassembles one kernel function
-- it has twice killed a theory for the price of a grep instead of a boot
(`platformAdjustService` returns 1 on every path; `AppleDisplayManager::probe`
is a pass-through). Both want `kernel/kernel.macho`, and Mach-O symbol names
carry a **leading underscore**. To find a class's owning kext, enumerate every
symbol and map one value through the fileset entries' segment ranges --
searching for mangled strings proves nothing, the string tables are shared.

`io=0x236` is **not** a usable switch: it reaches the kernel but IOKit's
matching narration sits behind `IOMATCHDEBUG` and reads the personality's flags,
so nothing appears. `Couldn't alloc class` *is* unconditional and does appear
(for `NativeUfs`), so absence of it is meaningful.

Corrections kept so they are not repeated: `no-accel=1` eliminated the
accelerator's *absence*, not its hollowness. `prepare()` does not make a name
allocatable -- `enrol()` does, **but a kext's hand load registers its own
classes and is usually enough**. An earlier version of this file called
`enrol()` a necessary condition for `AppleDisplayManager`; it was not -- the
entry sat past a hard-coded `enrol (names, 7)` and never ran, and the class was
allocatable regardless. `enrol()` is the fallback for a class its kext's load
leaves blank (the repair pass reports `repaired 3 of 219 classes`).
**A literal count beside an array people append to has cost a boot twice in
`StallionMobileDisplay.cpp`** -- the enrol call and the sampler's registry loop
both derive their counts from their arrays now. `build()` runs the real constructor but stubs
pure virtuals to answer zero, which is why abstract `IODisplay` aborted inside
the kext; only enrol **concrete** classes (one with its own `operator new`).
`IODisplayConnect`'s absence was never a symptom. **Read the process name on
every log line** -- three times an instrument was taken as measuring the
compositor when it was measuring our own probe.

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
