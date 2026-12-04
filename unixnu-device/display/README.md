# Giving macOS a screen

The kernel's own console now covers the panel, which is how anyone looking at
the phone can tell the system is alive. It is still only a console. macOS
shows a desktop when WindowServer finds a display, and WindowServer finds a
display when the kernel publishes an `IOMobileFramebuffer`.

Nothing here is written yet. These are the parts that exist already, put in
one place with what is known about fitting them to this board.

## What is here

`DroidVMDisplay.cpp` and `IOMobileFramebufferABI.h` are from
Droid-VM/macOS-DroidVM at 031c35a57c89946977e51a1d64e009062faaed19, the two
files the Snapdragon port names in `config/macos26-gop-reference.json`,
fetched at the paths it gives and matching the SHA-256 it pins:

    DroidVMDisplay.cpp        050ae69eec6f0340c4f3659285dfb16fce13058648a044f9149b89d40344bcac
    IOMobileFramebufferABI.h  842d3c100e799cd96d4334ca58bea6065de2d0c87a4f6e872ae2f4ed8b47bc8f

`gop_scanout.h` and `gop_layers.h` are the Snapdragon port's own, from
`platform/sheng/macos26/display/`, beside the patch that turns the
paravirtual display into a scanout of the framebuffer the firmware set up.

The idea is the same one that works there: publish an
`IOMobileFramebufferLegacy` of `IOMobileGraphicsFamily` over the firmware's
framebuffer, let the family run the swap queue, the user client and the
notifications, and copy each completed swap's surface into the scanout with
the CPU on a timer. No GPU, no acceleration -- a desktop that is drawn by
software and shown, which is all that is wanted first.

## What does not transfer

The offsets. Every number in the adapted file is a byte offset into a class
of a particular build of `IOMobileGraphicsFamily`, and the Snapdragon port
pins them to macOS 26.5, build 25F71: class sizes of 144 and 6904 bytes, 473
virtual slots, a swap record of 1416 bytes against macOS 27's 1760.

This board boots macOS 27.3, build 26C5035r. The family is in its
kernelcache -- `com.apple.iokit.IOMobileGraphicsFamily` is there and
`IOMobileFramebufferLegacy` appears twenty times -- so the approach stands,
but every one of those numbers has to be derived again from this
kernelcache before a line of it can run. That derivation is the work, and
it is the next thing.

## What this kernelcache says

`scripts/derive-iomfb-abi.py` reads the numbers out of the collection this
board boots, rather than trusting a comment, and `stallion-iomfb-abi.json` is
what it found for 27.3, build 26C5035r:

| | 26.5 (25F71), what the sources assume | 27.3 (26C5035r), this board |
|---|---|---|
| `IOMobileFramebuffer` | 144 bytes | 144 bytes |
| `IOMobileFramebufferLegacy` | 6904 bytes | 9120 bytes |
| virtual slots | 473 | 483 |
| family UUID | EA3273B7-… | DA9A6E36-FB52-39A1-A395-691666149E16 |

The base class has not moved. The legacy class has grown by 2216 bytes and
ten slots, which means every offset into it in `DroidVMDisplay.cpp` -- the
swap queue's head, the drop reasons, the surface pointers, the queue links --
is wrong here by an unknown amount, and each one has to be found again in
this family's own code. That is the next piece of work, and this script is
what will check it.

## The offsets may not be needed at all

`stallion-iomfb-vtable.txt` is every one of the 483 virtual slots of
`IOMobileFramebufferLegacy` in this board's kernelcache, with the name of
what each one points at. All 483 resolved; none had to be guessed.

That changes the shape of the work. The borrowed sources reach into the
class by byte offset because the build they were written for gave them
nothing else to go on. This collection ships full symbols -- 356 methods of
the legacy class alone, including `swap_submit`, `swap_queue`,
`verify_swap`, `swap_start`, `swap_cancel` and `swap_signal` by name -- so a
driver here can subclass it and call what it needs, and the prelinker can
resolve the names the way it already does for everything else this board
builds.

Of the 483 slots, 196 are the legacy class's own, 19 are the base class's,
254 come from IOService, IORegistryEntry, OSObject and OSMetaClassBase, and
nine are pure virtual -- those nine are what a concrete display must supply.
They sit beside `set_notify_tag_mask` and `resend_notify_tag_mask_gated`,
`get_displayed_surface` and `display_width`,
`set_crc_notification_state_gated` and `do_crc_notify`,
`finfo_support_io_shared_queue` and `reprogramDisplayWithDummySwap_gated`,
and `set_api_power_state_gated`. Their signatures are the next thing to
pin down, by reading the family's own calls to them.

### What did not work, so nobody tries it twice

