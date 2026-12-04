# The renderer, as work

Agreed scope: write it properly, however long it takes. This is the plan and
the two specifications it rests on, both of which are already in hand.

## Specification one: the hardware

The GPU is in the Pixel kernel source we already have, in full, as Arm's own
driver:

    zumapro-kernel/google-modules/gpu/mali_kbase      Arm's kbase, CSF variant
    zumapro-kernel/google-modules/gpu/mali_pixel      Google's additions
    zumapro-kernel/google-devices/zuma/dts/zuma-gpu.dtsi

and the device tree says what it is:

    mali@1F000000, compatible "arm,malit6xx", 0x480000 bytes of registers
    interrupts JOB, MMU, GPU
    power domains pd_g3d (top) and pd_embedded_g3d (cores)
    firmware_idle_hysteresis_time_ms = 60

A command-stream-frontend Mali -- Valhall generation, G715 class -- which
means an on-GPU microcontroller running Arm firmware, driven through queue
rings in shared memory rather than by poking job registers. The firmware
blob ships with the phone. `mali_kbase/csf` is the reference implementation
of every interface we need: MCU boot, the global interface, command stream
groups and queues, the MMU and its page tables, and the fence protocol.

## Specification two: what Metal expects

Apple's own plugin for the comparable hardware is `AGXMetalG17X`, named by
`MetalPluginName` in the AGXG17X personality. Its bundle on the installer
volume holds only its shader archives --
`Archive_release.metallib`, `Archive_release_gen3.metallib` -- because the
driver code itself lives in the dyld shared cache, where it can be read the
same way SkyLight and CoreDisplay were read this morning. That is the
interface the plugin side has to satisfy, and it is readable.

The discovery rules are already written down in [GPU-PLAN.md](GPU-PLAN.md):
class name, `IOMatchCategory` `IOAccelerator`, `MetalPluginName`, and an
`AppleARMIODevice` provider.

## The order of work

**P0 -- the skeleton, and proof that Metal will load ours.**
An accelerator of our own that impersonates Apple's by name, publishing
`MetalPluginName` pointing at a bundle we ship through the `--gpu-addon`
mechanism this board already uses for its libexec shims. The bundle does
nothing but exist and report a device. Done when the log shows Metal opening
our accelerator, which is a thing no boot has yet shown.

**P1 -- the GPU awake.**
Power domains, clocks and reset; the MCU firmware loaded and booted; the
global interface negotiated; the MMU with page tables; one command stream
queue; one fence signalled. Done when the GPU executes a trivial job and
says so.

**P2 -- enough Metal to composite.**
Buffers, textures wrapped over IOSurfaces, a command queue, and the blit and
clear paths WindowServer leans on most. Done at `First swap`: a frame
arrives in the display driver that is already written and waiting.

**P3 -- shaders.**
The long pole. Apple ships shaders as AIR inside metallibs; Mali needs its
own ISA. Mesa's Panfrost carries a complete Valhall compiler, so the route
is AIR to NIR to Valhall rather than anything written from nothing, with the
reference port's trick of compiling ahead into a shared cache.

P0 is small and answers the question that has blocked every boot since last
night. It is next.
