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

================================================================================
## 2026-12-16: AUTHORITATIVE BACKEND PLAN (supersedes the per-field stopgap plan above)
After cxagx7-21 the whole path is proven and scoped to the instruction level. This is the build plan.

STATE (all proven, on device cache dc904b96):
 - Boot + WindowServer/loginwindow STABLE; AGX device registers; deviceRef made non-null via cxagx8's
   faked IOServiceOpen (conn=0 -- a dead connection, which is the real blocker).
 - DISPLAY PIPELINE COMPLETE: enumerate WS IOSurfaces by id via IOSurfaceRoot::lookupSurface
   (@0xfffffff00aef3e80) in WS's task (gWSTask) -> stallion_copy_surface -> panel. Proven with a real
   WS 512x512 BGRA surface. consider_surface filters BGRA(0x42475241)/RGhA(0x52476841).
 - MALI renders full-screen (CSF self-test: 1080x2424 row 4320 at 0xfac00000). Mali submit path works.

THE WALL (exact): WS composites via Metal/AGX. Its command submission needs an IOGPU user client, but
IOGPU::newUserClient (@0xfffffff00aa88414) only implements types 5/7/0x20/0x21; type 5 (device) uses a
this+0x978 virtual factory that returns null without a real accelerator; and WS (seeing the spliced
AGXAccelerator) probes AGX client types 80-132 which IOGPU::newUserClient returns kIOReturnUnsupported for.
So no user client -> no command queue -> no submit -> no full-screen composite (only CPU-drawn 512x512 tiles).

BACKEND = Metal-on-Mali user client (the mountain), ordered:
 1. SYNTHESIZE the user clients WS opens. In stallion_hook_iogpu_newuserclient (already intercepts IOGPU
    newUserClient, slot 245), for the types WS actually opens, RETURN OUR OWN IOUserClient object (build()
    machinery) instead of orig's unsupported. Minimal first: make IOServiceOpen succeed + WS proceed.
 2. ANSWER the externalMethod protocol on that client: config (sel 2 -> the 0x218 device descriptor from
    the IOGPUDeviceCreateWithOptions disasm; sel 0), CommandQueueCreate (sel 7), create_shmem (sel 14),
    SUBMIT (sel 29). Give DRAM-backed buffers for resources/shmem.
 3. TRANSLATE submit (sel 29): the submitted command buffer is AGX-G19 encoder stream; translate the
    compositor's ops (clear/blit/quad-blend of layer IOSurfaces) into Mali-G715 CSF command streams and
    submit via the proven CSF path. (Full AGX ISA translation is huge; START with the compositor's narrow
    op set -- it mostly blits/blends layer surfaces into the scanout, which Mali can do directly.)
 4. PRESENT: the composite target surface is then scanned out by the existing display pipeline (step above).
RISK: steps 1-2 construct live IOUserClients WS/Metal must accept -- a wrong object crashes the (currently
stable) boot. Build incrementally (one type, minimal externalMethod, log everything) and keep cxagx20's
display pipeline as the stable fallback (present existing WS surfaces) so each step is observable.
SHORTCUT TO EVALUATE FIRST: can the compositor be made to blit layers WITHOUT a full AGX translation --
e.g., intercept at CommandQueueCreate/submit and, instead of running AGX commands, CPU/Mali-blit the layer
IOSurfaces named in the swap into the scanout? That reuses the proven display pipeline + Mali and sidesteps
AGX ISA translation. This is the most promising near-term route to a real composited frame.

## 2026-12-16: route-1 entry point confirmed; diagnostic phase CLOSED
Route 1 (Metal->Mali) step-1 entry is now pinned: IOGPU::newUserClient type-5 calls the device-client
FACTORY at IOGPU vtable +0x978 (disc 0xa5af); on base IOGPU (no accelerator) it returns null -> type-5 open
fails -> dead device conn -> no submit. To build route 1: in our newUserClient/vtable-swap machinery,
override that +0x978 factory (or newUserClient type 5) to return a serviceable IOGPUDeviceUserClient we
control, then answer its externalMethod (CommandQueueCreate=7, submit=29) and translate submit->Mali CSF.
This is a deliberate multi-week GPU-driver build with real crash risk to the currently-stable boot; it is
NOT a self-check-tick probe. The diagnostic/shortcut investigation (cxagx7-22) is CLOSED: no shortcut
exists; everything up to the GPU compositor is done+proven; the compositor needs this build (or route 2, a
CoreAnimation reimplementation). Awaiting a deliberate decision to commit the build effort.