The obvious shortcut for naming those nine is to find another concrete
subclass in the same collection and read what it puts in the same slots.
There is one -- `IOMobileFramebufferAP`, in IOMobileGraphicsFamily-DCP --
and it does not answer the question. It derives from `IOMobileFramebuffer`,
not from the legacy class, so the two vtables agree only over the part they
share: at slot 428 it reads `get_block_size_dcp`, at 463 a destructor thunk,
at 470 `OSMetaClass::release`, which is a layout that has drifted, not a set
of names. The nine have to come from the family's own call sites.

### And the second shortcut that does not work

Scanning the family's own code for the call sites of those slots does not
name them either, not the cheap way. A virtual call is a load of the vtable
followed by an authenticated branch, so the obvious filter is "a load whose
immediate is slot times eight, with a `blraa` on the same register just
after". Run over IOMobileGraphicsFamily that finds almost nothing, and what
it does find is wrong: the one apparent hit for slot 470, inside
`swap_wait_gated`, disassembles to `ldr x0, [x22, #0x2108]` then
`ldr x16, [x0]` -- a vtable call on an object held in a field, not on
`this`, which only matched because 0x2108 happens to be 1057 times eight.

Without that filter the same scan matches every structure field at the same
offset -- twenty-four "hits" for one slot, in functions that have nothing to
do with the display. The one lead worth keeping is slot 320, which the
loose scan put inside `IOMobileFramebufferUserClient::s_supported_frame_info`
and which the borrowed driver overrides as `supported_frame_info`; that
agreement is suggestive and not yet proof.

Naming the nine needs real disassembly with the type of each register
tracked, not pattern matching. That is the next session's work, and it is
worth doing properly because everything else here is already in place.

## Four of the nine are named, and the rest are narrowed

The third attempt worked, and it is the obvious one in hindsight: find the
*concrete* display in this collection and read what it puts in those slots.
Not `IOMobileFramebufferAP` -- that leaves the same four pure as the legacy
class does -- but `AppleCLCD2`, in AppleMobileDispT605X-DCP, which is the
driver Apple's own hardware actually runs, and which fills them:

| legacy slot | what AppleCLCD2 puts there |
|---|---|
| 318 | `set_notify_tag_mask_gated(IOMFB_NotificationType, IOMFBNotifyRequest *, unsigned)` |
| 320 | `supported_frame_info(unsigned, unsigned *, char (*)[64], unsigned *)` |
| 361 | `factory_portal(void *, task *)` |
| 362 | `executeFactoryConfigurations_gated()` |

All four are in the borrowed driver's list of overrides, which is the
cross-check: two independent sources, one a different build of macOS, naming
the same four methods at the same four indices. Slot 320 is also the lead the
loose call-site scan turned up, now confirmed.

The other five -- 428, 429, 462, 463 and 470 -- cannot be read the same way.
`AppleCLCD2` descends from `IOMobileFramebufferAP`, whose vtable is 462 slots
to the legacy class's 483, and past the part they share the two hierarchies
declare things in different orders: `set_crc_notification_state_gated` is at
427 in one and 453 in the other. Their neighbours in the legacy class are
known, though, and the borrowed driver's remaining overrides are a short
list, so they are no longer a search:

- 428 and 429 sit between `set_crc_notification_state_gated` and
  `do_crc_notify`, and `set_frame_info_notification_state_gated` and
  `do_swap_info_notify_gated` sit in exactly that position in AppleCLCD2.
- 470 sits between `set_api_power_state_gated` and
  `clear_up_swap_queue_gated`, where `do_power_state_change_gated` belongs.
- 462 and 463 sit between `finfo_support_io_shared_queue` and
  `reprogramDisplayWithDummySwap_gated`.

Those are inferences and are marked as such until something proves them.

## All nine, settled

The remaining five did not need guessing after all. A pure virtual slot is a
method the legacy class declares and does not implement, so its name cannot
appear anywhere in its own vtable. Take the borrowed driver's list of
overrides and ask which of them are absent from all 483 slots:

    set_notify_tag_mask_gated
    supported_frame_info
    factory_portal
    executeFactoryConfigurations_gated
    set_frame_info_notification_state_gated
    do_swap_info_notify_gated
    notify_swap_done_gated
    notify_crc_ready_gated
    are_timings_enabled

Nine names, and nine pure slots. The sets are the same size and the first
four are already pinned to 318, 320, 361 and 362 by AppleCLCD2, which leaves
five names for five slots, in declaration order on both sides:

| slot | method | how |
|---|---|---|
| 318 | `set_notify_tag_mask_gated(IOMFB_NotificationType, IOMFBNotifyRequest *, unsigned)` | AppleCLCD2 |
| 320 | `supported_frame_info(unsigned, unsigned *, char (*)[64], unsigned *)` | AppleCLCD2 |
| 361 | `factory_portal(void *, task *)` | AppleCLCD2 |
| 362 | `executeFactoryConfigurations_gated()` | AppleCLCD2 |
| 428 | `set_frame_info_notification_state_gated(IOMFBNotifyRequest *, bool)` | order |
| 429 | `do_swap_info_notify_gated(IOMFBNotifyRequest *, const SwapInfoBlob *)` | order |
| 462 | `notify_swap_done_gated(unsigned, SwapInfoBlob *, unsigned *, unsigned)` | order |
| 463 | `notify_crc_ready_gated(unsigned)` | order |
| 470 | `are_timings_enabled() const` | order |

