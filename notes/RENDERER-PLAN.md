# PAC-OS Renderer Build Plan (the one remaining wall: a Metal device)

Status as of 2026-12-16. Analysis COMPLETE. Everything below the "device backend" is solved:
boot chain, authapfs, the recurring swap-probe panic (slot_a20, FIXED), display enumerate + PAIR
(disp0, 1 pipe, all shim/connection slots answered), WindowServer finds the GPU (splice), loads the
AGXMetalG19P plugin, and CALLS our device-init overlay (it fires in WS).

## The wall (exact, cross-port-confirmed)
WindowServer `WSSystemCanCompositeWithMetal` calls `MTLCopyAllDevicesWithObserver`, finds NO Metal
device, waits 30s, then `abort()`s ("No suitable Metal devices present"). There is NO software
fallback -- a Metal device MUST exist in MTLCopyAllDevices. ForSheng (Snapdragon) is stuck at the
identical point.

## Why it's hard
A device registers only by COMPLETING AGXG19PDevice init, which runs AGX::Heap -> IOGPUMetalResource
-> IOGPUResourceCreate (GPU memory allocation). On Mali there is no AGX hardware:
 - pristine init bails (returns nil) at AGX hw detection -> no device.
 - forcing past the bail (our overlays) crashes: IOGPUResourceCreate derefs a device CONTEXT ptr
   (x0+0x34) that real init would have populated.
So a working/registering device must be IMPLEMENTED by us (memory mapping + command submission +
present), not faked.

## Key addresses / facts (26C5035r SystemOS cache, base 0x180000000)
- getMetalPluginClassForService: .05 unslid 0x1942b3b20 (our overlay point for the class).
- device chain: AGXG19PDevice -> AGXG19FamilyDevice -> IOGPUMetalDevice -> _MTLDevice.
- -[AGXG19PDevice initWithAcceleratorPort:] (1-arg entry): unslid 0x25466cf00  (.48 off 0x426cf00).
- -[IOGPUMetalDevice initWithAcceleratorPort:options:]: unslid 0x1940b8c58 (.05 off 0x3cb8c58); the
  1-arg at 0x1940b8c50 is a thunk (mov x3,#0; b :options:).
- device creation: -[MTLIOAccelServiceGlobalContext registerService:deviceClass:] ->
  [[MTLIOAccelService alloc] initWithAcceleratorPort:service deviceClass:cls].
- IOGPUResourceCreate: reads device-context x0+0x34; allocs struct; calls IOGPU externalMethod
  **selector 9** (via 0x198112a20) to create the kernel resource.
- objc addrs: objc_getClass 0x180410934, sel_registerName 0x180412ffc, class_getMethodImplementation
  0x180411f1c, class_replaceMethod 0x18041e668 (libobjc __TEXT 0x180404000).
- IOKit: IOServiceOpen 0x184ebdb74, IOConnectCallScalarMethod 0x184ec6784, mach_task_self_ 0x1ed902920.
- slide model: uniform cache slide; target = overlay_PC + (target_unslid - overlay_unslid). Proven.
- overlay+reseal pipeline: tools/cache-blob/*.s -> overlay in sc05/sc48 -> reseal (scratchpad
  reseal*.py, adapt EDIT/block/chunk) -> make-root-policies -> unixnu kernel (+authapfs_patch.py) ->
  unixnu payload -> flash cache(sda 17974011)/vroot(sda 18727163)/payload(macosroot)/boot -> waitlog.
- FAST diagnostics: in-WS announce = IOServiceOpen(port, mach_task_self_, <sentinel type>) -> kernel
  patch 0036 logs "opens ... (type <sentinel>)" when watchmatch=WindowServer. a2s symbol cache at
  scratchpad/dsc.a2s. wdfeed=8, watchmatch in board.toml.

## Build sequence (software-first, toward FIRST PIXELS)
1. REGISTER a device. Make device init COMPLETE without AGX hw:
   - Option A (own class): return an OUR-controlled MTLDevice-conforming object from
     getMetalPluginClassForService / the init, whose resource/queue/present we implement. (Beware
     objc_allocateClassPair PAC issues -- prefer reusing an existing realized class + swizzle.)
   - Option B (satisfy AGX): give AGXG19PDevice a valid device CONTEXT (allocate the struct, set
     x0+0x34 etc.) and make the kernel IOGPU answer externalMethod selector 9 with DRAM-backed
     resources so IOGPUResourceCreate returns non-null -> AGX::Heap completes -> registers.
   Success test: no "No suitable Metal devices" abort; a device in MTLCopyAllDevices; WS past
   WSSystemCanCompositeWithMetal (metal_lovin=1).
2. SURVIVE compositor activation: answer the MTLDevice methods WSCompositorActivateDefault calls
   (newCommandQueue, newTexture/newBuffer, newLibrary, etc.) with CPU/DRAM-backed stubs. Iterate via
   boot loop; each crash names the next method (same loop that cracked display pairing).
3. PRESENT: when WS submits a swap, copy the composited IOSurface to our framebuffer (our kernel
   driver already CPU-scans-out the 8 test bars -- reuse that path). swaps begun>0 / pixels change =
   FIRST DESKTOP (CPU-composited, unaccelerated).
4. ACCELERATE (later): back resources/commands with Mali-G715 CSF (the earlier gpu: test-buffer path
   proves kernel->Mali submit works) for real GPU compositing.

## Reality
Steps 1-3 are a substantial, multi-iteration implementation (the GPU device backend), each sub-step a
cache-reflash + ~10-min boot. This is the known-hard, cross-port-unsolved core of macOS-on-non-Apple-
GPU. Everything else is done.
