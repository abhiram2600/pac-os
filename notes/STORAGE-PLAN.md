# Storage: where this stands and what is left

macOS boots on this phone and stops in one place: it waits for a volume to
boot from, and nothing publishes one. Everything below is about closing that
gap.

## What works, measured on the phone

The kernel can read the disk. It adopts the controller the firmware leaves
running, reads any sector into any buffer, parses the partition table and
finds `macosroot` at sectors 14369787 to 31147002. Every number was checked
against what the phone itself reports.

Three facts that shaped it, all read off the hardware rather than assumed:

- The controller is left enabled, linked and idle at the handoff. None of
  the chip-specific bring-up — clocks, power domains, the physical layer —
  is needed in the kernel. That half stays in the firmware, which has a
  calibration library for this exact silicon.
- Transfers into the memory the kernel owns are allowed. The protection unit
  between the controller and DRAM does not refuse them.
- A region of a transfer may not cross a page on this controller. One region
  per sector. A region spanning two sectors reports complete success and
  delivers only the first.

## What is missing

A volume. The kernel is waiting for a disk to appear carrying the APFS
volume whose identifier the installer image declares, and three things have
to be true before it does.

**Something has to publish a disk.** In this kernel that means an
IOBlockStorageDevice, and such a class cannot simply be added: the kernel is
a prelinked collection containing Apple's own storage family, and a new
block device has to be bound into it by a build step that rewrites the
class's method table to inherit from Apple's. That step exists and works,
but it knows a fixed set of component names.

The way in is not to add a name but to substitute a source. The build takes
`--local-module driver:ShengUfs=<path>`, which "beats everything", so a
directory of ours can stand in for the Snapdragon port's storage driver and
be compiled under the name the machinery already knows. All the binding and
the storage-family wiring then work unchanged, and what we supply is the
part that is ours: this chip's registers and its one-page-per-region rule.

**The disk has to hold the installer's images.** Three of them, in windows
the device describes: the system volume at 11.4 GB, the system cryptex at
2.5 GB, and the application cryptex at 54 MB. They are encrypted archives in
the installer and are decrypted on the way in. `macosroot` is 64 GiB, which
is room enough.

**The root has to be presented as several volumes, not one.** The Snapdragon
driver publishes a window per image and orders them deliberately: the system
cryptex first, the OS last. That lifecycle logic is generic and reusable as
it stands.

## The writable half, which is already generic

The RAM-backed block device weak-imports eight functions, `native_ufs_store_mode`
through `native_ufs_store_gpt_check`. Supply them and the Data volume's
changed pages persist to flash; leave them out and it stays in memory, which
is what happens today. That is a clean seam and board-independent by design:
it is a window inside a partition, read and written in 4096-byte blocks.

Worth knowing: this store is an *overlay*. The base disk stays in RAM, so it
cannot serve an 11 GB root. It is how writes survive a reboot, not how the
root is read.

## Which of the two paths this build offers, and why only one is open

The build can put a block device in the kernel two ways, and the choice is
not free.

**Linked into the kernel.** The simpler one, and the one the RAM-backed
device uses on boards that are not running macOS. It was tried and it is
closed: linking that device in requires the qualified storage closure, which
requires the software cipher, which requires the crypto bootstrap to be the
prelinked one. This board deliberately uses the source bootstrap, because in
the prelinked mode an entry point is compiled out of one file while the kext
startup path still refers to it and the kernel does not link. That was
settled earlier for a good reason, and unwinding it to gain a block device
would trade a problem that is solved for one that is not.

**Apple's storage family, loaded at runtime.** The other path, the one this
board's configuration already selects, and the one macOS needs anyway: its
authenticated root path refers to globals that only exist in Apple's own
family. Nothing published a disk because this path also expects the device
to supply the runtime that starts one, and that runtime is nine files in the
Snapdragon board's own package, none of which are here.

That is the work, and it is now a list rather than a question. Three files do
the real job:

- `SourceStorage.cpp` — loads Apple's storage family and APFS, checks the
  original base class is the size it was compiled against, registers the
  classes and starts the device.