428 and 429 sit between `set_crc_notification_state_gated` and
`do_crc_notify`, which is exactly where AppleCLCD2 puts the first two of
them. 462 and 463 sit after `finfo_support_io_shared_queue`, and 470 beside
`set_api_power_state_gated`, which is where the borrowed driver declares the
last three.

That is the whole interface a display must supply on this board. The driver
is next.

## Confirmed a third time, by alignment

`scripts/diff-iomfb-abi.py` lines the borrowed header's method order up
against this board's vtable and prints what moved.
`stallion-iomfb-abi-diff.txt` is the result: 91.5% agreement across the two
hundred-odd slots the class owns, ten methods added in this build, three
gone from it, and nine slots where the header names a method and this build
has nothing.

Those nine are the same nine, at the same indices, found by a method that
knows nothing about AppleCLCD2 or about which overrides the borrowed driver
declares. Three independent derivations now agree.

The ten additions are the work of adapting the header: `get_dcp_rolename`,
`abort_block`, `start_task`, `abort_task`, `check_task_status`,
`get_block_size`, `set_gain_map_cap_buffer`, `create_lpr_metadata`,
`get_lpr_frame_timestamp`, `genlock_error_notify_gated`, `reset_vsh_comp`,
`check_swap_unblocked_gated`, `set_external_genlock_gated` -- and
`get_diags_handler`, `get_programfifo_blocked_state` and
`set_programfifo_blocked_state` come out. With those edits the header
describes this board's class, and the driver can be written against it.

## The driver compiles; it cannot be linked where it is

`package/StallionMobileDisplay.cpp` subclasses `IOMobileFramebufferLegacy`
against the adapted header and supplies all nine methods. It compiles --
which is itself the proof that the header is right, because a wrong slot
count or a wrong signature is a compile error here, and there is none.

It does not link. The parent class lives in IOMobileGraphicsFamily, a kext,
and everything this board builds goes into the kernel binary itself, which
is linked before any kext exists. The linker asks for what a subclass always
needs -- the parent's vtable, and every method its own vtable inherits:
`get_current_absolute_time`, `async_swap_supported`,
`get_timing_attributes_gated`, `swapWillChangeDisplayedData` and the rest --
and none of them is there. Kexts bind to the kernel, never the other way
round, so no amount of linker argument fixes this, and `emit_prelink.py`
roots existing bundles from Apple's collection but has no way to add a new
one.

So the class has to be built without naming anything in that kext at compile
time:

1. The addresses are known. The vtable is at 0x8623_2b8 in the collection,
   the class is 9120 bytes, and every slot is named in
   `stallion-iomfb-vtable.txt`. A build step can emit them as constants.
2. At run time the kernel is slid, and the slide is one subtraction away --
   a symbol whose link address and run address are both known.
3. The object is then that many zeroed bytes with a vtable of its own: a copy
   of the family's 483 entries with nine replaced.
4. The entries are signed pointers, and the discriminators are already in the
   header -- the hexadecimal beside each slot, which is what they are for.

That is the next piece. The driver file stays as it is, out of the build
until it has a way to be loaded, because it is correct and only misplaced.

## Who goes looking for a display, and when

The display being registered and castable is not enough: something has to
open it, and on this board nothing did for a day. The answer is in
`IOMobileFramebuffer.framework` -- not on the system volume, but in the
installer's own dyld shared cache, where `iomfb_populate_all_display_infos`
does this before it looks for a framebuffer at all:

    IORegistryEntryFromPath(master, "IODeviceTree:/arm-io")
    for each child, in the IODeviceTree plane:
        CFDataGetBytes(property "device_type") == "display-subsystem"
            -> one more framebuffer is expected
        or     == "ext-display-subsystem"
            -> likewise
        or  property "compatible" == "paravirtualizedgraphics,gpu"
            -> count the DisplayPortCount of the AppleParavirtGPU services

and only when the expected count exceeds the number already enumerated does
it start the thread that asks IOKit for `IOMobileFramebuffer` services --
`IOServiceFirstMatch`, class name, nothing else -- and reports them to
WindowServer.

This board had no `/arm-io`, so the expected count was zero, zero does not
exceed zero, and the framework concluded, in its own words, `All Display
Instances enumerated successfully - FB Count = 0`. Nobody was looking.

The two nodes it reads are now published in the device tree plane by
`stallion_publish_display_subsystem`. The matching callback afterwards
searches each framebuffer for `dfr` and `AppleTV`, and absence of both means
an ordinary primary panel, which is what this is.

Addresses, for the next person: the framework's `__TEXT` is at 0x1b5eac000
in `dyld_shared_cache_arm64e.13` of the SystemOS cryptex, and that function
begins at 0x1b5ee12c4.
