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

## P0: done

    renderer: watchdogd read MetalPluginName
    renderer: watchdogd read MetalPluginClassName
    renderer: a client opens it, type 0
    renderer: a client opens it, type 81

Read upwards, that is the whole pipeline in four lines. Something asked Metal
for a device -- the replaced watchdogd, because nothing else on this board
ever would. Metal found the accelerator this board publishes, and read both
of its properties. It then loaded `/Library/GPUBundles/NativeMaliMetal.bundle`
and ran the principal class named in the second one, which is how the third
line exists at all: that open comes from inside our own plugin, in
WindowServer's absence, from code macOS chose to load. The fourth line is the
plugin's own report through the same channel -- 0x51, Metal returned no
device -- which is correct, because the principal class implements nothing
yet.

So Metal will load a renderer of this board's own, from a writable volume,
through Apple's own discovery, with AMFI and the sandbox satisfied. Nothing
about the delivery is in question any more.

Four things cost a boot each on the way, all now written down: the macOS
plugin path is /Library/GPUBundles and not the Extensions union mount the
iPadOS path uses; the addon's header declares the whole file's length;
appending trust-cache hashes in two passes makes a bundle the loader refuses;
and EFI_COMPROMISED_DATA names neither of the two things it can mean.

## Next

The principal class has to become a device. What Metal asks of one is a
private protocol, and the one implementation of it on this machine is
AGXMetalG17X in the shared cache -- the same place SkyLight, CoreDisplay and
IOGPU were read. That is P2's specification, and reading it is the next
piece of work. P1, the GPU itself, can proceed in parallel: the kbase CSF
sources and mali@1F000000 are waiting.

## How the plugin is actually loaded (P0's specification, settled)

Read off a running Apple-silicon Mac, where the same mechanism is in plain
sight. `/System/Library/Extensions/AGXMetal13_3.bundle` is an ordinary
bundle:

    Contents/MacOS/AGXMetal13_3        18 MB dylib on disk
    CFBundleIdentifier                 com.apple.AGXMetal13-3
    CFBundleExecutable                 AGXMetal13_3
    NSPrincipalClass                   AGXPrincipalDevice

and the kernel side names it with the two properties this board's accelerator
already publishes: `MetalPluginName` is the bundle, `MetalPluginClassName` is
that principal class. Neither Metal.framework nor IOGPU.framework holds the
path -- they hold only the two key names -- so the load is an ordinary
CFBundle load of `/System/Library/Extensions/<MetalPluginName>.bundle`
followed by instantiating the principal class, which is then the MTLDevice.

So the plugin is an Objective-C class in a dylib in a bundle at a fixed path
on the system volume, which is sealed and read-only here. The reference port
solves exactly this by writing its plugin into the Data volume through the
`--gpu-addon` mechanism and having the kernel mount it over the path --
the same overlay trick it uses for the default wallpaper. This board already
carries that mechanism for its libexec shims.

## The stack the reference port actually built

Its `AdrenoMetal` is not a hand-written Metal driver. It is:

    Metal  ->  metal2vulkan (Rust)  ->  Vulkan  ->  Turnip (Mesa)  ->  kernel driver

