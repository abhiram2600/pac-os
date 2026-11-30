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

## Order of work

1. Stand in for the Snapdragon storage driver with a local module, so a
   block device of ours can be published at all. The transport underneath it
   already works.
2. Put the images on the disk.
3. Publish the windows and let the kernel match the volume it is waiting for.

Step 1 can be built and tested without the images: a published disk that the
kernel probes and rejects is a different and much more informative failure
than no disk at all. A small APFS container made locally would take it
further still, and would test the whole path end to end for a hundred
megabytes instead of fourteen gigabytes.