- `SourceRootPolicies.cpp` — the root policy tables.
- `SourceRootBinding.cpp` — binds the published volumes to the root.

Six more are named by the same build step and have nothing to do with
storage — a boot log, a reset path, a launchd job policy, a diagnostic
export, and wifi and bluetooth firmware loaders. On this board they can be
the smallest thing that satisfies the link, and saying so is part of the
estimate.

The block device itself is already written, in `drivers/RamBlock`. It stands
in for the RAM-backed one by name, finds the partition carved for macOS,
skips the part the firmware uses to hold the kernel, and serves the rest
read-only from flash. This path compiles that same file, so it is not wasted
work: it is the piece that was ready first.

## The images are a prerequisite, not a later step

This was the assumption worth checking, and it was wrong. The plan had the
images as step two, after the runtime. They are step one, because the
runtime cannot be built without them.

The build of the storage runtime refuses to start unless it is given a
signed root policy for each window, and it checks those policies hard: the
signature has to verify for real, and the digest inside each one has to
match the digest of the actual image named by the OS profile. The tool that
produces such a policy takes the image itself as its input, hashes it a
megabyte at a time, mounts it and signs what it finds.

So there is no version of this that can be built, let alone tested, without
Apple's own system volume present on disk. Nothing else about the design
changes; the order does.

What that costs: the system volume is 11.4 GB and the system cryptex 2.5 GB,
both as encrypted archives, with the application cryptex a further 54 MB.
Each is decrypted into a plain copy beside it, so the peak is about 28 GB and
the resting cost about 14 GB once the archives are removed.

## The images and their policies are now in hand

Done and checked:

- All three volume images fetched from Apple: the system volume, the system
  cryptex and the application cryptex. Decrypted with Apple's own tool, the
  key fetched from the key URL in each archive's header.
- Each one's digest compared against the digest the OS profile declares.
  All three match byte for byte, so these are exactly the images this
  profile describes and not a near miss.
- A root policy signed for each, and every block of each image verified by
  the real C provider rather than a stub: 3,538,432 blocks for the system
  volume, 712,192 for the system cryptex, 13,312 for the application
  cryptex.

They live in the build tree under `verified-root-26C5035r`, which is where
the storage runtime's build step looks for them.

What that cost on disk: 13 GB of encrypted archives and 16 GB decrypted. The
archives can be removed now that the plain images and their records exist;
the code expects that and validates the plain copy on its own.

The step after is no longer blocked by data. It is blocked by code, and the
build does not yet even ask for it: the component whose build step consumes
these policies is not selected for this board, so nothing invokes it. That
is the next thing to change, and it will make the build state its own
requirements in order instead of being guessed at.

## The disk is published; Apple's driver then faults on it

    storage: the block device classes are registered
    disk: publishing sectors 14435323 to 31147002 of this phone's flash,
          65280 MiB, read-only
    panic: PAC failure from kernel with DA key while authing x16

A disk of this board's own now exists inside macOS, covering the partition
carved for it and starting past the part the firmware keeps. Then Apple's
storage driver matches it, makes its first authenticated call into it, and
the kernel dies.

What took the longest here, and what to remember: the classes register
themselves from static initialisers, and that is too early. The class they
derive from lives in a kext inside the collection and is not registered
until later, so the registration finds no parent. The build detaches those
initialisers and exports them by name for this reason, and something has to
call them at the right moment. Until that was done, the only symptom was
IOKit saying repeatedly that it could not allocate the class.

Starting the device cannot be left to matching either. IOKit's matching pass
is over before the classes exist, and it does not come back. The device is
created on the platform directly instead.

Three things ruled out for the fault, so they are not re-examined:

- The class size. The device reports its own size and Apple's driver lays
  out its method table from it; a check now compares that against the class
  actually in the kernel, and they agree. That check stays, because the
  failure it would catch looks like this one and gives no other hint.
- The macOS ABI shim. The macOS storage family has three virtual methods the
  iOS one does not, and compiling without them puts every later method three
  slots early. The shim that restores them is applied; it was verified in
  the compile command rather than assumed.