with every input pinned in `UniXNU/scripts/data/gpu-metal-vulkan-inputs.json`:
`UniXNU/metal2vulkan` at 87a869f7, Mesa at c823a83e (its interest is
`src/freedreno/vulkan/tu_knl*`, Turnip's kernel-interface layer, which is
where a driver of one's own is spliced in), and -- most useful of all --
`nullmoth/nvidia-macos-driver` with an `nvk-macos.patch`, which is the
precedent for running a Mesa Vulkan driver on macOS at all.

For this phone the same shape lands on different parts: Mesa's **PanVK**
instead of Turnip, whose kernel interface is `src/panfrost/lib/kmod`
(already abstracted for more than one kernel driver, panfrost and panthor),
and panthor is the CSF driver -- the same generation of hardware as
mali@1F000000. So the shader problem of P3 is not a compiler to write: it is
Metal to SPIR-V to NIR to Valhall, all of it existing code.

That revises the plan: the original work is the kernel driver and the
`pan_kmod` backend that talks to it, plus the packaging. The translator and
the compiler come from upstream.

## The handshake, whole

    plugin: bundle loaded
    plugin: IOGPU loaded by hand
    plugin: IOGPUMetalDevice is here
    plugin: principal class registered
    plugin: initWithAcceleratorPort:options: entered
    plugin: principal asked to conform to MTLDeviceSPI
    renderer: the client started
    renderer: method 2, 0 scalars in, 0 bytes in, 0 scalars out
    renderer: the client closed
    plugin: super gave nothing

Metal loads the bundle, builds the class named by `MetalPluginClassName`,
calls `-initWithAcceleratorPort:options:` on it, checks that it claims
`MTLDeviceSPI`, and then `IOGPUMetalDevice`'s own initialiser opens a
connection to the accelerator and asks the kernel for external method 2.
Answering "unsupported" ends it: super returns nothing and Metal has no
device. Every step of that is now observable from both sides at once.

## What method 2 is, and why that changes the plan

`IOGPUDeviceUserClient`'s dispatch table is at 0x85a8220, 24 bytes an entry,
selectors up to 0x3b. The first few:

    0  no input, 64 bytes out
    1  no input, 64 bytes out
    2  no input, 536 bytes out      <- the one asked first
    3  no input, 16 bytes out
    4  no input, 8 bytes out

and the handlers have names in this kernel: `s_get_name`, `s_get_config`,
`s_get_device_info`, `s_new_resource`, `s_create_shmem`, `s_perform_io`,
`s_create_mtlevent`, and fifty more. All of it is **already here**, because
IOGPUFamily loads.

So implementing this ABI by hand would be rewriting a driver that is already
in the kernel. The better shape, and the one the reference port uses, is to
publish a real member of the family and let Apple's own user client serve
Metal: `IOGPU` is an `IOAccelerator`, it is complete in this collection -- 824
bytes, 322 slots -- and the pure-slot finder says exactly ten of its slots
are abstract: 274, 278, 293, 296, 299, 300, 301, 305, 307 and 310. Those ten
are where this board's hardware goes. Everything above them Apple wrote.

That is the next piece of work: build an IOGPU the way the display was built,
fill those ten, publish it as the accelerator, and let IOGPUDeviceUserClient
answer Metal. `IOGPU::start` refused when it was tried with the ten answering
zero, which is the first thing to read properly.

## Walking IOGPU's start

Each boot answers one more of its abstract slots and reads what follows.

    pure: slot 299 was asked for      a boolean, and a refusal:
                                      start makes an object, keeps it at
                                      this+0x138, calls 299 with it and bails
                                      unless the low bit comes back set
    pure: slot 296 was asked for      its answer is thrown away at the call
                                      site: a notification, not a question
    pure: slot 278 was asked for      returns an object, and the caller is
                                      written for nil (cbz x0, past). Saying
                                      yes to it dereferenced a 1 and took a
                                      data abort -- mine, not the kernel's
    pure: slot 300 was asked for

and after all four it still refuses, which is what the provider explains: a
real GPU driver's start finds its hardware on its nub, and this board's tree
exports two hardware nodes, `intc` and `disp0`. There is no GPU node at all.

## What a GPU node has to say

Every property IOGPUFamily reads is in the kernel's own strings, and there
are about a hundred and forty. Most are power and performance tuning with
defaults -- the filter time constants, the power zones, the idle-off
probabilities. The structural few are the ones a node cannot do without:

    gpu_gen, gpu_rev, gpu_var, gpu_type     the GPU's identity
    gpu-core-count
    gpu-num-perf-states, gpu-policies, gpu-policies-info
    gpu-region-base, gpu-sysmem-reserve-percent, gpu_iouat,
    gpu_pmem_selector
    reg, interrupts, interrupt-parent, compatible

So the next piece is a node for mali@1F000000 in this board's device tree,
carrying those, exported as an ADT hardware node the way `disp0` is, with the
IOGPU attached to its nub rather than to the platform. Then start can be
walked again from a provider that has something to tell it.

## Where the walk stops: the hardware itself

With a nub that answers every structural property IOGPUFamily reads, and
Mali's registers as its device memory, and all four of the slots its start
asks for answered, `IOGPU::start` still declines -- and silently, with no
message of its own in the log.

What the log does say is in its ordering. Between slot 296 and slots 278 and
300 the whole of apfs loads:

    pure: slot 299 was asked for
    pure: slot 296 was asked for
    ... apfs module start, security policy, sysctls ...
    pure: slot 278 was asked for
    pure: slot 300 was asked for
    renderer: the IOGPU would not start

So start is not failing a check: it is **waiting**, for something that never
answers, and then taking the path that asks those last two slots on the way
out. A coprocessor handshake with a timeout is exactly what that looks like,
and it is what a command-stream GPU has: firmware is loaded into the GPU's
own microcontroller and the driver waits to be greeted.

Which means the walk has arrived where it was always going to arrive. Nothing
above the hardware is in the way any more -- discovery, the plugin, the
device class, the user client, the nub and the slots are all answered -- and
what is left is to wake the GPU: power domains, clocks, reset, the MCU's
firmware, and the global interface it replies on. That is P1, and `mali_kbase`
is the reference for every step of it.