## 2026-12-16: ROUTE-1 IMPLEMENTATION MAP (from kernel.macho.a2s symbols -- build is now mapped, not vague)
Keystone class: IOGPUDeviceUserClient (the type-5 device client). Symbols present:
 - ctor __ZN21IOGPUDeviceUserClientC1Ev / C2Ev ; operator new __ZN21IOGPUDeviceUserClientnwEm ;
   vtable __ZTV21IOGPUDeviceUserClient ; init __ZN21IOGPUDeviceUserClient4initEP... ; metaClass/gMetaClass.
 - externalMethod dispatch table: __ZN21IOGPUDeviceUserClient14sDeviceMethodsE (selector -> s_* handler).
FULL SELECTOR PROTOCOL (sDeviceMethods handlers): s_new_command_queue, s_create_io_command_queue,
s_create_io_command_buffer, s_io_command_buffer_complete, s_io_command_buffer_barrier_complete,
s_perform_io (SUBMIT/execute), s_create_resource_iosurface, s_create_shmem, s_new_resource,
s_delete_resource, s_resource_replace_backing_bytes/ranges, s_resource_detach_backing, s_get_config,
s_get_device_info, s_get_surface_info, s_get_shared_info, s_create_mtlevent, s_create_mtlfence,
s_create_mtllateevalevent, t_wait_mtl_event, s_create_notificationqueue, s_create_vniodesc, s_get_name, ...
EXECUTION point (the Mali intercept): class IOGPUCommandQueue (ctor C1Ev, nwEm) with
 IOGPUCommandQueue::processKernelCommand(IOGPUSegmentResourceList*, IOGPUKernelCommand*, ..., 
   IOGPUCommandQueueCommandBufferArgs*), processSegment(s)KernelCommand(s), work_submitted(uint64),
   retireCommandBuffer(IOGPUEventFence*), schedule_mtl_event.