- The interface audit. There is a tool for qualifying exactly this ABI, and
  it does not apply here: it pins the older storage source the iPadOS path
  uses, while this path pins the newer one. Its record never existed for
  this board and never will.

Where the fault is: about sixty-eight megabytes past the last symbol in the
kernel, which puts it inside the prelinked kexts rather than in anything
built here. It is authenticating a data pointer, and in one run the register
that should have held it held the first eight characters of a class name
instead. So Apple's driver is reading a field of something of ours and
finding a name where it expects a pointer.

The next step is to name the function, which needs symbols this build does
not have: they are in the kernel collection's own storage family. Both
addresses are fixed across runs, so this is a matter of looking them up in
the decompressed collection rather than of further experiment.

## Apple's storage driver has claimed this board's disk

    storage: Apple's storage family is loaded and matching
    storage: the block device classes are registered
    disk: publishing sectors 14435323 to 31147002 of this phone's flash
    disk: this class is NativeRamBlock, its parent is UniXNUBlockStorageDevice
    disk: the type system accepts this as one of Apple's block devices
    disk: claimed by IOBlockStorageDriver

Every link holds. Four things had to be right and each failed differently:

**The classes must be registered inside a load.** A class constructor does
not publish a class; it adds it to a list belonging to whichever load is in
progress, and a second step moves that list into the live type system and
links each class to its parent. Calling the constructors alone leaves
classes that can be found and not used, and the kernel died in
`OSMetaClass::getClassName` with the first characters of a class name where
a pointer belonged.

**That load must name a kext that exists.** Finishing a load looks the kext
up by identifier and refuses the whole load if there is none. A name of our
own choosing was refused. These classes are compiled into the kernel, so the
kernel's own identifier is both what works and what is true.

**Loading a kext does not offer its drivers.** That has to be asked for
separately. Without it Apple's storage family is present, its classes
resolve, a device of ours registers and publishes and looks healthy, and
nothing ever claims it, because the driver that would was never put forward.

**Matching is someone else's thread.** Asked for in the ordinary way, it is
a queued job, and the thread that publishes the device goes on to wait for a
root volume. A device nothing wants and a device not yet considered look
identical. Doing it synchronously makes the answer known on the next line,
which is how the claim above is visible at all.

What remains is not code. The partition holds the volume the firmware reads
the kernel from and nothing else, so there is no APFS container for the
filesystem to find. The kernel is waiting for a volume that is not yet on
the disk.

## macOS mounts its root volume on this phone

    disk: OS is 13822 MiB at byte 0xdc44fb000, read-only
    nx_mount: disk0 checkpoint search: largest xid 690, best xid 690 @ 3
    disk: 6 of 6 entries published as disks
    handle_mount: disk1s1 vol-uuid: 84581E99-85BE-4957-AC53-2947E887B3E4
      block size: 4096 block count: 3538432
    apfs_log_op_with_proc: disk1s1 mount-complete volume Macintosh HD
    vfs_mountroot mounted; authentication pending

The volume identifier is the one the kernel was waiting for, and the block
count is the one the signed policy describes. Apple's filesystem found a
container on a disk this board publishes, read its checkpoints, and mounted
Macintosh HD.

Two things made the difference.

The images do not sit on the partition as a disk; they were written as one
file that describes itself, with a header naming each image and where it
begins. A single disk covering the partition shows that header and nothing
recognises it. Each image is now offered as its own disk, in 512-byte
blocks, which is what the header says they were written for and what the
filesystem inside them expects.

And the log was costing more than it was worth. Every character the kernel
printed was a cache clean and a full barrier, because the buffer it wrote
into was meant to be read after a reset. It cannot be, since DRAM does not
survive one, so that work bought nothing; and stretches of startup that run
with preemption disabled have a few milliseconds to finish in. The kernel
failed that deadline by two orders of magnitude inside its own lockdown, a
panic caused entirely by the instrument watching it.

What is left is the authentication, which is exactly what was left as stubs:

    is_root_hash_authentication_required: disk1s1 Root Volume,
      root hash authentication is required
    panic: rootvp not authenticated after mounting

