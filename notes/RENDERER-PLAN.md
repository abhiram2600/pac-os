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

## UPDATE 2026-12-16: validated up to the compositor; device backend confirmed as the build
Progress this session via init-overlay stopgaps (tools/cache-blob/blob_agxinit*.s, overlay the 1-arg
-[AGXG19PDevice initWithAcceleratorPort:] at .48 0x426cf00):
 - return self -> device REGISTERS (no-devices abort killed). [STEP 1 DONE]
 - calloc 1MB _impl -> self+0x428 -> survives _MTLDevice initLimits capability queries. [STEP 2]
 - _deviceRef=self -> self+0x2c8 -> command-queue CFRetain survives; COMPOSITOR runs
   (CA::OGL::new_metal_context -> [AGXG19FamilyDevice newCommandQueue] -> IOGPUCommandQueueCreate).
   But AGX detects the fake (_deviceRef=self not a real IOGPUDevice) -> AGX::Device::purgeDevice
   (teardown) -> dispatch_sync_f(null queue) crash.
KEY LEARNING: per-field stopgaps are now COUNTERPRODUCTIVE -- AGX::Device runs consistency checks and
TEARS DOWN a device with fake internals. So we cannot keep poking single fields; the device needs
genuinely valid internals. Device field map discovered: _impl (IOGPUMetalDevice ivar? no --
AGXG19FamilyDevice ivar) 0x428; _deviceRef (IOGPUMetalDevice) 0x2c8; initLimits reads _impl+0x4364
etc.; newCommandQueue needs [device deviceRef] = a real IOGPUDevice + a real dispatch queue.
REFINED PATH (the real backend, replaces per-field stopgaps):
 A. Create a REAL _deviceRef = an IOGPUDevice over our spliced kernel IOGPU (IOServiceOpen the
    accelerator -> io_connect -> the IOGPUDevice wrapper). INVESTIGATE: how IOGPUMetalDevice normally
    creates _deviceRef (which of :options:'s bl calls: 0x1940cb3b8/cb750/cb7ec/cbc88/d03d8/c1d10, or
    an IOGPUDeviceCreate). Make a real one so AGX accepts it (no purge).
 B. Then the command queue submits to the kernel IOGPU (IOGPUCommandQueueCreate -> externalMethod);
    our kernel IOGPU must answer queue-create + submit with DRAM-backed resources (sel 9 et al.).
 C. Present: copy the composited surface to our framebuffer (existing CPU scanout).
HONEST: Apple's AGXG19* device cannot be completed on Mali (no AGX hw); it must run far enough with a
REAL IOGPUDevice that AGX doesn't purge, then the kernel IOGPU backs the actual GPU ops (software/DRAM
first, Mali later). This is the command-submission backend -- the mountain -- now entered, with the
compositor live and the exact device internals mapped.
