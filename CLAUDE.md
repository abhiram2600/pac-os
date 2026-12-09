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

**THE GPU EXECUTES COMMAND STREAMS, REPEATABLY.** `CS_ACTIVE 1`, `extract`
tracking `insert`, zero faults, zero panics, full-length boot:

    gpu: eight nops: insert 0x40, extract 0x40 after 0 us -- THE GPU RAN THEM
    gpu: 64 more nops to 0x200: extract 0x200 after 20 us -- it ran them
    gpu: 64 more nops to 0x400: extract 0x400 after 10 us -- it ran them

A hundred and twenty-eight further instructions in two more submissions without
rebinding, so the stream survives its ring draining and a consumed ring can be
refilled. `CS_STATUS_CMD_PTR` reads 0 throughout, which is correct -- it points
at the *current* command and a drained stream has none; `extract` is the measure.

**Open: no GPU store has landed yet. There is no sequencing bug** -- that was
retracted. Our program *wedges the stream*: six real instructions at ring
offset 0, the slot that had run 128/128 times, gave `extract 0` for the whole
boot and every later all-NOP submission stopped too, with `CS_ACTIVE 1` and no
fault, fatal or blocked reason. Earlier boots only looked like a sequencing
problem because the program always sat last, so the NOPs ahead of it ran.

**NOTHING HAS EVER EXECUTED ON THIS GPU.** An unsatisfiable `SYNC_WAIT32`
(wait for a zero word to exceed one) retired in 20 us, as did the NOP after it.
`extract` advancing to meet `insert` means the ring was *consumed*, and that is
all it has ever meant. Retract: "THE GPU EXECUTES COMMAND STREAMS, REPEATABLY",
the 128-instruction runs, and every "accepted" staircase round. The stores
never failed to write -- they were never run. `CS_STATUS_CMD_PTR` has read zero
in every dump in every boot, and `CS_STATUS_REQ_RESOURCE` was never set by a
retired `REQ_RESOURCE`. The page-table cache-attribute fix does stand: it moved
us from "the firmware ignores the queue" to "the firmware drains the queue".