The kernel wants proof that the volume it mounted is the one it was signed
to boot. The proof exists: a signed header per window in the payload, and a
hash of every block in the disk image. Nothing yet hands one to the other.
That is SourceRootPolicies and SourceRootBinding.

One defect to fix while there: the data objects carrying the hash tables are
being published as disks too, because the test for an image accepts any
entry whose flags include its bit, and theirs do. Harmless so far, and
wrong.

## Order of work

1. ~~Fetch Apple's images and sign a root policy against each.~~ Done.
2. Select the component that drives the storage runtime, with its source
   substituted locally, and let the build name what it needs. Then write
   the storage runtime: three files that load Apple's family, register
   the public block device below the original class and start it. The six
   further inputs the build names are unrelated to storage and are already
   in place, empty, because nothing refers to them.
3. ~~Publish the windows~~ The disk is published and claimed. What is left
   is to write the three images into the partition in the window layout the
   OS profile describes, so there is something for the filesystem to find.

The block device and the transport beneath it are done. The one symbol the
runtime must hand back is `native_source_storage_parent`, which returns the
original block device metaclass so the compiled public one registers
underneath it; the build rewrites the registration macro to call it.

Step 1 can be built and tested without the images: a published disk that the
kernel probes and rejects is a different and much more informative failure
than no disk at all. A small APFS container made locally would take it
further still, and would test the whole path end to end for a hundred
megabytes instead of fourteen gigabytes.

## Where this stands: launchd and the shared cache

The storage stack is finished and the system boots to userspace. The root
volume mounts, the trust cache is accepted, the SystemOS cryptex mounts as
a read-only union over `/`, and `launchd` runs and maps the dyld shared
cache. Every image that has a hash table beside it now verifies every
block it serves -- the root, the system cryptex and the app cryptex, three
tables, all authentic -- and not one block has ever failed to match.

One thing stops the boot. `launchd` faults on a pointer that carries a
pointer-authentication signature in the bits above its address, at a plain
load, in a function whose first argument it is:

    instr ... mov x19, x0 / cbz x0 / ... / [ldr x8, [x19]]
    x24 = 0x0f007ffffffffff8      (an Objective-C isa mask)

So a caller passed an object pointer it had read from somewhere and never
authenticated, and the value it read was signed. Everything about the
signing has been checked and is right:

- the shared region's processor subtype is arm64e, so the cache's six
  authenticated mappings out of fourteen are recognised as such;
- they are remapped into the process's own map, onto a pager holding the
  signing key, from the original file-backed object, so nothing is slid
  twice;
- the kernel and every process share one architectural key set here, the
  keys are enabled in `SCTLR_EL1`, and the signing and faulting sides
  report the same key on the same processor;
- the sliding is done by the kernel's own whole-page code, not by anything
  written for this board: the 16 KiB slide page is reassembled from the
  file and slid in one piece, and only the 4 KiB of it that was asked for
  is kept;
- the address each slot is signed for reproduces, bit for bit, the
  discriminator userspace computes in `x17` for the pointers that *are*
  authenticated -- those now authenticate successfully, which is how the
  address arithmetic was confirmed;
- the bytes themselves are verified against the signed hash tables.

What that leaves is a slot the cache marks authenticated but whose consumer
treats as plain. The faulting pointer's target lies in one of the six
authenticated mappings, and the caller's `x20` is the base of a mapping
that is *not* authenticated, so the next thing to find out is which mapping
the slot itself is in. The authenticated mappings are not listed yet,
because the code that sets them up returns early before the line that
prints them; printing them from the other branch is the next step, and then
the slot's address can be placed.

## The testing loop

Each change costs a boot: build the kernel, build the payload with its seed
and trust cache, write 192 MiB over adb, flash, wait out three boot
attempts, restore stock Android, read the retained log back. That is about
twenty minutes, and the capture script now restores stock on its way out if
it is interrupted, because it has been -- repeatedly, by this machine
running out of memory, which killed roughly half of all runs and twice left
the phone running our firmware until it was recovered by hand.

## The two kinds of pointer

A switch for the cache's signing alone (`shared-region-jop-disable=1`,
separate from the dyld pager's) settled what these pointers are for, and
the answer is that there are two kinds and they want opposite things.

