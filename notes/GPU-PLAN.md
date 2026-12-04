# The renderer, and what it would take

The display is finished as far as the framebuffer goes: macOS accepts it,
opens it, powers it and reads the panel's own mode off it. What is missing
before anything is drawn is a renderer, and this is the shape of that work,
measured rather than guessed.

## What asks for it

`SkyLight.framework` -- WindowServer -- asks for an accelerator per display
(`AcceleratorForDisplayNumber`, `acceleratorPort`,
`kCGSDisplayAcceleratorChanged`) and creates its backing stores on it
directly: `IOAccelCreateSurface`, `IOAccelSetSurfaceFramebufferShape`,
`IOAccelWriteLockSurfaceWithOptions`. `IOSurfaceAccelerator` it can do
without, and says so. The accelerator it cannot.

This board's boot has `IOMFB_FDR_Loader` and `IOMFB_bics_daemon` open the
framebuffer and WindowServer never open it, which is the same statement from
the other side: there is nothing for it to render with, so it does not take
the display.

## What it is on the other board

UniXNU carries the pair for the Snapdragon board, and the division of labour
is worth copying:

- `drivers/Adreno740` -- about 11,800 lines. The kernel side: an
  `IOAccelerator`/IOGPU provider with its own user client, the GMU and
  command-processor bring-up, firmware loading, page tables, submission
  rings and fences.
- `drivers/AdrenoMetal` -- about 13,100 lines. The userspace side: a Metal
  plugin bundle (`NativeAdrenoMetal.bundle`) that Metal loads for that
  hardware, with its own shader compiler path and a shared shader cache.

The plugin is delivered by `scripts/make-gpu-addon.py` into the Data volume
under `/private/var/ngpu`, which is the same `--gpu-addon` mechanism this
board's payload already uses to carry its libexec replacements. So the
delivery is solved; the two drivers are not.

## What this board's hardware is

Tensor G4 (`zumapro`) has an Arm Mali GPU, not an Adreno, so neither half
transfers. What transfers is the scaffolding: the component layout, the
addon delivery, the IOGPU and IOAccelerator contracts the kernel side has to
satisfy, and the audit scripts in the UniXNU tree that check a candidate
driver against those contracts (`audit-target-iogpu-provider.py`,
`audit-target-iogpu-client-contract.py`,
`audit-target-iogpu-userclient.py`, `check-iogpu-checkpoints.py`).

## The order to do it in

1. Publish an `IOAccelerator` provider that satisfies the contracts the audit
   scripts check, with no hardware behind it, and see how far WindowServer
   gets before it needs real submission. That answers what the minimum is,
   and it is cheap.
2. Bring up the Mali command stream far enough to clear and blit, which is
   what a desktop at rest needs most of the time.
3. The Metal plugin, which is the long pole and the only part that cannot be
   faked, because Metal loads it to compile and submit real work.

Step 1 is worth doing next: it is small, it is testable in one boot, and it
converts "WindowServer will not take the display" into a list of calls it
makes and refuses.

## What the collection actually contains

Read out of the installer kernelcache's own prelink info (391 kexts), which
is the list of what could ever be made to run here:

- `com.apple.AGXG17X` -- `AGXAcceleratorG17X`, `IOMatchCategory`
  `IOAccelerator`, `MetalPluginName` `AGXMetalG17X`, matching an
  `AppleARMIODevice` named `gpu,t8015`, `gpu,t8027`, `gpu,t8030`,
  `gpu,t8103`, `gpu,t6050`, `gpu,t6051` or `gpu,t6052`. Its firmware comes
  from `com.apple.AGXFirmwareKextG17XRTBuddy`.
- `com.apple.driver.AppleMobileDispT605X-DCP` -- `IOMobileFramebufferShim`,
  matching an `AppleARMIODevice` named `disp0,t605x` through
  `dispext7,t605x`.
- `com.apple.iokit.IOGPUFamily` and `com.apple.iokit.IOMobileGraphicsFamily`
  carry **no personalities at all**. They are libraries; they publish
  nothing by themselves. Which is why nothing here will ever match a GPU or
  a framebuffer on its own.
- There is **no paravirtual GPU**: no `AppleParavirtGPU`, no
  `ParavirtualizedGraphics` kext, no personality naming either, even though
  IOMobileFramebuffer.framework and CoreDisplay both carry the paravirtual
  path in their code. That road, which would have been far shorter than a
  real driver, is not open on this collection.

Neither of the two real drivers is in the kernel this board builds: the OS
profile's fileset roots do not list them, so their code is dropped. Adding
them is a one-line change and would not help by itself -- `AGXAcceleratorG17X`
drives Apple's own GPU through RTBuddy firmware, and this phone's GPU is an
Arm Mali.

## So the renderer has to be written, and its shape is now exact

The reference port's answer, and the only one left: a kernel class that
**impersonates** the Apple accelerator -- its own code, named so that
userspace and the sandbox accept it, publishing `MetalPluginName` -- plus a
Metal plugin bundle of our own that Metal loads under that name and that
submits real work to the hardware underneath. Apple's match rules above are
the specification for the impersonation; the plugin is the part nothing can
stand in for, because Metal loads it to compile and submit.

That is the scope decision: it is the ~25k lines the other board needed, for
different silicon, and there is no shorter path visible from here.
