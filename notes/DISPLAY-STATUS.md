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

That question is now settled. The two opens per boot are:

    mobile display: IOMFB_FDR_Loader opens it, type 0
    mobile display: IOMFB_bics_daemo opens it, type 0

Both answered success. Neither is a compositor: one loads field-diagnostic
data and the other is the brightness and calibration daemon. **WindowServer
never opens the display at all**, although it is running the whole time.

That is not a framebuffer problem any more. The framework is satisfied --
these daemons reach the display through the same `_ioMobileFramebufferAlloc`
path that would refuse a framebuffer it did not accept -- and what
WindowServer wants beside a framebuffer is a renderer. SkyLight, which is
WindowServer, asks for one per display: `AcceleratorForDisplayNumber`,
`acceleratorPort`, `kCGSDisplayAcceleratorChanged`, and it links
`IOAccelerator.framework`. There is no accelerator on this board: Tensor's
GPU has no driver here, and on this architecture everything visible is
composited through Metal.

So the next piece is a GPU, and it is a large one. The reference port for the
other board carries exactly that -- a Metal plugin built for its Adreno,
delivered through the same `--gpu-addon` mechanism this board's payload
already uses for its libexec shims -- and that port's own progress notes put
`First swap` and `First frame` strictly after a working render path.

There is one thing in SkyLight worth looking at before accepting that:
`CGXSoftwareComposite` exists in it, beside the virtual display machinery
(`_CGXVirtualDisplayCreate`, `CA Virtual Renderer`). Whether it can be
reached without an accelerator, and what asks for it, is not yet known.

## What a renderer has to be, as far as SkyLight is concerned

Read out of `SkyLight.framework` (its `__TEXT` is at 0x1826AF000 in
`dyld_shared_cache_arm64e.01` of the installer's SystemOS cryptex):

- It asks for an accelerator per display -- `AcceleratorForDisplayNumber`,
  `acceleratorPort`, `kCGSDisplayAcceleratorChanged` -- and it links
  `IOAccelerator.framework`, whose surfaces it creates and locks directly:
  `IOAccelCreateSurface`, `IOAccelSetSurfaceFramebufferShape`,
  `IOAccelWriteLockSurfaceWithOptions`.
- `IOSurfaceAccelerator` is **not** required: it says so itself, with
  "IOSurfaceAccelerator unavailable in this environment."
- `CGXSoftwareComposite` exists, but it is a signpost name inside the
  compositor's own path selection, not a way to run without an accelerator.
  There is no preference in reach that turns the accelerator requirement off.

So the next piece is an `IOAccelerator` that WindowServer can create surfaces
on. The reference port for the other board does exactly this with a Metal
plugin built for its Adreno, delivered through the `--gpu-addon` mechanism
this board's payload already uses to carry its libexec shims, and that port's
progress record puts `First swap` and `First frame` strictly after it.

Nothing about the framebuffer is in the way any more, and the scanout behind
it is written: the frame clock takes the swap at the head of the family's
queue, copies its largest surface into the firmware's framebuffer and
completes the swap. While no frame arrives it writes a small green block into
the corner of the panel through that same mapping, so the geometry and the
row stride can be checked by looking at the phone.

## The switch, tried

`-disable_ws_acceleration` was passed on the kernel argument line and reached
userspace (launchd prints the whole line, and it is there). It changed
nothing: the same two daemons open the display and WindowServer still does
not. So that switch is either read somewhere this board does not reach, or it
disables something other than the requirement.

That closes the cheap options. The renderer is the work, and
[GPU-PLAN.md](GPU-PLAN.md) has its shape.