With the cache's pointers left plain, launchd's own code fails
authenticating one immediately:

    autda x16, x17   x16 0x1f75c2da0   x17 0x9abf0001f75c2d58

x16 is the plain value, x17 the discriminator over the slot's own address
blended with diversity 0x9abf. That is the very first authenticated pointer
the kernel signs, and when it is signed this authentication succeeds -- it
is how the signing address was confirmed correct. So signing is right and
must stay on.

With signing on, the boot gets past that and dies on a different pointer:
a plain load, in cache text, of a value that carries a signature, passed in
as a function's first argument with an Objective-C isa mask alongside. Its
target lies in one of the six authenticated mappings, so the kernel is
right to sign that region, and the bytes are verified against the signed
tables, so the data is right too. Caller and callee are 0x21c bytes apart
in the same stretch of cache text.

So one slot in the cache's authenticated mappings must be signed and
another must not, and nothing found so far distinguishes them. The next
things worth trying, in order:

- place the *slot* the second pointer was loaded from, not its target: the
  fault gives the target and the caller's registers, not the slot, so the
  loading instruction has to be found in the caller;
- find that code in the cache. The faulting program counter maps to a file
  offset: the cache base is 0x180000000 plus the slide the kernel prints,
  so pc 0x18b7813ec at slide 0xb378000 is file offset 0x4093ec of the
  first subcache. With the subcache extracted from the SystemOS image the
  instructions around it can be read directly, which is far cheaper than
  another boot;
- check whether dyld patches these slots itself for the cache's own
  images, which would make the kernel's signature the wrong one to have
  written.

Reading the cache out of the image was tried and does not work. The image
holds real subcache headers -- `dyld_v1  arm64e` with a mapping table
behind it -- but none of them sits on a block boundary, and the exact
forty-eight bytes of instructions the fault reported do not appear anywhere
in the seventeen gigabytes. The cache is stored compressed by the file
system, so its bytes are only itself once APFS has read them. Getting at it
needs an APFS reader or the image attached read-only, which is the owner's
disk to lend.

## Userspace runs

The pointer that nothing authenticated was not a pointer anyone had signed
wrongly. An Objective-C object keeps its class in its first word alongside
other bits, and recovers it by masking off everything above bit 46. That is
right when userspace addresses are 47 bits wide, because the signature the
kernel writes then sits at bit 47 and above, where the mask clears it. This
board gave userspace 39 bits, so the signature landed inside the field the
mask keeps, and every class pointer came out of the mask still carrying one.
The caller's own instructions said so:

    ldr x8, [x19] / and x0, x8, #0x7ffffffffff8 / bl ...

Widening userspace to 47 bits took four steps, because the width decides
how many levels the page table walk has:

- T0SZ of 17, which the pmap already turns into a root level of zero;
- the root-table size macro, which assumed the root was always level one;
- separate sizes for the two halves of the address space, which the
  architecture allows and this board had not used, so the kernel can keep
  the three levels its bootstrap tables are built with;
- the MMU turned on with the narrow half and widened at the end of
  arm_vm_init, because the tables it is turned on with have three levels;
- and each pmap carrying which geometry it uses, which is what
  ARM_PARAMETERIZED_PMAP does, because the kernel's and userspace's now
  differ.

With that, launchd runs. It says hello, reports the boot arguments, engages
System Integrity Protection, and runs its boot tasks: exclaves-boot, then
fsck, which checks the system cryptex and finds it clean, then mount-phase-1.

## What stops it now: no Data volume

    mount_by_role:451: failed to find volume with role = 8 in APFS container
        with volcnt = 0 for root device /dev/disk1s1
    wait_for_node:266: APFS IOKit node lookup timed out...
    panic: userspace panic: boot task failure: mount-phase-1 - exited due to SIGABRT

Role 8 is the Data volume, and there is not one: the images served are the
system volume and the two cryptexes, all read-only. macOS keeps everything
writable on a separate Data volume and will not finish booting without it.

The generic machinery for this is the owner Data mount, which the other
board uses with a packed Data seed carried in the payload
(CONFIG_XNU_OWNER_DATA_MOUNT, scripts/make-data-seed.py, and a data-uuid
telling the kernel which volume to expect). That is the next thing to build.