KEY STRUCTURE INSIGHT: most of the protocol (queues, resources, shmem, events, config) is GENERIC memory/
object management -- NOT GPU-hardware-specific; it can run over DRAM. The ONLY hardware-specific step is
IOGPUCommandQueue::processKernelCommand (processing the submitted IOGPUKernelCommand / command buffer =
the actual GPU work). So route 1 narrows to: (a) get IOGPUDeviceUserClient + IOGPUCommandQueue to
instantiate and run their generic paths (the type-5 factory at IOGPU vtable+0x978 is what returns null w/o
accel -- make it return a real IOGPUDeviceUserClient via nwEm+init), then (b) intercept processKernelCommand
and translate the IOGPUKernelCommand/command-buffer -> Mali-G715 CSF (our proven submit path). The build is
now a MAPPED set of named functions with a single execution intercept, not an open-ended mountain.
NEXT CONCRETE STEPS (resolve addresses via disass --symbol on these exact names, then implement):
 1. addr of the type-5 factory / IOGPUDeviceUserClient ctor+init+nwEm -> synthesize the client in our
    newUserClient override (so IOServiceOpen type 5 succeeds, WS gets a real conn).
 2. addr of IOGPUCommandQueue::processKernelCommand -> hook it; first just LOG/dump the IOGPUKernelCommand
    to learn the command-buffer format (the translator's input). 
 3. implement the format -> Mali CSF translation for the compositor's op set.

## 2026-12-16: ROUTE-1 STEP-1 IS FEASIBLE -- IOGPUDeviceUserClient::init needs NO accelerator
Disassembled IOGPUDeviceUserClient::init(OSDictionary*, task*, uint64) @ 0xfffffff00aa5646c. It does ONLY:
super::init; alloc two kalloc_type structs (-> this+0xd8, this+0xf0); store task at [this+0xd8]; store the
uint64 id at this+0x128; a couple of task refcount stubs -> this+0xe0; return 1. NO accelerator / GPU
hardware reference at all. => the client instantiates fine standalone.
So the type-5 factory (IOGPU vtable+0x978) returns null only because the FACTORY gates on a real accelerator
BEFORE creating the client -- the client's own init is benign. RECIPE for route-1 step 1 (synthesize the
client, bypassing the gate):
  in stallion_hook_iogpu_newuserclient, for type 5 (and WS's AGX device type): 
    c = (IOGPUDeviceUserClient*)IOGPUDeviceUserClient::operator new(size);   // __ZN21..nwEm
    c->init(properties, owningTask, id);                                     // @0xfffffff00aa5646c
    // then the IOUserClient attach/registerOwner/start as IOKit expects; return c via clientOut.
IOGPUDeviceUserClient::start(IOService*) @0xfffffff00aa56514 references IOGPU::metaClass @0xfffffff0085afe70
(validates/keeps the provider = our spliced IOGPU) -- should be satisfiable with our IOGPU as provider.
Then its externalMethod (sDeviceMethods) answers the protocol; the GPU-hardware work is isolated in
IOGPUCommandQueue::processKernelCommand(const IOGPUKernelCommand*, const IOGPUKernelCommand*)
@ (resolve addr) -- the Mali-translation intercept.
STATUS: route 1 is now not just scoped but shown FEASIBLE at step 1, with the construction recipe. Next
implementable experiment: synthesize the client in our override -> boot -> see if WS gets a real conn and
starts calling sDeviceMethods selectors (our externalMethod hook already logs them). This is the first
real build step and it is now concrete + de-risked (init is accelerator-free).

## 2026-12-16: ROUTE-1 STEP-1 TURNKEY RECIPE (ready to implement)
Synthesize IOGPUDeviceUserClient (bypassing the accel-gated factory), replicating IOGPU::newUserClient's
type-7/0x20 path but with the device client's metaClass:
  metaClass ptr storage @ 0xfffffff0085a7748 (__ZN21IOGPUDeviceUserClient9metaClassE): x0 = *[0x85a7748]
  alloc:  x16=[x0] (OSMetaClass vtable); client = ( [x16+0xa8] )(x0)   // OSMetaClass::alloc, constructs+vtable
  init:   client->init(props, task, id)  @ 0xfffffff00aa5646c  (sig: OSDictionary*, task*, uint64 id; NO accel)
  register: call client vtable+0x28 (the post-init step the type-7 path does at loc_8850c) then return client.
WIRING (two edits, needs a FULL reflash since one is a cache change):
 1. CACHE (sc05): revert cxagx8's faked IOServiceOpen in IOGPUDeviceCreateWithOptions (0x1940cb3f0 back to
    the real `bl _IOServiceOpen`) so the Metal device actually opens type 5 and gets our synthesized conn.
    (Keep the selector patches 0x1940cb4fc/5a8/5fc as-is OR revert too and let s_get_config answer.)
 2. KERNEL: in stallion_hook_iogpu_newuserclient, for type 5 (and, to be safe, the AGX types WS probes
    80-132), instead of returning orig's kIOReturnUnsupported, run the alloc/init/register recipe above and
    return our IOGPUDeviceUserClient via clientOut (r=0). Our externalMethod hook already logs sDeviceMethods
    selector calls -> observe WS driving s_new_command_queue / s_perform_io.
FIRST BUILD EXPERIMENT (falsifiable): does WS accept the synthesized client (IOServiceOpen type 5 succeeds)
and start calling device selectors? If yes -> command submission reaches us -> next: dump the command buffer
at IOGPUCommandQueue::processKernelCommand and begin Mali translation. If it crashes -> the register step or
a selector handler needs device state; iterate (payload/cache reflash, cxagx21 is the known-good fallback).
RISK: constructing a live IOUserClient WS must accept -- wrong details crash the boot; iterate like cxagx2-8
did for the device. This is the real build, now turnkey (addresses + recipe + wiring all resolved).
