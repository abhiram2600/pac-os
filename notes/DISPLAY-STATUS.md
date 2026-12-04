# The display, as it stands

Written at 06:00 on 4 December 2026, after a night of boots. Every claim
below is from a captured boot log, not from reasoning.

## What macOS now accepts

The display macOS drives on this version is an `IOMobileFramebuffer`, and
there is one on this board. It is not a subclass: nothing here can link
against a kext, so the object is built at run time out of the collection's
own class -- 9120 bytes, a copy of the family's 483-entry vtable with the
nine pure slots filled in and a dozen more taken over, and a first word
signed the way its own constructor signs it.

The chain of things that had to be true, each of which cost at least one
boot to find:

1. **The classes have to know themselves.** Nothing on this board loads
   kexts, so no kext's static initialisers have run, and a class whose
   initialiser never ran holds nothing: no vtable on its metaclass, no
   instance list, no name, no parent. Repairing them one at a time, as each
   boot found the next, went: the family, its parent, the two IOAVFamily
   element classes, the user client, `IOAVValueSet`. It is now done for all
   217 classes of these kexts at once, of which **154 needed it**.
2. **Pointer authentication, three different rules.** Vtable entries are
   signed with the slot's own address blended in, so a copied vtable has to
   be re-signed entry by entry. A plain function pointer is signed with the
   key alone. And `ptrauth_auth_function` hands back a pointer signed again
   rather than a bare address, so keeping its result and calling through it
   signs it twice -- which authenticates as nothing, and killed a boot
   branching to `hotPlug_notify`.
3. **Userspace counts displays before it looks for any.**
   `iomfb_populate_all_display_infos` walks `IODeviceTree:/arm-io` and counts
   the children whose `device_type` is `display-subsystem`. With none there
   it concludes, in its own words, `All Display Instances enumerated
   successfully - FB Count = 0`, and never asks IOKit for a framebuffer at
   all. The board's device tree now declares one.
4. **A mode.** `withData` refuses a timing record written by hand, and a
   record copied out of IOAVFamily's table is a standard mode rather than
   this panel. `withDimensions` works it out instead -- and the size has to
   be read from the firmware's console *before* the mode is published, which
   it was not, so the first attempts published a display of 0x0 and the
   family refused every timing for it.
5. **Power.** Nothing powered the display. It is in the power plane and the
   platform was asked to put it in a domain, and neither the system's state
   nor WindowServer's ever left zero, so the family never announced the panel
   as lit. Both words are set here and the change is announced.
6. **`primary` must not be zero.** `_ioMobileFramebufferAlloc`, at
   0x1b5ed49e4 in `IOMobileFramebuffer.framework`, searches the service plane
   for that one property, reads it as a 32-bit number and answers whether it
   is nonzero. Nothing else. A framebuffer that answers no is never
   allocated.

## What the log says now

    mobile display: repaired 154 of 217 classes
    mobile display: the timing is 1080x2424 at 60, shape 5
    mobile display: one mode published, and it is the panel's own
    mobile display: scanout 1080x2424 row 4320 depth 32 at ...
    mobile display: the frame clock is running
    mobile display: power asked: system 1, windowserver 1
    mobile display: on
    mobile display: casts to IOMobileFramebuffer: yes; to IOService: yes
    mobile display: ... opens it, type 0
    mobile display: that open answered 0x0

and the boot runs its whole budget with no panic.

## What is missing

No swap. Nothing has asked the display for a frame -- not a layer map, not
even the dot pitch -- although it is open, powered and reporting the panel's
own mode. The scanout path behind it is written and waiting: a sixteen
millisecond clock takes the swap at the head of the family's queue, copies
its largest surface into the firmware's framebuffer and completes the swap.

The next thing to settle is which process opens it and what it does next.
Two opens arrive per boot, and the census has three candidates in it:
WindowServer, `IOMFB_bics_daemon` and `IOMFB_FDR_Loader`. The last two are
not compositors, and if they are the openers then WindowServer is still
deciding not to use this display, which would point at what it needs beside
a framebuffer: on this architecture everything visible is composited through
Metal, and there is no GPU driver for this chip yet. The reference port for
the other board carries one, built for its Adreno, and its own notes put
`First swap` and `First frame` after a working render path.