**Tried and not the cause (both fixes kept, both real):**
- *The user doorbell.* `DOORBELL(n) = DOORBELL_0 + n * 65536`, doorbell 0 is
  `CSF_KERNEL_DOORBELL_NR` (the MCU's), and a queue's own doorbell comes from
  `CS_CONFIG` bits 8-15 -- ours says 1, so the hardware listens at `0x90000`
  and we only ever rang `0x80000`. Now both are rung. No change.

**The ring's address changes the symptom but nothing executes either way.**
kbase keeps two mappings per queue: `queue->base_addr` -> `CS_BASE` from a
*client* region (the vendor's live queues read `0x5fffe01000`), and
`queue->user_io_gpu_va` -> `CS_USER_INPUT` from
`kbase_csf_mcu_shared_add_queue`, inside `KBASE_REG_ZONE_MCU_SHARED`
(`0x04000000`-`0x08000000`). `CS_BASE` in the MCU zone: firmware retires every
submission in 20 us. `CS_BASE` outside it (ring now at `0x40000000`): firmware
does not touch the queue at all, and mapping it in *both* windows does not bring
the draining back. Neither executes.

**The vendor's own dump (`notes/mali-working-group.txt`, read properly) gives
the discriminator:** a working, idle, fully-drained queue reads
`CMD_PTR: 0x5ffffa1040` -- non-zero, pointing at ring+0x40. Ours has read zero
in every dump of every boot. It also reads `C_EP(Alloc/Req) 0/7`, independently
confirming that `EP_CURRENT 0` was never evidence of anything. Everything else
already matches: ring size 0x10000, queue priority 8, doorbell 1, `Active 1`.

**THE MMU HAS BEEN REFUSING THE FETCH.** Reading address space 1's fault
registers (never read before this) gave, identically on all sixteen rounds:

    AS1 fault 0x7c0002c1 at 0x40000000

The fault address is the ring exactly. `0xc1` is a **translation fault at
level 1**, access type read. So the command-stream processor *is* fetching
`CS_BASE` and always was -- the firmware was never ignoring us, and `extract`
standing still is a stalled fetch, not an unread queue.

Hardware and page table disagree about the same address: a software walk of
`0x40000000` resolves (level 0 slot 0, level 1 slot 1, leaf `0xfb7f5457`,
present, readable). The hardware is simply **not re-reading the table** -- there
is no `AS_COMMAND` anywhere in this driver, and `mali_kbase_mmu_hw_direct.c`
issues one on every page-table change. AS commands: `NOP 0, UPDATE 1, LOCK 2,
UNLOCK 3, FLUSH_PT 4, FLUSH_MEM 5`. Per-space block `0x2400 + space * 0x40`:
LOCKADDR `+0x10`, COMMAND `+0x18`, FAULTSTATUS `+0x1c`, FAULTADDRESS `+0x20`,
STATUS `+0x28`. A lock region is an address with `log2(size) - 1` low bits, so
`47` covers everything.

`stallion_mali_as_flush(space)` now does LOCKADDR-over-everything, `FLUSH_MEM`,
wait `AS_STATUS` bit 0, then `UNLOCK` + `MMU_IRQ_CLEAR` (a faulted space stays
stalled until cleared). Called when the queue's pages map and after the scratch
page maps.

**It worked: the fault is gone and the fetch path is fixed.**
`address space 1 flushed in 10 us, status 0, fault 0 at 0, mmu irq now 0xff0000`
-- bit 1 clear, AS1 fault registers zero, and the queue drains again with the
ring at `0x40000000` where before the flush it faulted on every round.

**Still unproven: execution.** `cmd ptr 0` on every round, and the impossible
`SYNC_WAIT32` still retires. That last one needs a caveat, not a conclusion:
one instruction per submission is the wrong instrument for a program whose
instructions depend on each other -- `SYNC_WAIT32` reads its address from
`r0x50`, set eight submissions earlier, and a group the firmware may suspend
between submissions need not preserve registers. The boot in flight submits all
ten instructions (vendor preamble + both stores) in **one** go at ring `0xc0`,
insert `0x110`, scratch zeroed first.

Also retracted: "fourteen words at offset 0 wedge the stream" -- that boot had
the MMU refusing every fetch; size had nothing to do with it.

This also explains the MCU-zone difference: those mappings were made *before*
AS1 was programmed, so the hardware's first table read already had them.
**Every address this driver mapped late has been invisible to the GPU.**

**The host cache clean was wrong, and is fixed.**
`GPU_COMMAND` is `opcode | (payload << 8)`; for FLUSH_CACHES (opcode 4) the
payload is L2 in bits 0-3 (CLEAN_INVALIDATE 0x3), LSC in 4-7 (0x30) and Other
in 8-11 (0x200). This driver sent `0x20304` -- L2 and Other, **LSC NONE** -- at
all four of its clean sites, and the load-store cache is exactly where a
command-stream store lands. Now `0x23304` everywhere. `FLUSH_CACHE2` is also
back in the staircase as its own step, since the wedge that got it dropped is
now explained by the fourteen-word submission instead.

Retracted: `CSG_STATUS_EP_CURRENT 0` meant nothing -- the reference reads that
register in one debugfs printer and never waits on it.

**The cause of two weeks of silence was the page-table cache attribute on three
pages.** The ring and both cursor pages were mapped `kAttrCached` (index 0, leaf
`0x443`/`0x4c3`) while the firmware's shared mailbox uses `kAttrNonCacheable`
(index 5, leaf `0x457`). The firmware read `insert` from a stale cache line and
correctly concluded the ring was empty. **Any page the host and firmware both
touch must use index 5** -- this file's own loader comment says exactly why.

That also voids the empty-ring test's conclusion: with a stale `insert`, an
empty ring and a full one are the same ring, so it could only ever report
"activation blocked".

Everything else fixed on the way is real and kept, but none of it was
sufficient: both `CSG_REQ` and `CS_REQ` state fields were being **toggled** when
they are values (`START 0x1` -- a running group was being told to TERMINATE);
`CSG_ACK_IRQ_MASK`, `CSG_IRQ_ACK`, `GLB_ACK_IRQ_MASK` and
`CSG_ITER_TRACE_CONFIG` were never written; `GLB_ACK_IDLE_EVENT` (bit 26) must
be **mirrored** into `GLB_REQ`, not toggled; the host must power the shader
cores (`SHADER_PWRON 0x180`) and re-power L2, because the firmware does not on
this part; and from a live capture of the vendor driver, `CS_CONFIG` is
`(doorbell 1 << 8) | priority 8` (zero is the kernel's reserved doorbell), the
tiler wants **7** endpoints, the slot priority is **13**, and the ring is 64 KB.

**Method that worked, in order of value:** (1) `debugfs/mali0/active_groups` on
Android dumps a live working group -- poll while an app composites, since the
scheduler suspends in milliseconds; saved as `notes/mali-working-group.txt`.
(2) Enumerate every register the reference writes **within the function that
matters**, diff against ours, and check each leftover against the source rather
than by its name. (3) When an external comparison is exhausted, **diff the
system against itself** -- the region that works against the one that does not.
That last one is what found it.

Dead ends, do not revisit: `fwlog` -- the vendor driver gets 0 bytes from
`fw_traces` with the mask at `ffffffff`, so **this firmware build does not
trace**; `mmu irq 0xff0000` is not bus errors (CSF has no bus-error path); the
declined firmware region is the protected-mode entry and skipping it is faithful;
the tiler heap registers are written only in kbase's out-of-memory path.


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