## Userspace, and where it stops

macOS userspace runs. launchd starts, engages integrity protection (when it
is left on), and completes its whole early boot: twenty-one boot tasks, then
endpointsecurityd, tzinit, rootless-init, prng_seedctl and init-exclavekit,
which its own table says is the last one. fsck checks the system cryptex and
finds it clean; mount and apfs_boot_util run; the App cryptex mounts; the
Data volume mounts, takes eighteen firmlinks, and is written to.

It then kills itself, and says nothing. The registers at its exit settle what
kind of death it is: x16 holds 0x148, the number of __pthread_kill, and the
program counter is in the shared cache, which is what abort() looks like. So
launchd reaches a case it refuses to continue from, instead of printing
"Early boot complete. Continuing system boot.", which its strings show is the
next thing it would say.

### What has been ruled out

- The exclave boot task. Replacing it with a program that succeeds (the
  union over /usr/libexec, same mechanism as apfs_boot_util) changes nothing:
  the abort happens at the same instant either way. Relaxing the kernel's
  exclave requirements changes nothing either.
- AppleKeyStore. It was genuinely missing -- launchd said so and carries
  "failed to create notification port for AKS" -- and it is published now,
  and the complaint is gone. The abort is unchanged.
- The Data volume's APFS role. It had none, and launchd asks APFS for the
  Data volume by role with fsctl(APFSIOC_GET_DEV_BY_ROLE). It has the Data
  role now (scripts/seed-data-role.py, which needs no root after all) and
  APFS's complaint moved from "role 0x0 is not a System or Data volume" to
  "is not in a volume group". The abort is unchanged.
- Core dumps, which turned the crash into a panic about memory: a core of
  launchd's four hundred gigabyte address space does not fit in a volume made
  of memory. They are off now.
- logd taking the log. It had not started.
- Memory. The kernel owns four gigabytes of the six it is handed.

### What is left, and what it would take

A volume group. System and Data are in separate containers here, which no
amount of role-setting makes a group; the generic owner Data mount is built
for exactly that layout, so this is probably not fatal, but it is the one
structural difference left.

The way to stop guessing is to read what launchd says. Its messages go to
os_log; the early ones reach the kernel's log and so the retained buffer,
but the one before it aborts does not. Giving launchd an environment that
asks os_log to write to standard error did not produce it either. The
reliable answer is a Data volume that outlives the boot, so logd's files can
be read afterwards from Android -- which also happens to be what a usable
system needs. Upstream has the shape of it: a persistence overlay that
writes changed pages into a window on the flash, which needs write support
in the UFS transport this board has only ever read through.

launchd is fully stripped (one symbol), so reverse engineering it is a poor
second to reading its own words.

### Artifacts that are not in this repository

The Data seed is installation state and is regenerated rarely:

    out/stallion/.../data-seed.img       the seed as built
    out/stallion/.../data-seed-role.img  the same with the Data role set

Both live in the build tree, not here: they are twenty megabytes each and
making them again is a documented command.

### A console for launchd: what it taught, and why it is reverted

launchd was given three descriptors onto /dev/console before the exec, on the
theory that an assertion's message goes to standard error and standard error
went nowhere. Two things came back.

The first is that it already has descriptors zero, one and two: the opens
landed on three, four and five. So nothing was being swallowed for want of a
descriptor.

The second is the interesting one. With a console open, launchd stopped
aborting silently and refused outright:

    initproc exited -- namespace 7 subcode 0x1
        description: launchd cannot be run directly (stdout: 1)

It inspects its own standard output and will not run when that looks like a
terminal, which is what opening /dev/console makes it: the open takes a
controlling terminal for the session. So the patch is kept in the tree with a
.rejected suffix rather than deleted, because the lesson is worth keeping --
do not give the first process a terminal -- and because the message proves
launchd's refusals do reach this log when it chooses to make one.

Which means the silent abort is silent by launchd's choice, not for want of
anywhere to write. Reading logd's files is the way to it, and that needs the
Data volume to outlive the boot.
