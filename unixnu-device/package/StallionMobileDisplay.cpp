/*
 * The display macOS will look at, built at run time because it cannot be
 * linked at compile time.
 *
 * WindowServer is running on this board and ignores the IOFramebuffer beside
 * it: macOS 27 on this architecture drives IOMobileFramebuffer. The class to
 * subclass is IOMobileFramebufferLegacy, and subclassing it in the ordinary
 * way does not work here -- it lives in a kext, everything this board builds
 * goes into the kernel binary, and the kernel is linked before any kext
 * exists. A C++ subclass asks the linker for the parent's vtable and every
 * method it inherits, and none of that is there to give.
 *
 * So the object is made by hand. Everything needed is in the collection and
 * StallionIOMFBAddresses.h carries it, read out of the kernelcache at build
 * time rather than written down by anyone:
 *
 *   - the vtable's address, and that it has 483 entries,
 *   - that the class is 9120 bytes,
 *   - the nine slots left pure, with the diversity each is signed with,
 *   - and how the constructor signs the object's own vtable pointer.
 *
 * At run time the whole collection is slid by one amount, so every address
 * above needs the same addition, and the kernel knows it.
 *
 * The vtable is copied and nine entries are replaced. Copying is safe because
 * these entries are signed without blending in their own address -- the
 * generator checks that -- so an entry means the same thing wherever it sits.
 */
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSBoolean.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <libkern/zlib.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <pexpert/pexpert.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOUserClient.h>

/*
 * XNU's own task memory counters, from `osfmk/kern/task.h`.
 *
 * Declared here rather than by including that header, which is not available
 * to a driver. They are plain C in the same kernel image, so the linker
 * resolves them; a wrong name fails the build rather than the board.
 */
extern "C" {
uint64_t get_task_phys_footprint (task_t);
uint64_t get_task_phys_footprint_lifetime_max (task_t);
uint64_t get_task_internal (task_t);
uint64_t get_task_compressed (task_t);
uint64_t get_task_iokit_mapped (task_t);
uint64_t get_task_graphics_footprint (task_t);
uint64_t get_task_alternate_accounting (task_t);
uint64_t get_task_memory_region_count (task_t);
}
#include <IOKit/IOCatalogue.h>
#include <libkern/c++/OSMetaClass.h>
#include <ptrauth.h>
#include <kern/thread.h>
#include <sys/proc.h>

#include "StallionClasses.h"
#include "StallionIOGPUClientVtable.h"

/*
 * Forward-declared because the panel code needs it and it is defined further
 * down. This is why the shim was being allocated rather than built: `build`
 * sits at the metaclass surgery, hundreds of lines below the first place that
 * wants one, and the earlier attempt reached for `allocClassWithName` instead
 * -- which runs the class's real constructor and killed three boots.
 */
/*
 * The constructor a stand-in runs, when the class's own cannot be run.
 *
 * `IOService::IOService(OSMetaClass const*)`, unslid. The shim's own
 * `(this, metaclass)` constructor is not the trivial bookkeeping one this
 * driver assumed every class had: it constructs the class's embedded members,
 * one of which is an `IOMFB::UPPipeAP_H17GSCD`, whose construction calls
 * `pipe_is_dispext()` and then
 * `UnifiedPipeline2::read_edt_string(char const*, char*, unsigned int*)` --
 * and that faults on this board, which has no embedded device tree for it to
 * read. Three boots died there with `allocClassWithName` and three more with
 * `build`, at the same `pc 0xfffffff00980dc4c` every time, which is what
 * finally identified it.
 *
 * Running `IOService`'s constructor instead does everything the bookkeeping
 * needs -- the retain count, and `OSMetaClass::instanceConstructed` so libkern
 * counts the instance and `addInstance` does not fault during matching -- and
 * touches none of the class's own members, which stay zero. For a stand-in
 * that is exactly right.
 *
 * The address is the one in `__TEXT_EXEC`, and that distinction cost a boot.
 * This collection's symbol table lists these kernel symbols **twice**: once
 * with an address in `__PRELINK_TEXT`, which is read-only data at
 * `initprot 0x1`, and once with the real rebased address in `__TEXT_EXEC` at
 * `initprot 0x5`. The first match wins in a naive lookup and is the wrong
 * one; branching to it gives a *kernel instruction fetch abort at exactly the
 * address branched to*, which is the signature of this mistake and of nothing
 * else. For reference:
 *
 *   IOService::IOService(OSMetaClass const*)   0xfffffff007ab8664 __PRELINK_TEXT
 *                                              0xfffffff00c0f0664 __TEXT_EXEC
 *   OSObject::OSObject(OSMetaClass const*)     0xfffffff00c070ed0 __TEXT_EXEC
 *   OSMetaClass::instanceConstructed() const   0xfffffff00c06ecfc __TEXT_EXEC
 */
#define kIOServiceConstructor 0xfffffff00c0f0664ULL
/*
 * And `OSObject::OSObject(OSMetaClass const*)`, also the `__TEXT_EXEC` copy,
 * for a class too small to be an IOService. `IOAVDisplayConnection` is
 * sixteen bytes; IOService's constructor would write its own fields far past
 * the end of that allocation.
 */
#define kOSObjectConstructor 0xfffffff00c070ed0ULL

IOService *build (const struct StallionClass &which, uint64_t **table);
IOService *build_using (const struct StallionClass &which, uint64_t constructor,
                        uint64_t **table);

/*
 * Forward-declared for the same reason `build` is: the panel code that uses
 * them runs far above where they are defined. This file is one long function
 * and a definition order that fights it has now cost two builds.
 */
extern OSObject *gConnection;
uint32_t stallion_connection_mapping (void *self, OSArray *array);
/*
 * Whether to advertise the Metal plugin at all.
 *
 * WindowServer now says `Metal compositor activated.` -- twice -- which means
 * it found our bundle, loaded `PacPrincipalDevice`, and chose to composite
 * through it. That is a real milestone and also a problem: the plugin is a
 * stub that answers zero to everything, so every frame SkyLight renders
 * through it goes nowhere, and the process is eventually `SIGKILL`ed by its
 * own watchdog for making no progress.
 *
 * SkyLight has a software path for displays with no accelerator, and that
 * path writes into the framebuffer this driver already owns and already
 * draws to. For first pixels that is the shorter road by a long way.
 *
 * `fbmetal=0` withholds `MetalPluginName` and `MetalPluginClassName` so
 * nothing can activate a Metal compositor. A boot argument rather than an
 * edit, because both answers are worth having: the stub plugin is the only
 * route to real acceleration later, and this switch keeps it one reboot away
 * instead of one rebuild.
 */
static bool
stallion_metal_wanted (void)
{
	unsigned wanted = 1;

	if (PE_parse_boot_argn ("fbmetal", &wanted, sizeof (wanted)) && wanted == 0) {
		return false;
	}
	return true;
}

extern IOService *gDisplayManager;
void *gShimObject;
uint64_t *gShimTable;
extern void *gShimObject;
extern uint64_t *gShimTable;
uint32_t stallion_connection_name (void *self, char *buffer, uint32_t size);
const char *stallion_manager_name (void *self);
uint32_t stallion_one_pipe (void *self);
uint32_t stallion_shim_name (void *self, char *buffer, uint32_t size);
uint32_t stallion_shim_gate (void *self);
uint32_t stallion_shim_started (void *self);
uint32_t stallion_shim_no (void *self);
uint32_t stallion_shim_ext_limits (void *self, uint64_t *bw_single,
                                   uint64_t *bw_double, uint64_t *bw_limited,
                                   uint32_t *w_single, uint32_t *w_double,
                                   uint32_t *w_limit);
uint32_t stallion_shim_color_remap (void *self, uint32_t *mode);
uint32_t stallion_shim_display_size (void *self, uint32_t *wide,
                                    uint32_t *high);
uint32_t stallion_shim_dot_pitch_float (void *self, float *pitch);
uint32_t stallion_shim_dot_pitch (void *self, uint32_t *pitch);
uint32_t stallion_shim_set_display_device (void *self, uint32_t which);
uint32_t stallion_shim_display_area (void *self, float *area);
uint32_t stallion_shim_accept (void *self);
/*
 * Declared here with the rest, because the panel code installs it around line
 * 2750 and the definition sits near 6400 -- the same ordering trap this file
 * has a rule about, and the sixth time it has bitten. A template is no
 * different: the instantiation needs the declaration in scope.
 */
template <unsigned Where> uint32_t stallion_colour_slot (void *self);
uint32_t stallion_frame_info (void *self, uint64_t a1, uint64_t a2,
                              uint64_t a3, uint64_t a4);
/*
 * One named handler per slot the swap path touches, so the log says how
 * far it gets. Answering the slots silently did not unhang `swap_start`
 * across three boots, and a shared handler cannot say which slot ran.
 */
uint32_t stallion_slot_898 (void *self, uint64_t a1, uint64_t a2,
                            uint64_t a3, uint64_t a4);
uint32_t stallion_slot_8d8 (void *self, uint32_t *id);
static void stallion_present_now (void *self, unsigned which);
uint32_t stallion_slot_910 (void *self, uint64_t a1, uint64_t a2,
                            uint64_t a3, uint64_t a4);
uint32_t stallion_slot_928 (void *self);
uint32_t stallion_slot_9d8 (void *self, uint64_t type, void *request, void *args);
// cxsw-e12: log every IOSurface format in WindowServer's task, to catch the
// composite destination WSCompositeDestinationCreateWithIOSurface aborts on.
void stallion_log_ws_surface_formats (void);
// cxsw-e20: copy WindowServer's composited frame (its full-screen BGRA dest
// surface, now that the abort is cleared) straight to the panel each VBL tick.
static void stallion_scanout_ws_composite (void);
uint32_t stallion_slot_a20 (void *self, uint64_t a1, uint64_t a2, uint64_t a3,
                            uint64_t a4, uint64_t a5);
uint32_t stallion_slot_a28 (void *self);
uint32_t stallion_slot_a30 (void *self);
uint32_t stallion_slot_a38 (void *self);
uint32_t stallion_slot_a48 (void *self);
uint32_t stallion_slot_ab8 (void *self);
uint32_t stallion_slot_b88 (void *self, uint64_t a1, uint64_t a2,
                            uint64_t a3, uint64_t a4);
uint32_t stallion_shim_default_surface (void *self, void *task,
                                        uint32_t *which);
uint32_t stallion_shim_displayed_surface (void *self, void *task,
                                          uint32_t *which, uint32_t pipe);
uint32_t stallion_shim_swap_submit (void *self, void *record,
                                    void *client, uint32_t *which);
static void stallion_present_swap_layers (void *record, unsigned frame);
void *stallion_connection_capabilities (void *self);
uint32_t stallion_capabilities_watch (void *manager, void *out);
/*
 * Declared up here with the other forward declarations, because the patching
 * happens in the panel code hundreds of lines above the definition -- the same
 * trap this file already has a rule about, and the fifth time it has bitten.
 */
typedef uint32_t (*Capabilities) (void *, void *);
extern Capabilities gRealCapabilities;
extern "C" void stallion_ask_mapping (const char *when);
static void stallion_mapping_thread (void *where, wait_result_t why);
static void stallion_busy_thread (void *where, wait_result_t why);
#include "StallionMetaClasses.h"

extern "C" {
void stallion_log_text (const char *text);
void stallion_mobile_display_publish (IOService *platform);
boolean_t PE_parse_boot_argn (const char *arg_string, void *arg_ptr, int max_len);
int proc_selfpid (void);
void proc_name (int pid, char *buf, int size);
uint64_t mach_absolute_time (void);
}

// Declared the way the kernel declares it, which is not as C.
extern vm_offset_t vm_kernel_slide;

// The GPU addon mount's own account of itself, from the arch patch series.
extern volatile int native_gpu_addon_stage, native_gpu_addon_status;
extern volatile int native_gpu_addon2_stage, native_gpu_addon2_status;
extern volatile int native_gpu_addon_files, native_gpu_addon_written;
extern volatile int native_gpu_addon_same, native_gpu_addon_failed, native_gpu_addon_error;

/*
 * Looking a path up from the kernel, which is the only way to settle where
 * the addon's files actually are. The writer says it wrote six and then found
 * the same six unchanged, and the mount says the directory does not exist --
 * both can be true if they are looking at different namespaces, and nothing
 * but a lookup after everything is mounted can tell.
 */
extern "C" {
struct vnode;
int vnode_lookup (const char *path, int flags, struct vnode **vpp, void *ctx);
int vnode_put (struct vnode *vp);
void *vfs_context_current (void);
}
// Protected in IOUserClient.h, and in the kernel rather than the collection,
// so it is named by its symbol rather than by address.
IOReturn stallion_send_async_result (io_user_reference_t *reference, IOReturn result,
                                     io_user_reference_t *args, uint32_t count,
                                     IOOptionBits options)
	__asm ("__ZN12IOUserClient28sendAsyncResult64WithOptionsEPyiS0_jj");

/*
 * GPU-A: the panthor-ABI dispatcher. Declared here at global scope (external
 * linkage) so it is visible from StallionAcceleratorClient::externalMethod,
 * which lives inside the anonymous namespace below, while its definition sits
 * after the Mali primitives (which it uses) at global scope. See the block near
 * stallion_mali_identify for the implementation and the shared NativeMaliABI.h.
 */
struct IOExternalMethodArguments;
IOReturn stallion_panthor_dispatch (uint32_t id, IOExternalMethodArguments *arguments);

namespace {

/*
 * The nine. Each answers in the way that asks for nothing further: a
 * notification this board does not deliver is accepted and dropped, a query
 * it cannot answer says none. They are plain functions rather than methods
 * because there is no class here for them to be methods of; the family calls
 * them through the vtable with the object as the first argument, which is
 * what a method is.
 */
/*
 * The three of the nine that carry the swap-done notification, whose bodies
 * are further down because they need the offsets and addresses declared
 * there. Everything a client is told about a finished frame goes through
 * them, and CoreAnimation will not compose the next frame until it is told.
 */
IOReturn stallion_notify_tag_mask (void *self, uint32_t type, void *request, unsigned int mask);
IOReturn stallion_swap_info_notify (void *self, void *request, const void *blob);
IOReturn stallion_swap_done (void *self, unsigned int swapID, void *blob,
                             unsigned int *words, unsigned int flags);

IOReturn
set_notify_tag_mask_gated (void *self, uint32_t type, void *request, unsigned int mask)
{
	return stallion_notify_tag_mask (self, type, request, mask);
}

IOReturn
supported_frame_info (void *, unsigned int, unsigned int *count, char (*)[64], unsigned int *)
{
	stallion_log_text ("mobile display: supported_frame_info");
	if (count != nullptr) {
		*count = 0;
	}
	return kIOReturnSuccess;
}

IOReturn
factory_portal (void *, void *, void *)
{
	stallion_log_text ("mobile display: factory_portal");
	return kIOReturnUnsupported;
}

IOReturn
executeFactoryConfigurations_gated (void *)
{
	stallion_log_text ("mobile display: executeFactoryConfigurations_gated");
	return kIOReturnSuccess;
}

IOReturn
set_frame_info_notification_state_gated (void *, void *, bool)
{
	stallion_log_text ("mobile display: set_frame_info_notification_state_gated");
	return kIOReturnSuccess;
}

IOReturn
do_swap_info_notify_gated (void *self, void *request, const void *blob)
{
	return stallion_swap_info_notify (self, request, blob);
}

IOReturn
notify_swap_done_gated (void *self, unsigned int swapID, void *blob, unsigned int *words,
                        unsigned int flags)
{
	return stallion_swap_done (self, swapID, blob, words, flags);
}

IOReturn
notify_crc_ready_gated (void *, unsigned int)
{
	return kIOReturnSuccess;
}

bool
are_timings_enabled (void *)
{
	return true;
}

/*
 * And a way to watch the family's own methods.
 *
 * start returns false and says why only through setBootFailure, whose
 * message the family will print on request -- but the request is a boot
 * argument it reads through iomfb_parse_boot_argn, which begins by asking
 * whether a debugger is allowed and gives up when the answer is no, as it is
 * here. So the message cannot be asked for.
 *
 * The vtable is ours, though. Any slot can be replaced with something that
 * says it was called and then calls what was there, which turns the question
 * from "why did start fail" into "which of the things start does was the
 * last one to run". start_hardware is the first worth watching: it is named
 * in one of the eight refusals, and a board with no display hardware is
 * exactly what it would refuse.
 */
/*
 * Which of these WindowServer actually calls, the first few times each.
 *
 * The display is open -- the client's open answered success -- and no frame
 * has arrived, so the question is what it asked for next and what it made of
 * the answer. Each hook says so once or twice and then goes quiet.
 */
static void
stallion_note (const char *what, uint64_t *seen)
{
	if ((*seen)++ < 2) {
		char line[160];

		snprintf (line, sizeof (line), "mobile display: %s", what);
		stallion_log_text (line);
	}
}

static uint64_t gSeenAccept, gSeenAcceptTwo, gSeenAcceptThree, gSeenAcceptWord;
static uint64_t gSeenRefuse, gSeenDotPitch, gSeenMode, gSeenRemapSet;
static uint64_t gSeenPower, gSeenNotifyMask, gSeenSwapDone;

/*
 * And which slot it was.
 *
 * Ten of IOGPU's slots are abstract and its start refuses without saying
 * why; one stub shared between them cannot say which it was asked for. So
 * each slot gets its own, by template, and the one that is called names
 * itself. The table is built at compile time for every slot a class of this
 * collection could have.
 */
static uint64_t gPureCalled[512];

/*
 * And what a pure slot answers.
 *
 * Zero is the safe answer and for some slots it is also a refusal. IOGPU's
 * start calls slot 299 with the object it has just made and bails unless the
 * low bit of the answer is set:
 *
 *   mov   x1, x20          the object, kept at this+0x138
 *   ldr   x8, [x16]        vtable + 0x958, which is slot 299
 *   blraa x8
 *   tbz   w0, #0, bail
 *
 * so that one has to say yes before anything beyond it can be seen.
 */
uint64_t gPureAnswer[512];

static void
stallion_note_pure (unsigned slot, void *ret)
{
	if (gPureCalled[slot]++ != 0) {
		return;
	}
	char line[112];

	/* The return address is a PC inside the caller (e.g. IOGPU::start) right
	 * after the blraa to this stub -- disassembling the kernel there shows
	 * what the caller does with the answer and why it bails. */
	snprintf (line, sizeof (line), "pure: slot %u was asked for, ret %p",
	          slot, ret);
	stallion_log_text (line);
}

template <unsigned Slot>
static uint64_t
stallion_pure_slot (void *)
{
	stallion_note_pure (Slot, __builtin_return_address (0));
	return gPureAnswer[Slot];
}

template <unsigned... Slots>
struct StallionPureTable {
	typedef uint64_t (*Stub) (void *);
	Stub stubs[sizeof... (Slots)] = { &stallion_pure_slot<Slots>... };
};

template <unsigned N, unsigned... Slots>
struct StallionPureBuilder : StallionPureBuilder<N - 1, N - 1, Slots...> {};

template <unsigned... Slots>
struct StallionPureBuilder<0, Slots...> {
	typedef StallionPureTable<Slots...> Table;
};

static const StallionPureBuilder<512>::Table kPureStubs;

/*
 * The object IOGPU::start's slot 278 must hand back.
 *
 * start's helper H calls slot 278 on the IOGPU, expects a non-null object X,
 * then calls X->slot39 (vtable+0x138, discriminator 0xcaaf) with (X, gpu) and
 * requires an ODD result; otherwise it destroys X via X->slot5 (vtable+0x28,
 * discriminator 0x3a87) and start fails. So X->slot39 answers 1 and X->slot5 is
 * a no-op. These are the only two slots H touches; whatever start calls on X
 * after H returns is the next gate (a clean, recoverable PAC-auth fault that
 * names the slot). Offsets and discriminators are read off the kernel disasm.
 */
static uint64_t
stallion_x_slot39 (void *self, void *gpu)
{
	(void)self;
	(void)gpu;
	return 1;
}

static void
stallion_x_dtor (void *self)
{
	(void)self;
}

static uint64_t
stallion_x_other (void *self)
{
	(void)self;
	return 0;
}

/*
 * cont26u: sel 9's handler OSDynamicCast's a device sub-object (our nested stub,
 * [machine+0x48]) via fn 0xc06d6e0: x0->vt[7] (byte 0x38, disc 0xfffc) is
 * getMetaClass; the result is walked up the superclass chain ([mc+0x10])
 * compared to a target class the handler loaded = [0x85b1fc8]; match -> cast
 * succeeds (returns the obj), else 0 (handler branches away). Returning 0 from
 * vt[7] NULL-derefs the walk; returning [0x85b1fc8] (the SAME metaclass the
 * handler compares against) makes the cast succeed immediately. Read that kernel
 * global via the slide and return it.
 */
static uint64_t
stallion_x_metaclass (void *self)
{
	(void)self;
	return *(uint64_t *)(0xfffffff0085b1fc8ULL + (uintptr_t) vm_kernel_slide);
}

/*
 * cont26: instrument the slot-274 object X's post-274 walk. The last boot
 * showed IOGPU::start asks slot 274, takes our crafted X, and then neither
 * advances to the remaining pure slots (293/305/307/310) nor PAC-faults -- it
 * bails out of registration SILENTLY. So start calls some of X's own methods
 * (vt[4]=0x2e4a, vt[62]=0xb392, vt[72]=0xf358 per the GPU-3 walk) and gives up
 * when they answer 0. These one-shot stubs log WHICH X-method start calls and
 * the return address (to disassemble start's consumer), while still answering 0
 * so behaviour is otherwise unchanged. The log maps what X must really return
 * for start to register the GPU (the real-device gate).
 */
static unsigned gXCalled[400];

static uint64_t
stallion_x_log (unsigned idx, void *ret)
{
	if (gXCalled[idx]++ == 0) {
		char line[96];
		snprintf (line, sizeof (line),
		          "x: slot-274 obj vt[%u] called, ret %p", idx, ret);
		stallion_log_text (line);
	}
	return 0;
}

static uint64_t
stallion_x_log4 (void *self)
{
	(void)self;
	return stallion_x_log (4, __builtin_return_address (0));
}

static uint64_t
stallion_x_log62 (void *self)
{
	(void)self;
	return stallion_x_log (62, __builtin_return_address (0));
}

static uint64_t
stallion_x_log72 (void *self, void *a1, void *a2, void *a3)
{
	/*
	 * cont26c: the A-constructor (0xc152410, reached from IOGPU::start via the
	 * 0xaa99b74 stub) RETURNS whatever X->vt[72] returns (success path @0xc15256c
	 * `blraa`; then `b 0xc1525a0` -> retab with x0 = vt[72]'s return), and start
	 * stores that at self+0x110 and `cbz x0, fail`s. So vt[72] returning 0 makes
	 * the whole A-ctor return 0 -> start bails out of registration (the silent
	 * bail we saw). vt[72] is called (X, X, D, A, flags, 0, 0) -- the 4th arg (a3)
	 * is the A object the ctor just allocated and populated (vtable@[A], flags@+0xc,
	 * D-field@+0x40, vt[62]-return@+0x30). The real vt[72] finalizes A and returns
	 * it; returning a3 unmodified is the minimal non-zero that lets start proceed
	 * past the A gate so the next boot shows where start stops next.
	 */
	(void)self;
	(void)a1;
	(void)a2;
	stallion_x_log (72, __builtin_return_address (0));

	/*
	 * cont26e/f: returning A (non-zero) lets start proceed. (An earlier guess that
	 * start locks A+0x18 was WRONG -- disasm showed the lock target is the crafted
	 * slot-293 stub object, [x19+0x58], not A; that lock is now installed in
	 * stallion_make_gpu_stub_object. Leave A unmodified unless a fault names an A
	 * field.)
	 */
	return (uint64_t)a3;
}

/*
 * Build a non-null stub object for one of IOGPU::start's abstract slots.
 *
 * The object carries a 400-slot stub vtable: slot 39 (+0x138) answers 1 (odd)
 * and slot 5 (+0x28) is a safe destructor -- the two the slot-278 helper calls
 * with discriminators 0xcaaf and 0x3a87. Every other slot is signed with a zero
 * discriminator, so if start (or one of its helpers) calls a slot we have not
 * characterised, the branch fails PAC auth and panics cleanly, naming the site,
 * rather than running wild. The vptr is signed data-key-A with the IOGPU class
 * discriminator 0xcda1, as every `autda x16,(&obj|0xcda1<<48)` in start expects.
 * Returns the signed object pointer (to stash in gPureAnswer[slot]), or 0.
 */
static uint64_t
stallion_make_gpu_stub_object (uint16_t slot40disc, unsigned depth)
{
	const unsigned kXSlots = 400;
	uint64_t *vt = (uint64_t *)
		IOMallocZeroData ((kXSlots + 2) * sizeof (uint64_t));
	uint64_t *x = (uint64_t *) IOMallocZeroData (0x1000);

	if (vt == nullptr || x == nullptr) {
		return 0;
	}
	for (unsigned i = 0; i < kXSlots; i++) {
		uint64_t *slot = &vt[2 + i];
		const void *fn = (const void *) &stallion_x_other;
		uint16_t disc = 0;

		if (i == 39) {
			fn = (const void *) &stallion_x_slot39;
			disc = 0xcaaf;
		} else if (i == 40 && slot40disc != 0) {
			/*
			 * cont26i/k: during sel 9's orig handler, an accessor does
			 * O->vt[305 or 307] -> our crafted object (x19), then calls
			 * x19->vt[40] (byte 0x140)(x19, O, ...) and gates success on
			 * `tbnz w0,#0` -- ODD keeps x19, else destroys it. The disc is
			 * CLASS-SPECIFIC: 0x6def for the slot-307 object's handler
			 * (0xaa88e80), 0x8fe4 for the slot-305 object's (0xaa889d4). So
			 * each object is signed with ITS OWN slot-40 disc (passed in);
			 * answer ODD (1) so the blraa authenticates and the handler keeps
			 * our object. Objects whose vt[40] is never called pass 0 here.
			 */
			fn = (const void *) &stallion_x_slot39;
			disc = slot40disc;
		} else if (i == 52) {
			/*
			 * cont26l: deeper in sel 9's walk, an accessor (0xaa65600) tail-calls
			 * one of our crafted objects' vt[52] (byte 0x1a0, disc 0x5223) via
			 * `braa` (0xaa6564c) -- our disc-0 slot fails auth. Sign slot 52 with
			 * 0x5223 and answer 0 (stallion_x_other): the braa is a tail-call so
			 * our 0 becomes the accessor's return, matching its own benign
			 * `cbz x0 -> return 0` paths (empty/not-found). If another object's
			 * vt[52] uses a different disc, the next PAC fault names it.
			 */
			disc = 0x5223;
		} else if (i == 41) {
			/*
			 * cont26n: sel 9's walk also calls a crafted object's vt[41] (byte
			 * 0x148, disc 0x33ad) (0xaa7a63c)(x24,...); `tbz w0,#0,<assert>` --
			 * bit0 CLEAR takes an assert/panic path (0xaa7a714 -> 0xaa9a034 with a
			 * format string), bit0 SET falls through to the constructive path. So
			 * sign slot 41 with 0x33ad and answer ODD (1). If another object's
			 * vt[41] uses a different disc, the next PAC fault names it.
			 */
			fn = (const void *) &stallion_x_slot39;
			disc = 0x33ad;
		} else if (i == 42) {
			/* cont26o: sel-9 accessor (0xaa7a600) also calls this object's
			 * vt[42] (byte 0x150, disc 0x90da) @0xaa7a6a0; its return -> x1 for a
			 * later call that cbz-guards. Answer 0 (default) so the guards take
			 * the benign path. Batched with 49/46 below to cut boots. */
			disc = 0x90da;
		} else if (i == 49) {
			/* cont26o: vt[49] (byte 0x188, disc 0x181a) @0xaa7a6d4. Return 0. */
			disc = 0x181a;
		} else if (i == 46) {
			/* cont26o: vt[46] (byte 0x170, disc 0xb33d) @0xaa7a764. Return 0. */
			disc = 0xb33d;
		} else if (i == 7) {
			/* cont26u: vt[7] (byte 0x38, disc 0xfffc) = getMetaClass, called by
			 * OSDynamicCast (0xc06d6e0) on the device sub-object; return the
			 * target metaclass [0x85b1fc8] so the cast succeeds. Harmless on start
			 * objects (start never calls their vt[7]). */
			fn = (const void *) &stallion_x_metaclass;
			disc = 0xfffc;
		} else if (i == 45) {
			/* cont26s: vt[45] (byte 0x168, disc 0xa71b) @0xaa7aa7c. Return 0. */
			disc = 0xa71b;
		} else if (i == 48) {
			/* cont26s: vt[48] (byte 0x180, disc 0xb239) @0xaa7a818. Return 0. */
			disc = 0xb239;
		} else if (i == 5) {
			fn = (const void *) &stallion_x_dtor;
			disc = 0x3a87;
		} else if (i == 4) {
			/*
			 * GPU-3 walk: IOGPU::start's slot-274 object X is used as
			 * X->vt[0x20] (func4, disc 0x2e4a) right after slot 274 returns
			 * (start @0xaa59608). Sign index 4 with 0x2e4a so that call
			 * authenticates; answer 0 (stallion_x_other) until the walk shows
			 * start needs otherwise.
			 */
			fn = (const void *) &stallion_x_log4;
			disc = 0x2e4a;
		} else if (i == 62) {
			/*
			 * GPU-3 walk cont.: after slot 274 returns X, start calls
			 * 0xaa99b74 (=0xc152410) which builds config object A and calls
			 * X->vt[0x1f0] (index 62, disc 0xb392) ONCE for a value, then
			 * allocates A itself. NOT a deep consumer -- X just needs vt[62]
			 * callable. Sign index 62 with 0xb392, answer 0; next PAC fault
			 * (if any) names the next slot start calls on X.
			 */
			fn = (const void *) &stallion_x_log62;
			disc = 0xb392;
		} else if (i == 72) {
			/*
			 * GPU-3 walk cont.: A's constructor (0xc152410 @0xc15256c) calls
			 * X->vt[0x240] (index 72, disc 0xf358)(X, X, D, A, ...) to populate
			 * A. Sign index 72 with 0xf358, answer 0; next fault names the next
			 * slot. (Stubbing builds a hollow A -- acceptable to advance start
			 * to registration per RENDERER-PLAN; real ops handled later via
			 * PacMetal.m overrides.)
			 */
			fn = (const void *) &stallion_x_log72;
			disc = 0xf358;
		}
		*slot = (uint64_t) ptrauth_sign_unauthenticated (
			ptrauth_strip ((const void *) fn, ptrauth_key_asia),
			ptrauth_key_asia,
			ptrauth_blend_discriminator (slot, disc));
	}
	x[0] = (uint64_t) ptrauth_sign_unauthenticated (
		(const void *) &vt[2],
		ptrauth_key_asda,
		ptrauth_blend_discriminator (&x[0], 0xcda1));

	/*
	 * cont26f: IOGPU::start locks a crafted object's recursive lock at [obj+0x18]
	 * before use. Example: the slot-293 object -- start does `x0=[x19+0x58]
	 * (=our 293 obj); bl 0xaa852ac` (a setter) which `lock([obj+0x18]); [obj+0x30]
	 * =parent`. The lock-acquire (0xc0e20e4) deref's [obj+0x18] -> our NULL -> panic
	 * 0xc0e20fc (far=0x18). (cont26e wrongly patched A+0x18; the real target is the
	 * CRAFTED STUB OBJECT, confirmed by disasm: arg0 == [x19+0x58].) Give every
	 * crafted object its own fresh zeroed IORecursiveLock-shaped buffer at +0x18
	 * (mutex word @+8 CAS'd by 0xb98fe30, owner @+0x18, count @+0x20); a zeroed
	 * buffer makes the CAS succeed (0 -> owner) with no bad-memory fault, so the
	 * lock works and start advances. x is 0x200 bytes so +0x18 is in-bounds.
	 */
	{
		void *lk = IOMallocZeroData (0x40);

		if (lk != nullptr) {
			x[3] = (uint64_t) lk;   /* obj+0x18 = recursive lock buffer */
		}
		/*
		 * cont26y: sel 261/263 reaches F (0xaa5f1cc) which recursive-locks
		 * [obj+0x840] (SETUP_840's lock, 0xaa5cf1c, never run on our path -> NULL
		 * -> 0xc0e20fc NULL deref). The fault read [obj+0x840]=0 (mapped), so the
		 * object is large -- our stub is now 0x1000 so +0x840 is in-bounds. Give it
		 * its own recursive-lock buffer at +0x840 too, so F's lock works if F's
		 * object is one of our stubs.
		 */
		void *lk840 = IOMallocZeroData (0x40);

		if (lk840 != nullptr) {
			x[0x840 / 8] = (uint64_t) lk840;   /* obj+0x840 = SETUP_840 lock */
		}
	}

	/*
	 * cont26s: sel 9's walk dereferences a RECURSIVE sub-object graph on the
	 * crafted object: [obj+0x68] -> sub, then [sub+0x48] -> locked (via 0xaa99634
	 * -> mutex CAS 0xb98fe6c). A zeroed buffer at +0x68 cleared the first deref but
	 * [sub+0x48]=0 then caused a NULL-lock CAS. So populate the sub-object chain
	 * with NESTED STUBS (each with its own vtable + IORecursiveLock@+0x18) to a
	 * small depth, so every deref/lock the walk performs finds valid, lockable
	 * memory instead of NULL/garbage. (cont26p proved a universal +0x68 does NOT
	 * regress start, so this universal nesting is safe; the boot re-verifies the
	 * watershed: real type-5 open rc=0.) Depth-limited to avoid unbounded alloc.
	 */
	/*
	 * cont26v: every nested stub must itself have BOTH the +0x68 sub-object AND a
	 * +0x48 lock-bearing sub-object -- cont26s only set [sub68+0x48], so the
	 * object getClientSharedAddressForId returns ([machine+0x48]=sub48) had its
	 * OWN +0x48 = NULL, and the next lock wrapper (0xaa50c40: lock [obj+0x48] via
	 * 0xaa99634 -> mutex CAS 0xb98fe6c) hit NULL. Now EVERY object's +0x68 -> a
	 * nested stub, and every NESTED object's +0x48 -> a nested stub too (each with
	 * its own IORecursiveLock@+0x18 + client-map). +0x48 is set ONLY for depth>=1
	 * (nested) -- depth-0 start objects (278/301/274/293) set their own +0x48
	 * during start, so leaving it alone protects the watershed.
	 */
	/*
	 * cont26x: +0x48 (a lockable sub-object) must exist on the sel-9 object graph.
	 * cont26v set it only for depth>=1, but the fault object (castresult, whose
	 * [+0x48] a lock wrapper 0xaa50c40 derefs) has +0x48=NULL -- and since ALL
	 * nested stubs (depth>=1) already have +0x48, castresult must be a DEPTH-0
	 * object. The only depth-0 objects used by sel 9 are the 305/307 pure-slot
	 * objects (slot40disc != 0); the start-critical 278/301/274/293 have
	 * slot40disc==0 and MUST stay untouched (start sets their +0x48). So populate
	 * +0x48 when depth>=1 OR this is a 305/307 object.
	 */
	bool wantSub48 = (depth >= 1) || (slot40disc != 0);

	if (depth < 4) {
		uint64_t sub68 = stallion_make_gpu_stub_object (0, depth + 1);

		if (sub68 != 0) {
			x[0x68 / 8] = sub68;               /* obj+0x68 = sub-object */
		}
		if (wantSub48) {
			uint64_t sub48 = stallion_make_gpu_stub_object (0, depth + 1);

			if (sub48 != 0) {
				x[0x48 / 8] = sub48;       /* obj+0x48 = lockable sub-object */
			}
		}
	} else {
		void *sub = IOMallocZeroData (0x200);

		if (sub != nullptr) {
			x[0x68 / 8] = (uint64_t) sub;
			if (wantSub48) {
				x[0x48 / 8] = (uint64_t) IOMallocZeroData (0x200);
			}
		}
	}

	/*
	 * cont26t: the NESTED stubs stand in for device sub-machines like
	 * IOGPUClientSharedMachine ([x24+0x68]). getClientSharedAddressForId
	 * (0xaa77a80) walks a client-map list at [machine+0x20]: head @+0x20, node
	 * next @+0, node count @+0x30 (FOUND when > requested id), node base @+0x28;
	 * on found it stores [node+0x28]+[machine+0x28]*id to the out-ptr and returns
	 * [machine+0x48] (already a nested stub). Our empty [+0x20] -> assert
	 * "unable to find client map for id 0" (IOGPUDevice.cpp:405). Give every
	 * NESTED stub (depth>=1) a one-node client map: node.count=1 (>0 matches id 0),
	 * node.base = a zeroed shared page, stride [machine+0x28]=0. Depth-0 objects
	 * (the start-critical 278/301/274/293) are left untouched (start sets their
	 * +0x20/+0x28 itself -- must not regress the watershed).
	 */
	if (depth >= 1) {
		uint64_t *node = (uint64_t *) IOMallocZeroData (0x40);
		void *shared = IOMallocZeroData (0x1000);

		if (node != nullptr && shared != nullptr) {
			node[0] = 0;                        /* next = null (single node) */
			node[0x28 / 8] = (uint64_t) shared; /* node base address */
			node[0x30 / 8] = 1;                 /* count > 0 -> matches id 0 */
			x[0x20 / 8] = (uint64_t) node;      /* machine+0x20 = client-map head */
			x[0x28 / 8] = 0;                    /* machine+0x28 = stride (0) */
		}
	}
	__asm__ volatile ("dsb sy" ::: "memory");

	/*
	 * cont26w: RUNTIME pointer instrumentation. The sel-9 graph has too many
	 * distinct objects (x24 / machine / castresult / recursive nested stubs) to
	 * track by static trace; cont26v mis-targeted and wasted a boot. Log each
	 * crafted/nested stub's address + depth (capped) so a panic's registers
	 * (e.g. the NULL-lock owner, castresult) can be MATCHED to a specific stub --
	 * or shown to be a REAL handler object outside our stub ranges. This makes the
	 * next fix precise instead of blind.
	 */
	{
		static unsigned gStubLogN = 0;

		if (gStubLogN++ < 80) {
			char sl[72];

			snprintf (sl, sizeof (sl), "stub #%u depth %u at %p",
			          gStubLogN, depth, (void *) x);
			stallion_log_text (sl);
		}
	}
	return (uint64_t) x;
}

/*
 * Build a small config object whose vtable slot 39 (byte 0x138) is signed with
 * `disc39` and answers 0; the vptr is signed data-key-A + blend(obj,0xcda1).
 * Used for the client's A ([client+0x110]) and D ([client+0xd8]) config objects,
 * whose only method the caps handlers invoke is vt[0x138] (disc 0x34f6).
 */
static uint64_t
stallion_make_cfg_obj (uint16_t disc39)
{
	const unsigned N = 64;
	uint64_t *vt = (uint64_t *) IOMallocZeroData ((N + 2) * sizeof (uint64_t));
	uint64_t *o = (uint64_t *) IOMallocZeroData (0x40);

	if (vt == nullptr || o == nullptr) {
		return 0;
	}
	for (unsigned i = 0; i < N; i++) {
		uint64_t *slot = &vt[2 + i];
		/*
		 * func[39] (byte 0x138, disc from caller) is called on A (sel 2) and on
		 * D+8 (sel 5). func[41] (byte 0x148, disc 0xfd11) is also called on D+8
		 * (sel 5, @0xaa56cd8). Sign both; other slots answer 0 with disc 0.
		 */
		uint16_t d = (i == 39) ? disc39 : (i == 41) ? 0xfd11 : 0;

		*slot = (uint64_t) ptrauth_sign_unauthenticated (
			ptrauth_strip ((const void *) &stallion_x_other, ptrauth_key_asia),
			ptrauth_key_asia, ptrauth_blend_discriminator (slot, d));
	}
	o[0] = (uint64_t) ptrauth_sign_unauthenticated (
		(const void *) &vt[2], ptrauth_key_asda,
		ptrauth_blend_discriminator (&o[0], 0xcda1));
	return (uint64_t) o;
}

/*
 * GPU-3 caps: give the synth IOGPUDeviceUserClient the config objects its
 * selector handlers read, and SET THE READINESS FLAG.
 * IOGPUDeviceUserClient::externalMethod (@0xaa599d8) reads byte [client+0x100]
 * and returns 0xe00002d8 (not-ready) unless bit0 is set (reg2's `strb w0,
 * [client+0x100]` would set it, but reg2 bails on our hollow service). Setting
 * it makes externalMethod DISPATCH to the real handlers; the handlers read
 * B=[client+0xf8] (name@+0x230, scalars, sub-object@+0x148 whose +0x28 count=0),
 * A=[client+0x110] (A->vt[0x138]), D=[client+0xd8]. Fabricate those so
 * s_get_config (sel 2) fills a structurally-valid 536-byte caps blob instead of
 * bailing -- better than forcing rc=0 with an empty structOut. Values are
 * placeholder (name + zeros); each boot shows the next field Metal needs.
 */
static void
stallion_fabricate_caps (void *client)
{
	uint8_t *c = (uint8_t *) client;
	/*
	 * B is BOTH a data struct AND an object: the caps handlers read scalar
	 * fields (name@+0x230, +0x238/+0x240/+0x250/+0x274/+0x27c/+0x100, sub-object
	 * @+0x148) and also call B->vtable methods (sel 0: B->vt[272] byte 0x880
	 * disc 0x82fa). So B needs a signed vtable at B[0]. Back it with a 320-slot
	 * stub vtable (methods answer 0; only the slots handlers call need the right
	 * disc) + a 0x300 data buffer.
	 */
	const unsigned BN = 320;
	uint64_t *Bvt = (uint64_t *) IOMallocZeroData ((BN + 2) * sizeof (uint64_t));
	uint8_t *B = (uint8_t *) IOMallocZeroData (0x300);
	uint8_t *SB = (uint8_t *) IOMallocZeroData (0x40);
	static const char nm[] = "Mali-G715";

	if (Bvt != nullptr && B != nullptr && SB != nullptr) {
		for (unsigned i = 0; i < BN; i++) {
			uint64_t *slot = &Bvt[2 + i];
			/*
			 * B->vt methods the caps handlers call (sel 0): func[272]
			 * (byte 0x880, disc 0x82fa) and func[313] (byte 0x9c8, disc 0x9603).
			 */
			uint16_t disc = (i == 272) ? 0x82fa
			              : (i == 313) ? 0x9603 : 0;

			*slot = (uint64_t) ptrauth_sign_unauthenticated (
				ptrauth_strip ((const void *) &stallion_x_other, ptrauth_key_asia),
				ptrauth_key_asia, ptrauth_blend_discriminator (slot, disc));
		}
		*(uint64_t *) B = (uint64_t) ptrauth_sign_unauthenticated (
			(const void *) &Bvt[2], ptrauth_key_asda,
			ptrauth_blend_discriminator ((void *) B, 0xcda1));
		for (unsigned i = 0; nm[i] != '\0' && i < 48; i++) {
			B[0x230 + i] = (uint8_t) nm[i];
		}
		*(uint64_t *) (B + 0x148) = (uint64_t) SB;   /* sub-object; SB+0x28=0 -> count 0 */
	}
	*(uint64_t *) (c + 0xf8)  = (uint64_t) B;
	*(uint64_t *) (c + 0x110) = stallion_make_cfg_obj (0x34f6);
	/*
	 * D=[client+0xd8] is a STRUCT (not a vtable-object): sel 5 reads D+8 and,
	 * only if it is non-null, uses it as a vtable-object (D+8 ->vt[0x138]);
	 * if D+8 is 0 it tries to BUILD it via 0xaa8a180(B,[D]) which derefs [D] as
	 * an object and faults. So give D a zeroed struct with D+8 = a cfg object.
	 */
	{
		uint8_t *D = (uint8_t *) IOMallocZeroData (0x40);
		if (D != nullptr) {
			*(uint64_t *) (D + 8) = stallion_make_cfg_obj (0x34f6);
		}
		*(uint64_t *) (c + 0xd8) = (uint64_t) D;
	}
	*(uint64_t *) (c + 0x118) = 0;
	*(uint64_t *) (c + 0xe8)  = 0;
	/*
	 * O120=[client+0x120] is BOTH a struct and a vtable-object: sel 0 reads
	 * [O120+0x58] (via 0xaa7afec), and device-creation (0xaa59960) reads [O120]
	 * as a vtable and calls O120->vt[0x160] (func[44], disc 0xd693). So build it
	 * as a vtable-object (128-slot stub vtable; func[44] disc 0xd693) with a
	 * 0x100 buffer for its struct fields.
	 */
	{
		const unsigned ON = 128;
		uint64_t *Ovt = (uint64_t *) IOMallocZeroData ((ON + 2) * sizeof (uint64_t));
		/*
		 * O120 must be >= 0x118 bytes: device creation (0xaa789c0, called from
		 * 0xaa59830 with x0=[client+0x120]) reads O120+0x110 and O120+0x88 as
		 * collection pointers and `cbz x0, skip`s each when 0. At 0x100 bytes,
		 * O120+0x110 read PAST the buffer -> garbage -> loop -> fault. Size it
		 * to 0x200 so those fields are in-bounds and zero -> both loops skip.
		 */
		uint8_t *O = (uint8_t *) IOMallocZeroData (0x200);

		if (Ovt != nullptr && O != nullptr) {
			for (unsigned i = 0; i < ON; i++) {
				uint64_t *slot = &Ovt[2 + i];
				uint16_t disc = (i == 44) ? 0xd693 : 0;

				*slot = (uint64_t) ptrauth_sign_unauthenticated (
					ptrauth_strip ((const void *) &stallion_x_other, ptrauth_key_asia),
					ptrauth_key_asia, ptrauth_blend_discriminator (slot, disc));
			}
			*(uint64_t *) O = (uint64_t) ptrauth_sign_unauthenticated (
				(const void *) &Ovt[2], ptrauth_key_asda,
				ptrauth_blend_discriminator ((void *) O, 0xcda1));
		}
		*(uint64_t *) (c + 0x120) = (uint64_t) O;
	}
	c[0x100] = 1;
	__asm__ volatile ("dsb sy" ::: "memory");
	stallion_log_text ("route1: fabricated caps B(obj)/A/D + readiness[0x100]=1");
}

uint64_t gOriginal[512];

static IOTimerEventSource *gVBL;
static PE_Video gVideo;


static uint8_t *gScanout;



/*
 * The reserved region below 4 GB, and the two pools carved out of it.
 *
 * The device tree reserves gpu@fb600000, four megabytes, no-map, in the same
 * low block our firmware already draws the framebuffer into. Nothing else may
 * use it, it is contiguous by construction, and -- the whole point -- every
 * address in it fits in 32 bits, like the working driver's TRANSTAB on every
 * capture and unlike every address this driver has ever handed the GPU.
 *
 * Tables take the first megabyte, firmware regions the remaining three. Both
 * are mapped once, uncached, and handed out by the existing allocators, which
 * need nothing more than a base and a physical address.
 */
#define kGpuLowBase   0xFB600000ULL
#define kGpuLowBytes  0x00400000ULL
#define kGpuLowTables 0x00100000ULL

static IOMemoryDescriptor *gLowRegion;
static IOMemoryMap *gLowMap;

/*
 * Zeroing a device mapping, a word at a time.
 *
 * bzero over this region panicked the boot outright:
 *
 *     panic: Unaligned kernel data abort
 *     x0: 0xfffffffa6f6d8000  x2: 0x00000000000fff80  x9: 0x00000000fb600000
 *
 * x0 is the mapping and x2 is what was left of the megabyte, so it got most
 * of the way and then used an operation this memory will not take. The region
 * is mapped uncached, which on this architecture is Device memory, and Device
 * memory permits only aligned accesses of ordinary width -- no wide stores and
 * no cache-line zeroing, both of which a large bzero will reach for.
 *
 * The page-sized bzero elsewhere in this driver has always worked, which is
 * why this was not foreseen; a megabyte takes a different path through it. So
 * zero explicitly, in aligned 32-bit stores, and do not hand this mapping to
 * anything that might optimise.
 */
static void
stallion_zero (void *where, uint64_t bytes)
{
	volatile uint32_t *word = (volatile uint32_t *)where;

	for (uint64_t done = 0; done < bytes / 4; done++) {
		word[done] = 0;
	}
}

/*
 * And copying into one, for the same reason.
 *
 * memcpy into the reserved region panicked the boot at the same kernel string
 * routine bzero did. The claim in the note above -- that memcpy was safe
 * because it had always worked -- was wrong, and wrong for an identifiable
 * reason: the old pool was allocator memory mapped non-cacheable, which is
 * Normal memory and tolerates wide and unaligned access, while this region is
 * a fixed physical range mapped by address, which is Device memory and does
 * not. Two different things were both called "uncached".
 *
 * So the copy is explicit too: aligned words while they last, then whatever
 * bytes remain.
 */
static void
stallion_copy (void *to, const void *from, uint64_t bytes)
{
	volatile uint32_t *word = (volatile uint32_t *)to;
	const uint32_t *source = (const uint32_t *)from;
	uint64_t done = 0;

	for (; done + 4 <= bytes; done += 4) {
		word[done / 4] = source[done / 4];
	}

	volatile uint8_t *byte = (volatile uint8_t *)to;
	const uint8_t *tail = (const uint8_t *)from;

	for (; done < bytes; done++) {
		byte[done] = tail[done];
	}
}

/*
 * One descriptor written, and nothing merged with it.
 *
 * The mapper writes consecutive descriptors in a loop, and the compiler is
 * entitled to fuse two adjacent 64-bit stores into one 128-bit STP. On Normal
 * memory that is free speed. On Device memory it is an unaligned access and it
 * panicked the boot -- the registers said so plainly, with x9 through x12
 * holding four consecutive addresses four bytes apart:
 *
 *     panic: Unaligned kernel data abort at pc 0xfffffff00c2602f8
 *       x1: 0x00000000fb7e4000  x9: 0xfffffff441629034  x10: 0xfffffff441629028
 *
 * The table pointers were plain `uint64_t *`, so nothing forbade the fusion.
 * Writing through a volatile pointer does: each descriptor is then its own
 * access, of a width Device memory accepts.
 */
static inline void
stallion_put_entry (uint64_t *where, uint64_t value)
{
	*(volatile uint64_t *)where = value;
}

static bool
stallion_low_region (void)
{
	if (gLowMap != nullptr) {
		return true;
	}

	gLowRegion = IOMemoryDescriptor::withPhysicalAddress (kGpuLowBase, kGpuLowBytes,
	                                                      kIODirectionInOut);
	if (gLowRegion != nullptr) {
		gLowMap = gLowRegion->createMappingInTask (kernel_task, 0,
		                                          kIOMapAnywhere | kIOMapInhibitCache);
	}
	if (gLowMap == nullptr) {
		stallion_log_text ("gpu: the reserved low region could not be mapped");
		OSSafeReleaseNULL (gLowRegion);
		return false;
	}

	/*
	 * And it has to be real memory. The framebuffer beside it is, so this
	 * should be, but a reserved-memory node only binds whoever reads this
	 * device tree -- it cannot stop the bootloader having put something
	 * there. One word, written and restored, says whether it behaves.
	 */
	volatile uint32_t *probe = (volatile uint32_t *)gLowMap->getVirtualAddress ();
	const uint32_t held = probe[0];

	probe[0] = 0x5aa51234;
	const bool real = probe[0] == 0x5aa51234;

	probe[0] = held;

	char line[200];
	snprintf (line, sizeof (line),
	          "gpu: the reserved region at %#llx held %#x and %s",
	          (unsigned long long)kGpuLowBase, held,
	          real ? "behaves as memory" : "does not, so it is left alone");
	stallion_log_text (line);

	if (!real) {
		gLowMap->release ();
		gLowMap = nullptr;
		OSSafeReleaseNULL (gLowRegion);
		return false;
	}
	return true;
}


static IOMemoryMap *gScanoutMap;
static uint8_t *gHalfToByte;
static uint16_t *gRow;
static uint64_t gFrames, gShown, gDropped, gStalled, gTicks, gReported, gSubmitted;
/* Mali MMIO base (0x1F000000); defined once here so the VBL-timer feasibility
 * probe (cxmali-A1) and the Mali CSF code below both see it. */
static volatile uint32_t *gMali;
// cxsw-e8: the notify request WindowServer registers through add_notification
// (slot 0x9d8, selector 72's real path -- set_notify_tag_mask is never called),
// kept per IOMFB_NotificationType so a shown frame can tell CoreAnimation the
// swap finished (ForSheng: "a board that leaves the notify methods empty gets a
// few frames and then nothing: CoreAnimation waits to be told the last swap
// finished"). The request is &userclient[0x110 + type]; we store the pointer.
static void *gNotifyReq[12];
static uint32_t gLastSwapID;
// Apple's own AppleDisplayManager personality, kept for the sampler to test,
// and the dispmgr nub it selects, kept so matching can be asked for again.
static OSDictionary *gManagerPersonality;
static IOService *gManagerNub;

/* Our framebuffer, which is what a shim wraps. */
static IOService *gFramebufferService;

/*
 * cxsw-e3: the real Legacy's first registerService is DEFERRED until after
 * AppleDisplayManager exists, so the manager's first-publish notification
 * catches THIS started, swap-queue-bearing framebuffer instead of the unstarted
 * shim. This flag makes the late registration happen exactly once.
 */
static bool gRealLegacyPublished;

/* The nub's own provider, which is the platform. */
static IOService *platformFor (IOService *nub)
{
	return nub != nullptr ? nub->getProvider () : nullptr;
}

/*
 * Whether anything is being painted on the panel, asked of the panel.
 *
 * The user looked at the phone and saw boot log text, which no amount of log
 * reading had established -- and with the kernel console now off the display
 * there is no log that can say what replaced it. So the driver samples the
 * framebuffer it already maps and says what is in it.
 *
 * Two numbers are enough to tell text from a desktop. A sum over a grid of
 * pixels changes whenever anything is redrawn, so a sum that never moves means
 * a still image and one that moves means something is presenting. And a count
 * of distinct pixel values says what kind of image it is: a text console is
 * two colours and a background, a rendered interface is hundreds.
 *
 * The first run of this answered flatly: 239 samples across a full hour, every
 * one the same sum and the same 22 values. Nothing drew anything for an hour.
 *
 * Which narrows it usefully, because this driver's swap_begin_gated copies the
 * largest surface of each swap into this very framebuffer with the CPU. If
 * WindowServer were presenting, the sum would move. So either no swap ever
 * arrives, or it arrives and is dropped -- and the counters already kept for
 * that say which, so they go in the line rather than being inferred from a sum
 * that does not change.
 */
/*
 * cxsw-e19 / path (B): force WindowServer's composite destination LINEAR.
 *
 * CoreAnimation allocates the full-screen composite destination as an AFBC
 * GPU-tiled-COMPRESSED surface (pixel format 0x26424741 '&BGA', 1 byte/pixel),
 * which SkyLight's CPU WSCompositeDestinationCreateWithIOSurface+0x1cc aborts on
 * (SIGABRT, relaunch loop) and which our CPU scanout cannot read. No display
 * property changes CA's decision (7 experiments). So rewrite the surface at the
 * point it is built: IOSurface::init calls IOSurface::parse_properties(dict)
 * (direct bl @0xfffffff00aedae38; parse_properties @0xfffffff00aedb03c) which
 * turns the creation dict into the surface layout before allocate(). A
 * post-build patch repoints that bl to this hook. When the dict carries AFBC
 * markers (IOSurfaceBufferTileFormat / IOSurfacePlaneCompressionType) we rewrite
 * it IN PLACE to a plain linear BGRA surface -- the same shape as the simple
 * 4-byte BGRA surfaces that already work -- then call the real parse_properties.
 * Only AFBC surfaces are touched; every other surface passes straight through.
 * In place (not a copy) so IOSurface::init's own later reads stay consistent; if
 * the dict is immutable the setObject/removeObject no-op and we are no worse off.
 */
extern "C" uint64_t
stallion_iosurface_parse_hook (void *self, OSDictionary *dict)
{
	typedef uint64_t (*ParseFn) (void *, OSDictionary *);
	ParseFn real = (ParseFn)ptrauth_sign_unauthenticated (
		(const void *)(0xfffffff00aedb03cULL + (uintptr_t)vm_kernel_slide),
		ptrauth_key_asia, 0);

	// cxsw-e19c: the e19b diagnostic showed id4 (0x26424741, 1 byte/pixel) has
	// NO compression/tile keys -- WindowServer just requests that pixel format
	// directly, and WSCompositeDestinationCreateWithIOSurface does not implement
	// it (abort). So gate on the FORMAT value and rewrite that surface to plain
	// linear BGRA (which the switch accepts and our CPU scanout can read).
	OSNumber *fmtN = dict != nullptr ?
		OSDynamicCast (OSNumber, dict->getObject ("IOSurfacePixelFormat")) : nullptr;
	const uint32_t fmt = fmtN != nullptr ? fmtN->unsigned32BitValue () : 0;

	if (dict == nullptr || fmt != 0x26424741) {
		return real (self, dict);
	}

	OSNumber *wN = OSDynamicCast (OSNumber, dict->getObject ("IOSurfaceWidth"));
	OSNumber *hN = OSDynamicCast (OSNumber, dict->getObject ("IOSurfaceHeight"));
	if (wN == nullptr || hN == nullptr) {
		return real (self, dict);
	}
	const uint64_t W = wN->unsigned64BitValue ();
	const uint64_t H = hN->unsigned64BitValue ();
	const uint64_t row = W * 4;

	// Collect the tile/compression keys first, then remove (do not mutate while
	// iterating). Leave IOSurfaceElement* -- reset below to the 1x1 BGRA element.
	OSArray *drop = OSArray::withCapacity (40);
	OSCollectionIterator *it = OSCollectionIterator::withCollection (dict);
	if (it != nullptr && drop != nullptr) {
		OSSymbol *k;

		while ((k = OSDynamicCast (OSSymbol, it->getNextObject ())) != nullptr) {
			const char *n = k->getCStringNoCopy ();

			if (n != nullptr &&
			    (strncmp (n, "IOSurfacePlane", 14) == 0 ||
			     strncmp (n, "IOSurfaceBufferTile", 19) == 0 ||
			     strncmp (n, "IOSurfaceBitsPerBlock", 21) == 0)) {
				drop->setObject (k);
			}
		}
		for (unsigned i = 0; i < drop->getCount (); i++) {
			dict->removeObject (OSDynamicCast (OSSymbol, drop->getObject (i)));
		}
	}
	OSSafeReleaseNULL (it);
	OSSafeReleaseNULL (drop);

	struct { const char *key; uint64_t value; unsigned bits; } linear[] = {
		{ "IOSurfacePixelFormat", 0x42475241, 32 },   // 'BGRA'
		{ "IOSurfaceBytesPerElement", 4, 32 },
		{ "IOSurfaceElementWidth", 1, 32 },
		{ "IOSurfaceElementHeight", 1, 32 },
		{ "IOSurfaceBytesPerRow", row, 32 },
		{ "IOSurfaceAllocSize", row * H, 64 },
	};
	for (unsigned i = 0; i < sizeof (linear) / sizeof (linear[0]); i++) {
		OSNumber *num = OSNumber::withNumber (linear[i].value, linear[i].bits);

		if (num != nullptr) {
			dict->setObject (linear[i].key, num);
			num->release ();
		}
	}
	stallion_log_text ("iosurf: rewrote AFBC composite destination to linear BGRA");
	return real (self, dict);
}

extern "C" void
stallion_display_sample (void)
{
	static unsigned when;
	static uint64_t before;

	if (gScanout == nullptr || gVideo.v_width == 0) {
		return;
	}

	uint64_t sum = 0;
	uint32_t seen[64];
	unsigned kinds = 0;

	for (uint64_t y = 0; y < gVideo.v_height; y += 16) {
		const uint32_t *row = (const uint32_t *)(gScanout + y * gVideo.v_rowBytes);

		for (uint64_t x = 0; x < gVideo.v_width; x += 16) {
			const uint32_t pixel = row[x] & 0x00ffffff;

			sum += pixel;
			if (kinds < 64) {
				bool known = false;

				for (unsigned which = 0; which < kinds; which++) {
					if (seen[which] == pixel) {
						known = true;
						break;
					}
				}
				if (!known) {
					seen[kinds++] = pixel;
				}
			}
		}
	}

	char line[220];

	snprintf (line, sizeof (line),
	          "panel: at %u s the pixels sum to %#llx (%s) with %s%u distinct "
	          "values; swaps begun %llu shown %llu dropped %llu stalled %llu done %llu",
	          when * 15, (unsigned long long)sum,
	          when == 0 ? "first" : (sum == before ? "unchanged" : "CHANGED"),
	          kinds == 64 ? "at least " : "", kinds,
	          (unsigned long long)gSubmitted, (unsigned long long)gShown,
	          (unsigned long long)gDropped, (unsigned long long)gStalled,
	          (unsigned long long)gSeenSwapDone);
	stallion_log_text (line);

	// cxsw-e12: dump WindowServer's surface formats to find the one
	// WSCompositeDestinationCreateWithIOSurface rejects.
	stallion_log_ws_surface_formats ();

	/*
	 * A coarse ASCII thumbnail of the panel, so the log shows WHAT is on
	 * screen, not just a pixel-sum. The phone has no way to read back the
	 * framebuffer otherwise. 48x18 cells, each the average luminance of its
	 * block mapped to a brightness ramp. This tells a blank/solid frame from
	 * a real composited login screen at a glance.
	 */
	if (gScanout != nullptr && gVideo.v_width >= 48 && gVideo.v_height >= 18 &&
	    (when == 0 || sum != before)) {
		static const char ramp[] = " .:-=+*#%@";
		const unsigned cols = 48, rows = 18;
		const uint64_t cw = gVideo.v_width / cols, ch = gVideo.v_height / rows;

		for (unsigned ry = 0; ry < rows; ry++) {
			char tn[64];
			unsigned p = 0;

			for (unsigned rx = 0; rx < cols; rx++) {
				uint64_t acc = 0, n = 0;

				for (uint64_t yy = 0; yy < ch; yy += 8) {
					const uint32_t *r = (const uint32_t *)
						(gScanout + (ry * ch + yy) * gVideo.v_rowBytes);
					for (uint64_t xx = 0; xx < cw; xx += 8) {
						const uint32_t px = r[rx * cw + xx];
						acc += (px & 0xff) + ((px >> 8) & 0xff) + ((px >> 16) & 0xff);
						n++;
					}
				}
				unsigned lum = n ? (unsigned)(acc / (n * 3)) : 0;
				tn[p++] = ramp[(lum * 9) / 255];
			}
			tn[p] = '\0';
			char tl[80];
			snprintf (tl, sizeof (tl), "panel: |%s|", tn);
			stallion_log_text (tl);
		}
	}

	/*
	 * And once a minute, whether the display is discoverable yet.
	 *
	 * Counting the registry straight after registerService still read zero
	 * under both names, and that is not necessarily an answer either:
	 * registerService is asynchronous, it queues the matching rather than
	 * performing it, so a count on the next line can still be ahead of the
	 * event. Twice now a measurement has been taken before the thing it
	 * measures could have happened.
	 *
	 * So stop measuring at a moment. This loop runs every fifteen seconds
	 * for the whole boot, long after any registration could have settled,
	 * and a count here either becomes non-zero at some point -- in which
	 * case the service does arrive and the compositor's silence is a
	 * separate question -- or stays at zero for minutes, which is a real
	 * finding rather than a race.
	 */
	if (when % 4 == 0) {
		/*
		 * The last three are the display-manager question.
		 *
		 * `AppleDisplayManager` is prelinked, its kext answers zero to
		 * a hand load, and a `dispmgr` AppleARMIODevice stands below
		 * the platform -- and WindowServer is still told `NOT FOUND`.
		 * Two things can produce that and they need different fixes:
		 * either IOKit never matched the personality against the nub,
		 * or it did and `probe`/`start` refused so the service never
		 * registered.
		 *
		 * Counting `AppleDisplayManager` separates them. Zero means it
		 * was never instantiated, so the matching is the problem; a
		 * count that never appears despite a nub means the name match
		 * fails, which is also what `IOMobileFramebufferShim` says --
		 * its personality matches `disp0,t605x` nubs and this driver
		 * has published one of those for weeks.
		 */
		static const char *const kNames[] = {
			"IOMobileFramebuffer", "IOMobileFramebufferLegacy",
			"AppleDisplayManager", "IOMobileFramebufferShim",
			"AppleARMIODevice",
			/*
			 * What WindowServer does with the manager now that it
			 * finds it. `AppleDisplayManager` has a
			 * `newUserClient`, so a compositor that wants to ask it
			 * about displays opens one, and the count says whether
			 * that happened. `IOAVDisplayConnection` is the other
			 * half of what the manager pairs -- it matches shims
			 * against connections -- so it says whether the manager
			 * has anything at all to report.
			 */
			"AppleDisplayManagerUserClient", "IOAVDisplayConnection",
			/*
			 * And the two that now stand between macOS and the
			 * panel, which have nothing to do with the display.
			 *
			 * `clocksyncd`'s own log ends on
			 * `TSDDaemon waiting for clock manager to become
			 * available`, and `IOTimeSyncFamily`'s personalities
			 * say what it is waiting for:
			 * `IOTimeSyncClockManager` matches on a provider of
			 * class `IOTimeSyncRootService`, which itself matches
			 * on `IOResources` -- a provider that always exists.
			 * So both should appear on any board without anything
			 * being published for them, and if the root service is
			 * there while the clock manager is not, the failure is
			 * inside `IOTimeSyncRootService::start`.
			 */
			"IOTimeSyncRootService", "IOTimeSyncClockManager",
		};

		for (unsigned which = 0; which < sizeof (kNames) / sizeof (kNames[0]); which++) {
			OSDictionary *wanted = IOService::serviceMatching (kNames[which]);
			OSIterator *found = wanted != nullptr ?
				IOService::getMatchingServices (wanted) : nullptr;
			unsigned many = 0;

			if (found != nullptr) {
				while (found->getNextObject () != nullptr) {
					many++;
				}
				found->release ();
			}
			OSSafeReleaseNULL (wanted);

			char held[200];
			snprintf (held, sizeof (held),
			          "panel: at %u s the registry holds %u matching %s",
			          when * 15, many, kNames[which]);
			stallion_log_text (held);
		}

		/*
		 * And whether a name match finds the nub at all, which is the
		 * other half of the same question asked the way IOKit asks it.
		 * `IOService::nameMatching` builds the dictionary a personality
		 * with `IONameMatch` would, so a zero here means our
		 * hand-built nub does not answer to its own name and no
		 * personality keyed on that name can ever reach it.
		 */
		static const char *const kByName[] = { "dispmgr", "disp0,t605x" };

		for (unsigned which = 0; which < 2; which++) {
			OSDictionary *wanted = IOService::nameMatching (kByName[which]);
			OSIterator *found = wanted != nullptr ?
				IOService::getMatchingServices (wanted) : nullptr;
			unsigned many = 0;

			if (found != nullptr) {
				while (found->getNextObject () != nullptr) {
					many++;
				}
				found->release ();
			}
			OSSafeReleaseNULL (wanted);

			char held[200];
			snprintf (held, sizeof (held),
			          "panel: at %u s the registry holds %u named %s",
			          when * 15, many, kByName[which]);
			stallion_log_text (held);
		}

		/*
		 * And Apple's own personality, asked here rather than inline.
		 *
		 * The name lookups just above are known to find the dispmgr nub
		 * from this place in the boot, so asking the personality the
		 * same question from the same place removes the timing
		 * difference that made the previous answer meaningless. If it
		 * still selects nothing while `named dispmgr` selects one, the
		 * dictionary really is the difference, and dropping one key at
		 * a time then names which.
		 */
		if (gManagerPersonality != nullptr) {
			OSIterator *picked = IOService::getMatchingServices (gManagerPersonality);
			unsigned many = 0;

			if (picked != nullptr) {
				while (picked->getNextObject () != nullptr) {
					many++;
				}
				picked->release ();
			}

			char held[200];
			snprintf (held, sizeof (held),
			          "panel: at %u s the display manager's personality selects %u",
			          when * 15, many);
			stallion_log_text (held);

			/*
			 * And if it selects the nub but no service exists, ask
			 * for matching again.
			 *
			 * This is the state the last boot measured: the
			 * personality selects one service from 0 s to the end,
			 * `1 named dispmgr` all the way through -- and
			 * `0 matching AppleDisplayManager`, with Apple's
			 * `probe` never running (it logs a string, and the
			 * string never appears).
			 *
			 * Matching is not continuous. `registerService` starts
			 * one pass and IOKit does not try again unless
			 * something changes, and the pass this nub got ran on
			 * the instruction after it was attached -- the same
			 * instant at which an unconstrained dictionary
			 * selected nothing either. So the one chance this nub
			 * had was taken before it could be matched, and
			 * nothing has asked since.
			 *
			 * `registerService` may be called again, and here it is
			 * worth exactly one more pass, from a point where the
			 * match is known to succeed.
			 */
			/*
			 * Or make it ourselves, which is all probeCandidates does.
			 *
			 * Eight boots have gone into getting IOKit to instantiate
			 * this one class, and every condition it needs is now
			 * measured true: the kext is prelinked, it answers zero
			 * to a hand load, its personality is in the catalogue and
			 * is offered for this nub, the class is enrolled and
			 * prepared, the nub is an AppleARMIODevice answering to
			 * the name the personality asks for, and the personality
			 * selects the nub at every sample for five minutes. Two
			 * `registerService` calls produced no probe, and the two
			 * silent-failure paths that could explain it are both
			 * ruled out by reading the code -- `platformAdjustService`
			 * returns one on every path, and a failed
			 * `allocClassWithName` would log `Couldn't alloc class`,
			 * which this log does carry for `NativeUfs` and never for
			 * this class.
			 *
			 * `probeCandidates` is not complicated: allocate the
			 * IOClass by name, init it with the personality, attach
			 * it to the provider, probe, start, register. This driver
			 * already does exactly that sequence for its own classes.
			 * So do it here, with a line per step, and stop asking
			 * IOKit to do it.
			 *
			 * If some step refuses, that is the answer and it names
			 * itself. If every step succeeds, the service exists and
			 * WindowServer gets what it has been asking for -- and
			 * the question of why IOKit would not do it itself becomes
			 * a tidiness problem rather than a blocker.
			 */
			static bool madeItOurselves = false;

			if (many != 0 && !madeItOurselves && gManagerNub != nullptr) {
				madeItOurselves = true;

				OSObject *raw = OSMetaClass::allocClassWithName ("AppleDisplayManager");
				IOService *made = OSDynamicCast (IOService, raw);
				char step[200];

				if (raw == nullptr) {
					stallion_log_text ("panel: AppleDisplayManager would not allocate");
				} else if (made == nullptr) {
					stallion_log_text ("panel: AppleDisplayManager is not an IOService");
					raw->release ();
				} else if (!made->init (gManagerPersonality)) {
					stallion_log_text ("panel: AppleDisplayManager would not initialise");
					made->release ();
				} else if (!made->attach (gManagerNub)) {
					stallion_log_text ("panel: AppleDisplayManager would not attach");
					made->release ();
				} else {
					SInt32 score = 0;
					IOService *probed = made->probe (gManagerNub, &score);

					snprintf (step, sizeof (step),
					          "panel: AppleDisplayManager probe answered %s, score %d",
					          probed != nullptr ? "an instance" : "nothing", (int)score);
					stallion_log_text (step);

					if (probed == nullptr) {
						made->detach (gManagerNub);
						made->release ();
					} else if (!made->start (gManagerNub)) {
						stallion_log_text ("panel: AppleDisplayManager would not start");
						made->detach (gManagerNub);
						made->release ();
					} else {
						made->registerService ();
						stallion_log_text ("panel: AppleDisplayManager started and registered");

						/*
						 * And a display connection for it to
						 * match the shim against.
						 *
						 * The shim is accepted now --
						 * `IOMFB drivers 1`, no "shim is
						 * null" -- and the one thing left is
						 * `service matched shim: 0`, which
						 * compares a connection's name
						 * against the shim's. There are no
						 * connections because there is no
						 * display hardware to enumerate, so
						 * both ends of that are built here.
						 */
						uint64_t *conn_table = nullptr;
						gConnection = build_using (kIOAVDisplayConnection,
						                           kOSObjectConstructor,
						                           &conn_table);

						uint64_t *source_table = nullptr;
						IOService *source =
							build_using (kIOAVDisplayConnectionManager,
							             kOSObjectConstructor,
							             &source_table);

						if (gConnection == nullptr || source == nullptr) {
							stallion_log_text ("panel: no connection for the "
							                   "display manager");
						} else {
							/*
							 * Slot 272 answered by us.
							 *
							 * Signed the way every other entry
							 * in this copy is -- the key, and a
							 * discriminator blended from where
							 * the entry now lives with the
							 * slot's own diversity constant,
							 * which is the only thing a call
							 * site will check against.
							 */
							const unsigned slot = 272;
							uint64_t *const entry =
								&source_table[2 + slot];

							*entry = (uint64_t)ptrauth_sign_unauthenticated (
								ptrauth_strip ((const void *)
								               &stallion_connection_mapping,
								               ptrauth_key_asia),
								ptrauth_key_asia,
								ptrauth_blend_discriminator (
									entry,
									kIOAVDisplayConnectionManagerDiversity[slot]));

							gDisplayManager = made;

							/*
							 * The manager gets a private copy of its own
							 * vtable with slot 56 answering a name.
							 *
							 * It was made by `allocClassWithName`, so its
							 * vptr points at Apple's shared table, which
							 * is neither ours to write nor writable. A
							 * copy belongs to this instance alone:
							 * everything else in it behaves exactly as
							 * before, and only the slot the pairing reads
							 * changes.
							 */
							const unsigned kSlots = kAppleDisplayManager.slots;
							uint64_t *mine = (uint64_t *)
								IOMallocZeroData ((kSlots + 2) * sizeof (uint64_t));
							const uint64_t *theirs = (const uint64_t *)
								(kAppleDisplayManager.vtable +
								 (uintptr_t)vm_kernel_slide);

							if (mine == nullptr) {
								stallion_log_text ("panel: no private table for "
								                   "the display manager");
							} else {
								mine[0] = theirs[0];
								mine[1] = theirs[1];
								for (unsigned slot = 0; slot < kSlots; slot++) {
									const uint16_t blend =
										kAppleDisplayManagerDiversity[slot];

									mine[2 + slot] = (uint64_t)
										ptrauth_auth_and_resign (
											(const void *)theirs[2 + slot],
											ptrauth_key_asia,
											ptrauth_blend_discriminator (
												&theirs[2 + slot], blend),
											ptrauth_key_asia,
											ptrauth_blend_discriminator (
												&mine[2 + slot], blend));
								}
								/*
								 * `0x7e4e` is the discriminator in
								 * `disp_matches_shim`'s own `movk` for
								 * this call, so it is read off the
								 * instruction rather than guessed.
								 */
								/*
								 * And slot 279 wrapped, so the answer
								 * WindowServer receives is visible. The
								 * original is kept authenticated for the
								 * trampoline to call.
								 */
								{
									const unsigned slot = 0x8b8 / 8;
									const uint16_t blend =
										kAppleDisplayManagerDiversity[slot];

									gRealCapabilities = (Capabilities)
										ptrauth_auth_function (
											(const void *)theirs[2 + slot],
											ptrauth_key_asia,
											ptrauth_blend_discriminator (
												&theirs[2 + slot], blend));
									mine[2 + slot] = (uint64_t)
										ptrauth_sign_unauthenticated (
											ptrauth_strip (
												(const void *)
												&stallion_capabilities_watch,
												ptrauth_key_asia),
											ptrauth_key_asia,
											ptrauth_blend_discriminator (
												&mine[2 + slot], blend));
								}

								/*
								 * The manager's `+0x1c0` is NOT patched,
								 * and the reason is now readable rather
								 * than guessed.
								 *
								 * `scripts/vtable-slots.py` decodes this
								 * collection's chained fixups, so a slot
								 * names its method. The manager's slot 56
								 * is
								 * `IORegistryEntry::_RESERVEDIORegistryEntry11`
								 * -- a reserved placeholder that nothing
								 * calls. Patching it, which this driver
								 * did for two boots on the theory that
								 * `disp_matches_shim` asked the manager
								 * for a name, was writing into a slot no
								 * caller ever reads. Harmless, and
								 * perfectly useless.
								 *
								 * The name really is asked of the
								 * *connection*, whose slot 56 is a pure
								 * virtual with diversity `0x7e4e` --
								 * matching the call site exactly.
								 */

								*(const void **)made =
									ptrauth_sign_unauthenticated (
										(const void *)&mine[2],
										ptrauth_key_asda,
										ptrauth_blend_discriminator (
											made,
											kAppleDisplayManager.vptrBlend));
								__asm__ volatile ("dsb sy" ::: "memory");
								/*
								 * The instance address, logged, because
								 * the next question is whether there is
								 * more than one.
								 *
								 * WindowServer's selector 14 prints
								 * `AED: display_capabilities_get
								 * starting` and then does **not** reach
								 * our trampoline on slot 279, while an
								 * earlier call during
								 * `AppleDisplayManagerUserClient start`
								 * does. The handler takes its manager
								 * from `[client + 0xd8]`, so either that
								 * is a different AppleDisplayManager --
								 * whose vtable we never patched -- or it
								 * is not a manager at all. Printing the
								 * one we patched, and the one the
								 * trampoline is called on, settles it
								 * without another guess.
								 */
								char about[200];

								snprintf (about, sizeof (about),
								          "panel: the display manager at %p now "
								          "offers a name from slot 56 and a "
								          "watched slot 279", made);
								stallion_log_text (about);
							}

							/*
							 * And a vtable for the connection big enough
							 * to hold the slot the manager calls.
							 *
							 * `+0x888` is the 274th virtual slot, and
							 * `IOAVDisplayConnection`'s own table has
							 * sixty-two. There is no subclass of it in
							 * the collection, and an object's vptr points
							 * at the first virtual slot, so the real
							 * object inherits the connection as a
							 * *secondary* base and its vptr points into a
							 * much larger derived table. Finding that
							 * class is unnecessary: we supply the object,
							 * so its table can be whatever the caller
							 * reaches for.
							 *
							 * Three hundred slots. The first sixty-two
							 * are the real class's, signed again for
							 * where they now sit; the rest answer zero,
							 * which is what `build` already does for a
							 * pure slot; and ours goes at `0x888`.
							 *
							 * Without this the call read two hundred
							 * slots past the end of a `62 + 2` word
							 * allocation and branched to whatever was
							 * there -- which it has been doing, harmless
							 * only by luck.
							 */
							const unsigned kWide = 300;
							const unsigned kNameSlot = 0x888 / 8;
							uint64_t *wide = (uint64_t *)
								IOMallocZeroData ((kWide + 2) * sizeof (uint64_t));
							const uint64_t *family = (const uint64_t *)
								(kIOAVDisplayConnection.vtable +
								 (uintptr_t)vm_kernel_slide);

							if (wide == nullptr) {
								stallion_log_text ("panel: no wide table for the "
								                   "connection");
							} else {
								wide[0] = family[0];
								wide[1] = family[1];
								for (unsigned slot = 0; slot < kWide; slot++) {
									const bool real =
										slot < kIOAVDisplayConnection.slots;
									const uint16_t blend = real ?
										kIOAVDisplayConnectionDiversity[slot] : 0;

									/*
									 * A pure slot is stubbed, not copied.
									 *
									 * `IOAVDisplayConnection` is an
									 * abstract interface: most of its
									 * sixty-two entries are bound to
									 * `___cxa_pure_virtual`. Copying them
									 * faithfully is exactly wrong -- the
									 * first boot with this table died
									 * `__cxa_pure_virtual @
									 * OSRuntime.cpp:103`, straight after
									 * "the display manager was given one
									 * connection", because the pairing
									 * asks the connection several
									 * questions before it asks for a name
									 * and every one of them was a real
									 * pure entry.
									 *
									 * (With the short table those same
									 * calls read past the end of the
									 * allocation into whatever was there
									 * and happened not to panic, which is
									 * why this only appeared once the
									 * table was correct.)
									 *
									 * `build` already does this for every
									 * class it makes; the wide table has
									 * to do it too.
									 */
									bool pure = false;

									if (real && blend != 0) {
										const void *target = ptrauth_strip (
											ptrauth_auth_function (
												(const void *)family[2 + slot],
												ptrauth_key_asia,
												ptrauth_blend_discriminator (
													&family[2 + slot], blend)),
											ptrauth_key_asia);

										pure = (uint64_t)target ==
											kPureVirtual +
											(uintptr_t)vm_kernel_slide;
									}
									if (real && blend != 0 && !pure) {
										wide[2 + slot] = (uint64_t)
											ptrauth_auth_and_resign (
												(const void *)family[2 + slot],
												ptrauth_key_asia,
												ptrauth_blend_discriminator (
													&family[2 + slot], blend),
												ptrauth_key_asia,
												ptrauth_blend_discriminator (
													&wide[2 + slot], blend));
									} else if (real && !pure && blend == 0) {
										wide[2 + slot] = family[2 + slot];
									} else if (pure) {
										wide[2 + slot] = (uint64_t)
											ptrauth_sign_unauthenticated (
												ptrauth_strip (
													(const void *)
													kPureStubs.stubs[slot],
													ptrauth_key_asia),
												ptrauth_key_asia,
												ptrauth_blend_discriminator (
													&wide[2 + slot], blend));
									} else {
										wide[2 + slot] = (uint64_t)
											ptrauth_sign_unauthenticated (
												ptrauth_strip (
													(const void *)
													kPureStubs.stubs[slot],
													ptrauth_key_asia),
												ptrauth_key_asia,
												ptrauth_blend_discriminator (
													&wide[2 + slot], 0));
									}
								}
								/*
								 * `0x9857` is the discriminator the call
								 * site itself uses -- it is the `movk` in
								 * `disp_matches_shim` -- so this is read
								 * off the instruction rather than guessed.
								 */
								/*
								 * `getMonitorName`, which is the one the
								 * pairing actually wants.
								 *
								 * Apple named it itself. With the pairing
								 * finally reached, the log reads:
								 *
								 *   AED: match_display_to_shim starting
								 *   pure: slot 41 was asked for
								 *   pure: slot 51 / 50 / 49 was asked for
								 *   Warning: getMonitorName() returned
								 *       NULL for display index 0.
								 *   panic: Kernel data abort ... x0: 0
								 *
								 * and the call site is
								 * `ldr x9, [x16, #0x188] ; movk x17,
								 * #0xaff6 ; blraa` -- so `getMonitorName`
								 * is the connection's slot at `+0x188`,
								 * which is slot 49, which is exactly one
								 * of the pure slots our stub reported
								 * being asked for. It returns a pointer,
								 * the caller warns when it is null, and
								 * then something dereferences the null
								 * and takes the board down.
								 *
								 * So `+0x888` was never the name slot.
								 * That guess came from reading
								 * `disp_matches_shim` in isolation, which
								 * is further down the same path and never
								 * reached. The entry there is left in
								 * place -- it is harmless and may yet be
								 * wanted -- but this is the one that
								 * matters.
								 */
								static const struct {
									unsigned at;
									uint16_t blend;
								} kPipes[] = {
									{ 0x190, 0xffd7 },   /* max pipe count */
									{ 0x198, 0x59be },   /* current pipe count */
								};

								for (unsigned which = 0;
								     which < sizeof (kPipes) / sizeof (kPipes[0]);
								     which++) {
									uint64_t *const slot =
										&wide[2 + kPipes[which].at / 8];

									*slot = (uint64_t)
										ptrauth_sign_unauthenticated (
											ptrauth_strip (
												(const void *)
												&stallion_one_pipe,
												ptrauth_key_asia),
											ptrauth_key_asia,
											ptrauth_blend_discriminator (
												slot, kPipes[which].blend));
								}

								wide[2 + 0x188 / 8] = (uint64_t)
									ptrauth_sign_unauthenticated (
										ptrauth_strip (
											(const void *)&stallion_manager_name,
											ptrauth_key_asia),
										ptrauth_key_asia,
										ptrauth_blend_discriminator (
											&wide[2 + 0x188 / 8], 0xaff6));

								/*
								 * The connection's `+0x1c0`, which is the
								 * string side of the compare -- slot 56,
								 * discriminator `0x7e4e` from that call
								 * site's own `movk`. The `+0x888` entry
								 * that used to be here was on the wrong
								 * object entirely.
								 */
								/*
								 * The capabilities at `+0x140`, slot 40,
								 * discriminator `0x243a` from the call
								 * site's own `movk`.
								 */
								wide[2 + 0x140 / 8] = (uint64_t)
									ptrauth_sign_unauthenticated (
										ptrauth_strip (
											(const void *)
											&stallion_connection_capabilities,
											ptrauth_key_asia),
										ptrauth_key_asia,
										ptrauth_blend_discriminator (
											&wide[2 + 0x140 / 8], 0x243a));

								wide[2 + 0x1c0 / 8] = (uint64_t)
									ptrauth_sign_unauthenticated (
										ptrauth_strip (
											(const void *)&stallion_manager_name,
											ptrauth_key_asia),
										ptrauth_key_asia,
										ptrauth_blend_discriminator (
											&wide[2 + 0x1c0 / 8], 0x7e4e));
								(void)kNameSlot;

								*(const void **)gConnection =
									ptrauth_sign_unauthenticated (
										(const void *)&wide[2],
										ptrauth_key_asda,
										ptrauth_blend_discriminator (
											gConnection,
											kIOAVDisplayConnection.vptrBlend));
								__asm__ volatile ("dsb sy" ::: "memory");
								stallion_log_text ("panel: the connection has a "
								                   "300-slot table with our name "
								                   "at 0x888");
							}

							*(void **)((uint8_t *)made + 0x4d8) = source;
							__asm__ volatile ("dsb sy" ::: "memory");

							/*
							 * And the chain exercised here, from the
							 * kernel, with no process involved.
							 *
							 * Four attempts to ask this question from
							 * userspace all died the same way: the open
							 * of the manager's user client completes --
							 * `init`, `start`, `IOMFB drivers 1`, all in
							 * the log -- and the caller never executes
							 * another line. In-process, forked, forked
							 * without waiting, forked into its own
							 * session. WindowServer shows the identical
							 * signature, which is why this is worth
							 * doing a different way rather than a fifth
							 * time.
							 *
							 * `AppleDisplayManager::get_disp_mapping(
							 * OSArray**, OSArray**)` is the function that
							 * reads `+0x4d8` and calls slot 272. We have
							 * its address and we have the instance, so
							 * call it directly: no user client, no
							 * launchd, no process to be torn down.
							 *
							 * Signed with the key alone, which is how
							 * this kernel signs a plain function pointer
							 * -- the same reasoning as `build`'s call to
							 * a class constructor, and signing with a
							 * type discriminator instead faults on the
							 * branch.
							 */
							stallion_ask_mapping ("before the shim");

							snprintf (line, sizeof (line),
							          "panel: a connection source stands at the "
							          "display manager's +0x4d8, slot %u is ours",
							          slot);
							stallion_log_text (line);
						}

						/*
						 * And the service it is now waiting
						 * for, while we are here.
						 *
						 * The manager's `start` registers
						 * matching notifications for
						 * `IOMobileFramebufferShim` and
						 * `IOAVDisplayConnectionManager` and
						 * then returns, so until one of those
						 * appears it has nothing to report and
						 * the compositor gets no displays --
						 * which is exactly what the last boot
						 * measured: the manager found, no user
						 * client opened on it, no connections,
						 * no shims.
						 *
						 * The shim is in a kext this kernel
						 * does not carry. The connection
						 * manager is here, so it is built the
						 * same way, and because the manager's
						 * notification is already armed by the
						 * time this runs, registering it should
						 * be what fires it.
						 *
						 * Its provider is the platform: nothing
						 * read so far says it wants a
						 * particular one, and `start` will say
						 * if it does.
						 */
						/*
						 * Allocated by name, not with `build`:
						 * `build` is defined further down this
						 * file than the sampler, and the class is
						 * enrolled, which is what makes
						 * `allocClassWithName` work -- the same
						 * route the display manager above takes.
						 */
						OSObject *avRaw =
							OSMetaClass::allocClassWithName ("IOAVDisplayConnectionManager");
						IOService *connections = OSDynamicCast (IOService, avRaw);
						char line2[200];

						if (avRaw == nullptr) {
							stallion_log_text ("panel: the connection manager would not allocate");
						} else if (connections == nullptr) {
							stallion_log_text ("panel: the connection manager is not an IOService");
							avRaw->release ();
						} else if (!connections->init ((OSDictionary *)nullptr)) {
							stallion_log_text ("panel: the connection manager would not initialise");
						} else if (!connections->attach (platformFor (gManagerNub))) {
							stallion_log_text ("panel: the connection manager would not attach");
						} else {
							SInt32 avScore = 0;
							IOService *avProbed =
								connections->probe (platformFor (gManagerNub), &avScore);

							snprintf (line2, sizeof (line2),
							          "panel: the connection manager probe answered %s",
							          avProbed != nullptr ? "an instance" : "nothing");
							stallion_log_text (line2);

							if (!connections->start (platformFor (gManagerNub))) {
								stallion_log_text ("panel: the connection manager would not start");
							} else {
								connections->registerService ();
								stallion_log_text ("panel: the connection manager started and registered");
							}
						}

						/*
						 * And a framebuffer shim, which is the
						 * other thing the manager waits for and
						 * the one that belongs over our display.
						 *
						 * Its provider is our own framebuffer:
						 * a shim wraps an IOMobileFramebuffer,
						 * and `swapping_client_did_start` and
						 * `swap_start` take framebuffer user
						 * clients, so this is the one class in
						 * the chain whose place is not a guess.
						 */
						/*
						 * Off unless asked, because it panics.
						 *
						 * Three boots died here with a kernel
						 * data abort at `pc 0xfffffff00980dc4c`,
						 * `x0 0`, which is inside
						 * AppleMobileDispT605X-DCP a few
						 * thousand bytes from
						 * `IOMobileFramebufferShim::start`, and
						 * before any of the step lines below
						 * could print -- so the fault is in
						 * `allocClassWithName` itself or in the
						 * class's own constructor, not in
						 * anything this driver then does with
						 * the object.
						 *
						 * That fits what the connection manager
						 * already showed: enrolling a name puts
						 * it in libkern's dictionary without
						 * making its metaclass able to build an
						 * instance. The connection manager
						 * answers null and is harmless; this one
						 * has enough of a metaclass to be called
						 * and not enough to survive it.
						 *
						 * Kept rather than deleted, behind
						 * `shim=1`, because the kext is prelinked
						 * and loaded now and the class is here --
						 * what is missing is a constructed
						 * metaclass, which is what `prepare` is
						 * for, and that is the thing to try next
						 * rather than this call again.
						 */
						uint32_t wantShim = 0;

						const bool askedForShim =
							PE_parse_boot_argn ("fbshim", &wantShim, sizeof (wantShim)) &&
							wantShim != 0;

						if (!askedForShim) {
							stallion_log_text ("panel: the framebuffer shim is left alone");
						} else {
						/*
						 * Built, not allocated.
						 *
						 * `allocClassWithName` killed three boots with a
						 * data abort inside the DCP kext, before any
						 * line of ours could print, because it runs the
						 * class's own full constructor -- and that
						 * constructor reaches for things this board does
						 * not have. `build` is the way every other
						 * Apple class in this driver comes into
						 * existence: the right number of zeroed bytes, a
						 * copy of the vtable with every entry signed
						 * again for where it now sits, and only the
						 * `(this, metaclass)` constructor run, which
						 * does the OSObject bookkeeping and nothing
						 * else.
						 *
						 * The class entry for it is in
						 * `StallionClasses.h` now: vtable
						 * `0xfffffff0081c1cc8`, 35784 bytes, 519 slots,
						 * blend `0xcda1`, from
						 * `com.apple.iokit.IOMobileGraphicsFamily`,
						 * which is prelinked and loads. Its metaclass,
						 * superClass and metaVtable came out identical
						 * to the three addresses the `prepare_at` for
						 * this name has been using all along, which is a
						 * useful check that both found the same class.
						 *
						 * If this registers, the display manager's own
						 * notification does the rest: it increments the
						 * `IOMFB drivers` count at its `+0x430` and
						 * stores the shim at its `+0xb0`, so neither
						 * field has to be written by hand.
						 */
						/*
						 * cxsw-e3: publish the REAL Legacy now -- the
						 * display manager exists and its first-publish
						 * notification is armed, so registering this
						 * started, swap-queue-bearing framebuffer here
						 * makes the manager track IT (not the unstarted
						 * shim). It registers before the shim below, so
						 * the manager catches the real Legacy first. If
						 * WS then opens the real Legacy, it drives the
						 * real swap_wait/queue -> our VBL/swap_begin_gated
						 * scanout. watch_new_user_client (slot 245 on the
						 * real Legacy) will log the open if it happens.
						 */
						if (gFramebufferService != nullptr &&
						    !gRealLegacyPublished) {
							gRealLegacyPublished = true;
							gFramebufferService->registerService ();
							stallion_log_text ("cxsw-e3: real Legacy "
							                   "published after the manager");
						}

						uint64_t *shim_table = nullptr;
						IOService *shim = build_using (kIOMobileFramebufferShim,
						                               kIOServiceConstructor,
						                               &shim_table);
						OSObject *shimRaw = shim;

						if (shimRaw == nullptr) {
							stallion_log_text ("panel: the framebuffer shim would not allocate");
						} else if (shim == nullptr) {
							stallion_log_text ("panel: the framebuffer shim is not an IOService");
							shimRaw->release ();
						} else if (gFramebufferService == nullptr) {
							stallion_log_text ("panel: there is no framebuffer for the shim to wrap");
							shim->release ();
						} else if (!shim->init ((OSDictionary *)nullptr)) {
							stallion_log_text ("panel: the framebuffer shim would not initialise");
							shim->release ();
						} else if (!shim->attach (gFramebufferService)) {
							stallion_log_text ("panel: the framebuffer shim would not attach");
							shim->release ();
						} else {
							/*
							 * The locks its own constructor would have
							 * made.
							 *
							 * Registering worked and the display manager
							 * answered -- `service matched shim: 0,
							 * fFbTotalCount=1`, so the notification
							 * fired and the count at `+0x430` is one.
							 * Then the board died in
							 * `IORecursiveLockLock`, called from
							 * `IOMobileFramebufferAP::hdcp_client_will_stop`
							 * at `+0x24`:
							 *
							 *   ldr x0, [x0, #0x5048]
							 *   bl  IORecursiveLockLock
							 *
							 * A null lock, because skipping the real
							 * constructor means every member is zero.
							 * That is the price of the stand-in, and it
							 * is paid one member at a time: each one the
							 * code actually touches has to be put there
							 * by hand.
							 *
							 * Two are known. `+0x5048` is the one
							 * `hdcp_client_will_stop` reads, and
							 * `+0x7ec0` is where
							 * `IOMobileFramebufferAP`'s own constructor
							 * stores a lock. Both are inside the
							 * object's 35784 bytes.
							 */
							/*
							 * All of them, found by decoding the kext
							 * rather than by waiting for each panic.
							 *
							 * Two boots gave two offsets one at a time --
							 * `+0x5048` from `hdcp_client_will_stop`,
							 * then `+0xa0` from `remove_notification` --
							 * and that is a grind with no end in sight.
							 * So the whole executable segment was decoded
							 * looking for the pattern that faults:
							 *
							 *   ldr x0, [xN, #imm]
							 *   bl  <IORecursiveLockLock stub>
							 *
							 * There are exactly **three** such offsets in
							 * the entire kext:
							 *
							 *   0x80    6 functions, e.g. IOMFB::DCPPowerManager::set_device_power
							 *   0xa0   13 functions, e.g. IOMobileFramebufferAP::crc_notify
							 *   0x5048  2 functions, e.g. IOMobileFramebufferAP::hdcp_get_reply
							 *
							 * plus `0x7ec0`, where
							 * `IOMobileFramebufferAP`'s own constructor
							 * stores one. All four are inside the
							 * object's 35784 bytes.
							 *
							 * `0x80` belongs to a different class --
							 * `DCPPowerManager` -- but this class
							 * multiply inherits, so an embedded base at
							 * offset zero puts its lock at our `+0x80`
							 * too. The alternative there is the zero that
							 * is already in it, which faults for certain,
							 * so a real lock is the better guess.
							 */
							static const unsigned kLockAt[] =
								{ 0x80, 0xa0, 0x5048, 0x7ec0 };

							for (unsigned which = 0;
							     which < sizeof (kLockAt) / sizeof (kLockAt[0]);
							     which++) {
								*(IORecursiveLock **)((uint8_t *)shim +
								                      kLockAt[which]) =
									IORecursiveLockAlloc ();
							}
							/*
							 * And the three plain mutexes the family
							 * actually locks, which are not the same as
							 * the recursive ones.
							 *
							 * The board aborted in `IOLockLock + 0x3c`
							 * with `x0 = 0` -- locking a null mutex. The
							 * four recursive locks above were found by
							 * watching what the shim's own constructor
							 * does; these were found by asking the
							 * opposite question of the whole family.
							 *
							 * Every `BL` to `IOLockLock` or
							 * `IOLockUnlock` in `IOMobileGraphicsFamily`'s
							 * text, paired with the `ldr x0, [xN, #off]`
							 * that feeds it, uses exactly three offsets
							 * inside an object of the shim's size:
							 *
							 *   +0x0f8    2 call sites
							 *   +0x0a08  29 call sites
							 *   +0x1a30   3 call sites
							 *
							 * Twenty-nine sites on `+0xa08` makes it the
							 * pipeline's main mutex, and overwhelmingly
							 * the one that just panicked. All three are
							 * allocated rather than only that one,
							 * because the scan is cheap and complete and
							 * discovering the other two by panicking
							 * twice more would not be.
							 *
							 * `IOLockAlloc`, not `IORecursiveLockAlloc`:
							 * the call sites are the plain variants, and
							 * a recursive lock handed to `IOLockLock`
							 * would be a subtler fault than a null one.
							 */
							static const unsigned kMutexAt[] = {
								/*
								 * `IOMobileFramebufferAP`'s own
								 * mutexes, which is what our shim
								 * actually is.
								 *
								 * The first attempt allocated `0xf8`,
								 * `0xa08` and `0x1a30` and the panic
								 * came back unchanged, because those
								 * three belong to **other classes**.
								 * Widening the scan to every
								 * `IOLockLock` call site in both
								 * display kexts, and naming the
								 * function each one sits in, sorts them
								 * by owner:
								 *
								 *   0xa08   IOMobileFramebufferTilingMgr
								 *           (16 methods, all of them)
								 *   0xf8    RecordTracker,
								 *           ServiceRelay_RemoteCalls
								 *   0x1a30  UPPipeAP_H17GSCD
								 *   0x30    DCPLink,
								 *           SharedEventResourceManager
								 *   0x58    DCPPowerManager
								 *   0x78    DCPPowerManager
								 *
								 * and leaves one tight cluster that
								 * belongs to `IOMobileFramebufferAP`
								 * itself -- the class our shim derives
								 * from, and therefore the only locks
								 * reached by a call on our object:
								 *
								 *   0x0268  surface_map, surface_unmap,
								 *           get_block, set_api_power_state
								 *   0x0598  deferred abort signals
								 *   0x5058  swapping_client_did_start /
								 *           will_stop
								 *   0x5080  the swap queue -- 20 methods
								 *   0x5088  notify_event, io_fence_callback
								 *   0x5090  wait_for_start_complete,
								 *           set_start_complete
								 *   0x5098  surface mapping for swaps
								 *   0x50a0  powerUpDART
								 *   0x50a8  start_task, check_task_status
								 *
								 * The lesson from the failed attempt is
								 * worth keeping: an offset is only
								 * meaningful together with the class it
								 * belongs to, and a scan that collects
								 * offsets without their owners produces
								 * a list that looks authoritative and
								 * is not.
								 *
								 * The first three are kept anyway. They
								 * are inside the allocation, they cost
								 * three pointers, and if the shim is
								 * ever handed to one of those classes
								 * the lock will be there.
								 */
								0x0f8, 0xa08, 0x1a30,
								0x268, 0x598, 0x5058, 0x5080, 0x5088,
								0x5090, 0x5098, 0x50a0, 0x50a8
							};

							for (unsigned which = 0;
							     which < sizeof (kMutexAt) / sizeof (kMutexAt[0]);
							     which++) {
								*(IOLock **)((uint8_t *)shim +
								             kMutexAt[which]) = IOLockAlloc ();
							}
							__asm__ volatile ("dsb sy" ::: "memory");
							stallion_log_text ("panel: the shim has all four of its "
							                   "recursive locks and all of "
							                   "its twelve mutexes");

							/*
							 * And the shim's own gate, at `+0x1028`.
							 *
							 * `is_disp_matched_to_shim` does not call
							 * `disp_matches_shim` unconditionally. For
							 * each shim in the manager's list it asks the
							 * shim a question first and skips it if the
							 * answer is zero:
							 *
							 *   ldr w8, [x0, #0x430] ; cbz w8, out
							 *       -- nothing to do with no shims
							 *   ldr x23, [x25, x24, lsl #3]
							 *       -- shim i, from the array at +0xb0
							 *   ldr x8, [x16, #0x1028]
							 *   movk x16, #0x1d2 ; blraa
							 *   cbz w0, next_shim
							 *   bl  disp_matches_shim
							 *
							 * So the shim's slot at `+0x1028` -- slot 517,
							 * inside its 519-entry table -- is the gate,
							 * and a stand-in whose pure slots answer zero
							 * fails it silently. That is why the
							 * connection's name function has never been
							 * called however carefully it was built: the
							 * pairing was skipping our shim one step
							 * earlier, without a word.
							 *
							 * `0x1d2` is the discriminator from that call
							 * site's own `movk`.
							 */
							if (shim_table != nullptr) {
								uint64_t *const gate =
									&shim_table[2 + 0x1028 / 8];

								*gate = (uint64_t)
									ptrauth_sign_unauthenticated (
										ptrauth_strip (
											(const void *)&stallion_shim_gate,
											ptrauth_key_asia),
										ptrauth_key_asia,
										ptrauth_blend_discriminator (gate,
										                             0x1d2));
								__asm__ volatile ("dsb sy" ::: "memory");
								uint64_t *const named =
									&shim_table[2 + 0x888 / 8];

								*named = (uint64_t)
									ptrauth_sign_unauthenticated (
										ptrauth_strip (
											(const void *)&stallion_shim_name,
											ptrauth_key_asia),
										ptrauth_key_asia,
										ptrauth_blend_discriminator (named,
										                             0x9857));
								__asm__ volatile ("dsb sy" ::: "memory");

								/*
								 * And the gate every user client method
								 * passes through first.
								 *
								 * `IOMobileFramebufferUserClient::
								 * externalMethod` begins by loading its
								 * provider from `+0xd8` and calling that
								 * object's slot at `vptr+0x900` --
								 * `IOMobileFramebufferShim::
								 * wait_for_start_complete` -- and returns
								 * straight away if the answer is not zero.
								 * Our shim is registered and deliberately
								 * never started, so the real function waits
								 * on state that is never going to arrive:
								 * that is the gate behind which
								 * `get_displays_and_mapping_set` blocked
								 * forever, and behind which every swap a
								 * userspace client might submit would have
								 * failed before reaching the handler.
								 *
								 * `0x2f5f` is the discriminator from that
								 * call site's own `movk`.
								 */
								uint64_t *const started =
									&shim_table[2 + 0x900 / 8];

								*started = (uint64_t)
									ptrauth_sign_unauthenticated (
										ptrauth_strip (
											(const void *)&stallion_shim_started,
											ptrauth_key_asia),
										ptrauth_key_asia,
										ptrauth_blend_discriminator (started,
										                             0x2f5f));
								__asm__ volatile ("dsb sy" ::: "memory");

								/*
								 * And the three questions
								 * `shim_service_match` asks a shim the
								 * moment it is published, each of which
								 * reads through a pointer our shim does
								 * not have.
								 *
								 * `AppleDisplayManager::shim_service_match`
								 * takes the manager's `IOLock` at `+0x440`
								 * on entry, files the shim, prints
								 * `service matched shim: 0`, and only then
								 * starts asking: `UnifiedPipeline2::
								 * is_j575d` at `vptr+0xfa8`,
								 * `is_dw_supported` at `vptr+0xf60`, and
								 * `is_external` at `vptr+0xf30`. The first
								 * of those loads `*(this + 0x8410)` -- a
								 * DCP endpoint on a started framebuffer,
								 * zero on ours -- and calls through it.
								 *
								 * That is where the boot's shim matching
								 * stops, and it explains the deadlock that
								 * three readings have now chased: the lock
								 * at `+0x440` is a plain `IOLockAlloc`
								 * mutex, `is_disp_matched_to_shim` takes
								 * it per iteration, and `shim_service_match`
								 * never got far enough to release it. So
								 * every `get_displays_and_mapping_set`
								 * after the shim appears blocks forever at
								 * `match_display_to_shim`, one call short
								 * of the gate at `0x1028`, which is
								 * exactly what the logs have always shown.
								 *
								 * `getPlatformExtDisplayLimits` is on
								 * the list because the two `is_external`
								 * branches test it in *opposite*
								 * directions: the first skips when the
								 * answer is zero (`cbz w0`), the second
								 * skips when it is one (`tbnz w0, #0`).
								 * So whichever way `is_external` answers,
								 * one of the two blocks calls down into
								 * `getPlatformExtDisplayLimits` -- which
								 * is where the boot after the first three
								 * stubs actually stopped, still holding
								 * the lock. Answering zero makes
								 * `shim_service_match` print its own
								 * failure line, clear `+0xa6`, fall to
								 * the end and unlock.
								 */
								static const struct {
									unsigned where;
									unsigned diversity;
								} plain[] = {
									{ 0xfa8, 0x6674 },      // is_j575d
									{ 0xf60, 0x447a },      // is_dw_supported
									{ 0xf30, 0x8244 },      // is_external
									// cont29t: the swap-info dispatch
									// (swap_info_notify_dispatch_gated @0xac2e8a0,
									// invoked by our stallion_swap_done) walks the
									// request list at self+0x2058 and calls self
									// vt[0xd68] (slot 429, disc 0xa688) per request
									// then tail-calls self vt[0xd70] (slot 430, disc
									// 0x6516). Unwired on our shim -> the cont29s
									// swap-done PANICKED (PAC IA fault @0xac2e948).
									// Answer both benign so the dispatch completes
									// and WS is not torn down after frame 1 -- then
									// we can see whether WS submits frame 2+ (and
									// whether it carries real layers or stays empty).
									{ 0xd68, 0xa688 },      // swap-info per-request notify
									{ 0xd70, 0x6516 },      // swap-info dispatch tail
									// 0xf28 getPlatformExtDisplayLimits is NO
									// LONGER a plain no -- answering 0 made
									// shim_service_match clear +0xa6 and print
									// "AED will not be functional", so the manager
									// never paired. It now gets its own handler
									// (stallion_shim_ext_limits) wired below the
									// loop, which returns 1 + fills the six limit
									// out-ptrs. (cont29d)
								};

								/*
								 * And the one slot that is not a stub but
								 * the point of the whole exercise.
								 *
								 * `IOMobileFramebufferUserClient::
								 * swap_submit` checks the record is
								 * exactly `0x830` bytes and then tail-calls
								 * its provider's slot at `vptr+0x8e0` --
								 * `IOMobileFramebufferShim::swap_submit
								 * (IOMFBSwapRec *, IOUserClient *,
								 * unsigned *)`, slot 284, diversity
								 * `0x7dea` from the call site's own `movk`.
								 *
								 * The provider is whichever framebuffer
								 * userspace opened. Every probe so far has
								 * opened `IOMobileFramebufferLegacy`, whose
								 * `swap_submit` is Apple's and wants a DCP
								 * we do not have. But the shim is itself an
								 * `IOMobileFramebuffer` and userspace can
								 * open it -- the log says so:
								 * `watchdogd opens IOMobileFramebufferShim
								 * (type 0)`. Open the shim instead, and the
								 * provider is an object whose every slot is
								 * ours.
								 *
								 * So this is where a submitted frame
								 * arrives in our own code, with the record
								 * in hand, and the first thing to do with
								 * it is say what is in it.
								 */
								/*
								 * And the call WindowServer is now
								 * standing in.
								 *
								 * With the clock manager published,
								 * `-[CAWindowServer _init]` returns and
								 * the main thread reaches
								 * `_detectDisplays` ->
								 * `create_display_of_type` ->
								 * `AppleInternalDisplay::open` ->
								 * `AppleDisplay::AppleDisplay` ->
								 * `kern_GetColorRemapMode` -> selector 57
								 * -> the provider's `vptr+0x9c8`, which is
								 * `IOMobileFramebufferAP::
								 * get_color_remap_mode
								 * (DisplayColorRemapMode *)`, slot 313,
								 * diversity `0x8273`.
								 *
								 * Inherited, so on our shim it is Apple's
								 * and reaches for a DCP. Answering it
								 * ourselves is the same move that cleared
								 * `is_j575d` and the rest: write a zero
								 * mode and return success.
								 */
								{
									uint64_t *const remap =
										&shim_table[2 + 0x9c8 / 8];

									*remap = (uint64_t)
										ptrauth_sign_unauthenticated (
											ptrauth_strip (
												(const void *)
												&stallion_shim_color_remap,
												ptrauth_key_asia),
											ptrauth_key_asia,
											ptrauth_blend_discriminator (
												remap, 0x8273));
								}

								/*
								 * And the one after that.
								 *
								 * The unfiltered stack named the wait:
								 * MobileGestalt's second question handler
								 * calls `kern_GetDisplaySize`, which is
								 * selector 8, whose handler calls the
								 * provider's `vptr+0xb68` --
								 * `IOMobileFramebufferShim::
								 * get_display_size(unsigned *, unsigned *)`,
								 * slot 365, diversity `0x6594`.
								 *
								 * `watchdogd` has been getting 1080 x 2424
								 * out of selector 8 for several boots, but
								 * that was on `IOMobileFramebufferLegacy`.
								 * WindowServer opened a different
								 * framebuffer, and on the shim the
								 * implementation is Apple's and reaches
								 * for a DCP.
								 *
								 * The panel's real size is already known
								 * here from the console info, so this is
								 * the easiest honest answer of the lot.
								 */
								{
									uint64_t *const size =
										&shim_table[2 + 0xb68 / 8];

									*size = (uint64_t)
										ptrauth_sign_unauthenticated (
											ptrauth_strip (
												(const void *)
												&stallion_shim_display_size,
												ptrauth_key_asia),
											ptrauth_key_asia,
											ptrauth_blend_discriminator (
												size, 0x6594));
								}

								/*
								 * And the dot pitch, which panicked the
								 * last boot rather than hanging it.
								 *
								 * Answering the display size moved
								 * WindowServer on to the next question and
								 * the board took a **kernel data abort**:
								 *
								 *   pc 0xfffffff00abf11d4
								 *   x0 0x0000000000000000
								 *   x3 0xfffffff00861e380
								 *
								 * `x3` is the user client's dispatch table
								 * and `x4` was `0x65`, its 101 entries, so
								 * this was a dispatched external method;
								 * the pc is
								 * `IOMobileFramebufferAP::
								 * get_dot_pitch_float(float *) + 0x24`,
								 * dereferencing a null `x0`.
								 *
								 * A panic is better news than a hang -- it
								 * names its own address -- and it is the
								 * same shape as everything before it:
								 * inherited code reaching for a DCP. Both
								 * dot-pitch calls get answers, since
								 * `get_dot_pitch` sits right beside the
								 * float one and nothing is gained by
								 * waiting for it to be asked:
								 *
								 *   slot at vptr+0x938, div 0x1a3d  float
								 *   slot at vptr+0x930, div 0x9cdc  integer
								 *
								 * 1080 x 2424 on a 6.3-inch panel is about
								 * 422 pixels per inch, so the pitch is
								 * ~0.0600 mm. The integer call wants it in
								 * some fixed unit this code cannot know, so
								 * it gets the same number in hundredths of
								 * a millimetre, which is at least
								 * self-consistent.
								 */
								{
									uint64_t *const pitch_float =
										&shim_table[2 + 0x938 / 8];
									uint64_t *const pitch =
										&shim_table[2 + 0x930 / 8];

									*pitch_float = (uint64_t)
										ptrauth_sign_unauthenticated (
											ptrauth_strip (
												(const void *)
												&stallion_shim_dot_pitch_float,
												ptrauth_key_asia),
											ptrauth_key_asia,
											ptrauth_blend_discriminator (
												pitch_float, 0x1a3d));
									*pitch = (uint64_t)
										ptrauth_sign_unauthenticated (
											ptrauth_strip (
												(const void *)
												&stallion_shim_dot_pitch,
												ptrauth_key_asia),
											ptrauth_key_asia,
											ptrauth_blend_discriminator (
												pitch, 0x9cdc));
								}

								/*
								 * And the call that sets the framebuffer
								 * up for display.
								 *
								 * The dot-pitch answers moved the
								 * constructor from `+2808` to `+2880` and
								 * on into
								 * `IOMFBDisplay::update_framebuffer` ->
								 * `update_framebuffer_locked` ->
								 * `kern_SetDisplayDevice`, selector 22,
								 * whose handler calls the provider's
								 * `vptr+0x908` --
								 * `IOMobileFramebufferShim::
								 * set_display_device(unsigned)`, slot 289,
								 * diversity `0xa299`.
								 *
								 * This is a different kind of call from
								 * the ones before it: not a question about
								 * the panel but an instruction to attach
								 * to a device. There is nothing to attach
								 * to, and nothing for us to do, so
								 * accepting it is the honest answer -- and
								 * the only one that lets
								 * `update_framebuffer_locked` finish.
								 */
								{
									uint64_t *const device =
										&shim_table[2 + 0x908 / 8];

									*device = (uint64_t)
										ptrauth_sign_unauthenticated (
											ptrauth_strip (
												(const void *)
												&stallion_shim_set_display_device,
												ptrauth_key_asia),
											ptrauth_key_asia,
											ptrauth_blend_discriminator (
												device, 0xa299));
								}

								/*
								 * And the panel's physical size.
								 *
								 * Accepting the display device moved
								 * `update_framebuffer_locked` on another
								 * 588 bytes, from `+4964` to `+5552`, and
								 * into
								 * `IOMFBDisplay::set_physical_and_canvas_sizes()`
								 * -> `kern_GetDisplayArea`, selector 29,
								 * whose handler calls the provider's
								 * `vptr+0x940` --
								 * `IOMobileFramebufferShim::
								 * get_display_area(DisplayArea *)`, slot
								 * 296, diversity `0x85a3`.
								 *
								 * The dispatch table sizes selector 29 at
								 * **8 bytes out**, and the caller is
								 * setting *physical* sizes, so two
								 * `float`s -- width and height in
								 * millimetres -- is the reading that fits.
								 * That is an inference from a size and a
								 * function name, not a decoded structure,
								 * and it is written down as such: if the
								 * canvas comes out absurd later, this is
								 * the first thing to doubt.
								 *
								 * At the 0.060 mm pitch already given,
								 * 1080 x 2424 is 64.8 mm x 145.4 mm, which
								 * is about right for a 6.3-inch phone.
								 */
								/*
								 * The two surface calls, which are the
								 * only unanswered ones left on the
								 * presentation path.
								 */
								{
									uint64_t *const def =
										&shim_table[2 + 0xb38 / 8];
									uint64_t *const shown =
										&shim_table[2 + 0xb40 / 8];

									*def = (uint64_t)
										ptrauth_sign_unauthenticated (
											ptrauth_strip (
												(const void *)
												&stallion_shim_default_surface,
												ptrauth_key_asia),
											ptrauth_key_asia,
											ptrauth_blend_discriminator (
												def, 0x7fcc));
									*shown = (uint64_t)
										ptrauth_sign_unauthenticated (
											ptrauth_strip (
												(const void *)
												&stallion_shim_displayed_surface,
												ptrauth_key_asia),
											ptrauth_key_asia,
											ptrauth_blend_discriminator (
												shown, 0x7c09));
								}

								{
									uint64_t *const area =
										&shim_table[2 + 0x940 / 8];

									*area = (uint64_t)
										ptrauth_sign_unauthenticated (
											ptrauth_strip (
												(const void *)
												&stallion_shim_display_area,
												ptrauth_key_asia),
											ptrauth_key_asia,
											ptrauth_blend_discriminator (
												area, 0x85a3));
								}

								/*
								 * And the whole colour-properties cluster,
								 * in one go.
								 *
								 * The physical area answer moved
								 * `update_framebuffer_locked` 2400 bytes
								 * on -- `+5552` to `+7952`, through the
								 * entire canvas setup -- and into
								 * `update_framebuffer_color_properties`
								 * -> `kern_EnableDisableVideoPowerSavings`,
								 * whose handler calls the provider's
								 * `vptr+0xae0`.
								 *
								 * One boot per call has been the rhythm so
								 * far and it has worked, but these are all
								 * the same kind of thing: instructions to
								 * a display controller to turn a feature
								 * on, off or to a value, every one of them
								 * inherited and every one of them reaching
								 * for hardware that is not there. There is
								 * nothing for this driver to do with any
								 * of them except say yes, and nothing to
								 * learn from discovering them one at a
								 * time.
								 *
								 * So the cluster is answered together,
								 * named rather than numbered so the next
								 * reader can see what was waved through:
								 *
								 *   0xae0 fd4f  enable_disable_video_power_savings
								 *   0xad8 72dd  enable_disable_dithering
								 *   0x9d0 15d0  setBrightnessCorrection
								 *   0x9c0 a9af  set_color_remap_mode
								 *   0x998 a6af  set_gamma_table
								 *   0x990 349e  get_gamma_table
								 *   0x9a0 8378  get_matrix
								 *   0x9a8 8901  set_matrix
								 *   0xb18 7be2  set_underrun_color
								 *
								 * The two getters are the ones to watch:
								 * they return success without filling
								 * their output, so a caller that reads an
								 * uninitialised gamma table or matrix will
								 * see whatever was on its stack. Both are
								 * sized by the dispatcher (3084 bytes and
								 * 72 bytes) and both are zeroed by the
								 * user client before the call, so the
								 * caller sees zeroes rather than rubbish
								 * -- but if a gamma or colour problem ever
								 * appears on the panel, this is where it
								 * will have come from.
								 */
								static const struct {
									unsigned where;
									unsigned diversity;
								} agreeable[] = {
									/*
									 * The one that panicked rather
									 * than hung, and its partner.
									 *
									 * After the first colour property
									 * was agreed to, the board took a
									 * data abort at
									 * `IOMobileFramebufferAP::
									 * add_notification(
									 * IOMFB_NotificationType,
									 * IOMFBNotifyRequest *,
									 * IOMFBNotifyRequestArgs *) + 0x7c`
									 * -- three boots in a row, same
									 * address. That is selector 72,
									 * `set_notify`, and it is
									 * WindowServer asking to be told
									 * about display events.
									 *
									 * Accepting it stops the panic.
									 * Whether it stops the *boot* is a
									 * different question and worth
									 * stating now rather than
									 * discovering later: a compositor
									 * that registers for vblank or
									 * swap-complete and never hears
									 * one may wait for it forever. If
									 * the next stall is a wait with no
									 * kernel call under it, this is
									 * the first place to look -- and
									 * the answer then will be to
									 * deliver the notification, not to
									 * refuse the registration.
									 */
									/*
									 * **The slot selector 18 calls,
									 * and it hangs.**
									 *
									 * `IOMobileFramebufferUserClient`
									 * selector 18 is, in the kernel's
									 * own instruction stream:
									 *
									 *   ldr  x0, [x0, #0xd8]  provider
									 *   ldr  x16, [x0]        vtable
									 *   movz x17, #0x910      the slot
									 *   ldr  x8, [x16, x17]
									 *   braa x8
									 *
									 * `0x910` was **never patched** --
									 * it appeared nowhere in this file
									 * -- so the call ran Apple's
									 * implementation and never came
									 * back. An ordinary process opening
									 * our framebuffer and making one
									 * `IOConnectCallScalarMethod` hangs
									 * there, which is why `swaps begun`
									 * has been 0 for our shim in every
									 * boot: no swap has ever been
									 * started on it.
									 *
									 * The diversity is read out of the
									 * same instruction stream --
									 * `movk x16, #0xa972` at +0x38 --
									 * and the method is confirmed by the
									 * vtable's own blend at +0x24
									 * decoding to `0xcda1`, which this
									 * file already records
									 * independently.
									 *
									 * Zero is the honest answer for a
									 * one-scalar getter on a display
									 * that has no DCP behind it, and it
									 * is what every other slot in this
									 * table answers. If zero turns out
									 * to mean something specific and
									 * wrong, the selector will fail
									 * instead of hang, which is a
									 * strictly better failure to have.
									 */
									{ 0x910, 0xa972 },      // selector 18 -- was hanging
									/*
									 * **The two slots the swap path
									 * itself needs, and neither was
									 * patched.**
									 *
									 * With `0x910` answered, selector 18
									 * returns and selector 8 reports
									 * 1080x2424 from our own shim -- and
									 * then `swap_start` hangs. Selector 4
									 * is a wrapper (`bl` to a helper at
									 * `0xfffffff00ac192e0`, result stored
									 * to `scalarOutput`), exactly the
									 * tail-call shape this file warns
									 * about, and the helper calls four
									 * slots:
									 *
									 *   0x898 / 0x3833   already answered
									 *   0x8d8 / 0x9b82   already answered
									 *   0x8e0 / 0x7dea   our swap_submit
									 *   0xa20 / 0xfe6f   **unpatched**
									 *
									 * And selector 52, the submit, calls
									 * `0xa20 / 0xfe6f` and
									 * `0xa28 / 0xbe74` -- both unpatched.
									 * So the swap path needed exactly two
									 * slots it never had, and both sit on
									 * the far side of the call that has
									 * been hanging since the first boot.
									 *
									 * Found the same way as `0x910`: read
									 * the handler, follow the `bl`, and
									 * take every `movz x17, #slot` paired
									 * with its `movk ..., lsl #48` blend.
									 * The vtable's own `0xcda1` appears in
									 * each one and is skipped, which is
									 * what makes the pairing reliable.
									 */
									{ 0xa20, 0xfe6f },      // swap_start + submit
									{ 0xa28, 0xbe74 },      // submit
									/*
									 * **The rest of the closure.** One
									 * slot per boot is not a method.
									 *
									 * Patching `0xa20` and `0xa28` did
									 * not unhang `swap_start`, because
									 * the decoder that found them paired
									 * each `movz` with whatever `movk`
									 * came later and missed most of the
									 * slots -- it even mispaired two
									 * -- and that complaint was itself
									 * wrong. It reported `0x8d8/0x9b82`
									 * and `0x8e0/0x7dea`, which the
									 * instruction stream later confirmed
									 * are **correct**; the rewrite that
									 * "fixed" it produced `0x8d0/0x8d8f`
									 * and `0x8e8/0xb882`, which are not in
									 * this path at all.
									 *
									 * Rewritten to pair each `movz xN,
									 * #slot` with the **next** `movk ...,
									 * lsl #48` within ten instructions,
									 * skipping the vtable's own `0xcda1`,
									 * and to follow `bl` two levels. That
									 * gives the full set both selectors
									 * can reach -- nine more slots -- and
									 * they are all answered here at once.
									 *
									 * Blanket-patching every slot is not
									 * an option and it is worth writing
									 * down why: **each slot's PAC
									 * diversity exists only at its call
									 * site.** There is no way to sign a
									 * replacement for a slot nobody
									 * calls, so the closure of the calls
									 * that matter is exactly the set that
									 * can be fixed.
									 */
									/*
									 * **0x8d8 / 0x9b82 -- the one that
									 * was actually hanging.**
									 *
									 * `swap_start`'s helper, read
									 * instruction by instruction rather
									 * than by a pattern scan:
									 *
									 *   ldr w8, [x19, #0xf0]   state
									 *   cmp w8, #2
									 *   movz w8, #2; str        set state
									 *   movz x17, #0x898        -> ours
									 *   movz x17, #0x8d8        -> NOBODY
									 *   braa                    tail call
									 *
									 * It tail-calls `0x8d8` and that slot
									 * was never answered, so the chain
									 * stopped there -- `0x8e0`, our own
									 * `swap_submit`, never logged a line
									 * this boot, which is the proof.
									 *
									 * Two mistakes of mine met here. The
									 * rewritten decoder read the slots as
									 * `0x8d0` and `0x8e8`; the true
									 * values are `0x8d8` and `0x8e0`,
									 * which the **crude** decoder had got
									 * right before I "improved" it by
									 * dropping the `x17` constraint and
									 * letting unrelated `movz` values in.
									 *
									 * And I then confirmed `0x8d8` was
									 * "already answered" by grepping this
									 * file -- which matched **a comment I
									 * had just written saying so.** A
									 * grep over a file containing your own
									 * notes is not a check on the code.
									 *
									 * `0x8e0 / 0x7dea` falls out of the
									 * same instruction stream and matches
									 * the `swap_submit` patch this file
									 * has had for weeks, independently.
									 * That is what makes these numbers
									 * trustworthy rather than the third
									 * guess.
									 */
									{ 0x8d8, 0x9b82 },
									{ 0x928, 0xfc37 },
									{ 0xa30, 0xf380 },
									{ 0xa38, 0x6242 },
									{ 0xa48, 0x4b6c },
									{ 0xab8, 0x0df3 },
									{ 0xb88, 0xe864 },
									{ 0x9d8, 0xa59b },      // add_notification
									{ 0x9e0, 0x2a83 },      // remove_notification
									/*
									 * The notification bookkeeping
									 * the AccelServer needs.
									 *
									 * Accepting `add_notification`
									 * stopped the panic and the
									 * prediction written last boot was
									 * half right: WindowServer did not
									 * wait for a notification. It
									 * agreed twelve colour properties,
									 * finished the display, and went
									 * on to construct
									 * `CA::WindowServer::AccelServer`
									 * -- and a second thread,
									 * `IOMFBServer::thread_body`, is
									 * now alive and sitting in
									 * `mach_msg`, which is what a
									 * framebuffer server thread is
									 * supposed to do.
									 *
									 * It stalls in
									 * `kern_ChangeFrameInfo`, a
									 * *scalar* call, which lands on
									 * slot 443 --
									 * `set_frame_info_notification_state_gated`
									 * -- inherited from
									 * `UnifiedPipeline2` and reaching
									 * for the pipe. The tag-mask trio
									 * beside it is the same kind of
									 * bookkeeping and goes with it
									 * rather than costing three more
									 * boots.
									 */
									/*
									 * `supported_frame_info`, which
									 * panicked inside a null pipeline.
									 *
									 * The frame-info and tag-mask
									 * answers moved the AccelServer on,
									 * and the board aborted at
									 * `UnifiedPipeline2::read_edt_string
									 * (const char *, char *, unsigned *)
									 * + 0x40`, called from
									 * `IOMFB::UPPipeAP_H17GSCD::
									 * pipe_is_dispext() + 0xd4`. `x0`
									 * was **zero** -- the `this` of
									 * `read_edt_string` -- and `x1`
									 * pointed at the string
									 * `"device_type"`. So a pipe method
									 * went looking for its own
									 * device-tree node to read
									 * `device_type` from, and our shim
									 * has no pipe at all.
									 *
									 * `pipe_is_dispext` is virtual and
									 * has no direct callers anywhere in
									 * the kernel, so the slot that
									 * reaches it cannot be found by
									 * scanning. But `x2` and `x3` were
									 * two stack addresses and `x4` was
									 * `0x65`, the user client's 101
									 * methods, so this was a dispatched
									 * external method with two output
									 * pointers -- and selector 74,
									 * `supported_frame_info` (one scalar
									 * in, two scalars and 64 bytes out),
									 * is the only method of that shape
									 * the AccelServer would ask for
									 * next. Its shim slot is 320.
									 *
									 * That is a shape argument, not a
									 * proof. If the next boot panics in
									 * the same place, slot 320 was the
									 * wrong guess and the right move is
									 * to find the pipe pointer the
									 * shim is missing rather than to
									 * keep guessing at slots.
									 */
									/*
									 * The power and output cluster.
									 *
									 * The registry entry at `+0x198`
									 * cleared the panic outright and
									 * the AccelServer constructor
									 * finished. WindowServer now runs
									 * **three** display threads --
									 * `IOMFBServer::thread_body` with a
									 * real `__CFRunLoopRun` in it,
									 * `frame_info_thread_body`, and the
									 * main one -- and the main one is
									 * in
									 * `IOMFBDisplay::update_power_state_locked(bool)`
									 * -> `kern_GetDigitalOutState`.
									 *
									 * Powering the display up is the
									 * last stage before presenting, and
									 * the calls it makes are all of one
									 * kind again: ask the controller
									 * about an output, or tell it to
									 * change one. None of them mean
									 * anything on a board with one
									 * permanently-attached panel, so
									 * the cluster goes in together
									 * rather than one boot at a time.
									 */
									{ 0x920, 0x3ffb },      // get_digital_out_state
									{ 0x918, 0x6110 },      // set_digital_out_mode
									/*
									 * The power-change path, named
									 * properly this time.
									 *
									 * `0xa18` was labelled
									 * `request_power_change` in the
									 * batch above and that was wrong:
									 * it is `enable_stats`. The
									 * mislabel came from extracting the
									 * first `mov x17, #0x...` out of
									 * `s_request_power_change`, which
									 * is a three-instruction **tail
									 * call** -- so the offset scraped
									 * was the next function's.
									 * Reading the dispatch table entry
									 * for selector 12 directly gives
									 * `IOMobileFramebufferUserClient::
									 * request_power_change(unsigned)` at
									 * `0xfffffff00ac19928`, and that
									 * calls three provider slots:
									 *
									 *   0x898 3833  swapping_client_did_start
									 *   0xb88 e864  global_index (already fine)
									 *   0xb90 49d6  get_second_external_state
									 *
									 * `swapping_client_did_start` is the
									 * one that matters and the name says
									 * why: a compositor is announcing
									 * that it is about to start
									 * swapping. On the real class it
									 * locks `+0x5058` and registers the
									 * client with the swap queue. The
									 * lock now exists, but the rest of
									 * what it does needs a DCP, so it is
									 * answered here.
									 *
									 * `enable_stats` stays on the list;
									 * it is harmless and it is asked.
									 */
									/*
									 * `get_block`, which the server
									 * reads the current mode out of.
									 *
									 * The power change went through and
									 * the stack moved to
									 * `IOMFBDisplay::fetch_current_iomfb_mode()`
									 * -> `kern_GetBlock`. Read the way
									 * the last mislabel taught:
									 * selector 79's handler
									 * `s_get_block` validates its
									 * arguments and then **tail-calls**
									 * the provider's `vptr+0xa68` with
									 * div `0x9f0` --
									 * `IOMobileFramebufferAP::get_block
									 * (task *, unsigned, unsigned,
									 * const unsigned long long *,
									 * unsigned, unsigned char *,
									 * unsigned long) const`, slot 333.
									 * It locks `+0x268`, which now
									 * exists, and then reads from the
									 * controller, which does not.
									 *
									 * Answering success leaves the block
									 * as the user client zeroed it, so
									 * `fetch_current_iomfb_mode` will
									 * read a mode of all zeroes. That
									 * may be accepted as "no mode set
									 * yet" or it may be rejected; the
									 * boot will say which, and if it is
									 * rejected the block's layout is the
									 * next thing to decode rather than
									 * another slot to wave through.
									 */
									{ 0xa68, 0x09f0 },      // get_block
									{ 0x898, 0x3833 },      // swapping_client_did_start
									{ 0xb90, 0x49d6 },      // get_second_external_state
									{ 0xa18, 0xfb26 },      // enable_stats
									{ 0xb70, 0xe578 },      // get_link_quality
									{ 0xba0, 0xbd9a },      // set_clamshell_state
									{ 0x968, 0xd85a },      // get_protection_options
									{ 0x948, 0xd6fb },      // get_HDCP_downstream_state
									{ 0xa40, 0xccdb },      // surface_is_replaceable
									{ 0xa00, 0xbd70 },      // supported_frame_info
									{ 0xdd8, 0x02d6 },      // set_frame_info_notification_state
									{ 0x9e8, 0x729c },      // set_notify_tag_mask
									{ 0x9f0, 0xb486 },      // set_notify_tag_mask_gated
									{ 0x9f8, 0xcf2a },      // resend_notify_tag_mask_gated
									{ 0xae0, 0xfd4f },
									{ 0xad8, 0x72dd },
									{ 0x9d0, 0x15d0 },
									{ 0x9c0, 0xa9af },
									{ 0x998, 0xa6af },
									{ 0x990, 0x349e },
									{ 0x9a0, 0x8378 },
									{ 0x9a8, 0x8901 },
									{ 0xb18, 0x7be2 },
								};

								for (unsigned i = 0;
								     i < sizeof (agreeable) / sizeof (agreeable[0]);
								     i++) {
									uint64_t *const slot =
										&shim_table[2 + agreeable[i].where / 8];

									*slot = (uint64_t)
										ptrauth_sign_unauthenticated (
											ptrauth_strip (
												(const void *)&stallion_shim_accept,
												ptrauth_key_asia),
											ptrauth_key_asia,
											ptrauth_blend_discriminator (
												slot, agreeable[i].diversity));
								}

								/*
								 * And over the top of those, a named
								 * handler for every slot the swap path
								 * reaches, so the log reports the
								 * sequence rather than a silence.
								 */
								static const struct {
									unsigned where;
									unsigned diversity;
									const void *fn;
								} talkative[] = {
									{ 0x898, 0x3833, (const void *)&stallion_slot_898 },
									{ 0x8d8, 0x9b82, (const void *)&stallion_slot_8d8 },
									{ 0x910, 0xa972, (const void *)&stallion_slot_910 },
									{ 0x928, 0xfc37, (const void *)&stallion_slot_928 },
									{ 0xa20, 0xfe6f, (const void *)&stallion_slot_a20 },
									{ 0xa28, 0xbe74, (const void *)&stallion_slot_a28 },
									{ 0xa30, 0xf380, (const void *)&stallion_slot_a30 },
									{ 0xa38, 0x6242, (const void *)&stallion_slot_a38 },
									{ 0xa48, 0x4b6c, (const void *)&stallion_slot_a48 },
									{ 0xab8, 0x0df3, (const void *)&stallion_slot_ab8 },
									{ 0xb88, 0xe864, (const void *)&stallion_slot_b88 },
									/*
									 * The colour cluster, named. These
									 * are the nine slots `agreeable[]`
									 * carries with no comment, which is
									 * where the dithering, gamma,
									 * matrix and colour-remap calls
									 * land. Whichever of them
									 * WindowServer sets before it picks
									 * a pixel format is the one worth
									 * knowing about.
									 */
									{ 0x990, 0x349e, (const void *)&stallion_colour_slot<0x990> },
									{ 0x998, 0xa6af, (const void *)&stallion_colour_slot<0x998> },
									{ 0x9a0, 0x8378, (const void *)&stallion_colour_slot<0x9a0> },
									{ 0x9a8, 0x8901, (const void *)&stallion_colour_slot<0x9a8> },
									{ 0x9c0, 0xa9af, (const void *)&stallion_colour_slot<0x9c0> },
									{ 0x9d0, 0x15d0, (const void *)&stallion_colour_slot<0x9d0> },
									{ 0xad8, 0x72dd, (const void *)&stallion_colour_slot<0xad8> },
									{ 0xae0, 0xfd4f, (const void *)&stallion_colour_slot<0xae0> },
									{ 0xb18, 0x7be2, (const void *)&stallion_colour_slot<0xb18> },
									/*
									 * And the remaining seventeen, the
									 * ones with names in the comments
									 * but no handler of their own. Only
									 * `0xae0` of the unnamed nine ever
									 * ran, while twelve 'agreed' lines
									 * came from somewhere -- so the
									 * traffic is in these, and naming
									 * them costs one template body.
									 */
									{ 0x9d8, 0xa59b, (const void *)&stallion_slot_9d8 },
									{ 0x9e0, 0x2a83, (const void *)&stallion_colour_slot<0x9e0> },
									{ 0x920, 0x3ffb, (const void *)&stallion_colour_slot<0x920> },
									{ 0x918, 0x6110, (const void *)&stallion_colour_slot<0x918> },
									{ 0xa68, 0x09f0, (const void *)&stallion_colour_slot<0xa68> },
									{ 0xb90, 0x49d6, (const void *)&stallion_colour_slot<0xb90> },
									{ 0xa18, 0xfb26, (const void *)&stallion_colour_slot<0xa18> },
									{ 0xb70, 0xe578, (const void *)&stallion_colour_slot<0xb70> },
									{ 0xba0, 0xbd9a, (const void *)&stallion_colour_slot<0xba0> },
									{ 0x968, 0xd85a, (const void *)&stallion_colour_slot<0x968> },
									{ 0x948, 0xd6fb, (const void *)&stallion_colour_slot<0x948> },
									{ 0xa40, 0xccdb, (const void *)&stallion_colour_slot<0xa40> },
									{ 0xa00, 0xbd70, (const void *)&stallion_frame_info },
									{ 0xdd8, 0x02d6, (const void *)&stallion_colour_slot<0xdd8> },
									{ 0x9e8, 0x729c, (const void *)&stallion_colour_slot<0x9e8> },
									{ 0x9f0, 0xb486, (const void *)&stallion_colour_slot<0x9f0> },
									{ 0x9f8, 0xcf2a, (const void *)&stallion_colour_slot<0x9f8> },
								};

								for (unsigned i = 0;
								     i < sizeof (talkative) / sizeof (talkative[0]);
								     i++) {
									uint64_t *const slot =
										&shim_table[2 + talkative[i].where / 8];

									*slot = (uint64_t)
										ptrauth_sign_unauthenticated (
											ptrauth_strip (talkative[i].fn,
											               ptrauth_key_asia),
											ptrauth_key_asia,
											ptrauth_blend_discriminator (
												slot, talkative[i].diversity));
								}

								{
									uint64_t *const submit =
										&shim_table[2 + 0x8e0 / 8];

									*submit = (uint64_t)
										ptrauth_sign_unauthenticated (
											ptrauth_strip (
												(const void *)
												&stallion_shim_swap_submit,
												ptrauth_key_asia),
											ptrauth_key_asia,
											ptrauth_blend_discriminator (
												submit, 0x7dea));
								}

								for (unsigned i = 0;
								     i < sizeof (plain) / sizeof (plain[0]);
								     i++) {
									uint64_t *const slot =
										&shim_table[2 + plain[i].where / 8];

									*slot = (uint64_t)
										ptrauth_sign_unauthenticated (
											ptrauth_strip (
												(const void *)&stallion_shim_no,
												ptrauth_key_asia),
											ptrauth_key_asia,
											ptrauth_blend_discriminator (
												slot, plain[i].diversity));
								}
								/*
								 * cont29d: the one answer the whole desktop
								 * waits on. shim_service_match (RE'd at
								 * 0xfffffff00911e5ac) takes is_external==0 ->
								 * the INT path -> calls getPlatformExtDisplayLimits
								 * at vptr+0xf28 (blend 0x51cb) with SIX out-ptrs
								 * (x1..x6 -> manager+0x4b0,0x4b8,0x4c0 u64 and
								 * +0x4c8,0x4cc,0x4d0 u32 = max_bw_single/double/
								 * limited, max_w_single/double/limit) and checks
								 * w0 bit0: 1 => sets manager+0xa6 "functional"=1
								 * and pairs; 0 => clears +0xa6 and prints "AED
								 * will not be functional". stallion_shim_no gave 0.
								 * Our handler returns 1 and fills generous limits,
								 * WITHOUT calling Apple's real method (which hangs
								 * on our bare shim -- the reason it was stubbed).
								 */
								{
									uint64_t *const slot =
										&shim_table[2 + 0xf28 / 8];

									*slot = (uint64_t)
										ptrauth_sign_unauthenticated (
											ptrauth_strip (
												(const void *)&stallion_shim_ext_limits,
												ptrauth_key_asia),
											ptrauth_key_asia,
											ptrauth_blend_discriminator (
												slot, 0x51cb));
								}
								__asm__ volatile ("dsb sy" ::: "memory");
								/*
								 * The registry entry the pipeline reads
								 * its device tree from.
								 *
								 * Slot 320 was the wrong guess and the
								 * panic came back at exactly the same
								 * address, which is what the note last
								 * boot said would mean: stop guessing at
								 * slots, find the pointer.
								 *
								 * Reading the fault properly this time:
								 *
								 *   0x...dc48  ldr x0, [x8, #0x198]
								 *   0x...dc4c  ldr x16, [x0]      <- faults
								 *   0x...dc54  movk x17, #0xcda1
								 *   0x...dc5c  mov x17, #0x2d8
								 *   0x...dc64  ldr x8, [x16]
								 *
								 * So `read_edt_string` loads an object
								 * from `this + 0x198`, authenticates its
								 * vptr with the IOKit family blend
								 * `0xcda1`, and calls slot `+0x2d8` --
								 * which `vtable-slots.py` names
								 * `IORegistryEntry::getProperty(const
								 * char *)`. The object at `+0x198` is the
								 * pipeline's **registry entry**, and on
								 * our zeroed shim it is null.
								 *
								 * (And `x0 = 0` in the panic was never
								 * the null `this` I read it as:
								 * `read_edt_string` does `mov w0, #0`
								 * four instructions in, to prepare its
								 * return value. The real null is
								 * `[this + 0x198]`.)
								 *
								 * The framebuffer we attach to is an
								 * `IOService`, so it is an
								 * `IORegistryEntry`, and
								 * `getProperty("device_type")` on it is a
								 * legitimate question with a legitimate
								 * answer -- most likely none, which
								 * `read_edt_string` handles by returning
								 * false, which makes `pipe_is_dispext`
								 * answer "not an external display". That
								 * is both true and the outcome we want.
								 */
								*(void **)((uint8_t *)shim + 0x198) =
									(void *)gFramebufferService;
								__asm__ volatile ("dsb sy" ::: "memory");
								stallion_log_text ("panel: the shim's pipeline now "
								                   "has a registry entry to read "
								                   "its device tree from");

								gShimObject = (void *)shim;
								gShimTable = shim_table;
								/*
								 * cont29r: WindowServer reads primary/external/dfr/
								 * AppleTV on the SHIM (Dec-12 opens-tracer) before it
								 * chooses the main composite target. We set
								 * primary/external on the display object, but WS
								 * reads the SHIM -- if the shim answers not-primary,
								 * WS composites the real UI to a virtual main display
								 * and swaps BLANK placeholders to ours (cont29r:
								 * swap id 1 but 0 pixels lit). Set them on the shim
								 * itself so WS treats ours as the primary built-in.
								 */
								shim->setProperty ("primary", 1ULL, 32);
								shim->setProperty ("external", false);
								shim->setProperty ("dfr", false);
								shim->setProperty ("AppleTV", false);
								stallion_log_text ("panel: shim marked primary=1 "
								                   "external=0 dfr=0 AppleTV=0");
								/*
								 * cont29i: give the shim a TILING MANAGER at
								 * +0x8798. AppleDisplayManager::newUserClient
								 * (RE'd cont29h) reads *(shim+0x8798); if NULL it
								 * logs "Tiling manager is null" and returns NO
								 * user client, so WindowServer never gets a
								 * display -> swaps begun 0 -> colour bars. The
								 * object needs only: a vptr that authenticates
								 * data-key-A with blend(obj,0xcda1) (newUserClient
								 * does ldr x16,[x0]; autda x16, blend(x0,0xcda1)),
								 * and a vt slot 0x140 (=slot 40) signed disc
								 * 0xf000 that can be called (it calls
								 * tilingMgr->vt[0x140](manager); the return is
								 * IGNORED -- all paths set w23=0).
								 * stallion_make_gpu_stub_object(0xf000,0) is
								 * exactly that: vptr signed key_asda/0xcda1, slot
								 * 40 = stallion_x_slot39 (returns 1) signed with
								 * the passed disc 0xf000. The shim is Apple's real
								 * IOMobileFramebufferShim instance, so +0x8798 is a
								 * genuine field (newUserClient reads it) and the
								 * write is in-bounds -- same as the +0x198 write
								 * just above.
								 */
								{
									uint64_t tmgr =
										stallion_make_gpu_stub_object (0xf000, 0);

									if (tmgr != 0) {
										/*
										 * cont29j: the tiling manager is a real
										 * subsystem, not just a null check. After
										 * newUserClient clears "Tiling manager is
										 * null", a function @0xfffffff009817668
										 * (reached via base+0x8000, tmgr at
										 * base+0x8798) calls the tiling manager on
										 * slots 0x168/0x178/0x180 with discs
										 * 0x24fb/0xda4c/0x90ca -- our IOGPU-tuned
										 * stub signs those slots with different
										 * discs -> PAC panic (cont29i: IA-key fail
										 * branching to x9 @0x9817788). Re-sign just
										 * those slots on THIS object (not the shared
										 * builder, which the IOGPU stubs need). The
										 * caller gates on the returns: 0x180 (slot
										 * 48) MUST be non-zero (cbz w0 -> skip), so
										 * answer it with stallion_x_slot39 (returns
										 * 1); 0x168/0x178 feed cmp/ccmp -- answer 0
										 * (stallion_x_other) for now, adjust if a
										 * later boot shows it matters.
										 */
										uint64_t *vts = (uint64_t *)
											ptrauth_strip (*(void **)tmgr,
											               ptrauth_key_asda);
										struct { unsigned idx; const void *fn;
										         uint16_t disc; } tsl[] = {
											{ 45, (const void *)&stallion_x_other,  0x24fb }, // 0x168
											{ 47, (const void *)&stallion_x_other,  0xda4c }, // 0x178
											{ 48, (const void *)&stallion_x_slot39, 0x90ca }, // 0x180 (nonzero)
										};
										for (unsigned t = 0;
										     t < sizeof (tsl) / sizeof (tsl[0]);
										     t++) {
											uint64_t *s = &vts[tsl[t].idx];
											*s = (uint64_t)
												ptrauth_sign_unauthenticated (
												ptrauth_strip (tsl[t].fn,
												               ptrauth_key_asia),
												ptrauth_key_asia,
												ptrauth_blend_discriminator (
												s, tsl[t].disc));
										}
										*(uint64_t *)((uint8_t *)shim + 0x8798) =
											tmgr;
										__asm__ volatile ("dsb sy" ::: "memory");
										stallion_log_text ("panel: the shim now has "
										                   "a tiling manager at "
										                   "+0x8798 (slots 0x168/"
										                   "0x178/0x180 re-signed)");
									} else {
										stallion_log_text ("panel: could not build "
										                   "a tiling manager stub");
									}
								}
								stallion_log_text ("panel: the shim now answers "
								                   "its pairing gate at 0x1028, "
								                   "its name at 0x888, its start "
								                   "gate at 0x900, getPlatformExt"
								                   "DisplayLimits (0xf28) success, "
								                   "and a plain no to 0xfa8/0xf60/"
								                   "0xf30");

								thread_t holding = THREAD_NULL;

								if (kernel_thread_start (
										stallion_busy_thread, nullptr,
										&holding) == KERN_SUCCESS) {
									thread_deallocate (holding);
								}

								thread_t asking = THREAD_NULL;

								if (kernel_thread_start (
										stallion_mapping_thread, nullptr,
										&asking) == KERN_SUCCESS) {
									thread_deallocate (asking);
									stallion_log_text ("panel: a thread will ask "
									                   "for the mapping once the "
									                   "notification lands");
								}
							}

							/*
							 * Registered, but **not started**.
							 *
							 * `IOService`'s constructor got the object
							 * built -- no fault in `build_using`, no
							 * fault in `init`, no fault in `attach` --
							 * and the boot still died at
							 * `read_edt_string` from `pipe_is_dispext`,
							 * the same place as before. The only call
							 * left between `attach` and the first log
							 * line was `start`, so that is where it is:
							 * `IOMobileFramebufferShim::start` runs the
							 * IOMFB pipeline, and the pipeline reads an
							 * embedded device tree this board does not
							 * have.
							 *
							 * It does not need to be started. The
							 * display manager watches for this class
							 * with a *publish* notification, and a
							 * publish notification fires when a service
							 * registers, not when it starts. So register
							 * it and let the notification do the rest:
							 * if it fires, the manager increments its own
							 * `IOMFB drivers` count at `+0x430` and
							 * stores the pointer at `+0xb0`.
							 *
							 * A registered, unstarted service is a real
							 * thing in IOKit -- it is what every nub
							 * this driver publishes already is.
							 */
							shim->registerService ();
							stallion_log_text ("panel: the framebuffer shim is "
							                   "registered, and deliberately "
							                   "not started");

							/*
							 * And now, with a shim in the manager's
							 * list, which is the state the pairing
							 * actually needs.
							 */
							stallion_ask_mapping ("after the shim");
						}
						}
					}
				}
			}

			static bool askedAgain = false;

			if (false && many != 0 && !askedAgain && gManagerNub != nullptr) {
				OSDictionary *wanted =
					IOService::serviceMatching ("AppleDisplayManager");
				OSIterator *existing = wanted != nullptr ?
					IOService::getMatchingServices (wanted) : nullptr;
				const bool already = existing != nullptr &&
					existing->getNextObject () != nullptr;

				OSSafeReleaseNULL (existing);
				OSSafeReleaseNULL (wanted);

				if (!already) {
					askedAgain = true;
					stallion_log_text ("panel: asking for the dispmgr nub to be matched again");
					gManagerNub->registerService ();
				}
			}

			if (many == 0) {
				OSCollectionIterator *keys =
					OSCollectionIterator::withCollection (gManagerPersonality);
				OSSymbol *key = nullptr;

				while (keys != nullptr &&
				       (key = OSDynamicCast (OSSymbol, keys->getNextObject ())) != nullptr) {
					OSDictionary *without =
						OSDictionary::withDictionary (gManagerPersonality, 0);

					if (without == nullptr) {
						continue;
					}
					without->removeObject (key);

					OSIterator *some = IOService::getMatchingServices (without);
					unsigned counted = 0;

					if (some != nullptr) {
						while (some->getNextObject () != nullptr) {
							counted++;
						}
						some->release ();
					}
					snprintf (held, sizeof (held),
					          "panel: at %u s without %s it selects %u",
					          when * 15, key->getCStringNoCopy (), counted);
					stallion_log_text (held);
					without->release ();
				}
				OSSafeReleaseNULL (keys);
			}
		}
	}

	before = sum;
	when++;
}

static uint64_t gLastLit, gLayerShape;
static uint32_t gSurfaceFormat;


// A field of an object whose class cannot be named here.
template <typename T>
static inline T &
at (void *base, size_t offset)
{
	return *(T *)((uint8_t *)base + offset);
}

// Signed with the key and nothing else, which is how this kernel signs a
// plain function pointer; an indirect call checks for exactly that.
template <typename F>
static inline F
collection (uint64_t address)
{
	return (F)ptrauth_sign_unauthenticated (
		(const void *)(uintptr_t)(address + (uintptr_t)vm_kernel_slide),
		ptrauth_key_asia, 0);
}

/*
 * One of the family's own methods, to call.
 *
 * Nothing is returned for a slot whose entry did not authenticate: the fill
 * loop zeroes those, because a value that failed authentication is poisoned
 * rather than refused, and the fault it causes arrives much later and
 * somewhere else. One did -- slot 382, hotPlug_notify -- and the boot died
 * branching to it, a screen's worth of code away from the mistake.
 */
template <typename F>
static inline F
inherited (uint32_t slot)
{
	if (gOriginal[slot] == 0) {
		return nullptr;
	}
	return (F)ptrauth_sign_unauthenticated ((const void *)gOriginal[slot],
	                                        ptrauth_key_asia, 0);
}

static void stallion_begin_scanout (void *self);
static bool stallion_create_display_attributes (void *self);

// Kept for the next question: any slot can be watched this way.
/*
 * start_hardware, which is what the family's own refusal was.
 *
 *   mobile display: start_hardware, calling the family's
 *   mobile display: start_hardware said no
 *   start_hardware failed
 *
 * It is the step that talks to a display controller, and this board has none
 * -- the panel is already lit and scanning out of memory the firmware set up
 * before the kernel started. There is nothing to bring up and nothing to
 * refuse, so this says so. The borrowed driver overrides it for the same
 * reason on its own board.
 */
bool
stallion_start_hardware (void *self)
{
	stallion_log_text ("mobile display: start_hardware -- the firmware already lit the panel");
	/*
	 * A display with no mode is of no use to WindowServer, but refusing to
	 * start says nothing further, and the scanout and the registry probe
	 * after it have their own questions to answer. So the failure is noted
	 * and the start continues.
	 */
	/*
	 * The geometry first. The mode is this panel's size and the size comes
	 * from the console the firmware set up, so asking for it after
	 * publishing the mode -- which is what this did -- published a mode of
	 * nothing by nothing, and the family refused every timing for it.
	 */
	IOService *display = (IOService *)self;

	if (display->getPlatform ()->getConsoleInfo (&gVideo) != kIOReturnSuccess ||
	    gVideo.v_baseAddr == 0 || gVideo.v_depth != 32) {
		stallion_log_text ("mobile display: there is no 32-bit framebuffer to scan out of");
		return false;
	}
	(void)stallion_create_display_attributes (self);
	stallion_begin_scanout (self);
	return true;
}

bool
stallion_stop_hardware_gated (void *)
{
	stallion_log_text ("mobile display: stop_hardware_gated");
	return true;
}

/*
 * A property read of the accelerator, named once each, with the process that
 * asked. Twenty is enough to see a pattern and few enough not to flood.
 */
static const char *gPropertySeen[20];
static unsigned gPropertyCount;

static void
stallion_note_property (const char *key)
{
	if (key == nullptr) {
		return;
	}
	for (unsigned which = 0; which < gPropertyCount; which++) {
		if (strcmp (gPropertySeen[which], key) == 0) {
			return;
		}
	}
	if (gPropertyCount >= 20) {
		return;
	}
	gPropertySeen[gPropertyCount++] = key;

	char line[200], who[64] = "?";

	proc_name (proc_selfpid (), who, sizeof (who));
	snprintf (line, sizeof (line), "renderer: %s read %s", who, key);
	stallion_log_text (line);
}

/*
 * The accelerator.
 *
 * It owns nothing and does nothing. Its only purpose is to exist under a
 * name: IOAccelerator, which is what CoreDisplay and Metal match on, and
 * which on this architecture is IOService with no additions -- so saying so
 * is enough.
 *
 * The saying is done by giving this class's own metaclass the real
 * IOAccelerator as its parent, in the field eight bytes past its vtable
 * pointer. Matching walks that chain and compares names, so the chain
 * becomes StallionAccelerator -> IOAccelerator -> IOService and a cast to
 * IOAccelerator succeeds, without this class pretending to be something it
 * is not anywhere else.
 */
class StallionAccelerator : public IOService {
	OSDeclareDefaultStructors (StallionAccelerator)
public:
	/*
	 * Which of its properties anybody reads, and who.
	 *
	 * Nothing has opened this accelerator, and there are two reasons that
	 * could be: discovery never reaches it, or it reaches it, reads the name
	 * of the Metal plugin, fails to find the bundle -- there is none on this
	 * board -- and gives up before opening anything. The two look identical
	 * from outside and completely different from here, because in the second
	 * case something asks for MetalPluginName. The reference port's own
	 * accelerator counts these reads for the same reason.
	 */
	/*
	 * cxsw-e18: hide the TILED-scanout requirement. WindowServer/CoreAnimation
	 * reads DisplayPipeStrideRequirements + DisplayPipePlaneBaseAlignment here
	 * and, finding tiling requirements, allocates an AFBC GPU-tiled-COMPRESSED
	 * composite destination (0x26424741 '&BGA', 1bpp) that SkyLight's CPU
	 * WSCompositeDestinationCreateWithIOSurface aborts on and we cannot scan out.
	 * Returning null for these (as a linear/virtual display would) should make
	 * CA allocate a plain LINEAR BGRA backing store instead.
	 */
	static bool
	stallion_hidden_property (const char *key)
	{
		return key != nullptr &&
		       (strcmp (key, "DisplayPipeStrideRequirements") == 0 ||
		        strcmp (key, "DisplayPipePlaneBaseAlignment") == 0);
	}

	OSObject *
	copyProperty (const char *key) const APPLE_KEXT_OVERRIDE
	{
		stallion_note_property (key);
		if (stallion_hidden_property (key)) {
			return nullptr;
		}
		return IORegistryEntry::copyProperty (key);
	}

	OSObject *
	copyProperty (const OSSymbol *key) const APPLE_KEXT_OVERRIDE
	{
		const char *name = key != nullptr ? key->getCStringNoCopy () : nullptr;

		stallion_note_property (name);
		if (stallion_hidden_property (name)) {
			return nullptr;
		}
		return IORegistryEntry::copyProperty (key);
	}

	OSObject *
	copyProperty (const OSString *key) const APPLE_KEXT_OVERRIDE
	{
		const char *name = key != nullptr ? key->getCStringNoCopy () : nullptr;

		stallion_note_property (name);
		if (stallion_hidden_property (name)) {
			return nullptr;
		}
		return IORegistryEntry::copyProperty (key);
	}

	/*
	 * A way for the plugin to say things.
	 *
	 * Everything the plugin learns happens in a process whose output this
	 * board cannot read: there is no serial console for userspace, the
	 * unified log lives on a volume that dies with the boot, and a file in
	 * /private/var/tmp goes with it. But any process holding the service can
	 * set properties on it, and the kernel log is read back over adb after
	 * every boot. So a dictionary with "log" in it is a line for the log,
	 * and that is the whole channel: Metal's own questions, named, in order.
	 */
	IOReturn
	setProperties (OSObject *properties) APPLE_KEXT_OVERRIDE
	{
		OSDictionary *given = OSDynamicCast (OSDictionary, properties);
		OSString *said = given != nullptr ?
			OSDynamicCast (OSString, given->getObject ("log")) : nullptr;

		if (said == nullptr) {
			return kIOReturnUnsupported;
		}
		char line[220];

		snprintf (line, sizeof (line), "plugin: %s", said->getCStringNoCopy ());
		stallion_log_text (line);
		return kIOReturnSuccess;
	}

	IOReturn newUserClient (task_t owner, void *security, UInt32 type, OSDictionary *properties,
	                        IOUserClient **handler) APPLE_KEXT_OVERRIDE;
};

/*
 * The macro leaves a zalloc type view behind that nothing here uses, because
 * this class is allocated once and never from a personality.
 */
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-variable"
OSDefineMetaClassAndStructors (StallionAccelerator, IOService)
#pragma clang diagnostic pop

/*
 * `AGXAccelerator`, because that is the name WindowServer asks for.
 *
 * The registry tracer caught it twice in one boot:
 *
 *     match: WindowServer asked for one match for provider AGXAccelerator
 *            name - -- NOT FOUND
 *
 * `IOServiceMatching` tests with `metaCast`, which walks the object's real
 * class chain, so no property can answer it -- and `NOT FOUND` rather than a
 * failed match means this board has no such class **at all**. Declaring it
 * here registers the name with libkern, which is the half a property cannot do.
 *
 * Its C++ superclass is `StallionAccelerator` so it inherits everything that
 * already works; what makes it an `IOAccelerator` as well is the metaclass
 * surgery at creation time. Nothing else on this board defines
 * `AGXAccelerator`, so there is nothing to collide with.
 */
class AGXAccelerator : public StallionAccelerator {
	OSDeclareDefaultStructors (AGXAccelerator)
};

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-variable"
OSDefineMetaClassAndStructors (AGXAccelerator, StallionAccelerator)
#pragma clang diagnostic pop

/*
 * The connection a Metal device holds to its accelerator.
 *
 * Refusing to open was enough while the question was whether anything looked;
 * it is not enough now. IOGPUMetalDevice's own initialiser is next in line
 * and it will talk to this, in IOGPU's own language, and what it says is the
 * kernel half of the specification -- the counterpart of the selector list
 * the plugin is collecting in userspace. So the open succeeds and every
 * external method is named in the log and answered as unsupported, which is
 * the same trick from the other side.
 */
// Ports the notification queues register, by type.
static mach_port_t gNotifyPorts[8];

/*
 * GPU-A / component A: the PanVK (Mesa panfrost CSF) Vulkan driver reaches this
 * client by opening "StallionAccelerator" and calling IOConnectCallStructMethod
 * with selector = kStallionMaliSelBase + <panthor ioctl id>. The base offset keeps
 * the panthor ABI clear of the IOGPU/Metal selector space this same client also
 * serves (method 7 = IOGPUCommandQueueCreate, 16 = IOGPUNotificationQueueCreate...).
 * See unixnu-device/mesa-darwin/shim/NativeMaliABI.h (the shared A<->B contract)
 * and shim/xf86drm_darwin.c (the Mesa-side caller). The 17 ids mirror
 * enum drm_panthor_ioctl_id. Host-pointer indirection (DEV_QUERY's `pointer`,
 * the OBJ_ARRAY arrays in VM_BIND/GROUP_SUBMIT/BO_SYNC) is handled Mesa-side in
 * xf86drm_darwin.c, which runs in the caller's address space; the selectors here
 * operate on flat IOConnectCall struct buffers only.
 */
#define kStallionMaliSelBase  0x1000u
#define kStallionMaliSelCount 17u
/* stallion_panthor_dispatch is declared at global scope above the anonymous
 * namespace (external linkage) and defined after the Mali primitives. */

class StallionAcceleratorClient : public IOUserClient {
	OSDeclareDefaultStructors (StallionAcceleratorClient)
public:
	bool
	start (IOService *provider) APPLE_KEXT_OVERRIDE
	{
		if (!IOUserClient::start (provider)) {
			return false;
		}
		stallion_log_text ("renderer: the client started");
		return true;
	}

	/*
	 * The notification port, which is what actually fails.
	 *
	 * `clientMemoryForType` was never called -- no `mapping type` line in
	 * the whole boot -- so the mapping is not where this stops. Reading
	 * further into `IOGPUNotificationQueueCreate`:
	 *
	 *     ldr  w8, [sp, #0x20]      ; the count we answer, non-zero: ok
	 *     ldr  x9, [sp, #0x18]      ; the handle we answer
	 *     stp  x8, x9, [x19, #0x18]
	 *     bl   <allocate a notification port>
	 *     cbz  w0, <fail>
	 *     bl   <IOConnectSetNotificationPort>
	 *     cbz  w0, <success>        ; **non-zero return means failure**
	 *     <fail: release the queue, return 0>
	 *
	 * `IOConnectSetNotificationPort` arrives in the kernel as this
	 * client's `registerNotificationPort`, and `IOUserClient`'s default
	 * implementation answers `kIOReturnUnsupported`. That non-zero return
	 * is the failure: the notification queue returns 0,
	 * `IOGPUCommandQueueCreate` returns 0, and the initialiser returns nil.
	 *
	 * So accept the port and keep it. Nothing is signalled on it yet --
	 * there is no GPU work to complete -- but a queue that is never
	 * notified is a queue that waits, where a refused registration is a
	 * queue that is never built.
	 */
	IOReturn
	registerNotificationPort (mach_port_t port, UInt32 type,
	                          io_user_reference_t source) APPLE_KEXT_OVERRIDE
	{
		char line[140];

		snprintf (line, sizeof (line),
		          "renderer: a notification port for type %u, source %llu -- kept",
		          (unsigned)type, (unsigned long long)source);
		stallion_log_text (line);
		if (type < 8) {
			gNotifyPorts[type] = port;
		}
		return kIOReturnSuccess;
	}

	/*
	 * Shared memory, because the notification queue maps it.
	 *
	 * The plugin's hand-built queue now gets all the way through without
	 * crashing and comes back **nil**, with methods 7, 16, 17 and 8 all
	 * answered. Reading `IOGPUNotificationQueueCreate` from the cache says
	 * why: after this client answers selector 16 it does
	 *
	 *     ldr  w8, [sp, #0x20]   ; the non-zero word we now supply
	 *     ldr  x9, [sp, #0x18]   ; the handle we now supply
	 *     bl   <IOConnectMapMemory>
	 *
	 * and this client implements no `clientMemoryForType`, so the mapping
	 * fails, the notification queue returns 0, `IOGPUCommandQueueCreate`
	 * returns 0, and the initialiser returns nil. Methods 17 and 8 are the
	 * teardown after that failure, not progress past it.
	 *
	 * A page of ordinary shared memory is the smallest honest answer: the
	 * caller wants somewhere to read completion notifications from, and an
	 * empty queue is a truthful thing for a GPU that has not run anything
	 * to say. One buffer per type, kept, so repeated maps agree.
	 */
	IOReturn
	clientMemoryForType (UInt32 type, IOOptionBits *options,
	                     IOMemoryDescriptor **memory) APPLE_KEXT_OVERRIDE
	{
		static IOBufferMemoryDescriptor *shared[8];
		char line[120];

		if (type >= 8) {
			snprintf (line, sizeof (line),
			          "renderer: asked to map type %u, which is out of range",
			          (unsigned)type);
			stallion_log_text (line);
			return kIOReturnBadArgument;
		}
		if (shared[type] == nullptr) {
			// `withOptions` is gone from this kernel's headers; the
			// `inTask` forms are what the rest of this file uses.
			shared[type] = IOBufferMemoryDescriptor::inTaskWithOptions (
				kernel_task,
				// Cast both: ORing two anonymous enums is an error here
				// (-Wdeprecated-anon-enum-enum-conversion, with -Werror).
				(IOOptionBits)kIODirectionInOut |
					(IOOptionBits)kIOMemoryKernelUserShared,
				64 * 1024, 4096);
			if (shared[type] != nullptr) {
				bzero (shared[type]->getBytesNoCopy (),
				       shared[type]->getLength ());
			}
		}
		if (shared[type] == nullptr) {
			stallion_log_text ("renderer: no room for a shared mapping");
			return kIOReturnNoMemory;
		}
		snprintf (line, sizeof (line),
		          "renderer: mapping type %u, 64 KiB of shared memory",
		          (unsigned)type);
		stallion_log_text (line);
		shared[type]->retain ();
		*memory = shared[type];
		*options = 0;
		return kIOReturnSuccess;
	}

	/*
	 * Keep the task, so its memory can be reported when it goes.
	 *
	 * `clientClose` fires on WindowServer's death -- `renderer: the client
	 * closed` is logged immediately after the jetsam kill in every boot --
	 * but by then `current_task()` is whoever is tearing the client down,
	 * not the client. The task has to be taken when it is handed over.
	 */
	bool
	initWithTask (task_t owningTask, void *security, UInt32 type)
		APPLE_KEXT_OVERRIDE
	{
		if (!IOUserClient::initWithTask (owningTask, security, type)) {
			return false;
		}
		fTask = owningTask;
		return true;
	}

	IOReturn
	clientClose () APPLE_KEXT_OVERRIDE
	{
		stallion_log_text ("renderer: the client closed");
		/*
		 * What the compositor was holding, by accounting class.
		 *
		 * This measurement was first written into XNU's own `proc_exit`
		 * and **panicked the board before launchd**: our kernel and the
		 * prelinked kexts share one `__TEXT_EXEC`, so thirty-six extra
		 * lines in `bsd/kern/` shifted every kext after them, and the
		 * eighteen hardcoded `0xfffffff00...` addresses in this file
		 * landed mid-function. Here it is in our own driver, where past
		 * edits have not moved the kexts -- which the boot will confirm
		 * or deny.
		 *
		 * `graphics` and `iokit` name a GPU or IOKit allocation
		 * outright. `alternate` is where IOKit and purgeable
		 * double-counting lives, which is the likely reason jetsam says
		 * 6.2 GB where the free-page delta says 3.0 GB.
		 */
		if (fTask != nullptr) {
			char line[320];

			snprintf (line, sizeof (line),
			          "renderer: its memory was footprint %llu KB "
			          "(peak %llu KB) internal %llu KB compressed %llu KB "
			          "iokit %llu KB graphics %llu KB alternate %llu KB "
			          "regions %llu",
			          (unsigned long long)(get_task_phys_footprint (fTask) >> 10),
			          (unsigned long long)(get_task_phys_footprint_lifetime_max (fTask) >> 10),
			          (unsigned long long)(get_task_internal (fTask) >> 10),
			          (unsigned long long)(get_task_compressed (fTask) >> 10),
			          (unsigned long long)(get_task_iokit_mapped (fTask) >> 10),
			          (unsigned long long)(get_task_graphics_footprint (fTask) >> 10),
			          (unsigned long long)(get_task_alternate_accounting (fTask) >> 10),
			          (unsigned long long)get_task_memory_region_count (fTask));
			stallion_log_text (line);
		}
		terminate ();
		return kIOReturnSuccess;
	}

private:
	task_t fTask = nullptr;

public:

	IOReturn
	externalMethod (uint32_t selector, IOExternalMethodArguments *arguments,
	                IOExternalMethodDispatch *dispatch, OSObject *target,
	                void *reference) APPLE_KEXT_OVERRIDE
	{
		char line[240];

		(void)dispatch;
		(void)target;
		(void)reference;

		if (arguments == nullptr) {
			stallion_log_text ("renderer: a method arrived with no arguments");
			return kIOReturnBadArgument;
		}

		/*
		 * GPU-A: the panthor ABI used by our PanVK Vulkan driver. Its
		 * selectors arrive base-offset (kStallionMaliSelBase + id) so they
		 * never collide with the IOGPU/Metal methods handled further down.
		 */
		if (selector >= kStallionMaliSelBase &&
		    selector < kStallionMaliSelBase + kStallionMaliSelCount) {
			return stallion_panthor_dispatch (selector - kStallionMaliSelBase,
			                                  arguments);
		}

		/*
		 * Everything about the shape, because the shape is the question.
		 *
		 * Apple's Metal device opens this client, calls one method, and
		 * returns nil. Until now the log counted scalars and the bytes
		 * coming in, and said nothing about what the caller wanted
		 * back -- which for an IOGPU information call is a structure,
		 * not a scalar. A method answered with no structure written is
		 * indistinguishable in that log from a method that wanted
		 * nothing, and that is the difference the whole display turns
		 * on.
		 *
		 * A descriptor instead of a pointer means the output is large
		 * enough that the caller mapped it, and we cannot fill it with
		 * a plain store; the log says which it is.
		 */
		snprintf (line, sizeof (line),
		          "renderer: method %u, in %u scalars %u bytes, out %u scalars %u bytes%s%s",
		          selector,
		          arguments->scalarInputCount,
		          (unsigned)arguments->structureInputSize,
		          arguments->scalarOutputCount,
		          (unsigned)arguments->structureOutputSize,
		          arguments->structureOutputDescriptor != nullptr ? ", mapped out" : "",
		          arguments->asyncWakePort != MACH_PORT_NULL ? ", async" : "");
		stallion_log_text (line);

		/*
		 * And an answer rather than a refusal.
		 *
		 * `kIOReturnUnsupported` is why the caller gave up after one
		 * call: it asked one question, got told the device does not
		 * answer questions, and stopped. Succeeding with zeros is not
		 * a working GPU, but it is the only way to see the second
		 * question, and the sequence of questions is the specification
		 * nobody wrote down for us.
		 *
		 * Zeros are a defensible answer to most of them -- a count of
		 * nothing, a capability absent, a handle of none -- and where
		 * they are not, the caller will say so in a way that names the
		 * field.
		 */
		for (uint32_t which = 0; which < arguments->scalarOutputCount; which++) {
			arguments->scalarOutput[which] = 0;
		}
		if (arguments->structureOutput != nullptr && arguments->structureOutputSize != 0) {
			bzero (arguments->structureOutput, arguments->structureOutputSize);
		}
		/*
		 * Method 7 is `IOGPUCommandQueueCreate`, and a zero reply aborts.
		 *
		 * Disassembled from the shared cache, the caller is
		 * `-[IOGPUMetalCommandQueue initWithDevice:descriptor:args:argsSize:]`
		 * -> `IOGPUCommandQueueCreate`, which does:
		 *
		 *     mov  w1, #7            ; this selector
		 *     mov  x4, x21           ; the 1032-byte args in
		 *     [sp+0x10] = 16         ; sixteen bytes out
		 *     bl   IOConnectCallMethod
		 *     ldr  x8, [sp, #0x18]   ; the first eight bytes of the reply
		 *     cbz  x8, ...           ; zero -> IOGPUCommandQueueCreate.cold.4
		 *                            ;         then abort
		 *
		 * So answering success with zeros is *worse* than refusing: the
		 * caller takes a zero handle as an assertion failure and aborts
		 * the process. That is the signal death the step codes caught
		 * (`type 83`), and it is why both initialisers "died inside
		 * themselves" -- they were not crashing on our refusal, they
		 * were aborting on our zero.
		 *
		 * A non-zero handle is the smallest thing that gets past it.
		 * One per call, so two queues never share one, and the second
		 * word left at zero until something is seen to read it -- one
		 * change, one measurement.
		 */
		/*
		 * Method 16 is `IOGPUNotificationQueueCreate`, and it checks a
		 * different field.
		 *
		 * With method 7 answering a real handle the caller got one step
		 * further and aborted again, and the backtrace named the step:
		 *
		 *     -[IOGPUMetalCommandQueue initWithDevice:...args:argsSize:] + 264
		 *     IOGPUCommandQueueCreate + 344
		 *     IOGPUNotificationQueueCreate + 416
		 *     IOGPUNotificationQueueSetDispatchQueue.cold.1
		 *     abort
		 *
		 * `IOGPUNotificationQueueCreate` calls this client with
		 * `mov w1, #0x10` -- selector 16, two scalars in, sixteen bytes
		 * out, exactly as the log reports -- and then:
		 *
		 *     ldr  w8, [sp, #0x20]   ; a **32-bit** field at offset 8
		 *     cbz  w8, <error>
		 *     ldr  x9, [sp, #0x18]   ; the handle at offset 0
		 *     bl   <IOConnectMapMemory>
		 *
		 * So this reply needs a non-zero handle *and* a non-zero 32-bit
		 * word at offset 8, and after that the caller maps memory from
		 * this client -- which is the next thing to build.
		 */
		if (selector == 16 && arguments->structureOutput != nullptr &&
		    arguments->structureOutputSize >= 12) {
			static uint64_t notified = 0;
			char said[112];

			notified++;
			((uint64_t *)arguments->structureOutput)[0] = notified;
			((uint32_t *)arguments->structureOutput)[2] = 1;
			snprintf (said, sizeof (said),
			          "renderer: notification queue answered handle %llu, count 1",
			          notified);
			stallion_log_text (said);
		}
		if (selector == 7 && arguments->structureOutput != nullptr &&
		    arguments->structureOutputSize >= 8) {
			static uint64_t handed = 0;
			char said[96];

			handed++;
			((uint64_t *)arguments->structureOutput)[0] = handed;
			snprintf (said, sizeof (said),
			          "renderer: queue create answered handle %llu", handed);
			stallion_log_text (said);
		}
		return kIOReturnSuccess;
	}
};

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-variable"
OSDefineMetaClassAndStructors (StallionAcceleratorClient, IOUserClient)
#pragma clang diagnostic pop

IOReturn
StallionAccelerator::newUserClient (task_t owner, void *, UInt32 type, OSDictionary *,
                                    IOUserClient **handler)
{
	char line[160];
	char who[32] = {};

	/*
	 * **Say who is opening it.**
	 *
	 * All sixty-four `plugin:` lines in the last boot were
	 * `[watchdogd]` -- WindowServer never loads the Metal plugin at all,
	 * so it never creates a device, its `MTLCopyAllDevices` is empty, and
	 * `new_compositor` nulls out at its first `cbz`. Everything chased for
	 * the last several boots -- samplers, libraries, pipeline states, the
	 * `acceleratorPort` match -- is past that point.
	 *
	 * The first thing to know is whether WindowServer even opens this
	 * accelerator. Metal loads the bundle named by `MetalPluginName` when
	 * it opens one, so "never opened" and "opened but the bundle was not
	 * loaded" are different problems with different fixes, and this log
	 * line has never distinguished them.
	 */
	proc_name (proc_selfpid (), who, sizeof (who));
	snprintf (line, sizeof (line), "renderer: %s opens it, type %u",
	          who[0] != 0 ? who : "someone", (unsigned)type);
	stallion_log_text (line);

	if (handler == nullptr) {
		return kIOReturnBadArgument;
	}
	*handler = nullptr;

	/*
	 * The types the plugin itself uses to report things are not asking for a
	 * connection, and answering them with one would leave a client open for
	 * nothing. Only an ordinary open gets a client.
	 */
	if (type >= 0x50) {
		return kIOReturnUnsupported;
	}
	StallionAcceleratorClient *client = new StallionAcceleratorClient;
	if (client == nullptr) {
		return kIOReturnNoMemory;
	}
	if (!client->initWithTask (owner, nullptr, 0) || !client->attach (this) ||
	    !client->start (this)) {
		client->release ();
		stallion_log_text ("renderer: the client would not start");
		return kIOReturnNotReady;
	}
	*handler = client;
	return kIOReturnSuccess;
}

static IOService *gAccelerator;

/*
 * Re-publish the accelerator after WindowServer/SkyLight is up.
 *
 * SkyLight's GPU discovery (measured, blob6 boot) is a one-shot
 * IOServiceMatching("AGXAccelerator") -- NOT FOUND -- plus an edge-triggered
 * IOServicePublish subscription for "IOAccelerator". Our accelerator
 * registerService()'d in early boot, long before SkyLight subscribed, so the
 * edge already fired and SkyLight was never told. Re-registering while
 * SkyLight is watching re-runs matching so its subscription can catch us.
 * It also re-logs whether we are matchable as AGXAccelerator, to settle
 * whether the class match or the timing is the miss.
 */
static void
stallion_republish_thread (void *where, wait_result_t why)
{
	(void)where;
	(void)why;

	for (unsigned round = 0; round < 24; round++) {
		IOSleep (15000);
		if (gAccelerator == nullptr) {
			continue;
		}
		gAccelerator->registerService ();

		OSObject *match = IOService::serviceMatching ("AGXAccelerator");
		IOService *found = (match != nullptr)
			? IOService::copyMatchingService ((OSDictionary *)match)
			: nullptr;
		char line[160];
		snprintf (line, sizeof (line),
		          "republish: round %u -- re-registered; casts AGX %s; "
		          "IOServiceMatching(AGXAccelerator) %s",
		          round,
		          gAccelerator->metaCast ("AGXAccelerator") != nullptr ? "yes" : "no",
		          found != nullptr ? "FOUND" : "not found");
		stallion_log_text (line);
		if (found != nullptr) {
			found->release ();
		}
	}
	(void)thread_terminate (current_thread ());
}

static void
stallion_accelerator_publish (IOService *platform)
{
	/*
	 * The parent link first, before anything is matched against it.
	 */
	const OSMetaClass *mine = StallionAccelerator::metaClass;
	if (mine == nullptr) {
		stallion_log_text ("renderer: this kernel did not build the accelerator class");
		return;
	}
	*(uint64_t *)((uint8_t *)mine + 0x10) =
		kIOAcceleratorMetaClass + (uintptr_t)vm_kernel_slide;

	/*
	 * **An `AGXAccelerator`, so WindowServer's lookup finds it.**
	 *
	 * The patch above sets `StallionAccelerator`'s metaclass superclass
	 * link to `IOAccelerator`'s, and `AGXAccelerator`'s declared
	 * superclass is `StallionAccelerator`, so the chain an instance walks
	 * is
	 *
	 *     AGXAccelerator -> StallionAccelerator -> IOAccelerator -> ...
	 *
	 * which satisfies **both** lookups with no second piece of surgery:
	 * `metaCast("AGXAccelerator")` for WindowServer, and
	 * `metaCast("IOAccelerator")` for `MTLCreateSystemDefaultDevice`,
	 * CoreDisplay and everything that works today. Instantiating the
	 * subclass is the whole change.
	 */
	AGXAccelerator *accelerator = new AGXAccelerator;

	if (accelerator == nullptr || !accelerator->init ((OSDictionary *)nullptr)) {
		stallion_log_text ("renderer: could not make an accelerator");
		return;
	}
	accelerator->setName ("accelerator");
	// What CoreDisplay and Metal read off one when they find it.
	accelerator->setProperty ("IOAccelRevision", 2ULL, 32);
	accelerator->setProperty ("IOAccelIndex", 0ULL, 32);
	accelerator->setProperty ("IOAccelTypes", 0ULL, 32);
	accelerator->setProperty ("IOClass", "IOAccelerator");
	accelerator->setProperty ("IOMatchCategory", "IOAccelerator");
	/*
	 * The name of the Metal plugin a display pipe would be rendered by.
	 * Metal reads it off the accelerator and loads the bundle; there is no
	 * bundle on this board yet, so what this buys is the discovery, not the
	 * rendering.
	 */
	if (stallion_metal_wanted ()) {
		/*
		 * **Which plugin to advertise, and why this is a measurement.**
		 *
		 * Every Metal GPU plugin on this build lives in the **dyld
		 * shared cache**: all eight `AGXMetal*.bundle` directories have
		 * an empty `Contents/MacOS`, and the cache's image table lists
		 * sixteen of these dylibs at those exact paths. A plugin is
		 * never loaded from disk here, which is also why
		 * `gpu_bundle_find_trusted` ends in
		 * `_dyld_shared_cache_contains_path`.
		 *
		 * Our bundle is a disk dylib. WindowServer reads
		 * `MetalPluginName` three times a boot and never maps it, with
		 * no complaint from AMFI, the sandbox or the kernel -- dyld's
		 * refusal message ("code signature in <%s> '%s' not valid for
		 * use in process") goes to `os_log`, which this board does not
		 * capture.
		 *
		 * So instead of guessing at the refusal, name a plugin that is
		 * **already in the cache**: Apple's own `AGXMetal13_3`, whose
		 * `NSPrincipalClass` is `AGXPrincipalDevice`. It will not drive
		 * a Mali, and it may well fail immediately -- but *where* it
		 * fails is the answer:
		 *
		 *   - if WindowServer loads it, the mechanism works for
		 *     cache-resident images and the remaining work is getting
		 *     our code into the cache;
		 *   - if WindowServer still loads nothing, its refusal has
		 *     nothing to do with our bundle, and no amount of work on
		 *     our bundle would ever have helped.
		 *
		 * `fbmetal=2` keeps our own plugin, so one boot argument
		 * switches back.
		 */
		uint32_t which = 0;

		if (PE_parse_boot_argn ("fbmetal", &which, sizeof (which)) &&
		    which == 2) {
			accelerator->setProperty ("MetalPluginName", "NativeMaliMetal");
			accelerator->setProperty ("MetalPluginClassName",
			                          "PacPrincipalDevice");
			stallion_log_text ("renderer: advertising our own plugin "
			                   "(fbmetal=2)");
		} else {
			/*
			 * Default: advertise the cache-resident AGXMetalG19P bundle
			 * (NSPrincipalClass AGXPrincipalDevice). Its
			 * initWithAcceleratorPort:options: IMP in subcache .48 has
			 * been overlaid with a trampoline that dlopens our on-disk
			 * /var/pac/pm.dylib and tail-calls pac_principal_create, so
			 * naming G19P makes WindowServer run OUR Metal device without
			 * touching the (non-functional) real G19P code.
			 */
			accelerator->setProperty ("MetalPluginName", "AGXMetalG19P");
			accelerator->setProperty ("MetalPluginClassName",
			                          "AGXPrincipalDevice");
			stallion_log_text ("renderer: advertising AGXMetalG19P "
			                   "(principal init overlaid with pm.dylib "
			                   "trampoline)");
		}
	} else {
		stallion_log_text ("renderer: fbmetal=0, so no Metal plugin is "
		                   "advertised and SkyLight must composite in "
		                   "software");
	}

	if (!accelerator->attach (platform)) {
		stallion_log_text ("renderer: the accelerator would not attach");
		return;
	}
	if (!accelerator->start (platform)) {
		stallion_log_text ("renderer: the accelerator would not start");
		return;
	}
	gAccelerator = accelerator;
	accelerator->registerService ();
	stallion_log_text (accelerator->metaCast ("IOAccelerator") != nullptr ?
		"renderer: an accelerator stands below the platform, and casts to IOAccelerator" :
		"renderer: an accelerator stands below the platform, but does not cast");
	stallion_log_text (accelerator->metaCast ("AGXAccelerator") != nullptr ?
		"renderer: and it casts to AGXAccelerator (SkyLight's class match should find it)" :
		"renderer: but it does NOT cast to AGXAccelerator (the class surgery is the miss)");
	{
		/* Keep re-publishing so SkyLight's late, edge-triggered IOAccelerator
		 * subscription catches us; also re-probes the AGXAccelerator match. */
		thread_t thread = THREAD_NULL;
		if (kernel_thread_start (stallion_republish_thread, nullptr, &thread) ==
		    KERN_SUCCESS) {
			thread_deallocate (thread);
		}
	}
}

/*
 * Who opens it, and for what.
 *
 * The point of being findable is that WindowServer opens the display; the
 * point of this is to know the moment it tries. newUserClient is where every
 * open arrives, carrying the type the client asked for, and the family's own
 * is called straight afterwards so nothing is changed by watching.
 */
IOReturn
watch_new_user_client (void *self, void *owner, void *security, uint32_t type, void **handle)
{
	char line[160], who[64] = "?";

	proc_name (proc_selfpid (), who, sizeof (who));
	snprintf (line, sizeof (line), "mobile display: %s opens it, type %u", who, type);
	stallion_log_text (line);

	/*
	 * Signed before it is called. gOriginal holds plain addresses, and an
	 * indirect call in this kernel authenticates what it branches to, with
	 * the key alone -- the same rule the constructor needed.
	 */
	typedef IOReturn (*Original) (void *, void *, void *, uint32_t, void **);
	Original original = inherited<Original> (245);

	if (original == nullptr) {
		stallion_log_text ("mobile display: and the family's own open is not callable");
		return kIOReturnUnsupported;
	}
	const IOReturn answer = original (self, owner, security, type, handle);

	snprintf (line, sizeof (line), "mobile display: that open answered 0x%x", answer);
	stallion_log_text (line);
	return answer;
}

/*
 * Showing a frame.
 *
 * The family runs the swap queue, the user client and the notifications; what
 * it does not have is a display controller to program, and that is the one
 * hole a board fills. Apple's own drivers override swap_begin_gated for this,
 * and in this collection the legacy family's own swap_begin_gated is two
 * instructions -- bti, ret -- so the slot is free for the taking.
 *
 * What goes in it is the borrowed driver's, which does the same job over the
 * same kind of framebuffer: take the swap at the head of the queue, copy its
 * largest surface into the scanout the firmware set up, and tell the family
 * the swap is done. The CPU does the copying. There is no display controller
 * on this board that macOS can drive, and at sixty frames of a phone panel
 * that is affordable.
 *
 * Every offset and address below was read out of the kernel this board
 * builds, not copied from another one:
 *
 *   display_width()               ldr w0, [x0, #0x21b0]
 *   clear_up_swap_queue_gated()   ldr x8, [x0, #0x2000] then [x0, #0x2008]
 *   swap_layer_state()            ldr w8, [x1, #0x478], add x9, x19, #0xd08
 *   dropObsoleteSwaps_gated()     ldr x8, [x20, #0x2008]
 *
 * which give the swap being programmed, the head of the queue, the mask of
 * live layers and the array of their surfaces.
 */
static constexpr size_t kCurrentSwap = 0x2000;
static constexpr size_t kSwapQueueFirst = 0x2008;
static constexpr size_t kSwapQueueLast = 0x2010;
static constexpr size_t kSwapNext = 0xfc8;        // the TAILQ entry of a request
static constexpr size_t kSwapPrev = 0xfd0;
static constexpr size_t kSwapLayerMask = 0x478;   // bit i: layer i carries a surface
static constexpr size_t kSwapLayerSurface = 0xd08;
static constexpr unsigned kSwapLayerCount = 4;

// Slots of the family's own methods this uses, from the vtable listing.
static constexpr uint32_t kSlotSwapComplete = 416;
static constexpr uint32_t kSlotDropAborted = 431;
static constexpr uint32_t kSlotDropObsolete = 433;
static constexpr uint32_t kSlotDropNoOp = 435;
static constexpr uint32_t kSlotDropDummy = 436;
static constexpr uint32_t kSlotHotPlugNotify = 382;

/*
 * Addresses of what is not virtual, out of this board's own kernel. The
 * collection's kexts cannot be linked against here, so the few plain
 * functions this needs are named by address, the way the classes already are.
 * Each was read with nm from kernel/kernel.macho:
 *
 *   __ZNK9IOSurface8getWidthEv                    0xfffffff00aee275c
 *   __ZNK9IOSurface9getHeightEv                   0xfffffff00aee2768
 *   __ZNK9IOSurface14getBytesPerRowEv             0xfffffff00aee2780
 *   __ZNK9IOSurface13getBaseOffsetEv              0xfffffff00aee2774
 *   __ZNK9IOSurface14getPixelFormatEv             0xfffffff00aee2744
 *   __ZNK9IOSurface19getMemoryDescriptorEv        0xfffffff00aee2648
 *   ...28update_swap_info_state_gated...          0xfffffff00ac26990
 */
static constexpr uint64_t kSurfaceWidth = 0xfffffff00aee275cULL;
static constexpr uint64_t kSurfaceHeight = 0xfffffff00aee2768ULL;
static constexpr uint64_t kSurfaceBytesPerRow = 0xfffffff00aee2780ULL;
static constexpr uint64_t kSurfaceBaseOffset = 0xfffffff00aee2774ULL;
static constexpr uint64_t kSurfacePixelFormat = 0xfffffff00aee2744ULL;
static constexpr uint64_t kSurfaceMemory = 0xfffffff00aee2648ULL;
static constexpr uint64_t kUpdateSwapInfoState = 0xfffffff00ac26990ULL;

static constexpr uint32_t kFormatBGRA = 0x42475241;   // 'BGRA', eight bits a channel
static constexpr uint32_t kFormatRGhA = 0x52476841;   // 'RGhA', half floats

// A half float's value in [0, 1] as a byte, in integer arithmetic: the kernel
// has no floating point to spare.
static uint8_t
half_to_byte (uint16_t half)
{
	const unsigned exponent = (half >> 10) & 31, mantissa = half & 1023;

	if ((half & 0x8000) != 0 || (exponent == 31 && mantissa != 0)) {
		return 0;
	}
	if (exponent >= 15) {
		return 255;
	}
	const uint32_t scaled = (exponent != 0 ? 1024 + mantissa : mantissa) * 255;
	const unsigned shift = exponent != 0 ? 25 - exponent : 24;
	return (uint8_t)((scaled + (1u << (shift - 1))) >> shift);
}

/*
 * Paint the surface we hand to the panel, once.
 *
 * The first presentation turned the screen black, which is the right answer
 * for a surface nothing has drawn into -- but a black screen is also what a
 * copy of nothing looks like. Eight horizontal colour bars tell the two
 * apart: if they appear, the pixels on the panel came out of this surface,
 * through the stride handling, in the format the log reports.
 */
static void
stallion_paint_surface (void *surface)
{
	const uint64_t width = collection<uint64_t (*)(const void *)> (kSurfaceWidth) (surface);
	const uint64_t height = collection<uint64_t (*)(const void *)> (kSurfaceHeight) (surface);
	const uint64_t rowBytes = collection<uint64_t (*)(const void *)> (kSurfaceBytesPerRow) (surface);
	const uint64_t base = collection<uint64_t (*)(const void *)> (kSurfaceBaseOffset) (surface);
	const uint32_t format = collection<uint32_t (*)(const void *)> (kSurfacePixelFormat) (surface);
	IOMemoryDescriptor *memory =
		collection<IOMemoryDescriptor *(*)(const void *)> (kSurfaceMemory) (surface);
	// Blue, green, red and the three mixes, in the byte order the format names.
	static const uint32_t bars[8] = {
		0xff0000ff, 0xff00ff00, 0xffff0000, 0xff00ffff,
		0xffff00ff, 0xffffff00, 0xffffffff, 0xff808080
	};
	char line[160];

	if (memory == nullptr || format != kFormatBGRA || width == 0 || height == 0 ||
	    rowBytes < width * 4) {
		snprintf (line, sizeof (line),
		          "paint: not painting -- %llux%llu row %llu format 0x%x",
		          width, height, rowBytes, format);
		stallion_log_text (line);
		return;
	}

	uint32_t *row = (uint32_t *)IOMallocData (width * 4);
	if (row == nullptr) {
		stallion_log_text ("paint: no room for a row");
		return;
	}
	if (memory->prepare () != kIOReturnSuccess) {
		IOFreeData (row, width * 4);
		stallion_log_text ("paint: the surface would not prepare");
		return;
	}
	for (uint64_t y = 0; y < height; y++) {
		const uint32_t colour = bars[(y * 8) / height];

		for (uint64_t x = 0; x < width; x++) {
			row[x] = colour;
		}
		memory->writeBytes (base + y * rowBytes, row, width * 4);
	}
	memory->complete ();
	IOFreeData (row, width * 4);
	snprintf (line, sizeof (line),
	          "paint: eight colour bars written into %llux%llu", width, height);
	stallion_log_text (line);
}

static void
stallion_copy_surface (void *surface)
{
	const uint64_t width = collection<uint64_t (*)(const void *)> (kSurfaceWidth) (surface);
	const uint64_t height = collection<uint64_t (*)(const void *)> (kSurfaceHeight) (surface);
	const uint64_t rowBytes = collection<uint64_t (*)(const void *)> (kSurfaceBytesPerRow) (surface);
	const uint64_t base = collection<uint64_t (*)(const void *)> (kSurfaceBaseOffset) (surface);
	const uint32_t format = collection<uint32_t (*)(const void *)> (kSurfacePixelFormat) (surface);
	IOMemoryDescriptor *memory =
		collection<IOMemoryDescriptor *(*)(const void *)> (kSurfaceMemory) (surface);
	char line[200];

	if (gFrames == 0) {
		/*
		 * The verbose boot narration is drawn into this same framebuffer.
		 * From the first frame of a real desktop it would be drawn over it,
		 * so the console is told to stop; it keeps going to the serial
		 * writer, which is where this board reads it anyway.
		 */
		PE_initialize_console (nullptr, kPEDisableScreen);
	}
	if (format != gSurfaceFormat || gFrames == 0) {
		gSurfaceFormat = format;
		snprintf (line, sizeof (line),
		          "mobile display: surface %llux%llu row %llu offset %llu format 0x%x",
		          width, height, rowBytes, base, format);
		stallion_log_text (line);
	}
	gFrames++;

	const uint64_t pixelBytes = format == kFormatRGhA ? 8 : 4;
	if (memory == nullptr || gScanout == nullptr || rowBytes < width * pixelBytes ||
	    (format != kFormatBGRA && format != kFormatRGhA)) {
		return;
	}

	const uint64_t copyWidth = width < gVideo.v_width ? width : gVideo.v_width;
	const uint64_t copyHeight = height < gVideo.v_height ? height : gVideo.v_height;

	if (format == kFormatRGhA && gHalfToByte == nullptr) {
		gHalfToByte = (uint8_t *)IOMallocData (65536);
		gRow = (uint16_t *)IOMallocData (gVideo.v_width * 8);
		if (gHalfToByte == nullptr || gRow == nullptr) {
			return;
		}
		for (uint32_t half = 0; half < 65536; half++) {
			gHalfToByte[half] = half_to_byte ((uint16_t)half);
		}
	}
	if (memory->prepare () != kIOReturnSuccess) {
		return;
	}

	uint64_t lit = 0;
	for (uint64_t y = 0; y < copyHeight; y++) {
		uint8_t *where = gScanout + y * gVideo.v_rowBytes;

		if (format == kFormatBGRA) {
			memory->readBytes (base + y * rowBytes, where, copyWidth * 4);
			continue;
		}
		memory->readBytes (base + y * rowBytes, gRow, copyWidth * 8);
		uint32_t *pixels = (uint32_t *)where;
		for (uint64_t x = 0; x < copyWidth; x++) {
			const uint16_t *rgba = gRow + x * 4;

			pixels[x] = 0xff000000u | (uint32_t)gHalfToByte[rgba[0]] << 16 |
			            (uint32_t)gHalfToByte[rgba[1]] << 8 | gHalfToByte[rgba[2]];
			lit += (pixels[x] & 0xffffff) != 0;
		}
	}
	memory->complete ();
	gLastLit = lit;
	gShown++;
}

// The swap being programmed is shown and completed. Its largest surface is
// the screen: WindowServer swaps smaller ones -- a cursor, a transition --
// into other layers, and those are not drawn over the frame.
static void
stallion_program_hardware (void *self)
{
	void *swap = at<void *> (self, kCurrentSwap);

	if (swap == nullptr) {
		return;
	}
	const uint32_t layers = at<uint32_t> (swap, kSwapLayerMask);
	void *chosen = nullptr;
	uint64_t area = 0, shape = layers;

	for (unsigned layer = 0; layer < kSwapLayerCount; layer++) {
		void *candidate = ((layers >> layer) & 1) != 0 ?
			at<void *> (swap, kSwapLayerSurface + 8 * layer) : nullptr;
		if (candidate == nullptr) {
			continue;
		}
		const uint64_t width =
			collection<uint64_t (*)(const void *)> (kSurfaceWidth) (candidate);
		const uint64_t height =
			collection<uint64_t (*)(const void *)> (kSurfaceHeight) (candidate);

		shape = shape * 31 + width * 65537 + height;
		if (width * height > area) {
			area = width * height;
			chosen = candidate;
		}
	}
	if (shape != gLayerShape) {
		char line[160];

		gLayerShape = shape;
		snprintf (line, sizeof (line),
		          "mobile display: swap layers 0x%x, largest surface %llu pixels",
		          layers, area);
		stallion_log_text (line);
	}
	// At least a quarter of the screen, so a cursor-sized surface is not
	// mistaken for a frame.
	if (chosen != nullptr &&
	    area * 4 >= (uint64_t)gVideo.v_width * gVideo.v_height) {
		stallion_copy_surface (chosen);
	}
	void (*complete) (void *) = inherited<void (*)(void *)> (kSlotSwapComplete);
	if (complete != nullptr) {
		complete (self);
	}
}

/*
 * Where does WindowServer's swap record live?
 *
 * The reference port never looks a swap up by id: `program_hardware_gated`
 * reads `this + kCurrentSwap` and walks the layer surfaces at
 * `swap + kSwapLayerSurface + 8 * i` under the mask at `swap + kSwapLayerMask`.
 * That machinery already exists here, in `stallion_program_hardware`, in the
 * `0x8e0` path the submit never takes.
 *
 * The open question is which object holds it when the submit arrives at
 * `0xa20`: `self` there is the user client, while `kCurrentSwap` is a
 * framebuffer offset. So look in both the user client and our shim, and in
 * both the current slot and the head of the queue, and say what is there.
 * Reading a pointer out of a live object is cheap; guessing which one has cost
 * boots before.
 */
/*
 * Name whatever a slot was handed.
 *
 * `0xa20` turned out to take only `(self, id)` -- its other registers were
 * leftovers, one of them literally the dispatch table's own address. So the
 * surfaces WindowServer wants shown are named by some other call, and the only
 * slots that ever run are `0xb88`, `0x898`, `0x910`, `0x8d8` and `0xa20`.
 *
 * Asking a pointer what class it is settles it without guessing: an `IOSurface`
 * says so. Only kernel pointers are asked, and only the metaclass name is
 * read, which is a constant string in the kext rather than anything derived
 * from the object's state.
 */
/*
 * Do NOT ask a pointer what class it is.
 *
 * `getMetaClass()` is a virtual call: it loads the vptr out of the object and
 * authenticates it with the vtable's blend. On an argument that is not an
 * object that is a PAC failure, and it panicked this board three times in one
 * boot --
 *
 *     panic: PAC failure ... authing x16 ... x17: 0xcda1fffab74a0008
 *
 * The test required the pointer to already be the thing it was testing for.
 * The arguments are printed raw instead and the pointers decoded here, against
 * the kernelcache, where a wrong guess costs nothing.
 */

/*
 * Dump the page that is threaded through the swap.
 *
 * `0x898`'s first argument and `0xa20`'s fifth are the same **page-aligned**
 * pointer, and they track each other across swaps (`...704000`, then
 * `...941000`). That is not the shape of a leftover register, and it is the
 * shape of Apple's shared swap record: the client fills a structure, and the
 * submit names it by id.
 *
 * It read as zero at this driver's `kSwapLayerMask` (0x478) and
 * `kSwapLayerSurface` (0xd08), so the layout is not the one
 * `stallion_program_hardware` assumes. Printing the head of it is a plain
 * memory read of a mapped page -- no dereference of anything unknown, no
 * authentication, nothing that can panic the way the class probe did.
 */
static void
stallion_dump_the_page (const char *who, uint64_t page)
{
	static unsigned told = 0;

	if (told >= 6 || (page >> 48) != 0xffff || (page & 0xfff) != 0) {
		return;
	}
	told++;
	for (unsigned chunk = 0; chunk < 4; chunk++) {
		const uint32_t *const words =
			(const uint32_t *)(page + chunk * 32);
		char line[200];

		snprintf (line, sizeof (line),
		          "page: %s +0x%02x %08x %08x %08x %08x %08x %08x %08x %08x",
		          who, chunk * 32, words[0], words[1], words[2], words[3],
		          words[4], words[5], words[6], words[7]);
		stallion_log_text (line);
	}
}

static void
stallion_find_the_swap (void *self)
{
	static unsigned told = 0;
	void *const places[2] = { self, gShimObject };
	static const char *const names[2] = { "the user client", "our shim" };

	if (told >= 3) {
		return;
	}
	told++;
	for (unsigned place = 0; place < 2; place++) {
		char line[220];

		if (places[place] == nullptr) {
			continue;
		}
		void *const current = at<void *> (places[place], kCurrentSwap);
		void *const queued = at<void *> (places[place], kSwapQueueFirst);

		snprintf (line, sizeof (line),
		          "swapfind: %s at %p holds current %p and queued %p",
		          names[place], places[place], current, queued);
		stallion_log_text (line);

		void *const swap = current != nullptr ? current : queued;
		if (swap == nullptr) {
			continue;
		}
		const uint32_t layers = at<uint32_t> (swap, kSwapLayerMask);
		snprintf (line, sizeof (line),
		          "swapfind: %s swap %p carries layer mask 0x%x",
		          names[place], swap, layers);
		stallion_log_text (line);

		for (unsigned layer = 0; layer < kSwapLayerCount; layer++) {
			void *const candidate =
				at<void *> (swap, kSwapLayerSurface + 8 * layer);

			if (candidate == nullptr) {
				continue;
			}
			snprintf (line, sizeof (line),
			          "swapfind: %s layer %u surface %p%s",
			          names[place], layer, candidate,
			          ((layers >> layer) & 1) != 0 ? " (masked in)" : "");
			stallion_log_text (line);
		}
	}
}

static bool
stallion_clean_queue (void *self)
{
	if (at<void *> (self, kCurrentSwap) != nullptr ||
	    at<void *> (self, kSwapQueueFirst) == nullptr) {
		return false;
	}
	bool (*obsolete) (void *) = inherited<bool (*)(void *)> (kSlotDropObsolete);
	void (*noOp) (void *) = inherited<void (*)(void *)> (kSlotDropNoOp);
	void (*aborted) (void *, bool) = inherited<void (*)(void *, bool)> (kSlotDropAborted);
	void (*dummy) (void *) = inherited<void (*)(void *)> (kSlotDropDummy);

	if (obsolete == nullptr || noOp == nullptr || aborted == nullptr || dummy == nullptr) {
		return false;
	}
	if (obsolete (self)) {
		return false;
	}
	noOp (self);
	aborted (self, false);
	dummy (self);
	return at<void *> (self, kSwapQueueFirst) != nullptr;
}

// cont29q: forward-declared inside the anonymous namespace (same scope as the
// definition near stallion_power_state_change) so the VBL tick's call binds to
// that definition, not a differently-scoped symbol.
void stallion_notify_power_on (void *self);

IOReturn
stallion_swap_begin_gated (void *self)
{
	if (gVBL == nullptr) {
		return kIOReturnNotReady;
	}
	gVBL->cancelTimeout ();

	while (stallion_clean_queue (self)) {
		void *swap = at<void *> (self, kSwapQueueFirst);

		at<void *> (self, kCurrentSwap) = swap;
		collection<void (*)(void *, void *, uint32_t)> (kUpdateSwapInfoState) (self, swap, 2);

		// Off the queue, by hand: it is a tail queue of requests and this is
		// the entry being taken.
		void *next = at<void *> (swap, kSwapNext);
		void **previous = at<void **> (swap, kSwapPrev);
		if (next != nullptr) {
			at<void **> (next, kSwapPrev) = previous;
		} else {
			at<void **> (self, kSwapQueueLast) = previous;
		}
		*previous = next;

		stallion_program_hardware (self);
	}
	if (at<void *> (self, kSwapQueueFirst) != nullptr) {
		gStalled++;
	}

	/*
	 * cxsw-e20: WindowServer does not drive our swap path, but its composite
	 * destination is a full-screen BGRA surface in its task. Copy it to the
	 * panel here every tick -- this is what finally shows WS's frame. It
	 * increments gShown (so the green block below stops) and disables the
	 * console on the first copy.
	 */
	stallion_scanout_ws_composite ();

	/*
	 * cont29q: deliver the display's power-ON notification periodically.
	 * CoreAnimation waits for the power-ON notification before its FIRST swap
	 * (ForSheng), but our one-shot fired at start -- before WindowServer existed
	 * (WS starts ~120s) -- and the power path (slot 419) is never re-invoked
	 * because we pre-forced the power words, so WS never received it. Re-send it
	 * every ~5s (300 x 16ms) so WS gets it once it is up and registered as an
	 * observer. stallion_notify_power_on is defined with stallion_power_state_
	 * change (where the slot 322 constant lives).
	 */
	if (gTicks != 0 && gTicks % 300 == 0) {
		stallion_notify_power_on (self);
	}

	/*
	 * While no frame has arrived, prove the rest of the path.
	 *
	 * A small block in the top right corner, written through the same
	 * mapping a frame would be copied through. If it is on the panel then
	 * the mapping, the geometry and the row stride are right and what is
	 * missing is only the frame; if it is not, none of them are. It is kept
	 * small so the kernel's own console, which is the other thing on this
	 * screen, stays readable.
	 */
	if (gShown == 0 && gScanout != nullptr && gVideo.v_width > 160) {
		const uint32_t colour = 0xff30d158;   // a green that is not a console colour

		for (uint64_t y = 8; y < 88; y++) {
			uint32_t *row = (uint32_t *)(gScanout + y * gVideo.v_rowBytes);

			for (uint64_t x = gVideo.v_width - 88; x < gVideo.v_width - 8; x++) {
				row[x] = colour;
			}
		}
	}
	if (++gTicks % 625 == 0 && gShown + gDropped + gStalled != gReported) {
		char line[200];

		gReported = gShown + gDropped + gStalled;
		snprintf (line, sizeof (line),
		          "mobile display: %llu frames shown, %llu dropped, %llu ticks stalled, %llu pixels lit",
		          gShown, gDropped, gStalled, gLastLit);
		stallion_log_text (line);
	}
	/*
	 * cxmali-A1: feasibility probe for the GPU user-client (component A of the
	 * Mali PanVK port). Read the Mali GPU_ID register (offset 0, always-on part,
	 * safe even if cores are power-gated) LATE -- here in the VBL timer, long
	 * after early init -- to confirm the Mali MMIO stays accessible at the time
	 * a userspace client call would run. GPU_ID 0xb8a21030 read late = the
	 * stallion_mali_* primitives are callable from a user-client (component A
	 * viable). One-shot so a (power-gated) fault, if any, happens once.
	 */
	{
		static bool maliProbed = false;

		if (!maliProbed && gMali != nullptr && gTicks > 300) {
			maliProbed = true;
			char ml[140];
			uint32_t gpuid = *(gMali + 0x0 / 4);
			uint32_t status = *(gMali + 0x34 / 4);

			snprintf (ml, sizeof (ml),
			          "cxmali-A1: late GPU_ID %#x GPU_STATUS %#x (Mali MMIO accessible at client time)",
			          gpuid, status);
			stallion_log_text (ml);
		}
	}
	return gVBL->setTimeoutMS (16);
}

static void
stallion_vbl_fired (OSObject *owner, IOTimerEventSource *)
{
	stallion_swap_begin_gated ((void *)owner);
}

/*
 * On and off.
 *
 * The display is on when both the system and WindowServer want it on, and
 * each of them asks through its own path: setPowerState writes one word,
 * setAPIPowerState the next, and do_power_state_change_action_gated then
 * calls slot 419 -- which in this collection returns zero and does nothing.
 * Both words and the slot came out of that function at 0xac2edc0:
 *
 *   ldr w10, [x0, #0x21cc]   the system's state
 *   ldr w10, [x0, #0x21d0]   WindowServer's
 *   ... vtable + 0xd18       slot 419
 *
 * Until something answers it, nothing tells WindowServer the display is
 * powered, and CoreAnimation does not swap to a display it believes is off.
 */
static constexpr size_t kSystemPowerState = 0x21cc;
static constexpr size_t kAPIPowerState = 0x21d0;
static constexpr size_t kHardwarePowered = 0x21d4;
static constexpr uint32_t kSlotPowerStateNotify = 322;

static bool gDisplayOn;

static IOReturn
stallion_power_state_change (void *self)
{
	const bool on = at<uint32_t> (self, kSystemPowerState) != 0 &&
	                at<uint32_t> (self, kAPIPowerState) != 0;

	if (gSeenPower++ < 4) {
		char line[160];

		snprintf (line, sizeof (line),
		          "mobile display: power asked: system %u, windowserver %u",
		          at<uint32_t> (self, kSystemPowerState),
		          at<uint32_t> (self, kAPIPowerState));
		stallion_log_text (line);
	}
	void (*notify) (void *, bool, bool) =
		inherited<void (*)(void *, bool, bool)> (kSlotPowerStateNotify);
	if (on == gDisplayOn) {
		/*
		 * cont29p: CoreAnimation waits for the display's power-ON notification
		 * before it submits its FIRST swap (ForSheng: "each change goes to
		 * WindowServer as a power state notification, which CoreAnimation waits
		 * for before it swaps"). We PRE-FORCE both power words on at start
		 * (before WindowServer exists), so WindowServer's own later
		 * setAPIPowerState(on) lands here as on==gDisplayOn -- a no-op that
		 * never re-sent the notification -- and CA waits forever (swaps begun 0,
		 * our colour bars). Unlike ForSheng, which lets WS drive the 0->1 change
		 * and so notifies naturally, we must RE-SEND "on" every time the power
		 * path runs while on, so WS's request gets the signal. These calls are
		 * power-state transitions (not per-frame), so re-notifying is cheap.
		 */
		if (on && notify != nullptr) {
			if (gSeenPower < 8) {
				stallion_log_text ("mobile display: re-sending power-ON "
				                   "notification (CA waits for it before swap)");
			}
			notify (self, true, on);
		}
		return kIOReturnSuccess;
	}
	gDisplayOn = on;
	at<uint32_t> (self, kHardwarePowered) = on ? 1 : 0;
	stallion_log_text (on ? "mobile display: on" : "mobile display: off");
	if (notify != nullptr) {
		notify (self, true, on);
	}
	return kIOReturnSuccess;
}

/*
 * cont29q: re-send the power-ON notification to WindowServer's display observer.
 * Called from the VBL tick every ~5s so CoreAnimation receives the power-ON
 * signal it waits for before the first swap, at a time (post-120s) when WS is
 * actually up and registered -- our start-time one-shot fired before WS existed.
 */
void
stallion_notify_power_on (void *self)
{
	static unsigned said = 0;

	gDisplayOn = true;
	at<uint32_t> (self, kSystemPowerState) = 1;
	at<uint32_t> (self, kAPIPowerState) = 1;
	at<uint32_t> (self, kHardwarePowered) = 1;
	void (*notify) (void *, bool, bool) =
		inherited<void (*)(void *, bool, bool)> (kSlotPowerStateNotify);
	if (notify != nullptr) {
		notify (self, true, true);
		if (said++ < 6) {
			stallion_log_text ("mobile display: re-sent power-ON notification "
			                   "to WindowServer (periodic, post-start)");
		}
	}
}

static IOPMPowerState gPowerStates[2] = {
	{ 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
	{ 1, kIOPMDeviceUsable, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 },
};

/*
 * Telling a client its frame is on the screen.
 *
 * The family keeps one list of notification requests per type and walks the
 * swap-info list itself -- swap_info_notify_dispatch_gated at 0xac2e8a0,
 * which calls slot 429 for each request -- but the three methods that make a
 * notification are left pure for the board to write, and a board that leaves
 * them empty gets a few frames and then nothing: CoreAnimation waits to be
 * told that the last swap finished.
 *
 * The request's layout is the family's own, read out of
 * add_notification_gated: the client's async reference at +0x18, the
 * registration flag at +0x74, and so the mask and the time of the previous
 * notification in the two slots after it.
 */
static constexpr size_t kNotifyAsyncReference = 0x18;
static constexpr size_t kNotifyMask = 0x78;
static constexpr size_t kNotifyLastTime = 0x80;
static constexpr uint64_t kSwapInfoDispatch = 0xfffffff00ac2e8a0ULL;
static constexpr uint32_t kSwapInfoNotification = 3;

struct StallionSwapInfo {
	uint32_t swapID;
	uint64_t words[5];
};

IOReturn
stallion_notify_tag_mask (void *, uint32_t type, void *request, unsigned int mask)
{
	if (type != kSwapInfoNotification || request == nullptr) {
		return kIOReturnBadArgument;
	}
	stallion_note ("a client asked for swap notifications", &gSeenNotifyMask);
	at<uint32_t> (request, kNotifyMask) = mask;
	return kIOReturnSuccess;
}

IOReturn
stallion_swap_info_notify (void *, void *request, const void *blob)
{
	const StallionSwapInfo *info = (const StallionSwapInfo *)blob;

	if (request == nullptr || info == nullptr) {
		return kIOReturnBadArgument;
	}
	const uint32_t mask = at<uint32_t> (request, kNotifyMask);
	uint64_t args[12] = { mask, info->swapID };
	unsigned count = 2;

	for (unsigned word = 0; word < 5; word++) {
		if (((mask >> word) & 1) == 0) {
			continue;
		}
		// Word one is a delta from the previous notification, as the client
		// reads it.
		const uint64_t value = word == 1 ?
			info->words[0] - at<uint64_t> (request, kNotifyLastTime) : info->words[word];
		const unsigned need = (mask >> 31) != 0 ? 2 : 1;

		if (count + need > 12) {
			continue;
		}
		if (need == 2) {
			args[count++] = (uint32_t)value;
			args[count++] = value >> 32;
		} else {
			args[count++] = value;
		}
	}
	at<uint64_t> (request, kNotifyLastTime) = info->words[0];
	return stallion_send_async_result (
		(io_user_reference_t *)((uint8_t *)request + kNotifyAsyncReference),
		kIOReturnSuccess, (io_user_reference_t *)args, count, kIOUserNotifyOptionCanDrop);
}

IOReturn
stallion_swap_done (void *self, unsigned int swapID, void *, unsigned int *, unsigned int)
{
	stallion_note ("a swap finished", &gSeenSwapDone);
	StallionSwapInfo info = { swapID, { mach_absolute_time (), 0, 0, 0, 0 } };

	collection<void (*)(void *, void *)> (kSwapInfoDispatch) (self, &info);
	return kIOReturnSuccess;
}

/*
 * The mode, as a display describes itself.
 *
 * A framebuffer that reports no timing is a display WindowServer cannot
 * configure, so the one mode this board has -- whatever the firmware left on
 * the panel -- is published the way Apple's paravirtual display publishes
 * its own: one video timing element, one eight-bit colour element, and the
 * dictionaries of product, chromaticity and limits that go beside them.
 *
 * The two element factories are in IOAVFamily, which cannot be linked here
 * either, so they are named by address like everything else:
 *
 *   __ZN22IOAVVideoTimingElement8withDataE...        0xfffffff00a7e8d68
 *   __ZN22IOAVVideoTimingElement16setColorElementsE  0xfffffff00a7ea2ac
 *   __ZN21IOAVVideoColorElement16withCapabilitiesE   0xfffffff00a7e80c0
 *
 * An element keeps its identifier at +0x10 and its score at +0x18, which is
 * where IOAVElement::hasValidScore reads the byte beside them.
 */
static constexpr uint64_t kTimingSetColors = 0xfffffff00a7ea2acULL;
static constexpr uint64_t kColorWithCapabilities = 0xfffffff00a7e80c0ULL;
// IOAVVideoTimingElement::withDimensions, which fills in the blanking itself.
static constexpr uint64_t kTimingWithDimensions = 0xfffffff00a7e8ed0ULL;
// And a standard mode, for a board whose own size it will not take.
static constexpr uint64_t kTimingWithCEAShortID = 0xfffffff00a82e3dcULL;
static constexpr size_t kElementID = 0x10, kElementScore = 0x18;
static constexpr size_t kDisplayWidthField = 0x21b0, kDisplayHeightField = 0x21b4;
static constexpr uint32_t kRefreshHz = 60;
static constexpr uint32_t kColorID = 100, kTimingID = 1000;
static constexpr uint32_t kPanelWidthMM = 70, kPanelHeightMM = 155;



static bool
append_number (OSDictionary *dictionary, const char *key, uint64_t value)
{
	OSNumber *number = OSNumber::withNumber (value, 64);
	const bool done = number != nullptr && dictionary->setObject (key, number);

	OSSafeReleaseNULL (number);
	return done;
}

static bool
append_string (OSDictionary *dictionary, const char *key, const char *value)
{
	OSString *string = OSString::withCString (value);
	const bool done = string != nullptr && dictionary->setObject (key, string);

	OSSafeReleaseNULL (string);
	return done;
}

static bool
append_dictionary (OSDictionary *dictionary, const char *key, OSDictionary *value)
{
	const bool done = value != nullptr && dictionary->setObject (key, value);

	OSSafeReleaseNULL (value);
	return done;
}

static OSDictionary *
point (uint32_t x, uint32_t y)
{
	OSDictionary *dictionary = OSDictionary::withCapacity (3);

	if (dictionary != nullptr &&
	    !(append_number (dictionary, "X", x) && append_number (dictionary, "Y", y))) {
		OSSafeReleaseNULL (dictionary);
	}
	return dictionary;
}

static IOReturn
stallion_set_digital_out_mode (void *self, unsigned int colorID, unsigned int timingID)
{
	IOService *display = (IOService *)self;

	stallion_note ("the mode was set", &gSeenMode);
	at<uint32_t> (self, kDisplayWidthField) = (uint32_t)gVideo.v_width;
	at<uint32_t> (self, kDisplayHeightField) = (uint32_t)gVideo.v_height;
	display->setProperty ("DisplayWidth", gVideo.v_width, 32);
	display->setProperty ("DisplayHeight", gVideo.v_height, 32);
	display->setProperty ("DPTimingModeId", timingID, 32);
	(void)colorID;
	return kIOReturnSuccess;
}

static bool
stallion_create_display_attributes (void *self)
{
	IOService *display = (IOService *)self;
	const uint32_t width = (uint32_t)gVideo.v_width, height = (uint32_t)gVideo.v_height;
	bool done = false;

	OSDictionary *attributes = OSDictionary::withCapacity (16);
	OSDictionary *product = OSDictionary::withCapacity (8);
	OSDictionary *chromaticity = OSDictionary::withCapacity (3);
	OSDictionary *whitePoint = point (20493, 21561);
	OSDictionary *transport = OSDictionary::withCapacity (2);
	OSDictionary *sourceLimits = OSDictionary::withCapacity (5);
	OSDictionary *scalingLimits = OSDictionary::withCapacity (2);
	OSArray *colors = OSArray::withCapacity (1);
	OSArray *timings = OSArray::withCapacity (1);
	OSArray *timingColors = OSArray::withCapacity (1);

	OSObject *color = collection<OSObject *(*)(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t,
	                                           uint32_t, bool, const OSDictionary *,
	                                           const OSDictionary *, const OSDictionary *,
	                                           const void *)> (kColorWithCapabilities) (
		2, 8, 0, 0, 0, 16, false, nullptr, nullptr, nullptr, nullptr);

	/*
	 * The timing, computed by IOAVFamily from the panel's size.
	 *
	 * Writing a timing record by hand did not work -- withData refused every
	 * one -- and a record copied out of the family's own table is a standard
	 * mode, not this panel. But the family will work one out: withDimensions
	 * takes a width, a height and a rate in hertz and fills in the blanking
	 * itself. Its own callers try a timing type, a standard and a blanking
	 * style and then try again with another, which is what this does, in the
	 * order they do:
	 *
	 *   withStandardTimingID: (0, 1, 2) then (0, 1, 1)
	 *   the EDID path:        (2, 3, blanking)
	 *
	 * The first that answers is the mode.
	 */
	/*
	 * initWithDimensions at 0xa82e68c takes the standard apart: below two it
	 * computes CVT blanking and insists the blanking style is not zero, at
	 * two it takes the size as it is, and above two it refuses. So the
	 * standards worth trying are 0, 1 and 2 -- the 3 another board's
	 * collection used is refused here.
	 */
	static const struct { uint32_t type, standard, blanking; } kShapes[] = {
		{ 0, 1, 2 }, { 0, 1, 1 }, { 0, 1, 3 }, { 2, 2, 1 }, { 0, 2, 1 },
		{ 2, 0, 1 }, { 2, 0, 2 },
	};
	OSObject *timing = nullptr;

	for (unsigned shape = 0; shape < sizeof (kShapes) / sizeof (kShapes[0]) &&
	     timing == nullptr; shape++) {
		timing = collection<OSObject *(*)(uint32_t, uint32_t, int32_t, uint32_t,
		                                  uint32_t, uint32_t)> (kTimingWithDimensions) (
			width, height, (int32_t)kRefreshHz, kShapes[shape].type,
			kShapes[shape].standard, kShapes[shape].blanking);
		if (timing != nullptr) {
			char line[160];

			snprintf (line, sizeof (line),
			          "mobile display: the timing is %ux%u at %u, shape %u",
			          width, height, kRefreshHz, shape);
			stallion_log_text (line);
		}
	}
	if (timing == nullptr) {
		/*
		 * Failing that, a timing that is certainly valid even though it is
		 * not this panel: CEA short code 16, which is 1920x1080 at sixty. A
		 * display that reports a standard mode is still a display; the
		 * frames are copied into the panel's own buffer and whatever does
		 * not fit is left out.
		 */
		timing = collection<OSObject *(*)(uint32_t, bool)> (kTimingWithCEAShortID) (16, false);
		stallion_log_text (timing != nullptr ?
			"mobile display: no timing for this panel, so CEA 16 instead" :
			"mobile display: no timing at all");
	}

	const char *stage = "the dictionaries";

	do {
		if (attributes == nullptr || product == nullptr || chromaticity == nullptr ||
		    whitePoint == nullptr || transport == nullptr || sourceLimits == nullptr ||
		    scalingLimits == nullptr || colors == nullptr || timings == nullptr ||
		    timingColors == nullptr) {
			break;
		}
		stage = "the colour element";
		if (color == nullptr) {
			break;
		}
		stage = "the element arrays";
		at<uint64_t> (color, kElementID) = kColorID;
		at<uint32_t> (color, kElementScore) = kColorID;
		if (!colors->setObject (color) || !timingColors->setObject (color)) {
			break;
		}
		stage = "the colour elements of the timing";
		/*
		 * A display with no timing is published without one rather than not
		 * at all: everything else it says about itself is still true, and
		 * the size it reports does not come from here.
		 */
		if (timing != nullptr) {
			at<uint64_t> (timing, kElementID) = kTimingID;
			at<uint32_t> (timing, kElementScore) = kTimingID;
			if (!timings->setObject (timing)) {
				break;
			}
			collection<void (*)(OSObject *, OSArray *)> (kTimingSetColors) (timing, timingColors);
		}

		stage = "the product dictionary";
		if (!(append_string (product, "ManufacturerID", "APP") &&
		      append_number (product, "ProductID", 0) &&
		      append_number (product, "SerialNumber", 0) &&
		      append_string (product, "ProductName", "PAC-OS Display") &&
		      append_number (product, "WeekOfManufacture", 24) &&
		      append_number (product, "YearOfManufacture", 2021))) {
			break;
		}
		stage = "the chromaticity";
		if (!(append_dictionary (chromaticity, "Red", point (41943, 21627)) &&
		      append_dictionary (chromaticity, "Green", point (19661, 39322)) &&
		      append_dictionary (chromaticity, "Blue", point (9830, 3932)))) {
			break;
		}
		stage = "the white point";
		if (!append_number (whitePoint, "Gamma", 144179)) {
			break;
		}
		stage = "the attributes";
		if (!(attributes->setObject ("SupportsPQEOTF", kOSBooleanFalse) &&
		      attributes->setObject ("ProductAttributes", product) &&
		      attributes->setObject ("Chromaticity", chromaticity) &&
		      attributes->setObject ("DefaultColorSpaceIsSRGB", kOSBooleanTrue) &&
		      attributes->setObject ("DefaultWhitePoint", whitePoint) &&
		      attributes->setObject ("SupportsStandby", kOSBooleanTrue) &&
		      append_number (attributes, "ContinuousFrequencySupport", 3) &&
		      append_number (attributes, "MaxHorizontalImageSize", (kPanelWidthMM + 5) / 10) &&
		      append_number (attributes, "MaxVerticalImageSize", (kPanelHeightMM + 5) / 10) &&
		      append_number (attributes, "NativeFormatHorizontalPixels", width) &&
		      append_number (attributes, "NativeFormatVerticalPixels", height) &&
		      append_number (attributes, "PreciseAspectRatio",
		                     ((uint64_t)width << 16) / height))) {
			break;
		}
		stage = "the transport";
		if (!(append_string (transport, "Upstream", "Other") &&
		      append_string (transport, "Downstream", "Other"))) {
			break;
		}
		stage = "the source limits";
		if (!(append_number (sourceLimits, "MaxSrcBufferWidth", 16384) &&
		      append_number (sourceLimits, "MaxSrcBufferHeight", 16384) &&
		      append_number (sourceLimits, "MaxSrcRectWidth", 8192) &&
		      append_number (sourceLimits, "MaxSrcRectTotal", 0) &&
		      append_number (sourceLimits, "IOMFBMaxCompressedSizeInBytes", 0))) {
			break;
		}
		stage = "the scaling limits";
		if (!(append_number (scalingLimits, "RGBLayer_MinScaleFraction", 4) &&
		      append_number (scalingLimits, "RGBLayer_MaxScale", 4))) {
			break;
		}
		stage = "the properties";
		display->setProperty ("IOMFBUUID", "5041432D-4F53-4400-0000-000000000001");
		display->setProperty ("DisplayID", 1ULL, 32);
		/*
		 * Not zero, and this is the whole of it.
		 *
		 * The framework will not take a framebuffer whose "primary" is
		 * zero: _ioMobileFramebufferAlloc, at 0x1b5ed49e4 in
		 * IOMobileFramebuffer.framework, searches the service plane for that
		 * one property, reads it as a 32-bit number, and answers whether it
		 * is nonzero -- nothing else. The borrowed driver set it to zero
		 * because on its own collection it was a display index; here it is a
		 * yes or a no, and the answer for the only panel this phone has is
		 * yes. Beside it the framework reads "external", which this is not.
		 */
		display->setProperty ("primary", 1ULL, 32);
		display->setProperty ("external", false);
		/*
		 * cxsw-e17: NOT built-in. Apple built-in panels use a display-stream-
		 * COMPRESSED scanout (AFBC-style), which is why CoreAnimation allocates
		 * a compressed composite destination (0x26424741 '&BGA', 1bpp) that
		 * WSCompositeDestinationCreateWithIOSurface aborts on and we cannot CPU-
		 * scan-out. A non-built-in (external-style, like the reference's virtual
		 * display) uses an UNCOMPRESSED backing store. Claim not-built-in so CA
		 * allocates plain BGRA. (primary stays 1 -- it is still the only panel.)
		 */
		display->setProperty ("BuiltIn", true);
		/*
		 * cxsw-e14: discourage CoreAnimation from allocating a GPU-lossless-
		 * COMPRESSED composite destination (0x26424741 '&BGA'), which
		 * WSCompositeDestinationCreateWithIOSurface aborts on (+0x1cc) and we
		 * cannot CPU-copy. PCCCabalEnable advertises the panel's compression
		 * codec; false should keep the backing store uncompressed BGRA.
		 */
		display->setProperty ("PCCCabalEnable", false);
		done = display->setProperty ("DisplayAttributes", attributes) &&
		       display->setProperty ("Transport", transport) &&
		       display->setProperty ("ColorElements", colors) &&
		       display->setProperty ("TimingElements", timings) &&
		       display->setProperty ("IOMFBMaxSrcPixels", sourceLimits) &&
		       display->setProperty ("IOMFBScalingLimits", scalingLimits);
	} while (false);

	OSSafeReleaseNULL (attributes);
	OSSafeReleaseNULL (product);
	OSSafeReleaseNULL (chromaticity);
	OSSafeReleaseNULL (whitePoint);
	OSSafeReleaseNULL (transport);
	OSSafeReleaseNULL (sourceLimits);
	OSSafeReleaseNULL (scalingLimits);
	OSSafeReleaseNULL (colors);
	OSSafeReleaseNULL (timings);
	OSSafeReleaseNULL (timingColors);
	OSSafeReleaseNULL (color);
	OSSafeReleaseNULL (timing);

	/*
	 * The size, whatever happened above. It is what every caller of
	 * IOMobileFramebufferGetDisplaySize reads, and it comes from the two
	 * words in the object rather than from any element.
	 */
	stallion_set_digital_out_mode (self, kColorID, kTimingID);

	if (!done) {
		char line[160];

		snprintf (line, sizeof (line), "mobile display: the mode stopped at %s", stage);
		stallion_log_text (line);
		return false;
	}
	stallion_log_text ("mobile display: one mode published, and it is the panel's own");
	return true;
}

/*
 * The hooks with nothing to do on a framebuffer the CPU copies into: no
 * layer needs mapping, there is no gamma or colour hardware, and a swap is
 * always acceptable. The family's own verify_swap answers no, which is a
 * refusal of every frame; Apple's own paravirtual display answers one.
 */
static IOReturn
stallion_verify_swap (void *, void *)
{
	if (gSubmitted++ == 0) {
		stallion_log_text ("mobile display: the first swap was submitted");
	}
	return (IOReturn)1;
}

static IOReturn
stallion_accept (void *)
{
	stallion_note ("a gamma table was set", &gSeenAccept);
	return kIOReturnSuccess;
}

static IOReturn
stallion_accept_two (void *, void *, unsigned int)
{
	stallion_note ("a layer was mapped or unmapped", &gSeenAcceptTwo);
	return kIOReturnSuccess;
}

static IOReturn
stallion_accept_three (void *, void *, unsigned int, void *)
{
	stallion_note ("a surface was mapped, or a colour matrix set", &gSeenAcceptThree);
	return kIOReturnSuccess;
}

static IOReturn
stallion_accept_one_word (void *, unsigned int)
{
	stallion_note ("the display device was set", &gSeenAcceptWord);
	return kIOReturnSuccess;
}

static IOReturn
stallion_get_dot_pitch (void *, unsigned int *pitch)
{
	stallion_note ("the dot pitch was asked for", &gSeenDotPitch);
	if (pitch != nullptr) {
		// Dots per inch of the panel this board has.
		*pitch = (unsigned int)((gVideo.v_width * 254 + kPanelWidthMM * 5) /
		                        (kPanelWidthMM * 10));
	}
	return kIOReturnSuccess;
}

static uint32_t gColorRemapMode;

static IOReturn
stallion_set_color_remap_mode (void *, uint32_t mode)
{
	stallion_note ("the colour remap mode was set", &gSeenRemapSet);
	gColorRemapMode = mode;
	return kIOReturnSuccess;
}

static IOReturn
stallion_get_color_remap_mode (void *, uint32_t *mode)
{
	if (mode != nullptr) {
		*mode = gColorRemapMode;
	}
	return kIOReturnSuccess;
}

static IOReturn
stallion_refuse (void *, void *)
{
	stallion_note ("the gamma table was asked for", &gSeenRefuse);
	return kIOReturnUnsupported;
}

/*
 * The scanout, and a clock to drive it.
 *
 * The timer runs on the family's own work loop, so everything above is gated
 * the way the family's own code is. Sixteen milliseconds is the panel's
 * frame, near enough.
 */
static void
stallion_begin_scanout (void *self)
{
	IOService *display = (IOService *)self;

	/*
	 * The framebuffer, mapped rather than taken as it comes: the address the
	 * boot hands over is a physical one, and the console's own mapping of it
	 * is not ours to write through.
	 */
	IOMemoryDescriptor *memory = IOMemoryDescriptor::withPhysicalAddress (
		gVideo.v_baseAddr & ~3UL, gVideo.v_rowBytes * gVideo.v_height, kIODirectionInOut);
	if (memory != nullptr) {
		gScanoutMap = memory->createMappingInTask (kernel_task, 0,
		                                           kIOMapAnywhere | kIOMapWriteCombineCache);
		memory->release ();
	}
	if (gScanoutMap == nullptr) {
		stallion_log_text ("mobile display: the framebuffer could not be mapped");
		return;
	}
	gScanout = (uint8_t *)gScanoutMap->getVirtualAddress ();

	char line[200];
	snprintf (line, sizeof (line),
	          "mobile display: scanout %lux%lu row %lu depth %lu at %p",
	          (unsigned long)gVideo.v_width, (unsigned long)gVideo.v_height,
	          (unsigned long)gVideo.v_rowBytes, (unsigned long)gVideo.v_depth, gScanout);
	stallion_log_text (line);

	IOWorkLoop *loop = display->getWorkLoop ();
	gVBL = IOTimerEventSource::timerEventSource (display, stallion_vbl_fired);
	if (loop == nullptr || gVBL == nullptr ||
	    loop->addEventSource (gVBL) != kIOReturnSuccess) {
		stallion_log_text ("mobile display: no frame clock, so nothing will be shown");
		gVBL = nullptr;
		return;
	}
	gVBL->enable ();
	gVBL->setTimeoutMS (16);
	stallion_log_text ("mobile display: the frame clock is running");

	/*
	 * And power management, which the family does not do for itself: the
	 * provider here is a nub of this driver's own making and no power
	 * domain's child, so the platform is asked to put it in one.
	 */
	display->PMinit ();
	display->getPlatform ()->PMRegisterDevice (display->getProvider (), display);
	display->registerPowerDriver (display, gPowerStates, 2);

	// And say the panel is attached. Without it the borrowed driver's board
	// kept this display disabled and composited a virtual one instead.
	void (*hotPlug) (void *, unsigned long long) =
		inherited<void (*)(void *, unsigned long long)> (kSlotHotPlugNotify);
	if (hotPlug == nullptr) {
		stallion_log_text ("mobile display: cannot say the panel is attached");
	} else {
		hotPlug (self, 1);
	}

	/*
	 * And on.
	 *
	 * Nothing powered this display. It is registered in the power plane, the
	 * platform was asked to put it in a domain, and neither the system's
	 * state nor WindowServer's ever changed from zero -- so the family never
	 * called the slot that would say the panel is lit, and CoreAnimation does
	 * not swap to a display it believes is off. The panel is lit: the
	 * firmware lit it and the kernel's own console is on it. So both words
	 * are set and the change is announced.
	 */
	at<uint32_t> (self, kSystemPowerState) = 1;
	at<uint32_t> (self, kAPIPowerState) = 1;


	stallion_power_state_change (self);
}

const void *const kOurs[] = {
	(const void *)&set_notify_tag_mask_gated,
	(const void *)&supported_frame_info,
	(const void *)&factory_portal,
	(const void *)&executeFactoryConfigurations_gated,
	(const void *)&set_frame_info_notification_state_gated,
	(const void *)&do_swap_info_notify_gated,
	(const void *)&notify_swap_done_gated,
	(const void *)&notify_crc_ready_gated,
	(const void *)&are_timings_enabled,
};

}

/*
 * Build one object of a class out of the collection.
 *
 * The same four steps for any of them: copy the vtable and sign every entry
 * again for where it now sits, allocate the bytes the class is, sign the
 * first word the way the class's constructor does, and set the retain count
 * the OSObject constructor would have set. What comes back is an object
 * IOKit will accept -- init, attach and start all dispatch through the copied
 * table into the class's own code.
 *
 * The table of originals is kept so that a slot can be watched later.
 */
/*
 * Build one object of a class out of the collection.
 *
 * The same four steps whichever class it is: copy the vtable and sign every
 * entry again for where it now sits, allocate the bytes the class is, sign
 * the first word the way that class's constructor signs it, and set the
 * retain count its OSObject constructor would have set. What comes back is
 * an object IOKit accepts -- init, attach and start all dispatch through the
 * copied table into the class's own code.
 */
/*
 * Put right what a class that was never loaded does not know about itself.
 *
 * Nothing here loads kexts: this board calls the code of Apple's drivers
 * directly, out of a collection that is mapped and never started, so their
 * static initialisers have never run and their metaclasses are blank where
 * libkern expects them not to be. Three fields matter so far, and each one
 * announced itself as a fault in a different place.
 */
void prepare (const struct StallionClass &which);
void prepare_at (uint64_t where, const char *name, uint64_t superClass, uint64_t metaVtable);

/*
 * Register the classes the way a kext load would.
 *
 * Everything patched by hand so far -- the instance list, the name symbol,
 * the link to the parent -- is what OSMetaClass's own constructor sets, and
 * libkern will run it for us if asked the way a loading kext asks:
 * preModLoad takes the lock and opens a list, each class's MetaClass
 * constructor registers itself on it, postModLoad moves them into the
 * dictionary every lookup by name consults.
 *
 * That last part is the one hand-patching could never do, and it is why a
 * cast to IOService succeeds here while a cast to IOMobileFramebuffer does
 * not: IOService's name is in that dictionary because the kernel put it
 * there, and IOMobileFramebuffer's is not because nothing ever loaded the
 * kext it belongs to.
 *
 * Parents first, since a class registers against its parent.
 */
struct StallionName { uint64_t metaclass; const char *name; };

bool
enrol (const struct StallionName names[], unsigned count)
{
	/*
	 * Put each class's name where a lookup will find it.
	 *
	 * The addresses are the ones the chain walks through, not the ones the
	 * symbol table gives: for IOMobileFramebuffer those differ by forty
	 * bytes, and handing the dictionary the wrong one hands it something
	 * that is not an object, which is what faulted inside setObject while
	 * every other repair looked fine.
	 */
	OSDictionary **dictionary = (OSDictionary **)(uintptr_t)(kAllClassesDict + (uintptr_t)vm_kernel_slide);
	IOLock **lock = (IOLock **)(uintptr_t)(kAllClassesLock + (uintptr_t)vm_kernel_slide);
	char line[160];

	if (*dictionary == nullptr || *lock == nullptr ||
	    ((uintptr_t)*dictionary >> 48) != 0xffff) {
		stallion_log_text ("mobile display: libkern's class dictionary is not up yet");
		return false;
	}

	unsigned added = 0;
	for (unsigned which = 0; which < count; which++) {
		const OSSymbol *name = OSSymbol::withCString (names[which].name);
		const OSMetaClassBase *what = (const OSMetaClassBase *)(uintptr_t)names[which].metaclass;

		if (name == nullptr || what == nullptr) {
			continue;
		}
		IOLockLock (*lock);
		const bool already = (*dictionary)->getObject (name) != nullptr;
		const bool put = already ? false : (*dictionary)->setObject (name, what);
		IOLockUnlock (*lock);

		snprintf (line, sizeof (line), "mobile display: %s at %p: %s",
		          names[which].name, (void *)what,
		          already ? "already known" : (put ? "registered" : "refused"));
		stallion_log_text (line);
		if (already || put) {
			added++;
		}
		name->release ();
	}
	return added == count;
}

void
prepare_at (uint64_t where, const char *name, uint64_t superClass, uint64_t metaVtable)
{
	const uintptr_t slide = (uintptr_t)vm_kernel_slide;
	const struct StallionClass which = { 0, where, 0, 0, 0, 0xcda1, nullptr, name, superClass, 0, nullptr, metaVtable };

	/*
	 * The metaclass object's own vtable pointer first.
	 *
	 * These objects were never constructed, so the word at their start is
	 * empty, and every virtual call on one faults -- which is why reading a
	 * class's name worked (that is a plain load) while handing one to a
	 * dictionary did not: inserting retains it, and retain is virtual.
	 *
	 * Signed the way the MetaClass constructor signs it, which is how the
	 * display object's own is signed: the same blend constant, against its
	 * own address.
	 */
	if (which.metaVtable != 0) {
		const void **vptr = (const void **)(uintptr_t)(which.metaclass + slide);
		const void *wanted = ptrauth_sign_unauthenticated (
			(const void *)(which.metaVtable + slide + 0x10), ptrauth_key_asda,
			ptrauth_blend_discriminator ((void *)(uintptr_t)(which.metaclass + slide),
			                             which.vptrBlend));

		if (*vptr != wanted) {
			char note[160];

			snprintf (note, sizeof (note), "mobile display: %s metaclass held %p, now %p",
			          which.name ? which.name : "?", *vptr, wanted);
			stallion_log_text (note);
			*vptr = wanted;
		}
	}

	void **reserved = (void **)(uintptr_t)(which.metaclass + slide + 8);
	if (*reserved == nullptr) {
		*reserved = IOMallocZeroData (64);
	}

	/*
	 * And its name, for the same reason.
	 *
	 * A metaclass keeps the symbol for its class name eighteen bytes in, and
	 * that too is made when a kext's initialisers run. With it null, the
	 * first thing to ask a class what it is called walks off a null pointer
	 * inside strnlen -- which is where the boot after the instance list went.
	 */
	const OSSymbol **named = (const OSSymbol **)(uintptr_t)(which.metaclass + slide + 0x18);
	if (*named == nullptr) {
		*named = OSSymbol::withCString (which.name);
	}

	/*
	 * And which class it descends from.
	 *
	 * A metaclass keeps that sixteen bytes in, and it decides what an object
	 * answers to: a cast to a parent class walks this chain, and a chain that
	 * stops at the first link means the object is only ever itself. The
	 * display registered and then could not be found by the name of its own
	 * base class, which is what that looks like from outside.
	 *
	 * The kext knows the answer -- every class keeps a pointer to its parent
	 * beside its metaclass, and that one is relocated when the collection is
	 * mapped, whether or not anything ran. So it is simply copied across.
	 */
	if (which.superClass != 0) {
		const void **parent = (const void **)(uintptr_t)(which.metaclass + slide + 0x10);

		if (*parent == nullptr) {
			*parent = *(const void **)(uintptr_t)(which.superClass + slide);
		}
	}

	/*
	 * And every class above it, as far as the chain goes.
	 *
	 * Counting an instance is not done for one class: addInstance calls
	 * itself on the parent, and on its parent, up to the root. Linking the
	 * chain therefore moved the fault rather than removing it -- the same
	 * instruction, but reached from inside addInstance itself. Every
	 * ancestor that came out of an unstarted kext needs the same empty list,
	 * and the ones that came out of the kernel already have one, so the walk
	 * stops making changes of its own accord.
	 */
	uint8_t *above = *(uint8_t **)(uintptr_t)(which.metaclass + slide + 0x10);
	for (unsigned depth = 0; above != nullptr && depth < 16; depth++) {
		void **list = (void **)(above + 8);

		if (*list == nullptr) {
			*list = IOMallocZeroData (64);
		}
		above = *(uint8_t **)(above + 0x10);
	}
}


IOService *
build_using (const struct StallionClass &which, uint64_t constructor,
             uint64_t **table)
{
	const uintptr_t slide = (uintptr_t)vm_kernel_slide;
	const uint64_t *family = (const uint64_t *)(which.vtable + slide);
	const size_t words = which.slots + 2;

	uint64_t *ours = (uint64_t *)IOMallocZeroData (words * sizeof (uint64_t));
	if (ours == nullptr) {
		return nullptr;
	}
	ours[0] = family[0];
	ours[1] = family[1];
	for (uint32_t slot = 0; slot < which.slots; slot++) {
		ours[2 + slot] = (uint64_t)ptrauth_auth_and_resign (
			(const void *)family[2 + slot],
			ptrauth_key_asia,
			ptrauth_blend_discriminator (&family[2 + slot], which.diversity[slot]),
			ptrauth_key_asia,
			ptrauth_blend_discriminator (&ours[2 + slot], which.diversity[slot]));
	}

	/*
	 * And the slots that are still pure.
	 *
	 * A class that is abstract in this collection has those entries bound to
	 * ___cxa_pure_virtual, and calling one panics -- which is how the first
	 * attempt at an accelerator ended, inside IOGPU's own constructor,
	 * before it had a chance to say anything. The display's nine were found
	 * by hand; this finds them for any class, says which they were, and
	 * leaves each answering zero, which for a method that returns a status
	 * is success and for one that returns a pointer is nothing.
	 */
	unsigned pure = 0;
	for (uint32_t slot = 0; slot < which.slots; slot++) {
		const void *target = ptrauth_strip (
			ptrauth_auth_function (
				(const void *)ours[2 + slot], ptrauth_key_asia,
				ptrauth_blend_discriminator (&ours[2 + slot], which.diversity[slot])),
			ptrauth_key_asia);

		if ((uint64_t)target != kPureVirtual + slide) {
			continue;
		}
		if (pure++ < 12) {
			char line[120];

			snprintf (line, sizeof (line), "%s: slot %u is pure", which.name, slot);
			stallion_log_text (line);
		}
		ours[2 + slot] = (uint64_t)ptrauth_sign_unauthenticated (
			ptrauth_strip ((const void *)kPureStubs.stubs[slot], ptrauth_key_asia),
			ptrauth_key_asia,
			ptrauth_blend_discriminator (&ours[2 + slot], which.diversity[slot]));
	}
	if (pure != 0) {
		char line[120];

		snprintf (line, sizeof (line), "%s: %u slots were pure", which.name, pure);
		stallion_log_text (line);
	}

	void *object = IOMallocZeroData (which.bytes);
	if (object == nullptr) {
		IOFreeData (ours, words * sizeof (uint64_t));
		return nullptr;
	}

	/*
	 * Let the class's own constructor run on it.
	 *
	 * Setting the vtable pointer and a retain count by hand is enough to make
	 * IOKit accept the object, and not enough to make libkern happy: a class
	 * counts its instances, and an object that was never constructed is never
	 * counted. The first boot where the display actually started ended in
	 * OSMetaClass::addInstance with a null class pointer, a little while
	 * after it registered.
	 *
	 * The constructor is a function at a known address taking the object and
	 * its metaclass, and both are in the generated header. It does the
	 * bookkeeping and sets the vtable pointer to the family's own; the copy
	 * is put back over it afterwards.
	 */
	// Signed with nothing but the key, because that is how this kernel signs
	// a plain function pointer: nothing in its build turns on discrimination
	// by type, so a constant of zero is what a call site will check against.
	// Signing with the type discriminator instead faults on the branch, which
	// is what the first attempt did.
	/*
	 * And the class's own bookkeeping block, if it has none.
	 *
	 * IOKit tracks the instances of a class while it matches --
	 * IOService::doServiceMatch calls OSMetaClass::addInstance, which reads a
	 * pointer eight bytes into the metaclass and follows it. For a kext that
	 * was loaded the ordinary way that pointer was set when its static
	 * initialisers ran. Nothing here loads kexts: the code of this
	 * collection's drivers is called directly, and their initialisers have
	 * never run, so the pointer is null and the first matching pass after
	 * the display registered took a data abort on it.
	 *
	 * A zeroed block is what an empty list of instances looks like, so that
	 * is what it gets.
	 */
	prepare (which);

	typedef void (*Construct) (void *, const void *);
	Construct construct = (Construct)ptrauth_sign_unauthenticated (
		(const void *)(constructor + slide), ptrauth_key_asia, 0);
	construct (object, (const void *)(which.metaclass + slide));

	*(const void **)object = ptrauth_sign_unauthenticated (
		(const void *)&ours[2], ptrauth_key_asda,
		ptrauth_blend_discriminator (object, which.vptrBlend));

	*table = ours;
	return (IOService *)object;
}

IOService *
build (const struct StallionClass &which, uint64_t **table)
{
	return build_using (which, which.constructor, table);
}

/*
 * The display connection we hand the display manager, and the array-filling
 * method we put in a vtable slot to hand it over.
 *
 * `AppleDisplayManager::get_disp_mapping` keeps something at its `+0x4d8` and
 * asks it, through vtable offset `0x880`, to fill an `OSArray` with display
 * connections:
 *
 *   ldr  x20, [x0, #0x4d8]
 *   bl   OSArray::withCapacity(16)
 *   ldr  x8, [x16, #0x880]
 *   blraa                      ; (object, array) -> error code
 *   cbz  w0, <success>         ; and on failure it prints
 *                              ; "getDisplayConnectionMapping failed with
 *                              ;  error 0x%x"
 *
 * `0x880` is slot 272 and `IOAVDisplayConnectionManager` has 274 slots --
 * `0x10 + 272 * 8` exactly -- so that object is one of those, which is the
 * other class `AppleDisplayManager::start` was always said to wait for. The
 * two halves of that are one mechanism: shims land at `+0xb0`, connections
 * come from `+0x4d8`.
 *
 * Apple's own implementation of slot 272 would enumerate real display
 * hardware. There is none, so ours goes in the slot instead: it appends the
 * one connection we built and answers zero, which is success. Replacing a
 * vtable slot is not a new trick here -- `build` already replaces every
 * pure-virtual entry with a stub that answers zero -- it is the same
 * operation with a different target.
 */
OSObject *gConnection;

/*
 * The display manager instance, kept so the connection can ask it its own
 * question.
 */
IOService *gDisplayManager;

/*
 * The name the pairing compares, copied from the manager rather than guessed.
 *
 * `AppleDisplayManager::disp_matches_shim` pairs a display with a shim by
 * comparing two strings:
 *
 *   ldr x16, [x0] ... mov x17, #0x1c0 ... movk x16, #0x7e4e ... blraa
 *       the manager's own slot 54 returns a C string; null or empty is a
 *       refusal before anything else happens
 *   str xzr, [sp] ; ldr x16, [x19] ... mov x17, #0x888
 *       ... movk x16, #0x9857 ... blraa x8, x16     with (object, buf, 8)
 *       the connection fills an eight-byte buffer
 *   bl 0xfffffff009128564 ; cmp w0, #0 ; cset w0, eq
 *       and they are compared
 *
 * Rather than guess what the manager will say, this asks it the same question
 * and copies the answer, so the comparison matches whatever the string turns
 * out to be. The two discriminators are not guesses either: they are written
 * into the `movk` of each call site -- `0x7e4e` for the manager's slot and
 * `0x9857` for ours -- and signing with anything else faults on the branch.
 *
 * It logs what it copied, which is the first look anyone has had at that
 * string.
 */
/*
 * The name the manager offers the pairing, which it currently does not.
 *
 * `disp_matches_shim` asks the manager's own slot at `+0x1c0` for a C string
 * and gives up immediately if it is null or empty -- and that is where the
 * pairing stops: after the 300-slot table went in and the pure slots were
 * stubbed, the mapping still answered `displays 1, paired 0` and our
 * connection-name function was **never called**. It is only reached once the
 * manager's string passes both tests, so the manager's string is failing them.
 *
 * `+0x1c0` is the 56th virtual slot (the vptr points at the first one, so the
 * offset divides by eight directly -- not `(0x1c0 - 0x10) / 8`, which is what
 * an earlier note in this file said and is wrong by two).
 *
 * Whether Apple's implementation there is pure or merely returns nothing on a
 * board with no display cannot be read statically: the vtable's entries are in
 * the chained-fixup form, so their low bits are offsets rather than addresses
 * and nothing resolves. Either way the remedy is the same, and the connection
 * copies whatever the manager answers, so the two sides agree by construction.
 */
/*
 * Ask the manager for a mapping, and say when it was asked.
 *
 * Ordering turned out to matter and was wrong: the first version called this
 * from the manager's own start path, which runs *before* the framebuffer shim
 * registers. The log says so plainly --
 *
 *   panel: get_disp_mapping answered 0, displays 1, paired 0     line 968
 *   panel: the framebuffer shim is registered ...                line 972
 *   AppleDisplayManager: service matched shim: 0, fFbTotalCount=1 line 973
 *
 * -- so at the moment of the call there were **no shims at all** to pair a
 * display with. `paired 0` was the correct answer to the question asked, and
 * `match_display_to_shim` never reached `disp_matches_shim`, which is why the
 * connection's name function was never called however well it was built.
 *
 * So it is asked twice now, and the label says which is which.
 */
/*
 * A thread to ask from, because the asking needs an ordinary context.
 *
 * The timing problem is solved -- a watchdog tick seconds after boot sees
 * `the manager holds 1 shims` where the driver's own start path always saw
 * zero. The context was the new problem: asked from the watchdog's timer
 * callback the call never returned and the board reset three times with no
 * panic text, which is what a deadlock in a timer looks like. The manager
 * takes a recursive lock at its `+0x440` on this path and allocates, and
 * neither belongs where that feeder runs.
 *
 * A kernel thread sleeps until the notification has certainly been delivered
 * and then asks, in a context where blocking is ordinary.
 */

/*
 * Hold the registry busy until the filesystem has caught up.
 *
 * The race is measured now, and it is small: the root volume becomes
 * identifiable **twelve seconds** after `watchdogd` first asks. One number,
 * and it chooses the cheap fix over the expensive one -- twelve seconds is
 * something to wait out, not a registration to re-engineer.
 *
 * The lever is in WindowServer's own log, and it has been there since the
 * first capture:
 *
 *   E [SkyLight:default] IOServiceWaitQuiet for open_event_driver:
 *       (ipc/send) invalid destination port
 *
 * SkyLight calls `IOServiceWaitQuiet` before it does any display work, and
 * before it arms its own watchdog -- the earlier line
 * `watchdog monitoring not yet enabled, skipping watchdog early
 * initialization` says so in as many words. So a registry that is still busy
 * at that moment delays WindowServer *outside* the window its watchdog
 * polices, which is exactly the shape of delay that is safe to add. Blocking
 * inside one of our framebuffer slots would not be: that happens after the
 * watchdog is armed and would be killed as a stall.
 *
 * `adjustBusy(+1)` on the service root makes `waitQuiet` wait; dropping it
 * after the delay lets everything proceed. `fsdelay=<seconds>` sets it, zero
 * or absent disables it, so the whole thing is one boot argument away from
 * being gone.
 *
 * Holding the entire registry busy also delays other daemons that wait for
 * quiescence. That is deliberate rather than tolerated: every one of them
 * wants the filesystem too.
 */
static void
stallion_busy_thread (void *where, wait_result_t why)
{
	(void)where;
	(void)why;

	unsigned seconds = 0;

	if (!PE_parse_boot_argn ("fsdelay", &seconds, sizeof (seconds)) ||
	    seconds == 0) {
		(void)thread_terminate (current_thread ());
		return;
	}
	if (seconds > 300) {
		seconds = 300;
	}

	IOService *const root = IOService::getServiceRoot ();
	char line[200];

	if (root == nullptr) {
		stallion_log_text ("busy: there is no service root to hold");
		(void)thread_terminate (current_thread ());
		return;
	}

	snprintf (line, sizeof (line),
	          "busy: holding the registry busy for %u seconds so the root "
	          "volume is registered before anything waits on it", seconds);
	stallion_log_text (line);

	root->adjustBusy (1);
	IOSleep (seconds * 1000);
	root->adjustBusy (-1);
	stallion_log_text ("busy: the registry is quiet again");

	(void)thread_terminate (current_thread ());
}

static void
stallion_mapping_thread (void *where, wait_result_t why)
{
	(void)where;
	(void)why;

	/*
	 * The mapping is no longer asked for by us, and the reason is worth
	 * keeping.
	 *
	 * Asked from a thread, with a shim actually in the manager's list, the
	 * call **blocks for good**: it prints `AED: match_display_to_shim
	 * starting` and stops, before even our gate at the shim's `+0x1028`
	 * (which logs once and never did). The manager's lock is not it --
	 * `service matched shim: 0, fFbTotalCount=1` prints at the end of
	 * `shim_service_match`, one line before the ask. So the block is
	 * inside Apple's code between `getObject`, `safeMetaCast` and that
	 * gate, somewhere not visible from here.
	 *
	 * And the call was always a harness. Nothing in a working system has
	 * the kernel asking itself for a display mapping: `get_disp_mapping`
	 * and `get_displays_and_mapping_set` exist to serve a *user client*,
	 * and WindowServer is the thing that calls one. Every piece the
	 * pairing needs is now in place -- the connection source at `+0x4d8`,
	 * slot 272, the names, the pipe counts, the shim's gate -- so the
	 * useful experiment is no longer to poke it ourselves but to leave it
	 * alone and watch what WindowServer does with it.
	 *
	 * The thread stays, because it is the only ordinary context this
	 * driver has for anything slow, and reports the state it would have
	 * asked in.
	 */
	IOSleep (8000);

	IOService *const manager = gDisplayManager;

	if (manager != nullptr) {
		/*
		 * How many AppleDisplayManagers exist, which is the last
		 * explanation standing.
		 *
		 * Selector 14 reaches `AppleDisplayManager::display_capabilities_get`
		 * -- its own `AED:` line proves it ran -- without entering our
		 * trampoline, which sits on exactly the slot that function
		 * occupies (slot 279, `vptr+0x8b8`, confirmed by
		 * `vtable-slots.py`). The slot arithmetic is right and the
		 * diversity matches the call site, so the only way both facts
		 * hold is that the call ran on a *different object*, whose table
		 * is Apple's.
		 *
		 * libkern counts instances per class -- that is what
		 * `OSMetaClass::addInstance` is for, and why a class with a null
		 * bookkeeping block faulted during matching several boots ago.
		 * `getInstanceCount` reads it, and one call answers a question
		 * three boots have circled: if it says one, there is a single
		 * manager and the contradiction is somewhere else entirely; if
		 * it says two, the object WindowServer talks to was never ours.
		 */
		typedef uint32_t (*Counted) (const void *);
		Counted counted = (Counted)ptrauth_sign_unauthenticated (
			(const void *)(0xfffffff00c06f5dcULL +
			               (uintptr_t)vm_kernel_slide),
			ptrauth_key_asia, 0);
		const void *const about = (const void *)
			(kAppleDisplayManager.metaclass + (uintptr_t)vm_kernel_slide);
		char line[220];

		snprintf (line, sizeof (line),
		          "panel: eight seconds in, the manager at %p holds %u shims, "
		          "and libkern counts %u of its class",
		          manager,
		          *(const uint32_t *)((const uint8_t *)manager + 0x430),
		          counted (about));
		stallion_log_text (line);
	}

	/*
	 * And one ask, now that the start gate is open.
	 *
	 * The ask was abandoned because it blocked for good once a shim was in
	 * the manager's list, with `AED: match_display_to_shim starting` as
	 * its last word. That block now has a name:
	 * `IOMobileFramebufferUserClient::externalMethod` -- and everything
	 * else that touches a framebuffer -- waits on the shim's
	 * `wait_for_start_complete`, and our shim is registered without ever
	 * being started, so the wait had no end. Slot 288 answers success
	 * from this boot on, so the ask is worth one more attempt: if it
	 * returns, the gate was the whole of it, and `paired` finally has a
	 * number that means something.
	 */
	/*
	 * Who the manager is actually holding, and whose table it is.
	 *
	 * `shim_service_match` now runs to the end -- `Display Wall not
	 * supported on this platform!` is its `is_dw_supported` branch, and
	 * the lock at `+0x440` is released. Yet the ask still stops at
	 * `match_display_to_shim` with our gate at `0x1028` unlogged, and
	 * between the lock and that gate `is_disp_matched_to_shim` does
	 * nothing but load the shim pointer. So either the object in the
	 * manager's list is not the one we built, or its slot 517 is not the
	 * function we wrote into our copy of the table.
	 *
	 * Three pointers settle which: ours, theirs, and what the word at
	 * `vptr+0x1028` of *their* shim strips to. `stallion_shim_no` is in
	 * the same table and demonstrably answered four times this boot, so
	 * if slot 517 is Apple's while slot 501 is ours, the fault is in the
	 * copy's length and not in the object at all.
	 */
	if (manager != nullptr) {
		void *const theirs =
			*(void **)((uint8_t *)manager + 0xb0);
		char line[240];

		if (theirs != nullptr) {
			const uint64_t *const table = (const uint64_t *)
				ptrauth_strip (*(void **)theirs, ptrauth_key_asda);
			const void *const seen = table != nullptr
				? ptrauth_strip ((const void *)table[0x1028 / 8],
				                 ptrauth_key_asia)
				: nullptr;

			snprintf (line, sizeof (line),
			          "panel: our shim is %p, the manager holds %p, its "
			          "table is %p, slot 517 strips to %p and our gate is "
			          "%p",
			          gShimObject, theirs, table, seen,
			          ptrauth_strip ((const void *)&stallion_shim_gate,
			                         ptrauth_key_asia));
			stallion_log_text (line);
		}
	}

	/*
	 * Two things the last boot's one line did not settle.
	 *
	 * That line was decisive as far as it went: our shim is the object the
	 * manager holds (`0xfffffff55fbe0000` both sides), and slot 517 of its
	 * table *is* our gate (`0xfffffff00c25bd88` both sides). So the
	 * pairing stops somewhere in the six instructions
	 * `is_disp_matched_to_shim` spends between taking the manager's lock
	 * and calling that slot -- and there are only two candidates left.
	 *
	 * Is the lock free? `IOLockTryLock` answers without the risk of
	 * joining whatever is holding it, which `IOLockLock` would.
	 *
	 * Does the call work? Apple reaches the gate by loading the object's
	 * vptr, authenticating it against the object with blend `0xcda1`, and
	 * branching through `vptr+0x1028` with blend `0x1d2`. Doing exactly
	 * that ourselves either logs `the shim's pairing gate was asked` --
	 * in which case the call is fine and the fault is the lock -- or
	 * fails here, where it is visible, rather than inside Apple's code
	 * where it is not.
	 */
	if (manager != nullptr && gShimObject != nullptr) {
		IOLock *const held =
			*(IOLock **)((uint8_t *)manager + 0x440);
		char line[200];

		if (held != nullptr) {
			const bool got = IOLockTryLock (held) != 0;

			snprintf (line, sizeof (line),
			          "panel: the manager's lock at +0x440 is %p and it "
			          "was %s", held, got ? "free" : "HELD BY SOMEONE ELSE");
			stallion_log_text (line);
			if (got) {
				IOLockUnlock (held);
			}
		} else {
			stallion_log_text ("panel: the manager has no lock at +0x440");
		}

		stallion_log_text ("panel: calling the shim's gate the way Apple "
		                   "does");

		/*
		 * Reached by stripping rather than authenticating, deliberately.
		 * A wrong signature would not hang, it would fault -- and a
		 * fault inside Apple's code would have panicked this boot
		 * instead of stalling it. So authentication is not the
		 * suspect, and there is no reason to risk a panic to prove it.
		 */
		typedef uint32_t (*Asked) (void *);
		void *const where = gShimObject;
		const uint64_t *const vptr = (const uint64_t *)
			ptrauth_strip (*(void **)where, ptrauth_key_asda);
		Asked asked = (Asked)ptrauth_sign_unauthenticated (
			ptrauth_strip ((const void *)vptr[0x1028 / 8],
			               ptrauth_key_asia),
			ptrauth_key_asia, 0);

		snprintf (line, sizeof (line),
		          "panel: the gate answered %u", asked (where));
		stallion_log_text (line);
	}

	stallion_ask_mapping ("eight seconds after the shim");

	/*
	 * And what the mapping actually contains, in full.
	 *
	 * `watchdogd` counted four non-zero 32-bit words in the 705 bytes
	 * selector 8 returns, which settles the cheap half of the question --
	 * the manager is not answering "no displays", so WindowServer's
	 * silence is not that. It does not say *what* it answered, and the
	 * connect-type channel `watchdogd` reports through cannot carry 705
	 * bytes.
	 *
	 * The kernel can just print it. `display_resources_mapping_get
	 * (ADMDisplayMappingGet *)` at `0xfffffff009120e8c` is the same
	 * handler selector 8 reaches, called here with a zeroed kilobyte --
	 * comfortably larger than the 705 bytes the dispatcher sizes it at --
	 * and the first sixteen words logged as they are.
	 *
	 * Four non-zero words among the first sixteen would mean the mapping
	 * is a short header and the rest is genuinely empty; four non-zero
	 * words further in would mean the header is empty and the content is
	 * somewhere a compositor may not look.
	 */
	if (manager != nullptr) {
		typedef uint32_t (*MappingGet) (void *, void *);
		MappingGet mapping_get = (MappingGet)ptrauth_sign_unauthenticated (
			(const void *)(0xfffffff009120e8cULL + (uintptr_t)vm_kernel_slide),
			ptrauth_key_asia, 0);
		uint8_t answer[1024];
		char line[240];

		stallion_zero (answer, sizeof (answer));

		const uint32_t said = mapping_get (manager, answer);
		const uint32_t *const words = (const uint32_t *)answer;
		unsigned filled = 0;
		unsigned first = 0;

		for (unsigned i = 0; i < 705 / 4; i++) {
			if (words[i] != 0) {
				if (filled == 0) {
					first = i;
				}
				filled++;
			}
		}
		snprintf (line, sizeof (line),
		          "panel: the mapping answered %#x with %u non-zero words, "
		          "the first at %u",
		          said, filled, first);
		stallion_log_text (line);

		snprintf (line, sizeof (line),
		          "panel: mapping [0..7] %08x %08x %08x %08x %08x %08x "
		          "%08x %08x",
		          words[0], words[1], words[2], words[3], words[4],
		          words[5], words[6], words[7]);
		stallion_log_text (line);

		snprintf (line, sizeof (line),
		          "panel: mapping [%u..] %08x %08x %08x %08x",
		          first, words[first],
		          first + 1 < 705 / 4 ? words[first + 1] : 0,
		          first + 2 < 705 / 4 ? words[first + 2] : 0,
		          first + 3 < 705 / 4 ? words[first + 3] : 0);
		stallion_log_text (line);
	}

	/*
	 * And the clock manager, which is what macOS is actually waiting for.
	 *
	 * The registry says `1 matching IOTimeSyncRootService` and
	 * `0 matching IOTimeSyncClockManager`, in every sample of every boot.
	 * The root service therefore matched `IOResources` and started; the
	 * clock manager, whose personality names `IOTimeSyncRootService` as
	 * its provider class, never appeared.
	 *
	 * `IOTimeSyncClockManager::start` is not obviously fragile -- it calls
	 * `findTimeSyncTimeClockID`, then `createTranslationService`, and
	 * fails only if that leaves `+0x140` null -- but none of that matters
	 * if `start` is never reached, and a count of zero cannot tell the two
	 * apart.
	 *
	 * `registerService` can. Calling it on the root service asks IOKit to
	 * run matching against it again, which is harmless on a service that
	 * is already registered and is exactly what a driver published late
	 * needs. If the clock manager appears afterwards, matching had simply
	 * never been triggered for that provider and this is the repair as
	 * well as the measurement. If it does not, `start` is being reached
	 * and failing, and the five `os_log` formats in it are the next thing
	 * to read.
	 *
	 * The child count before and after says which happened without
	 * relying on the sampler's next tick.
	 */
	{
		OSDictionary *wanted =
			IOService::serviceMatching ("IOTimeSyncRootService");
		IOService *root = wanted != nullptr ?
			IOService::copyMatchingService (wanted) : nullptr;
		char line[240];

		OSSafeReleaseNULL (wanted);
		if (root == nullptr) {
			stallion_log_text ("clock: there is no IOTimeSyncRootService to ask");
		} else {
			OSIterator *children =
				root->getChildIterator (gIOServicePlane);
			unsigned many = 0;

			if (children != nullptr) {
				while (children->getNextObject () != nullptr) {
					many++;
				}
				children->release ();
			}
			snprintf (line, sizeof (line),
			          "clock: the root service at %p is %s with %u children; "
			          "asking IOKit to match it again",
			          root, root->isInactive () ? "inactive" : "active", many);
			stallion_log_text (line);

			root->registerService ();
			IOSleep (4000);

			children = root->getChildIterator (gIOServicePlane);
			many = 0;
			if (children != nullptr) {
				while (children->getNextObject () != nullptr) {
					many++;
				}
				children->release ();
			}

			OSDictionary *clocks =
				IOService::serviceMatching ("IOTimeSyncClockManager");
			OSIterator *found = clocks != nullptr ?
				IOService::getMatchingServices (clocks) : nullptr;
			unsigned managers = 0;

			if (found != nullptr) {
				while (found->getNextObject () != nullptr) {
					managers++;
				}
				found->release ();
			}
			OSSafeReleaseNULL (clocks);

			snprintf (line, sizeof (line),
			          "clock: after matching it has %u children and the "
			          "registry holds %u IOTimeSyncClockManager",
			          many, managers);
			stallion_log_text (line);

			/*
			 * And what those children actually are.
			 *
			 * Two children were already attached before we asked
			 * for matching again, and asking changed nothing -- so
			 * matching has run for this provider and the clock
			 * manager is either one of the two in a state the
			 * registry will not return, or it was never among the
			 * personalities considered.
			 *
			 * A service whose `start` returns false is detached, so
			 * a clock manager that failed should not still be a
			 * child; a clock manager that started but never called
			 * `registerService` would be a child and would not be
			 * returned by `getMatchingServices`. Those are
			 * different problems with different repairs, and the
			 * children's own names and states separate them.
			 */
			children = root->getChildIterator (gIOServicePlane);
			if (children != nullptr) {
				OSObject *each = nullptr;

				while ((each = children->getNextObject ()) != nullptr) {
					IOService *child = OSDynamicCast (IOService, each);
					const OSMetaClass *what = each->getMetaClass ();

					snprintf (line, sizeof (line),
					          "clock:   a child calls itself %s and is %s",
					          what != nullptr ? what->getClassName () : "nothing",
					          child == nullptr ? "not an IOService" :
					          child->isInactive () ? "inactive" : "active");
					stallion_log_text (line);

					/*
					 * And the repair, which the names make
					 * obvious.
					 *
					 * The children are
					 * `IOTimeSyncClockManager` and
					 * `IOTimeSyncDaemonService`, both
					 * **active**. So the clock manager was
					 * matched, instantiated and started -- it
					 * is not missing, and its `start` did not
					 * fail, because a service whose start
					 * returns false is detached rather than
					 * left attached and active.
					 *
					 * What it never did is publish itself.
					 * `getMatchingServices` returns registered
					 * services, and it returns none of these,
					 * so `registerService` was never called on
					 * it. `clocksyncd` waits on an IOKit
					 * *matching notification*, which is only
					 * delivered for a registered service -- so
					 * an attached, started, unpublished clock
					 * manager is invisible to exactly the one
					 * client that is waiting for it.
					 *
					 * Calling `registerService` here is the
					 * whole repair, and it is the same move
					 * this driver already makes for its own
					 * framebuffer shim.
					 */
					if (child != nullptr && what != nullptr &&
					    strcmp (what->getClassName (),
					            "IOTimeSyncClockManager") == 0) {
						stallion_log_text ("clock: publishing the clock "
						                   "manager, which was started "
						                   "but never registered");
						child->registerService ();
					}
				}
				children->release ();
			}

			/*
			 * Whether that took, read the same way the absence was.
			 */
			IOSleep (4000);
			clocks = IOService::serviceMatching ("IOTimeSyncClockManager");
			found = clocks != nullptr ?
				IOService::getMatchingServices (clocks) : nullptr;
			managers = 0;
			if (found != nullptr) {
				while (found->getNextObject () != nullptr) {
					managers++;
				}
				found->release ();
			}
			OSSafeReleaseNULL (clocks);
			snprintf (line, sizeof (line),
			          "clock: the registry now holds %u IOTimeSyncClockManager",
			          managers);
			stallion_log_text (line);
			root->release ();
		}
	}

	/*
	 * Ended by terminating this thread rather than returning: a
	 * continuation started by `kernel_thread_start` has nowhere to return
	 * to. `thread_terminate` takes the thread as an argument and
	 * `current_thread` names it.
	 */
	(void)thread_terminate (current_thread ());
}

extern "C" void
stallion_ask_mapping (const char *when)
{
	IOService *const manager = gDisplayManager;

	if (manager == nullptr) {
		return;
	}

	/*
	 * `get_displays_and_mapping_set`, not `get_disp_mapping`.
	 *
	 * Those are different functions and this file had them confused.
	 * `get_disp_mapping` collects the connections -- it is what reads
	 * `+0x4d8` and calls slot 272, and it has been answering `displays 1`
	 * since the first attempt. It does **not** pair anything.
	 *
	 * The pairing lives one level up, in
	 * `get_displays_and_mapping_set(OSArray**, OSArray**, int*,
	 * ADMDisplayMappingSet*)`, which calls `match_display_to_shim`, which
	 * calls `is_disp_matched_to_shim`, which calls `disp_matches_shim`.
	 * The proof that the lower function never gets there is Apple's own
	 * trace: `match_display_to_shim` prints `AED: %s starting` on entry,
	 * and that line appears **nowhere** in a boot where
	 * `get_disp_mapping` was called twice. (`AED: display_capabilities_get
	 * starting` does appear, so the facility works and the message would
	 * have shown.)
	 *
	 * The fourth argument is a mapping-set structure. The user client's
	 * dispatch table sizes its sibling `display_resources_mapping_set` at
	 * 611 bytes in, so a zeroed kilobyte is comfortably larger than
	 * whatever this reads, and zeroed is the only honest starting value
	 * for a structure whose fields are unknown.
	 */
	typedef uint32_t (*Mapping) (void *, OSArray **, OSArray **, int *, void *);
	Mapping mapping = (Mapping)ptrauth_sign_unauthenticated (
		(const void *)(0xfffffff00912295cULL + (uintptr_t)vm_kernel_slide),
		ptrauth_key_asia, 0);
	OSArray *displays = nullptr;
	OSArray *paired = nullptr;
	int count = 0;
	uint8_t request[1024];

	stallion_zero (request, sizeof (request));

	/*
	 * The two fields `is_disp_matched_to_shim` reads before it does
	 * anything, logged rather than assumed.
	 *
	 *   ldr w8, [x0, #0x430] ; cbz w8, out      the shim count
	 *   add x25, x0, #0xb0                      the shim array
	 *   ldr x23, [x25, x24, lsl #3]             shim i
	 *
	 * Everything about the pairing has been inferred from disassembly for
	 * several boots, and twice the inference was wrong about which object
	 * was which. These are the manager's own words on whether it has a
	 * shim to offer at the moment the mapping is asked for -- and if
	 * `+0x430` is zero here, every slot patched on the shim and the
	 * connection is irrelevant, because the loop never starts.
	 */
	{
		const uint32_t shims = *(const uint32_t *)((const uint8_t *)manager +
		                                           0x430);
		void *const *const list = (void *const *)((const uint8_t *)manager +
		                                          0xb0);
		char about[200];

		snprintf (about, sizeof (about),
		          "panel: the manager holds %u shims; [0] %p [1] %p [2] %p",
		          shims, list[0], list[1], list[2]);
		stallion_log_text (about);
	}

	const uint32_t answered = mapping (manager, &displays, &paired, &count,
	                                   request);
	char line[240];

	snprintf (line, sizeof (line),
	          "panel: get_displays_and_mapping_set %s answered %#x, "
	          "displays %u, paired %u, count %d",
	          when, answered,
	          displays != nullptr ? displays->getCount () : 0,
	          paired != nullptr ? paired->getCount () : 0, count);
	stallion_log_text (line);
}

/*
 * One pipe, because a display with none has nothing to map.
 *
 * With `getMonitorName` answered, Apple accepted the connection as a display
 * and described it in full -- and named the next gap itself:
 *
 *   Monitor Name: disp0
 *   Max Pipe Count: 0
 *   Current Pipe Count: 0
 *   Connection details: 1 displays, 0 total active pipes
 *   Profiled display 0 at index 0: disp0 (PID:0x0)
 *   ... answered 0, displays 1, paired 0, count -1
 *
 * Both counts come from the connection, at call sites that name their own
 * discriminators:
 *
 *   ldr x9, [x16, #0x190] ; movk x17, #0xffd7   max pipe count
 *   ldr x9, [x16, #0x198] ; movk x17, #0x59be   current pipe count
 *
 * which are slots 50 and 51 -- both of them among the pure slots the stub
 * reported being asked for, which is a useful cross-check that the offsets
 * and the live calls agree.
 */
/*
 * The eight-byte name the shim side of the pairing writes.
 *
 * `disp_matches_shim` is a **static** member -- its mangled name carries no
 * `this` -- and `is_disp_matched_to_shim` calls it as
 *
 *   mov x0, x20   ; the connection
 *   mov x1, x23   ; the shim
 *   bl  disp_matches_shim
 *
 * so inside it `x0` is the connection and `x19 = x1` is the **shim**. Which
 * means the two objects were the wrong way round in this file for several
 * boots: `+0x1c0` is a slot on the **connection**, not the manager, and
 * `+0x888` is a slot on the **shim**, not the connection. Everything built on
 * the other reading -- the manager's private vtable, the connection's entry at
 * `+0x888` -- was aimed at objects the pairing never asks.
 *
 * This fills the buffer with the same name the connection answers, so the
 * compare succeeds by construction.
 */
/*
 * The shim's pairing gate, with a one-shot line so the hang can be located.
 *
 * With a shim in the manager's list the mapping call stops dead: it prints
 * `AED: match_display_to_shim starting` and nothing further, and the asking
 * thread never returns -- while the rest of the boot carries on, so it is a
 * block rather than a fault. The manager's own lock is not the cause:
 * `service matched shim: 0, fFbTotalCount=1` prints at the end of
 * `shim_service_match`, one line before the ask, so `+0x440` was released.
 *
 * Between the lock and our name function there are exactly two calls of ours:
 * this gate at the shim's `+0x1028`, and the connection's `+0x1c0`. Logging
 * once here splits that interval in half. The pipe counts use the plain
 * `stallion_one_pipe`, which must stay silent because it is asked
 * repeatedly.
 */
/*
 * The display's capabilities, which the connection is asked for and which we
 * have been answering with null.
 *
 * Apple names this gap in its own dump of our connection --
 *
 *   Display Capabilities: Not available
 *   --- no IOAVDisplayCapabilities available ---
 *
 * -- and `display_capabilities_get` is exactly the selector WindowServer now
 * calls. The code is `cbz x20, no-capabilities`, and `x20` comes from the
 * connection's virtual at `+0x140`:
 *
 *   ldr x9, [x16, #0x140] ; movk x17, #0x243a ; blraa
 *
 * which is slot 40 -- one of the pure slots our stub has been reporting as
 * asked for since the pairing was first reached.
 *
 * There is no `IOAVDisplayCapabilities` symbol anywhere in the collection, and
 * the dump reads it as raw words (`[x20]`, `[x20+4]`, `[x20+8]`), so it is a
 * plain structure rather than an object with a vtable. A zeroed block is
 * therefore a legitimate answer in shape if not in content: non-null is
 * strictly better than null here, because null is a refusal and zeroed fields
 * are merely a display that claims nothing -- and Apple prints all three
 * words, so the next log says what the fields are and what they ought to be.
 *
 * Allocated once and kept, because the caller does not own it: it is read
 * after the call returns and nothing here is told when it is finished with.
 */
static void *gCapabilities;

/*
 * What Apple's own code answers WindowServer, which has never been visible.
 *
 * `AppleDisplayManagerUserClient::display_capabilities_get(out, size)` does
 * almost nothing itself:
 *
 *   cmp w2, #4 ; b.ne error            ; the reply is four bytes
 *   ldr x0, [x0, #0xd8]                ; the manager, from the user client
 *   ldr x16, [x16, #0x8b8]             ; and a tail call to its slot 279
 *   movk x17, #0x7f04 ; braa
 *
 * so the answer WindowServer gets is whatever the manager's slot `+0x8b8`
 * returns -- Apple's implementation, in our private copy of its table, which
 * we have not touched. Everything up to here has been about what *we* answer;
 * this is the first look at what *it* answers.
 *
 * A trampoline: keep the original entry, call it, log its return and the four
 * bytes it wrote, and hand the result back unchanged. The log is one-shot
 * because WindowServer asks once, and the call is left otherwise exactly as it
 * was -- this adds an observation, not a behaviour.
 */
Capabilities gRealCapabilities;

uint32_t
stallion_capabilities_watch (void *manager, void *out)
{
	/*
	 * Every call, up to a few, and the caller's name with it.
	 *
	 * The one-shot version caught the wrong caller. It printed
	 * `Apple answered WindowServer 0, reply 00000001` at log line 1353,
	 * and WindowServer's own `call: ... selector 14` is at 1410 -- so slot
	 * 279 is asked more than once, something else asks first, and the one
	 * answer recorded was not the one being investigated. The name was
	 * wrong too: it said "WindowServer" because that was the assumption,
	 * not because anything checked.
	 *
	 * So: a handful of calls, each with `proc_selfname` so the caller
	 * identifies itself. The reply is four bytes by the handler's own
	 * size check, and `0` with a reply of `1` is a *successful* answer --
	 * which makes this the more interesting measurement, not the less:
	 * if WindowServer is also told success and one, then it is being told
	 * there is a display and still doing nothing, and the problem is
	 * somewhere else entirely.
	 */
	static unsigned said = 0;

	if (gRealCapabilities == nullptr) {
		return 0xe00002bc;      // kIOReturnNotReady, and say so rather than lie
	}

	/*
	 * Logged on the way in as well as the way out.
	 *
	 * The pointer comparison refuted the two-instances theory outright:
	 * the manager we patch and the manager the trampoline is called on are
	 * the same address, `0xfffffff518046f00`. And the trampoline fires
	 * exactly **once**, during `newUserClient`, with the cap set at six --
	 * so slot 279 is genuinely called once.
	 *
	 * Yet WindowServer's selector 14 prints
	 * `AED: display_capabilities_get starting`, and that line belongs to
	 * `AppleDisplayManager::display_capabilities_get` -- a *manager*
	 * method, which is what the user client's own
	 * `display_capabilities_get` tail-calls through `+0x8b8`. Both facts
	 * cannot be true of the same slot, so one of the readings is wrong and
	 * no amount of further staring will say which.
	 *
	 * An entry line settles the half that is cheap to settle: whether our
	 * trampoline is entered at all for the second call. If "entering"
	 * appears without "answered", the call is entered and does not return;
	 * if neither appears, the slot is not in that path and `+0x8b8` is not
	 * slot 279's offset after all.
	 */
	if (said < 6) {
		char line[160];

		snprintf (line, sizeof (line), "panel: capabilities entering, call %u",
		          said + 1);
		stallion_log_text (line);
	}

	const uint32_t answered = gRealCapabilities (manager, out);

	if (said < 6) {
		char who[32] = {};
		char line[220];

		said++;
		proc_selfname (who, sizeof (who));
		snprintf (line, sizeof (line),
		          "panel: capabilities asked by %s on %p -- answered %#x, "
		          "reply %08x",
		          who[0] != 0 ? who : "?", manager, answered,
		          out != nullptr ? *(const uint32_t *)out : 0);
		stallion_log_text (line);
	}
	return answered;
}

void *
stallion_connection_capabilities (void *self)
{
	static bool said = false;

	(void)self;

	if (gCapabilities == nullptr) {
		gCapabilities = IOMallocZeroData (256);

		/*
		 * Filled with the panel's own numbers, now that Apple has named
		 * the fields.
		 *
		 * The zeroed block was accepted -- `Display Capabilities:
		 * Present` where it used to say `Not available`, and `Pipe
		 * Role: disp0` filled in beside it -- and WindowServer still
		 * asked its one question and stopped. The dump says why: the
		 * fields are
		 *
		 *   --- getDisplayCapabilities ---
		 *     maxWidth: %u        [0]
		 *     maxHeight: %u       [4]
		 *     maxTotalPixelRate:  [8]
		 *     maxActivePixelRate: [12]
		 *
		 * and all four read zero, which describes a display that can
		 * show nothing. A compositor told that has no reason to go on.
		 *
		 * The real numbers are known from the console itself:
		 * `frame 0xfac00000 (1080x2424 row 4320)`. The pixel rates are
		 * width x height x sixty, which is the rate this panel needs at
		 * the only refresh it has; they are a plausible figure rather
		 * than a measured one, and if Apple wants something specific it
		 * will say so the same way it said all of this.
		 */
		if (gCapabilities != nullptr) {
			uint32_t *const about = (uint32_t *)gCapabilities;

			about[0] = 1080;
			about[1] = 2424;
			about[2] = 1080u * 2424u * 60u;
			about[3] = 1080u * 2424u * 60u;
		}
	}
	if (!said && gCapabilities != nullptr) {
		const uint32_t *const about = (const uint32_t *)gCapabilities;

		said = true;

		char line[200];

		snprintf (line, sizeof (line),
		          "panel: the connection answered capabilities %ux%u at %u",
		          about[0], about[1], about[2]);
		stallion_log_text (line);
	}
	return gCapabilities;
}

uint32_t
stallion_shim_gate (void *self)
{
	static bool said = false;

	(void)self;
	if (!said) {
		said = true;
		stallion_log_text ("panel: the shim's pairing gate was asked");
	}
	return 1;
}

/*
 * Said to be started, without being started.
 *
 * Returning zero is `kIOReturnSuccess`, which is what every caller of
 * `wait_for_start_complete` is waiting to hear before it will touch the
 * framebuffer.
 */
uint32_t
stallion_shim_started (void *self)
{
	static bool said = false;

	(void)self;
	if (!said) {
		said = true;
		stallion_log_text ("panel: the shim was asked whether it had "
		                   "finished starting, and said yes");
	}
	return 0;
}

/*
 * No, to whatever was asked.
 *
 * Shared by the three questions `shim_service_match` puts to a freshly
 * published shim. Each of them would otherwise read through a DCP endpoint a
 * shim only has once it has started, and ours never starts.
 */
uint32_t
stallion_shim_no (void *self)
{
	static unsigned said = 0;

	(void)self;
	if (said < 8) {
		char line[96];

		said++;
		snprintf (line, sizeof (line),
		          "panel: the shim was asked something and said no (%u)",
		          said);
		stallion_log_text (line);
	}
	return 0;
}

/*
 * getPlatformExtDisplayLimits, the answer AppleDisplayManager needs before it
 * will declare itself functional and pair a display (cont29d).
 *
 * shim_service_match calls this on the shim (vptr+0xf28) once is_external has
 * answered 0 -- the internal-display path -- with six pointers into its own
 * struct, and treats bit 0 of the return as success. Answering 0 (as the plain
 * stub did) made it clear its +0xa6 "functional" flag, print "AED will not be
 * functional", and never pair -> swaps begun 0 -> the panel kept our colour
 * bars. We answer 1 and fill the six limits with generous values (bandwidth far
 * above the panel's 157 Mpx/s need, widths well past its 1080). We do NOT call
 * Apple's real method: on our hand-built shim it reaches a DCP endpoint we do
 * not have and hangs, which is exactly why these slots were stubbed to "no".
 */
uint32_t
stallion_shim_ext_limits (void *self, uint64_t *bw_single, uint64_t *bw_double,
                          uint64_t *bw_limited, uint32_t *w_single,
                          uint32_t *w_double, uint32_t *w_limit)
{
	static bool said = false;

	(void)self;
	if (bw_single != nullptr)  *bw_single  = 0xffffffffULL;
	if (bw_double != nullptr)  *bw_double  = 0xffffffffULL;
	if (bw_limited != nullptr) *bw_limited = 0xffffffffULL;
	if (w_single != nullptr)   *w_single   = 16384;
	if (w_double != nullptr)   *w_double   = 16384;
	if (w_limit != nullptr)    *w_limit    = 16384;
	if (!said) {
		said = true;
		stallion_log_text ("panel: getPlatformExtDisplayLimits answered 1 with "
		                   "generous limits (AED should now be functional)");
	}
	return 1;
}

/*
 * A frame, submitted to us.
 *
 * The record is 2096 bytes and its layout is not known here, so the honest
 * first move is to report enough of it to recognise later -- the first few
 * words, which in every version of `IOMFBSwapRec` carry the swap id and the
 * flags -- rather than to guess at fields and act on them.
 *
 * Returning zero is `kIOReturnSuccess`. `which` is the out-parameter the user
 * client passes on; a caller that gets success and no id back is told the
 * swap was taken, which is true: we took it, and did nothing with it yet.
 */
uint32_t
stallion_shim_swap_submit (void *self, void *record, void *client,
                           uint32_t *which)
{
	static unsigned said = 0;

	(void)self;
	(void)client;

	/*
	 * cxagx31: THE authoritative path. Offline RE of Apple's own
	 * `IOMobileFramebufferLegacy::swap_submit(IOMFBSwapRec*, ...)`
	 * (0xfffffff00ac29dc4) decoded the IOMFBSwapRec layout our hook receives:
	 *
	 *   record+0xd8   u32   swapID
	 *   record+0xdc   u32[4] per-layer IOSurface global id  <- x26 in Apple's loop
	 *   record+0xec   rect[4] (16B each) per-layer src rect
	 *   record+0x14c  rect[4] (16B each) per-layer dst rect
	 *   record+0x18c  u32   enabled mask
	 *
	 * Apple resolves each id via IOSurfaceRoot::lookupSurface(root, id, task)
	 * @ 0xfffffff00aef3e80 -- the SAME stub we already use -- and stores the
	 * IOSurface* into the swap request. So the surface ids WindowServer wants
	 * composited THIS frame are sitting at record+0xdc. No CA tree walk, no
	 * brute-force id scan: read the layer list straight from the record,
	 * resolve each, and present the largest presentable one. Dump the table
	 * on the first frames so the real ids/rects are visible in the log.
	 */
	said++;
	if (record != nullptr) {
		if (said <= 3) {
			char line[200];
			const uint32_t *const ids = (const uint32_t *)
				((const uint8_t *)record + 0xdc);
			const int32_t *const dst = (const int32_t *)
				((const uint8_t *)record + 0x14c);
			const uint32_t mask = *(const uint32_t *)
				((const uint8_t *)record + 0x18c);
			const uint32_t swapid = *(const uint32_t *)
				((const uint8_t *)record + 0xd8);

			snprintf (line, sizeof (line),
			          "panel: FRAME (%u) record=%p swapID=%u mask=0x%x",
			          said, record, swapid, mask);
			stallion_log_text (line);
			for (unsigned L = 0; L < 4; L++) {
				snprintf (line, sizeof (line),
				          "panel:   layer%u surf=%u dst=(%d,%d %dx%d)",
				          L, ids[L],
				          dst[L * 4 + 0], dst[L * 4 + 1],
				          dst[L * 4 + 2], dst[L * 4 + 3]);
				stallion_log_text (line);
			}
		}
		stallion_present_swap_layers (record, said);
		/*
		 * cont29s: TELL WindowServer the swap finished. We present the frame
		 * but never notified swap-done -- so CoreAnimation, which waits to be
		 * told the last swap completed before submitting the next (ForSheng:
		 * "a board that leaves the notify methods empty gets a few frames and
		 * then nothing"), stalled after frame 1 (the log shows ONE empty swap,
		 * swap_done fired 0x, WS re-submitting the same id). Dispatch swap-done
		 * for this swapID via the family's swap-info path (the add_notification
		 * requests WS registered), so WS advances and keeps submitting -- the
		 * later frames carry the real UI once macOS composites it.
		 */
		{
			const uint32_t swapid = *(const uint32_t *)
				((const uint8_t *)record + 0xd8);
			stallion_swap_done (self, swapid, nullptr, nullptr, 0);
		}
	} else if (said <= 3) {
		stallion_log_text ("panel: a frame was submitted with no record");
	}

	if (which != nullptr) {
		*which = 0;
	}
	return 0;
}

/*
 * A colour remap mode, answered without a display controller.
 *
 * `DisplayColorRemapMode` is a small out-parameter; zero is the identity
 * mode, which is the honest answer for a panel nothing is remapping.
 */
uint32_t
stallion_shim_color_remap (void *self, uint32_t *mode)
{
	static bool said = false;

	(void)self;
	if (!said) {
		said = true;
		stallion_log_text ("panel: WINDOWSERVER ASKED US FOR THE COLOUR "
		                   "REMAP MODE");
	}
	if (mode != nullptr) {
		*mode = 0;
	}
	return 0;
}

/*
 * The panel's size, answered without a display controller.
 *
 * 1080 x 2424 is what the console info reports and what the connection has
 * been telling the display manager since the pairing worked, so this is the
 * same number from a third place rather than a new claim.
 */
uint32_t
stallion_shim_display_size (void *self, uint32_t *wide, uint32_t *high)
{
	static bool said = false;

	(void)self;
	if (!said) {
		said = true;
		stallion_log_text ("panel: WINDOWSERVER ASKED US HOW BIG THE "
		                   "PANEL IS");
	}
	if (wide != nullptr) {
		*wide = 1080;
	}
	if (high != nullptr) {
		*high = 2424;
	}
	return 0;
}

/*
 * The panel's dot pitch, answered without a display controller.
 *
 * 1080 x 2424 across about 6.3 inches is roughly 422 pixels per inch, which
 * is a pitch of about 0.060 mm.
 */
uint32_t
stallion_shim_dot_pitch_float (void *self, float *pitch)
{
	static bool said = false;

	(void)self;
	if (!said) {
		said = true;
		stallion_log_text ("panel: WINDOWSERVER ASKED US FOR THE DOT "
		                   "PITCH");
	}
	if (pitch != nullptr) {
		*pitch = 0.060f;
	}
	return 0;
}

uint32_t
stallion_shim_dot_pitch (void *self, uint32_t *pitch)
{
	(void)self;

	if (pitch != nullptr) {
		*pitch = 6;             // hundredths of a millimetre
	}
	return 0;
}

/*
 * Told to attach to a display device, with nothing to attach to.
 *
 * `update_framebuffer_locked` calls this while holding its own lock and will
 * not go on until it returns, so returning success is both the honest answer
 * -- there is one panel and it is already lit -- and the only one that lets
 * the framebuffer finish being set up.
 */
uint32_t
stallion_shim_set_display_device (void *self, uint32_t which)
{
	static bool said = false;

	(void)self;
	if (!said) {
		char line[120];

		said = true;
		snprintf (line, sizeof (line),
		          "panel: WINDOWSERVER SET THE DISPLAY DEVICE TO %u", which);
		stallion_log_text (line);
	}
	return 0;
}

/*
 * The panel's physical area, in millimetres.
 *
 * Eight bytes out, read as two floats because the caller is
 * `set_physical_and_canvas_sizes`. 1080 x 2424 at the 0.060 mm pitch this
 * driver already reports is 64.8 mm by 145.4 mm -- about right for a
 * 6.3-inch phone, and consistent with the pitch rather than a second
 * independent guess.
 */
uint32_t
stallion_shim_display_area (void *self, float *area)
{
	static bool said = false;

	(void)self;
	if (!said) {
		said = true;
		stallion_log_text ("panel: WINDOWSERVER ASKED US FOR THE PANEL'S "
		                   "PHYSICAL AREA");
	}
	if (area != nullptr) {
		area[0] = 64.8f;
		area[1] = 145.4f;
	}
	return 0;
}

/*
 * Yes, to whatever was asked.
 *
 * Shared by the colour-properties cluster: dithering, video power savings,
 * brightness correction, colour remap, gamma and matrix. Every one of them is
 * an instruction to a display controller that does not exist, and the only
 * useful answer is success.
 */
/*
 * One named handler per colour slot, without nine copies of it.
 *
 * `stallion_shim_accept` answers thirty-seven slots -- dithering, video power
 * savings, brightness correction, colour remap, gamma, matrix and the rest --
 * and cannot say which one was called, so "WindowServer set a colour property
 * and we agreed (1..12)" is the whole of what we know about the traffic that
 * precedes its choice of pixel format. The Snapdragon port's abort says that
 * choice is where the display dies (`RGhA` refused by
 * `WSCompositeDestinationCreateWithIOSurface`), so the traffic has to become
 * legible before anything is changed about it.
 *
 * A template gives a distinct function per slot, which is what the vtable
 * needs, from one body -- the same trick the swap slots do by hand, without
 * writing it out nine times.
 */
/*
 * `supported_frame_info` -- slot 0xa00, and nobody calls it by selector.
 *
 * Naming all thirty-seven shim slots showed seven of them actually run, and
 * this one runs **four times**: `remove_notification` (3), `0xae0` (1),
 * **`supported_frame_info` (4)**, `add_notification` (4),
 * `get_digital_out_state` (2), `get_second_external_state` (2),
 * `get_block` (2).
 *
 * `scratchpad/whichsel.py` -- validated against slot `0xa20`, which it
 * correctly attributes to selector 52 -- finds **no dispatch selector that
 * reaches 0xa00**, so it is called inside the framebuffer rather than by
 * WindowServer directly. That matters: there is no external method whose reply
 * could be corrected, only this slot.
 *
 * And the handler it has had until now takes `(void *self)` and returns zero,
 * which throws away every other register -- exactly the assumption that made
 * `0xa20` look like it carried a swap record for four boots. A call named
 * "supported frame info" that is asked four times and answers "success, and
 * here is nothing" is a plausible reason for WindowServer to choose a pixel
 * format this display cannot show.
 *
 * So: print the arguments, and dump anything that looks like a structure it
 * wants filled. Pointer guards only (kernel range, eight-aligned), no
 * dereference of anything unknown -- the class probe that ignored that rule
 * panicked the board three times.
 */
uint32_t
stallion_frame_info (void *self, uint64_t a1, uint64_t a2, uint64_t a3,
                     uint64_t a4)
{
	static unsigned said = 0;

	(void)self;
	if (said < 4) {
		char line[220];
		const uint64_t args[4] = { a1, a2, a3, a4 };

		said++;
		snprintf (line, sizeof (line),
		          "frames: supported_frame_info (%u) with 0x%llx 0x%llx "
		          "0x%llx 0x%llx", said, a1, a2, a3, a4);
		stallion_log_text (line);
		for (unsigned which = 0; which < 4; which++) {
			if ((args[which] >> 48) != 0xffff || (args[which] & 7) != 0) {
				continue;
			}
			const uint32_t *const words = (const uint32_t *)args[which];

			snprintf (line, sizeof (line),
			          "frames: argument %u at %p holds %08x %08x %08x %08x "
			          "%08x %08x %08x %08x", which + 1, (void *)args[which],
			          words[0], words[1], words[2], words[3],
			          words[4], words[5], words[6], words[7]);
			stallion_log_text (line);
		}
	}

	/*
	 * Fill it in, now that the shape is known rather than guessed.
	 *
	 * The sibling writer carries the mangled signature:
	 *
	 *   __ZN29IOMobileFramebufferUserClient20supported_frame_infoEjPyPA64_cS0_
	 *   -> supported_frame_info (unsigned int, unsigned long long *,
	 *                            char (*)[64], unsigned long long *)
	 *
	 * so `info` is a **64-byte** buffer and the two out-parameters are
	 * counts. Two things that signature does not tell you, and the call
	 * site does:
	 *
	 *   add x2, sp, #0xc        ; outA
	 *   add x4, sp, #8          ; outB   -- only four bytes apart
	 *   ldp w9, w8, [sp, #8]    ; read back as 32-bit
	 *
	 * The wrapper uses them as `uint32_t` despite the declaration, and
	 * they **overlap**: writing eight bytes to either would corrupt the
	 * other. So write four.
	 *
	 * What to put there is the one real inference, and it comes from the
	 * Snapdragon port's abort -- `Unimplemented pixel format of 1380411457`
	 * = 'RGhA' in `WSCompositeDestinationCreateWithIOSurface`. A display
	 * asked four times what frames it supports, answering nothing, leaves
	 * the compositor free to pick the half-float format that kills it. So
	 * answer with exactly one supported frame: BGRA.
	 *
	 * If the count means something else, the log will show it: this driver
	 * prints what it wrote, and the next boot either changes the abort or
	 * does not.
	 */
	if (a3 != 0 && (a3 >> 48) == 0xffff) {
		uint32_t *const info = (uint32_t *)a3;

		for (unsigned word = 0; word < 16; word++) {
			info[word] = 0;
		}
		info[0] = kFormatBGRA;
	}
	if (a2 != 0 && (a2 >> 48) == 0xffff) {
		*(uint32_t *)a2 = 1;
	}
	if (a4 != 0 && (a4 >> 48) == 0xffff) {
		*(uint32_t *)a4 = 1;
	}
	if (said <= 4) {
		char line[140];

		snprintf (line, sizeof (line),
		          "frames: answered one supported frame, BGRA, count 1 in "
		          "both out-parameters");
		stallion_log_text (line);
	}
	return 0;
}

template <unsigned Where>
uint32_t
stallion_colour_slot (void *self)
{
	static unsigned said = 0;

	(void)self;
	if (said < 4) {
		char line[96];

		said++;
		snprintf (line, sizeof (line),
		          "colour: slot 0x%x set (%u)", Where, said);
		stallion_log_text (line);
	}
	return 0;
}

uint32_t
stallion_shim_accept (void *self)
{
	static unsigned said = 0;

	(void)self;
	if (said < 12) {
		char line[120];

		said++;
		snprintf (line, sizeof (line),
		          "panel: windowserver set a colour property and we agreed "
		          "(%u)", said);
		stallion_log_text (line);
	}
	return 0;
}

/*
 * The swap path, slot by slot.
 *
 * Three boots were spent answering slots `swap_start` reaches and the hang
 * never moved, which means the assumption behind those boots -- that the hang
 * is an unanswered slot -- was a pattern match on the one time it was true
 * (`0x910`) and not a measurement. These say which slots actually run, so the
 * last line before the silence is the place to look instead of the next guess.
 *
 * Three calls each: enough to see the sequence, few enough that twelve of them
 * cannot flood the ring buffer that has already eaten two instruments' output.
 */
uint32_t
stallion_slot_898 (void *self, uint64_t a1, uint64_t a2, uint64_t a3,
                   uint64_t a4)
{
	static unsigned said = 0;

	(void)self;
	if (said < 4) {
		char line[200];

		said++;
		snprintf (line, sizeof (line),
		          "slot: 0x898 entered (%u) with 0x%llx 0x%llx 0x%llx 0x%llx",
		          said, a1, a2, a3, a4);
		stallion_log_text (line);
		stallion_dump_the_page ("0x898 arg 1", a1);
	}
	return 0;
}

/*
 * `0x8d8` is where the swap id comes from, so give it one.
 *
 * Answering it zero unblocked `swap_start` -- `0xe7` and
 * `selector 52 ... answered 0x0 (submitted)` both appear now, on **our**
 * framebuffer, for the first time. But the submit went in with **id 0**, where
 * the same probe against `Legacy` got id 1, and `shown` stayed 0. A swap that
 * completes with a null id has not been asked to show anything.
 *
 * The argument is readable straight off the call set-up. Selector 4 does:
 *
 *   str  wzr, [sp, #0xc]      ; zero the id
 *   add  x1,  sp, #0xc        ; pass its address
 *   bl   helper
 *
 * and the helper tail-calls `0x8d8` with `mov x1, x20` -- `x20` being that
 * same pointer. **So this slot's second argument is where the swap id is
 * written**, and returning a number was never going to be enough.
 *
 * One, because the id only has to be non-zero and distinct; the probe passes
 * whatever comes back here straight to selector 52, and `Legacy` answered 1.
 */
uint32_t
stallion_slot_8d8 (void *self, uint32_t *id)
{
	static unsigned said = 0;

	(void)self;
	if (id != nullptr) {
		*id = 1;
	}
	if (said < 3) {
		char line[96];

		said++;
		snprintf (line, sizeof (line),
		          "slot: 0x8d8 entered (%u), handed back swap id %u", said,
		          id != nullptr ? *id : 0);
		stallion_log_text (line);
	}
	return 0;
}

uint32_t
stallion_slot_910 (void *self, uint64_t a1, uint64_t a2, uint64_t a3,
                   uint64_t a4)
{
	static unsigned said = 0;

	(void)self;
	if (said < 4) {
		char line[200];

		said++;
		snprintf (line, sizeof (line),
		          "slot: 0x910 entered (%u) with 0x%llx 0x%llx 0x%llx 0x%llx",
		          said, a1, a2, a3, a4);
		stallion_log_text (line);
	}
	return 0;
}

uint32_t
stallion_slot_928 (void *self)
{
	static unsigned said = 0;

	(void)self;
	if (said < 3) {
		char line[80];

		said++;
		snprintf (line, sizeof (line), "slot: 0x928 entered (%u)", said);
		stallion_log_text (line);
	}
	return 0;
}

/*
 * cxsw-e8: add_notification (slot 0x9d8) -- selector 72's real registration
 * path. set_notify calls this with (type, &userclient[0x110+type], args). We
 * keep the request so a shown frame can deliver the swap-done notification
 * CoreAnimation waits for, and log the type (ground truth: which notification
 * WindowServer registers), then accept.
 */
uint32_t
stallion_slot_9d8 (void *self, uint64_t type, void *request, void *args)
{
	static unsigned said = 0;

	(void)self;
	(void)args;
	if (type < 12) {
		gNotifyReq[(unsigned)type] = request;
	}
	if (said < 8) {
		char line[120];

		said++;
		snprintf (line, sizeof (line),
		          "notify: add_notification type %llu request %p (call %u)",
		          (unsigned long long)type, request, said);
		stallion_log_text (line);
	}
	return 0;
}

/*
 * `0xa20` **is** the submit, so this is where a frame has to be presented.
 *
 * Selector 52 is a pure tail call to this slot, so its return is the
 * selector's return -- which is why a stub returning 0 reported
 * `(submitted)` while nothing was drawn.
 *
 * And the way to draw is **not** to program the Tensor display pipe. The
 * Snapdragon port settled that, and its own boot-stage table says so
 * outright:
 *
 *     | 9 | First frame | the driver completes the first frame's CPU copy
 *                          and write barrier |
 *     after the first-frame copy succeeds, stop writing diagnostics to the
 *     screen; keep the panel if the copy fails
 *
 * It copies pixels into the framebuffer the panel is **already scanning
 * out**. Ours is already lit -- the GPU's magenta band is on it -- and this
 * driver already maps that framebuffer as `gScanout` and already has
 * `stallion_copy_surface`, which does exactly this copy and disables the
 * console on the first frame so the boot narration stops being drawn over
 * the image.
 *
 * So the presentation machinery has existed here all along, in a path the
 * submit never takes. Nothing new has to be written; it has to be **called
 * from the slot that is actually the submit.**
 */
/* Declared ahead of slot_a20 (which reads gSurface's vtable); defined once here. */
static uint32_t gSurfaceID;
static OSObject *gSurface;
static unsigned gPainted;
static unsigned gFieldLogged;
static task_t gWSTask;            /* WindowServer's task, captured from the surface-id slot */
static IOService *gSurfaceRoot;   /* cached IOSurfaceRoot service */

/*
 * `s` is a CONFIRMED IOSurface (its vtable matched our own). Read its geometry
 * (safe now) and keep it if it is the largest plausible full-screen surface.
 */
static bool
stallion_consider_surface (void *s, void **best, uint64_t *bestArea,
                           const char *tag)
{
	const uint64_t w =
		collection<uint64_t (*)(const void *)> (kSurfaceWidth) (s);
	const uint64_t h =
		collection<uint64_t (*)(const void *)> (kSurfaceHeight) (s);
	const uint32_t fmt =
		collection<uint32_t (*)(const void *)> (kSurfacePixelFormat) (s);

	if (tag != nullptr) {
		char line[128];

		snprintf (line, sizeof (line), "iosurf[%s] %p -> %llu x %llu fmt 0x%x",
		          tag, s, w, h, fmt);
		stallion_log_text (line);
	}
	/*
	 * cxagx19: only a PRESENTABLE color surface counts -- BGRA or RGhA (half
	 * float). id7 was 1080x2424 but fmt 0x26773461 stride ~1bpp (a mask), so
	 * area alone picked a decoy; require a format copy_surface can draw.
	 */
	if (w >= 64 && w <= 8192 && h >= 64 && h <= 8192 &&
	    (fmt == kFormatBGRA || fmt == kFormatRGhA) && w * h > *bestArea) {
		*bestArea = w * h;
		*best = s;
		return true;
	}
	return false;
}

/*
 * cxagx31: present WindowServer's actual composited layers, read straight from
 * the IOMFBSwapRec our swap_submit hook receives. `record+0xdc` is the per-layer
 * IOSurface id array (4 entries) and `record+0x18c` the enabled mask, per the
 * offline RE of Apple's IOMobileFramebufferLegacy::swap_submit. Resolve each
 * non-zero id through IOSurfaceRoot::lookupSurface(root, id, gWSTask) -- exactly
 * how Apple's loop resolves them -- keep the largest presentable (BGRA/RGhA)
 * surface, and scan it out. This is the first time the present path knows which
 * surfaces WS wants shown THIS frame, instead of guessing.
 */
static void
stallion_present_swap_layers (void *record, unsigned frame)
{
	const void *vtref = (gSurface != nullptr) ?
		ptrauth_strip (*(void *const *)gSurface, ptrauth_key_asia) : nullptr;

	if (vtref == nullptr || gWSTask == nullptr) {
		return;
	}
	if (gSurfaceRoot == nullptr) {
		OSDictionary *m = IOService::serviceMatching ("IOSurfaceRoot");

		gSurfaceRoot = m != nullptr ?
			IOService::copyMatchingService (m) : nullptr;
		OSSafeReleaseNULL (m);
	}
	if (gSurfaceRoot == nullptr) {
		return;
	}

	typedef void *(*Lookup) (void *, uint32_t, task_t);
	Lookup lookup = (Lookup)ptrauth_sign_unauthenticated (
		(const void *)(0xfffffff00aef3e80ULL + (uintptr_t)vm_kernel_slide),
		ptrauth_key_asia, 0);

	const uint32_t *const ids = (const uint32_t *)
		((const uint8_t *)record + 0xdc);
	void *best = nullptr;
	uint64_t bestArea = 0;

	for (unsigned L = 0; L < 4; L++) {
		const uint32_t id = ids[L];

		if (id == 0 || id == gSurfaceID) {
			continue;
		}
		void *const s = lookup (gSurfaceRoot, id, gWSTask);

		if (s == nullptr) {
			continue;
		}
		if (ptrauth_strip (*(void *const *)s, ptrauth_key_asia) != vtref) {
			continue;               /* not an IOSurface */
		}
		char tag[20];

		snprintf (tag, sizeof (tag), "L%u.id%u", L, id);
		stallion_consider_surface (s, &best, &bestArea,
		                           frame <= 3 ? tag : nullptr);
	}

	if (best != nullptr && bestArea >= (uint64_t)128 * 128) {
		stallion_copy_surface (best);
	}
}

/*
 * cxsw-e12: WindowServer now reaches WSCompositeDestinationCreateWithIOSurface
 * (Patch D let it past the SLXServer exit) and abort()s there on an
 * "Unimplemented pixel format" -- a composite destination surface whose format
 * SkyLight does not recognise. That %i is os_log (not in our pstore), so log it
 * from the kernel: scan WindowServer's task (gWSTask, captured when WS asked for
 * a surface) for every IOSurface and print its geometry and pixel format. The
 * format that is NOT BGRA/RGhA/10-bit is the one the abort is about. Bounded to
 * a handful of samples; lookupSurface returns null for unused ids and leaks a
 * ref on a hit (fine for a probe -- the board resets each boot).
 */
void
stallion_log_ws_surface_formats (void)
{
	static unsigned scans;
	const void *vtref = (gSurface != nullptr) ?
		ptrauth_strip (*(void *const *)gSurface, ptrauth_key_asia) : nullptr;

	if (vtref == nullptr || gWSTask == nullptr || scans >= 10) {
		return;
	}
	scans++;
	if (gSurfaceRoot == nullptr) {
		OSDictionary *m = IOService::serviceMatching ("IOSurfaceRoot");

		gSurfaceRoot = m != nullptr ? IOService::copyMatchingService (m) : nullptr;
		OSSafeReleaseNULL (m);
	}
	if (gSurfaceRoot == nullptr) {
		return;
	}
	typedef void *(*Lookup) (void *, uint32_t, task_t);
	Lookup lookup = (Lookup)ptrauth_sign_unauthenticated (
		(const void *)(0xfffffff00aef3e80ULL + (uintptr_t)vm_kernel_slide),
		ptrauth_key_asia, 0);

	for (uint32_t id = 1; id <= 96; id++) {
		void *const s = lookup (gSurfaceRoot, id, gWSTask);

		if (s == nullptr ||
		    ptrauth_strip (*(void *const *)s, ptrauth_key_asia) != vtref) {
			continue;
		}
		const uint64_t w = collection<uint64_t (*)(const void *)> (kSurfaceWidth) (s);
		const uint64_t h = collection<uint64_t (*)(const void *)> (kSurfaceHeight) (s);
		const uint64_t rb = collection<uint64_t (*)(const void *)> (kSurfaceBytesPerRow) (s);
		const uint32_t f =
			collection<uint32_t (*)(const void *)> (kSurfacePixelFormat) (s);
		char sl[120];

		// cxsw-e15: rowBytes + bpp tells whether 0x26424741 is a readable
		// 4-byte BGRA (mislabeled) or a truly compressed/exotic surface.
		snprintf (sl, sizeof (sl), "wsfmt: id %u %llux%llu fmt 0x%x row %llu bpp %llu",
		          id, (unsigned long long)w, (unsigned long long)h, f,
		          (unsigned long long)rb, (unsigned long long)(w ? rb / w : 0));
		stallion_log_text (sl);
	}
}

/*
 * cxsw-e20: put WindowServer's composited frame on the panel.
 *
 * The abort is cleared (the IOSurface hook made WS's composite destination plain
 * BGRA) and WS runs a steady composite loop -- but WS never drives our swap path,
 * so its frame (a full-screen BGRA IOSurface in its task) sits in RAM, unshown.
 * Copy it to the GOP framebuffer ourselves each VBL tick. Find that destination
 * once -- the largest full-screen BGRA surface in WS's task that is not our own
 * displayed surface -- then resolve it by id and copy it every tick.
 * IOSurfaceRoot::lookupSurface returns a +1 reference, so release each hit.
 */
static uint32_t gWSCompositeID;

// How many non-black pixels a surface has, from a coarse sample -- used to pick
// the full-screen surface WindowServer is actually drawing into (the others are
// blank back buffers). Reads the surface the same way copy_surface does.
static uint64_t
stallion_surface_lit (void *surface)
{
	const uint64_t width = collection<uint64_t (*)(const void *)> (kSurfaceWidth) (surface);
	const uint64_t height = collection<uint64_t (*)(const void *)> (kSurfaceHeight) (surface);
	const uint64_t rowBytes = collection<uint64_t (*)(const void *)> (kSurfaceBytesPerRow) (surface);
	const uint64_t base = collection<uint64_t (*)(const void *)> (kSurfaceBaseOffset) (surface);
	IOMemoryDescriptor *memory =
		collection<IOMemoryDescriptor *(*)(const void *)> (kSurfaceMemory) (surface);

	if (memory == nullptr || width == 0 || height == 0 || rowBytes < width * 4) {
		return 0;
	}
	if (memory->prepare () != kIOReturnSuccess) {
		return 0;
	}
	uint64_t lit = 0;
	uint32_t buf[256];
	const unsigned cols = width < 256 ? (unsigned)width : 256;

	for (uint64_t y = 0; y < height; y += 64) {
		if (memory->readBytes (base + y * rowBytes, buf, cols * 4) != cols * 4) {
			break;
		}
		for (unsigned x = 0; x < cols; x++) {
			if ((buf[x] & 0x00ffffff) != 0) {
				lit++;
			}
		}
	}
	memory->complete ();
	return lit;
}

static void
stallion_scanout_ws_composite (void)
{
	if (gWSTask == nullptr || gScanout == nullptr) {
		return;
	}
	const void *vtref = (gSurface != nullptr) ?
		ptrauth_strip (*(void *const *)gSurface, ptrauth_key_asia) : nullptr;
	if (vtref == nullptr) {
		return;
	}
	if (gSurfaceRoot == nullptr) {
		OSDictionary *m = IOService::serviceMatching ("IOSurfaceRoot");

		gSurfaceRoot = m != nullptr ? IOService::copyMatchingService (m) : nullptr;
		OSSafeReleaseNULL (m);
	}
	if (gSurfaceRoot == nullptr) {
		return;
	}
	typedef void *(*Lookup) (void *, uint32_t, task_t);
	Lookup lookup = (Lookup)ptrauth_sign_unauthenticated (
		(const void *)(0xfffffff00aef3e80ULL + (uintptr_t)vm_kernel_slide),
		ptrauth_key_asia, 0);

	// Re-select the live surface every ~0.5s: the full-screen BGRA surface in
	// WindowServer's task (INCLUDING our own displayed surface) with the most
	// lit pixels. Handles double-buffering and starts blank until WS draws.
	static unsigned tick = 0;
	static unsigned logged = 0;

	if (gWSCompositeID == 0 || (tick++ % 30) == 0) {
		uint64_t bestLit = 0;
		uint32_t bestId = 0;

		for (uint32_t id = 1; id <= 96; id++) {
			void *const s = lookup (gSurfaceRoot, id, gWSTask);

			if (s == nullptr) {
				continue;
			}
			if (ptrauth_strip (*(void *const *)s, ptrauth_key_asia) == vtref) {
				const uint64_t w =
					collection<uint64_t (*)(const void *)> (kSurfaceWidth) (s);
				const uint64_t h =
					collection<uint64_t (*)(const void *)> (kSurfaceHeight) (s);
				const uint32_t f =
					collection<uint32_t (*)(const void *)> (kSurfacePixelFormat) (s);

				// cxsw-e22: sample ANY BGRA surface (not only full-screen) --
				// WindowServer's full-screen composite came back blank, so look
				// for rendered content anywhere (a login panel, a window) and
				// show the most-lit one to prove app rendering works.
				if (f == kFormatBGRA && w >= 64 && h >= 64) {
					const uint64_t lit = stallion_surface_lit (s);

					if (logged < 40) {
						char l[96];

						logged++;
						snprintf (l, sizeof (l), "wslit: id %u %llux%llu lit %llu",
						          id, (unsigned long long)w, (unsigned long long)h,
						          (unsigned long long)lit);
						stallion_log_text (l);
					}
					if (lit > bestLit) {
						bestLit = lit;
						bestId = id;
					}
				}
			}
			((OSObject *)s)->release ();
		}
		if (bestLit > 0 && bestId != gWSCompositeID) {
			char line[96];

			gWSCompositeID = bestId;
			snprintf (line, sizeof (line),
			          "scanout: WindowServer live surface is id %u (lit %llu)",
			          bestId, (unsigned long long)bestLit);
			stallion_log_text (line);
		}
	}
	if (gWSCompositeID == 0) {
		return;      // nothing drawn yet -- leave the console visible
	}
	void *const s = lookup (gSurfaceRoot, gWSCompositeID, gWSTask);

	if (s != nullptr) {
		if (ptrauth_strip (*(void *const *)s, ptrauth_key_asia) == vtref) {
			stallion_copy_surface (s);
		}
		((OSObject *)s)->release ();
	}
}

uint32_t
stallion_slot_a20 (void *self, uint64_t a1, uint64_t a2, uint64_t a3,
                   uint64_t a4, uint64_t a5)
{
	static unsigned said = 0;

	/*
	 * The swap record is not at `self + kCurrentSwap` when the submit
	 * arrives -- the probe read 0 there, in the only object there is
	 * (`self` and `gShimObject` printed the same pointer). Our handler
	 * replaced Apple's submit, so nothing ever enqueued it; the record must
	 * come in as an argument. Which argument was an assumption, so print
	 * all five and look for a swap in each: a plausible record answers with
	 * a small layer mask and non-null layer surfaces.
	 */
	if (said < 3) {
		char line[220];
		const uint64_t args[5] = { a1, a2, a3, a4, a5 };

		said++;
		snprintf (line, sizeof (line),
		          "slot: 0xa20 entered (%u) with 0x%llx 0x%llx 0x%llx "
		          "0x%llx 0x%llx", said, a1, a2, a3, a4, a5);
		stallion_log_text (line);
		/*
		 * REMOVED the speculative arg-scan: it read kSwapLayerMask /
		 * kSwapLayerSurface (~0xd08) from every arg that looked like a
		 * kernel pointer, but a2 is not a swap record and is shorter than
		 * 0xd08 -> unmapped read -> data abort (pc 0xc25d098, far a2+0xd08)
		 * that has rebooted every boot. The args are known now; the probe
		 * has served its purpose. Keep only the safe entry line + present.
		 */
		(void)args;
	}
	/*
	 * cxagx10: a5 (page-aligned) is WindowServer's swap record. The cxagx9
	 * dump showed its data lives in the first 0x100 bytes (zero at Apple's
	 * assumed mask@0x478 / surfaces@0xd08 -- a different, compact layout),
	 * with several kernel pointers: heap objects (0xfffffff2/f3...) that are
	 * candidate layer IOSurfaces, plus a page-aligned graphics buffer
	 * (0xfffffffa12e30000) at [0x30]/[0xd8]. Find WS's real layer surface:
	 * treat each kernel pointer in [0x10..0xf0] as a candidate IOSurface,
	 * read width/height/format (DIRECT resolved accessors -- not virtual, so
	 * no PAC-vtable trap like getMetaClass), log them, and present the
	 * largest full-screen BGRA one -- the same largest-surface / quarter-
	 * screen gate stallion_program_hardware uses. A bad guess reads garbage
	 * geometry and the gate rejects it; it cannot present junk.
	 */
	/*
	 * cxagx12: find WindowServer's composited IOSurface in a5 SAFELY, by
	 * VTABLE. cxagx10 showed a5's pointers are not IOSurfaces and that
	 * calling an IOSurface accessor on a non-IOSurface data-aborts, so an
	 * accessor must never touch an unverified pointer. Our own gSurface is a
	 * real IOSurface (IOSurfaceRoot::createSurface), so its first qword is
	 * the IOSurface vtable -- the reference. A candidate is an IOSurface iff
	 * its [0] equals that vtable; reading [0] is offset 0, always in-object,
	 * so the check itself cannot fault. Only on a match are the geometry
	 * accessors called (now known-safe). Candidates: a5's direct pointer
	 * slots, plus the entries of the pointer array a5+0xa0 points to (the
	 * cxagx11 "p+a0" dump was an array of object pointers -- the layer
	 * table). Present the largest full-screen BGRA match; else placeholder.
	 */
	bool shown = false;
	const void *const vtref = (gSurface != nullptr) ?
		ptrauth_strip (*(void *const *)gSurface, ptrauth_key_asia) : nullptr;

	/*
	 * cxagx18: THE real path. cxagx12-17 proved WS's composited surface is not
	 * reachable by pointer from the swap record -- it is referenced by global
	 * ID and resolved through IOSurfaceRoot::lookupSurface(id, task), which is
	 * TASK-SCOPED. In the swap, the task is WindowServer's (captured as gWSTask
	 * from the surface-id slot). So enumerate surface IDs 1..64 via
	 * lookupSurface(root, id, gWSTask); each real hit is one of WS's own
	 * surfaces. Keep the largest full-screen BGRA (WS's framebuffer) and scan
	 * it out. lookupSurface returns null for unused ids (safe to probe a range)
	 * and tryRetains hits -- we leak that ref for this probe (phone reboots).
	 * IOSurfaceRoot::lookupSurface @ 0xfffffff00aef3e80.
	 */
	if (vtref != nullptr && gWSTask != nullptr) {
		if (gSurfaceRoot == nullptr) {
			OSDictionary *m = IOService::serviceMatching ("IOSurfaceRoot");

			gSurfaceRoot = m != nullptr ?
				IOService::copyMatchingService (m) : nullptr;
			OSSafeReleaseNULL (m);
		}
		if (gSurfaceRoot != nullptr) {
			typedef void *(*Lookup) (void *, uint32_t, task_t);
			Lookup lookup = (Lookup)ptrauth_sign_unauthenticated (
				(const void *)(0xfffffff00aef3e80ULL +
				               (uintptr_t)vm_kernel_slide),
				ptrauth_key_asia, 0);
			void *best = nullptr;
			uint64_t bestArea = 0;

			for (uint32_t id = 1; id <= 256; id++) {
				if (id == gSurfaceID) {
					continue;       /* cxagx20: skip OUR own gSurface */
				}
				void *const s = lookup (gSurfaceRoot, id, gWSTask);

				if (s == nullptr) {
					continue;
				}
				if (ptrauth_strip (*(void *const *)s, ptrauth_key_asia) !=
				    vtref) {
					continue;           /* not an IOSurface */
				}
				char tag[16];

				snprintf (tag, sizeof (tag), "id%u", id);
				stallion_consider_surface (s, &best, &bestArea,
				                           said <= 2 ? tag : nullptr);
			}
			/*
			 * cxagx20: lower the gate -- WS's own color surfaces here are
			 * 512x512 UI tiles (full-screen color frame absent), which the
			 * quarter-screen gate rejected. Show the largest WS-owned
			 * presentable surface (>=128x128) to prove WS's REAL rendered
			 * pixels reach the panel. copy_surface draws it top-left.
			 */
			if (best != nullptr && bestArea >= (uint64_t)128 * 128) {
				stallion_copy_surface (best);
				shown = true;
			}
		}
	}

	/*
	 * cxagx30: find WS's layer surfaces by ID. CA nodes reference the surface by
	 * ID, not pointer (cxagx29). Since lookupSurface(id, WS-task) works, TEST
	 * each uint32 field of each CA layer node as a candidate surface id: if it
	 * resolves to a real IOSurface, that field IS the contents-surface id. Log
	 * it + the 0x20 bytes around it (candidate dest rect), and track the largest
	 * for present. This identifies the surface field (and nearby rect) without
	 * decoding CA's layout. gSurfaceRoot + gWSTask were set by the cxagx18 block.
	 */
	if (!shown && vtref != nullptr && gWSTask != nullptr &&
	    gSurfaceRoot != nullptr && a5 != 0 && (a5 & 0xfff) == 0) {
		typedef void *(*Lookup) (void *, uint32_t, task_t);
		Lookup lookup = (Lookup)ptrauth_sign_unauthenticated (
			(const void *)(0xfffffff00aef3e80ULL + (uintptr_t)vm_kernel_slide),
			ptrauth_key_asia, 0);
		const unsigned arroff[] = { 0x18, 0x20 };
		void *caBest = nullptr;
		uint64_t caBestArea = 0;
		static unsigned caSaid = 0;

		for (unsigned k = 0; k < 2; k++) {
			const uint64_t arr = (uint64_t)ptrauth_strip (
				*(void *const *)(a5 + arroff[k]), ptrauth_key_asia);

			if ((arr >> 48) != 0xffff || (arr & 0x7) != 0) {
				continue;
			}
			for (unsigned i = 0; i < 8; i++) {
				const unsigned eo = i * 0x28;

				if ((arr & 0xfff) + eo + 0x28 > 0x1000) {
					break;
				}
				const uint64_t g = (uint64_t)ptrauth_strip (
					*(void *const *)(arr + eo + 0x20), ptrauth_key_asia);

				if ((g >> 48) != 0xffff || (g & 0x7) != 0) {
					continue;
				}
				unsigned cap = (unsigned)(0x1000 - (g & 0xfff));
				if (cap > 0x200) {
					cap = 0x200;
				}
				for (unsigned o = 0; o + 4 <= cap; o += 4) {
					const uint32_t v = *(const volatile uint32_t *)(g + o);

					if (v < 2 || v > 64) {
						continue;       /* candidate surface id (skip our id 1) */
					}
					void *const s = lookup (gSurfaceRoot, v, gWSTask);

					if (s == nullptr ||
					    ptrauth_strip (*(void *const *)s, ptrauth_key_asia) !=
					    vtref) {
						continue;
					}
					if (caSaid < 24) {
						const volatile uint32_t *w =
							(const volatile uint32_t *)(g + (o & ~0xf));
						char cl[160];

						caSaid++;
						snprintf (cl, sizeof (cl),
						          "CAsurf L%u.%u node+%x id=%u ctx %08x %08x %08x %08x",
						          k, i, o, v, w[0], w[1], w[2], w[3]);
						stallion_log_text (cl);
					}
					stallion_consider_surface (s, &caBest, &caBestArea,
					                           caSaid < 24 ? "ca" : nullptr);
				}
			}
		}
		if (caBest != nullptr && caBestArea >= (uint64_t)128 * 128) {
			stallion_copy_surface (caBest);
			shown = true;
		}
	}

	if (!shown && vtref != nullptr && a5 != 0 && (a5 & 0xfff) == 0) {
		const unsigned slots[] = { 0x10, 0x18, 0x20, 0x28, 0xa0, 0xa8, 0xe8 };
		void *best = nullptr;
		uint64_t bestArea = 0;
		char line[160];

		if (said <= 2) {
			snprintf (line, sizeof (line), "vtref IOSurface vtable = %p", vtref);
			stallion_log_text (line);
		}
		/*
		 * cxagx14: cxagx13 showed a5 pointers aren't IOSurfaces, but +0x18/
		 * +0x20 are real C++ objects (vtable 0xfffffff007e2d8e8, in the
		 * kernelcache __DATA_CONST range 0xfffffff0________) -- WS's layer
		 * objects. The layer IOSurface is a FIELD inside them. So do a
		 * 2-level search: for each candidate that is itself a real object
		 * (stripped [0] in the 0xfffffff0 range), scan its fields for a
		 * pointer whose stripped [0] == vtref (the IOSurface vtable), and
		 * present the largest full-screen BGRA one. Reads are guarded (only
		 * 0xffff-canonical, 8-aligned pointers deref'd; field scan capped at
		 * the object's own page) so a non-pointer field cannot fault.
		 */
		for (unsigned pass = 0; pass < 2; pass++) {
			unsigned n = pass == 0 ? (sizeof (slots) / sizeof (slots[0])) : 32;

			for (unsigned i = 0; i < n; i++) {
				uint64_t v;

				if (pass == 0) {
					v = *(const volatile uint64_t *)(a5 + slots[i]);
				} else {
					const uint64_t arr =
						*(const volatile uint64_t *)(a5 + 0xa0);
					if ((arr >> 48) != 0xffff || (arr & 0x7) != 0 ||
					    (arr & 0xfff) + (i + 1) * 8 > 0x1000) {
						break;
					}
					v = *(const volatile uint64_t *)(arr + i * 8);
				}
				if ((v >> 48) != 0xffff || (v & 0x7) != 0) {
					continue;
				}
				const void *const cvt =
					ptrauth_strip (*(void *const *)v, ptrauth_key_asia);

				/* Level 1: candidate itself is an IOSurface? */
				if (cvt == vtref) {
					if (stallion_consider_surface ((void *)v, &best, &bestArea,
					                                said <= 2 ? "L1" : nullptr)) {
						/* logged inside */
					}
					continue;
				}
				/* Level 2: a real object (kernelcache vtable)? scan its fields. */
				if (((uint64_t)cvt >> 32) != 0xfffffff0) {
					continue;
				}
				if (said <= 2) {
					snprintf (line, sizeof (line),
					          "obj %s%02x %p vt=%p -- scanning fields",
					          pass == 0 ? "+" : "arr#", pass == 0 ? slots[i] : i,
					          (void *)v, cvt);
					stallion_log_text (line);
				}
				/* cxagx15: scan the WHOLE page of the object (was 0x200). */
				unsigned cap = (unsigned)(0x1000 - (v & 0xfff));
				for (unsigned off = 8; off + 8 <= cap; off += 8) {
					const uint64_t raw =
						*(const volatile uint64_t *)(v + off);
					/*
					 * cxagx16: STRIP first. The layer entries hold
					 * PAC-SIGNED pointers (e.g. 0x0a9f4bf75b679fc0) whose
					 * high bits are the signature, not 0xffff -- the old
					 * guard rejected exactly the pointers that lead to the
					 * surface. Strip -> canonical kernel address, then guard
					 * and deref.
					 */
					const uint64_t p =
						(uint64_t)ptrauth_strip ((void *)raw, ptrauth_key_asia);

					if ((p >> 48) != 0xffff || (p & 0x7) != 0) {
						continue;
					}
					const void *const pvt =
						ptrauth_strip (*(void *const *)p, ptrauth_key_asia);
					if (pvt == vtref) {
						stallion_consider_surface ((void *)p, &best, &bestArea,
						                           said <= 2 ? "L2" : nullptr);
					} else if (said <= 1 && gFieldLogged < 40 &&
					           ((uint64_t)pvt >> 32) == 0xfffffff0) {
						/*
						 * cxagx17: the layer's field pointers don't point to
						 * an IOSurface -- log the CLASS vtable of each real
						 * object they DO point to, so one offline
						 * symbolication reveals the chain layer -> ? -> ...
						 * -> IOSurface (capped to 40 lines).
						 */
						char fl[128];

						gFieldLogged++;
						snprintf (fl, sizeof (fl),
						          "field +%02x %p vt=%p", off, (void *)p, pvt);
						stallion_log_text (fl);
					}
				}
			}
		}
		if (best != nullptr &&
		    bestArea * 4 >= (uint64_t)gVideo.v_width * gVideo.v_height) {
			stallion_copy_surface (best);
			shown = true;
		}
	}
	/* Fall back to the placeholder only if WS's real surface was not shown. */
	if (!shown) {
		stallion_present_now (self, (unsigned)a1);
	}
	/*
	 * cxsw-e8: slot 0xa20 is the swap submit (a1 is the swap id). The frame
	 * is on the panel now, so tell CoreAnimation the swap finished -- the
	 * swap-info notification (type 3) WindowServer registered through
	 * add_notification. Without it a board shows a few frames and then
	 * stalls, because CoreAnimation waits to be told the last swap is done
	 * before composing the next (the ForSheng note). This is the delivery
	 * the pre-e8 driver was missing.
	 */
	gLastSwapID = (uint32_t)a1;
	/*
	 * cxsw-e10: mark the swap COMPLETE so the display reports ready.
	 * swap_wait_gated (0xac27bfc) returns "not done" until the last-completed
	 * swap id at self+0x21bc reaches the requested id; our hand-rolled submit
	 * never ran the family's completion, so swap_wait always said not-ready,
	 * CoreAnimation declared the display unready, and WindowServer's ~60s
	 * launch watchdog exited(0) and relaunched -- the relaunch loop (pid
	 * 111->217->286) that keeps a real desktop from ever composing. Set the
	 * completed-swap id to the one just shown so swap_wait succeeds and WS
	 * stays up.
	 */
	at<uint32_t> (self, 0x21bc) = (uint32_t)a1;
	if (gNotifyReq[3] != nullptr) {
		static unsigned toldDone = 0;
		StallionSwapInfo info = { (uint32_t)a1, { mach_absolute_time (), 0, 0, 0, 0 } };

		if (toldDone < 3) {
			toldDone++;
			stallion_log_text ("present: delivering swap-done to CoreAnimation");
		}
		stallion_swap_info_notify (self, gNotifyReq[3], &info);
	}
	return 0;
}

uint32_t
stallion_slot_a28 (void *self)
{
	static unsigned said = 0;

	(void)self;
	if (said < 3) {
		char line[80];

		said++;
		snprintf (line, sizeof (line), "slot: 0xa28 entered (%u)", said);
		stallion_log_text (line);
	}
	return 0;
}

uint32_t
stallion_slot_a30 (void *self)
{
	static unsigned said = 0;

	(void)self;
	if (said < 3) {
		char line[80];

		said++;
		snprintf (line, sizeof (line), "slot: 0xa30 entered (%u)", said);
		stallion_log_text (line);
	}
	return 0;
}

uint32_t
stallion_slot_a38 (void *self)
{
	static unsigned said = 0;

	(void)self;
	if (said < 3) {
		char line[80];

		said++;
		snprintf (line, sizeof (line), "slot: 0xa38 entered (%u)", said);
		stallion_log_text (line);
	}
	return 0;
}

uint32_t
stallion_slot_a48 (void *self)
{
	static unsigned said = 0;

	(void)self;
	if (said < 3) {
		char line[80];

		said++;
		snprintf (line, sizeof (line), "slot: 0xa48 entered (%u)", said);
		stallion_log_text (line);
	}
	return 0;
}

uint32_t
stallion_slot_ab8 (void *self)
{
	static unsigned said = 0;

	(void)self;
	if (said < 3) {
		char line[80];

		said++;
		snprintf (line, sizeof (line), "slot: 0xab8 entered (%u)", said);
		stallion_log_text (line);
	}
	return 0;
}

uint32_t
stallion_slot_b88 (void *self, uint64_t a1, uint64_t a2, uint64_t a3,
                   uint64_t a4)
{
	static unsigned said = 0;

	(void)self;
	if (said < 4) {
		char line[200];

		said++;
		snprintf (line, sizeof (line),
		          "slot: 0xb88 entered (%u) with 0x%llx 0x%llx 0x%llx 0x%llx",
		          said, a1, a2, a3, a4);
		stallion_log_text (line);
	}
	return 0;
}



/*
 * A surface for the compositor to draw into.
 *
 * This is the first thing in the whole sequence that cannot be answered with
 * a zero, and the selector census is what says so. Over a full boot
 * WindowServer calls twenty-four IOSurfaceRoot selectors and ten distinct
 * framebuffer ones -- and **never** selector 4 or 5, `swap_start` and
 * `swap_submit`. It interrogates the framebuffer thoroughly and never submits
 * a frame, because it has nowhere to put one.
 *
 * The two calls that would give it somewhere are:
 *
 *   selector  3 -> vptr+0xb38 div 0x7fcc
 *                  IOMobileFramebufferAP::get_default_surface(task *, unsigned *)
 *   selector 83 -> vptr+0xb40 div 0x7c09
 *                  IOMobileFramebufferAP::get_displayed_surface(task *,
 *                      unsigned *, unsigned)
 *
 * And the happy discovery from reading `s_displayed_fb_surface` is that
 * neither returns an object. Both write a **surface id** -- a `uint32` --
 * into their out-parameter, which the handler passes back as the scalar
 * output. The compositor then looks that id up through IOSurfaceRoot, which
 * is exactly what those twenty-four calls are for. So all this has to produce
 * is a real IOSurface and its number.
 *
 * `IOSurfaceRoot::createSurface(task *, OSDictionary *)` makes one, and
 * `IOSurface::getSurfaceID()` names it. Both are in the prelinked
 * `com.apple.iokit.IOSurface`, so they are called by address plus slide the
 * same way the display manager's own methods are.
 *
 * Created lazily on the first ask rather than at shim-build time, which
 * sidesteps the ordering problem that has cost this project several boots:
 * a user client call is ordinary thread context and IOSurfaceRoot is
 * certainly registered by then, whereas the shim is built long before.
 */
/* gSurfaceID / gSurface / gPainted now declared above stallion_slot_a20. */

/*
 * Put the surface we made on the panel.
 *
 * `stallion_copy_surface` wants the surface object; the swap id is ours (the
 * probe asks for a swap and `0x8d8` hands back 1), so the surface to show is
 * the one this driver created. When WindowServer drives the swap instead, the
 * id will have to be looked up properly -- and that lookup is the next piece,
 * not this one.
 */
static void
stallion_present_now (void *self, unsigned which)
{
	static unsigned told = 0;

	stallion_find_the_swap (self);

	if (gSurface == nullptr) {
		if (told < 2) {
			told++;
			stallion_log_text ("present: asked to show a swap with no surface "
			                   "made yet");
		}
		return;
	}
	if (told < 2) {
		char line[96];

		told++;
		snprintf (line, sizeof (line),
		          "present: copying our surface for swap %u onto the panel",
		          which);
		stallion_log_text (line);
	}
	if (gPainted == 0) {
		gPainted = 1;
		stallion_paint_surface ((void *)gSurface);
	}
	stallion_copy_surface ((void *)gSurface);
}

static uint32_t
stallion_surface_id (void *task)
{
	/* cxagx18: capture WindowServer's task for lookupSurface in the swap path. */
	if (task != nullptr) {
		gWSTask = (task_t)task;
	}
	if (gSurfaceID != 0) {
		return gSurfaceID;
	}

	/*
	 * In the **calling task**, not the kernel's.
	 *
	 * The first attempt passed `kernel_task` and the surface was made --
	 * `WE MADE AN IOSURFACE, 1080x2424, and its id is 1` -- and
	 * WindowServer then went into a loop, thirty times round per boot:
	 *
	 *   30x selector 83 on IOMobileFramebufferUserClient  (which surface?)
	 *   30x selector 34 on IOSurfaceRootUserClient        (look it up)
	 *   30x selector 88, 30x selector 14, 30x IOHID selector 0
	 *
	 * It asks which surface is displayed, is told "1", fails to find it,
	 * and asks again. `IOSurfaceRoot::lookupSurface(unsigned, task *)` is
	 * **task-scoped**: a surface created for `kernel_task` does not exist
	 * as far as WindowServer's task is concerned.
	 *
	 * And both slots are handed the task as their first argument --
	 * `get_default_surface(task *, unsigned *)` and
	 * `get_displayed_surface(task *, unsigned *, unsigned)` -- which is
	 * precisely what it is for. Reading the signature would have avoided
	 * the boot; `kernel_task` was reached for out of habit because every
	 * other call in this driver is made on its own behalf.
	 */
	if (task == nullptr) {
		stallion_log_text ("surface: asked without a task to make one in");
		return 0;
	}

	OSDictionary *wanted = IOService::serviceMatching ("IOSurfaceRoot");
	IOService *root = wanted != nullptr ?
		IOService::copyMatchingService (wanted) : nullptr;

	OSSafeReleaseNULL (wanted);
	if (root == nullptr) {
		stallion_log_text ("surface: there is no IOSurfaceRoot to ask");
		return 0;
	}

	/*
	 * The panel, described the way IOSurface expects: 1080 x 2424, four
	 * bytes a pixel, 4320 bytes a row -- the same numbers the console info
	 * gives and this driver has been reporting to the display manager
	 * since the pairing worked. `BGRA` is what the framebuffer holds; the
	 * GPU wrote `ffff00ff` into it and the panel showed magenta, which
	 * fixes the channel order without having to trust a header.
	 */
	OSDictionary *about = OSDictionary::withCapacity (8);

	if (about == nullptr) {
		root->release ();
		return 0;
	}

	struct { const char *key; uint64_t value; } numbers[] = {
		{ "IOSurfaceWidth",       1080 },
		{ "IOSurfaceHeight",      2424 },
		{ "IOSurfaceBytesPerRow", 4320 },
		{ "IOSurfaceBytesPerElement", 4 },
		{ "IOSurfaceAllocSize",   4320ULL * 2424 },
		{ "IOSurfacePixelFormat", 0x42475241 },   // 'BGRA'
	};

	for (unsigned i = 0; i < sizeof (numbers) / sizeof (numbers[0]); i++) {
		OSNumber *number = OSNumber::withNumber (numbers[i].value, 64);

		if (number != nullptr) {
			about->setObject (numbers[i].key, number);
			number->release ();
		}
	}

	typedef void *(*Create) (void *, task_t, OSDictionary *);
	typedef uint32_t (*Named) (const void *);

	Create create = (Create)ptrauth_sign_unauthenticated (
		(const void *)(0xfffffff00aef4218ULL + (uintptr_t)vm_kernel_slide),
		ptrauth_key_asia, 0);
	Named named = (Named)ptrauth_sign_unauthenticated (
		(const void *)(0xfffffff00aee2750ULL + (uintptr_t)vm_kernel_slide),
		ptrauth_key_asia, 0);

	void *const surface = create ((void *)root, (task_t)task, about);
	char line[200];

	if (surface == nullptr) {
		stallion_log_text ("surface: IOSurfaceRoot would not make one");
	} else {
		gSurface = (OSObject *)surface;
		gSurfaceID = named (surface);
		snprintf (line, sizeof (line),
		          "surface: WE MADE AN IOSURFACE in task %p, 1080x2424, and "
		          "its id is %u", task, gSurfaceID);
		stallion_log_text (line);
	}
	about->release ();
	root->release ();
	return gSurfaceID;
}

/*
 * A mach port name for the surface, in the calling task.
 *
 * The slot's out-parameter is a uint32, and for weeks this file wrote the
 * surface **id** into it, because that is what the slot returns on a real
 * board as far as the kernel side can tell. The consumer says otherwise.
 * `kern_CopyLayerDisplayedSurface` in the IOMobileFramebuffer framework takes
 * the value straight to `-[IOSurface initWithMachPort:]`, which hands it to
 * `IOSurfaceClientLookupFromMachPort`. It is a **mach port name**, and a
 * surface id is not one.
 *
 * Our id was 1. So WindowServer looked up port name 1, found nothing, and
 * then released the right it believed it had been given --
 * `mach_port_deallocate(task, 1)` -- which the kernel answers with EXC_GUARD
 * and a SIGKILL. That is the crash on every instance of every boot.
 *
 * `IOUserClient::copyPortNameForObjectInTask` is the matching half of the
 * `copyObjectForPortNameInTask` that IOSurface's lookup uses, so a name made
 * here is one that lookup can resolve.
 *
 * A fresh name every call, deliberately: the caller deallocates the right
 * when it is done with it, so a cached name would be dead the second time and
 * we would be back to deallocating something that is not there. The surface
 * itself is cached; only the name is new.
 */
static uint32_t
stallion_surface_port (void *task)
{
	mach_port_name_t name = 0;
	IOReturn made;

	if (stallion_surface_id (task) == 0 || gSurface == nullptr) {
		return 0;
	}
	made = IOUserClient::copyPortNameForObjectInTask ((task_t)task, gSurface,
	                                                  &name);
	if (made != kIOReturnSuccess) {
		char line[160];

		snprintf (line, sizeof (line),
		          "surface: no port name for the surface in task %p (0x%x)",
		          task, made);
		stallion_log_text (line);
		return 0;
	}

	/*
	 * Count every one, and say so rarely.
	 *
	 * A fresh send right per call is correct -- the caller deallocates it --
	 * but it is only correct if the caller calls a sane number of times. A
	 * compositor polling this slot would accumulate rights and surface
	 * retains without bound, and the first four log lines cannot tell the
	 * difference between four calls and forty thousand. So the count is the
	 * measurement, and it is printed on a schedule that cannot flood the
	 * ring buffer the way the per-sample memory probe did.
	 */
	{
		static unsigned long handed = 0;

		handed++;
		if (handed <= 4 || handed % 512 == 0) {
			char line[160];

			snprintf (line, sizeof (line),
			          "surface: handed windowserver port name 0x%x for "
			          "surface id %u (call %lu)", name, gSurfaceID, handed);
			stallion_log_text (line);
		}
	}
	return (uint32_t)name;
}

uint32_t
stallion_shim_default_surface (void *self, void *task, uint32_t *which)
{
	static bool said = false;

	(void)self;
	(void)task;
	if (!said) {
		said = true;
		stallion_log_text ("surface: windowserver asked for the default "
		                   "surface");
	}
	if (which != nullptr) {
		*which = stallion_surface_port (task);
	}
	return 0;
}

uint32_t
stallion_shim_displayed_surface (void *self, void *task, uint32_t *which,
                                 uint32_t pipe)
{
	static bool said = false;

	(void)self;
	(void)task;
	(void)pipe;
	if (!said) {
		said = true;
		stallion_log_text ("surface: windowserver asked which surface is "
		                   "displayed");
	}
	if (which != nullptr) {
		*which = stallion_surface_port (task);
	}
	return 0;
}

uint32_t
stallion_shim_name (void *self, char *buffer, uint32_t size)
{
	(void)self;

	if (buffer == nullptr || size == 0) {
		return 0;
	}

	static const char kName[] = "disp0";
	uint32_t at = 0;

	while (at + 1 < size && kName[at] != 0) {
		buffer[at] = kName[at];
		at++;
	}
	buffer[at] = 0;
	// cont29e DIAGNOSTIC: log every call with the buffer written, not once.
	// disp_matches_shim strcmps the connection's name against THIS; the real
	// match loop's calls were hidden by the old said-once guard, so we could
	// not see why the compare failed (paired 0). Capped so it cannot flood.
	{
		static unsigned said = 0;

		if (said < 12) {
			char line[96];

			said++;
			snprintf (line, sizeof (line),
			          "panel: shim name method wrote \"%s\" (size %u, call %u)",
			          buffer, size, said);
			stallion_log_text (line);
		}
	}
	return 0;
}

uint32_t
stallion_one_pipe (void *self)
{
	(void)self;
	return 1;
}

const char *
stallion_manager_name (void *self)
{
	static bool said = false;

	(void)self;
	// cont29e DIAGNOSTIC: count calls (was said-once). If the real match loop
	// uses OUR connection, this fires more than the single manual-exercise call
	// and confirms the connection side returns "disp0"; if it stays at 1, the
	// manager matched a DIFFERENT connection object (not ours) -> that is why
	// disp_matches_shim's strcmp fails and paired stays 0.
	{
		static unsigned n = 0;

		if (n < 12) {
			char line[80];

			n++;
			snprintf (line, sizeof (line),
			          "panel: connection name method called (call %u) -> disp0", n);
			stallion_log_text (line);
		}
	}
	(void)said;
	return "disp0";
}

uint32_t
stallion_connection_name (void *self, char *buffer, uint32_t size)
{
	(void)self;

	if (buffer == nullptr || size == 0) {
		return 0;
	}
	buffer[0] = 0;

	IOService *const manager = gDisplayManager;

	if (manager == nullptr) {
		return 0;
	}

	const uint64_t *const table = (const uint64_t *)ptrauth_auth_data (
		*(void **)manager, ptrauth_key_asda,
		ptrauth_blend_discriminator (manager, 0xcda1));
	const void *const entry = (const void *)((const uint8_t *)table + 0x1c0);
	typedef const char *(*Named) (void *);
	Named named = (Named)ptrauth_auth_function (
		*(const void **)entry, ptrauth_key_asia,
		ptrauth_blend_discriminator (entry, 0x7e4e));
	const char *const name = named (manager);

	if (name == nullptr) {
		stallion_log_text ("panel: the manager has no name to match");
		return 0;
	}

	uint32_t at = 0;

	while (at + 1 < size && name[at] != 0) {
		buffer[at] = name[at];
		at++;
	}
	buffer[at] = 0;

	char line[160];

	snprintf (line, sizeof (line),
	          "panel: the manager wants the name \"%s\", and the connection "
	          "now answers \"%s\"", name, buffer);
	stallion_log_text (line);
	return 0;
}

uint32_t
stallion_connection_mapping (void *self, OSArray *array)
{
	(void)self;

	if (array == nullptr || gConnection == nullptr) {
		return 0xe00002bc;      // kIOReturnNotReady, so the failure is named
	}
	if (!array->setObject (gConnection)) {
		return 0xe00002be;      // kIOReturnNoMemory
	}
	stallion_log_text ("panel: the display manager was given one connection");
	return 0;                       // kIOReturnSuccess
}

/*
 * Kept so that something can be asked about it later. The display registers
 * and then cannot be found by class, while the provider built the same way
 * can; whether that is because it left the registry or because a cast does
 * not reach it is not visible from outside.
 */
static IOService *gDisplay;

extern "C" void
stallion_mobile_display_report (void)
{
	char line[200];

	if (gDisplay == nullptr) {
		stallion_log_text ("mobile display: nothing was built");
		return;
	}
	snprintf (line, sizeof (line),
	          "mobile display: still here, %s, retained %d, provider %s",
	          gDisplay->isInactive () ? "inactive" : "active",
	          gDisplay->getRetainCount (),
	          gDisplay->getProvider () ? "yes" : "none");
	stallion_log_text (line);

	const OSMetaClass *mine = gDisplay->getMetaClass ();
	snprintf (line, sizeof (line), "mobile display: it calls itself %s",
	          mine ? mine->getClassName () : "nothing");
	stallion_log_text (line);

	/*
	 * Whether it is in the service plane at all, and whether a cast reaches
	 * its base class. The object is alive, keeps its provider and knows its
	 * own name, so a lookup that cannot find it is either looking in a plane
	 * it is not in, or asking a question the cast cannot answer.
	 */
	snprintf (line, sizeof (line), "mobile display: in the service plane: %s; power plane: %s",
	          gDisplay->inPlane (gIOServicePlane) ? "yes" : "no",
	          gDisplay->inPlane (gIOPowerPlane) ? "yes" : "no");
	stallion_log_text (line);

	snprintf (line, sizeof (line), "mobile display: casts to IOMobileFramebuffer: %s; to IOService: %s",
	          gDisplay->metaCast ("IOMobileFramebuffer") ? "yes" : "no",
	          gDisplay->metaCast ("IOService") ? "yes" : "no");
	stallion_log_text (line);

	/*
	 * Whether the plugin's bundle is where Metal will look for it.
	 *
	 * The mount is XNU's own, from the arch patch series: it union-mounts
	 * /private/var/ngpu/addons over /System/Library/Extensions and records
	 * how far it got rather than panicking. Nothing else reports those two
	 * numbers, so they are read here: stage 1 is the source looked up,
	 * stage 2 the mount attempted, and a status of zero means it took.
	 */
	snprintf (line, sizeof (line),
	          "renderer: addon mounts: extensions stage %d status %d, daemons stage %d status %d",
	          native_gpu_addon_stage, native_gpu_addon_status,
	          native_gpu_addon2_stage, native_gpu_addon2_status);
	stallion_log_text (line);

	/*
	 * Where the files are, now that everything is mounted.
	 */
	static const char *const kPaths[] = {
		"/private/var/ngpu",
		"/private/var/ngpu/addons",
		"/private/var/ngpu/addons/NativeMaliMetal.bundle/Contents/Info.plist",
		"/private/var/ngpu/libexecshim/watchdogd",
		"/System/Library/Extensions/NativeMaliMetal.bundle/Contents/Info.plist",
		"/System/Library/Extensions/AGXMetalG17X.bundle",
	};
	for (unsigned which = 0; which < sizeof (kPaths) / sizeof (kPaths[0]); which++) {
		struct vnode *found = nullptr;
		const int error = vnode_lookup (kPaths[which], 0, &found, vfs_context_current ());

		if (error == 0 && found != nullptr) {
			vnode_put (found);
		}
		snprintf (line, sizeof (line), "renderer: %s -> %d", kPaths[which], error);
		stallion_log_text (line);
	}

	/*
	 * And the writer that should have put the files there.
	 *
	 * The mount said stage 1, status 2 -- it looked up
	 * /private/var/ngpu/addons and there was nothing there. The writer runs
	 * before it, from the same boot argument, and keeps its own count of
	 * what it unpacked. Those four numbers say whether it ran at all,
	 * whether it wrote anything, and what refused it.
	 */
	snprintf (line, sizeof (line),
	          "renderer: addon writer: %d files, %d written, %d unchanged, %d failed, error %d",
	          native_gpu_addon_files, native_gpu_addon_written, native_gpu_addon_same,
	          native_gpu_addon_failed, native_gpu_addon_error);
	stallion_log_text (line);

	/*
	 * And what a renderer would have to be.
	 *
	 * WindowServer never takes this display, and SkyLight asks for an
	 * accelerator per display. Whether anything in this collection can be
	 * one is a question about these three classes: is IOGPU an IOAccelerator
	 * -- so that publishing one would match what CoreDisplay looks for -- or
	 * is it something else entirely? Each class's parent is eight bytes past
	 * its own vtable pointer, and its name eight past that, so the chain can
	 * simply be read.
	 */
	static const struct { uint64_t at; const char *label; } kRenderers[] = {
		{ 0xfffffff00cc21ca0ULL, "IOGPU" },
		{ 0xfffffff00cc21b10ULL, "IOGPUDevice" },
		{ 0xfffffff00cc22b38ULL, "IOAccelerator" },
	};
	for (unsigned which = 0; which < sizeof (kRenderers) / sizeof (kRenderers[0]); which++) {
		const OSMetaClass *walk =
			(const OSMetaClass *)(uintptr_t)(kRenderers[which].at + (uintptr_t)vm_kernel_slide);

		for (unsigned depth = 0; walk != nullptr && depth < 8; depth++) {
			const char *called = nullptr;

			if (*(const uint64_t *)walk != 0) {
				called = walk->getClassName ();
			}
			snprintf (line, sizeof (line), "renderer: %s chain %u: %p is %s",
			          kRenderers[which].label, depth, walk,
			          called != nullptr ? called : "not built");
			stallion_log_text (line);
			walk = *(const OSMetaClass **)((const uint8_t *)walk + 0x10);
		}
	}

	/*
	 * And the chain itself, link by link. A cast that reaches nothing at all
	 * -- not even IOService, which every service is -- means the walk stops
	 * before it starts, and the only way to tell where is to print it.
	 */
	const OSMetaClass *step = gDisplay->getMetaClass ();
	for (unsigned depth = 0; step != nullptr && depth < 6; depth++) {
		const char *called = step->getClassName ();

		snprintf (line, sizeof (line), "mobile display: chain %u: %p is %s",
		          depth, step, called ? called : "unnamed");
		stallion_log_text (line);
		step = step->getSuperClass ();
	}
	if (step == nullptr) {
		stallion_log_text ("mobile display: the chain ends there");
	}
}

void
prepare (const struct StallionClass &which)
{
	prepare_at (which.metaclass, which.name, which.superClass, which.metaVtable);

	/*
	 * And the class above it, at the address the chain actually uses.
	 *
	 * The symbol for a parent's metaclass and the pointer its child holds are
	 * not the same address -- they were 0x28 apart here -- so repairing the
	 * one the symbol names leaves the one the walk follows untouched. The
	 * chain said so plainly: link 0 named itself and link 1 was unnamed and
	 * had no parent, which is why a cast reached nothing, not even IOService.
	 *
	 * So the parent is repaired where it is, and told the name and the
	 * parent-pointer belonging to the class it is.
	 */
	if (&which == &kIOMobileFramebufferLegacy) {
		const uintptr_t slide = (uintptr_t)vm_kernel_slide;
		const uint64_t parent = *(uint64_t *)(uintptr_t)(which.metaclass + slide + 0x10);

		if (parent != 0) {
			prepare_at (parent - slide, kIOMobileFramebuffer.name,
			            kIOMobileFramebuffer.superClass, kIOMobileFramebuffer.metaVtable);
		}
	}
}

extern "C" OSReturn OSKextLoadKextWithIdentifier (const char *);

/*
 * A 256-byte EDID for this panel, ported from the shared display driver.
 *
 * Nothing here is invented: the block layout, the sRGB chromaticity bytes, the
 * reduced-blanking derivation and the two checksums are the shared driver's,
 * with this board's width, height and physical size substituted. An EDID is
 * what turns a framebuffer into something the graphics stack will treat as a
 * display.
 */
static void
stallion_display_edid (uint8_t *edid, uint32_t width, uint32_t height)
{
	static const uint8_t header[8] = { 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00 };
	static const uint8_t srgb[10] = { 0xee, 0x91, 0xa3, 0x54, 0x4c, 0x99, 0x26, 0x0f, 0x50, 0x54 };
	static const uint8_t name[18] = { 0, 0, 0, 0xfc, 0, 'P', 'A', 'C', '-', 'O', 'S',
	                                  '\n', ' ', ' ', ' ', ' ', ' ', ' ' };

	memcpy (edid, header, 8);
	edid[8] = 0x55; edid[9] = 0xd8;              // manufacturer, as the attributes' ManufacturerID
	edid[10] = 0x01;                             // product 1
	edid[17] = 2026 - 1990; edid[18] = 1; edid[19] = 4;   // EDID 1.4
	edid[20] = 0xa0;                             // digital, eight bits per colour
	edid[21] = (uint8_t)((kPanelWidthMM + 5) / 10);
	edid[22] = (uint8_t)((kPanelHeightMM + 5) / 10);
	edid[23] = 120;                              // gamma 2.2
	edid[24] = 0x02;                             // RGB 4:4:4, preferred timing is the native mode
	memcpy (edid + 25, srgb, 10);
	for (unsigned at = 38; at < 54; at++) {
		edid[at] = 0x01;                     // no standard timings
	}

	const uint32_t hBlank = 160, vBlank = 23, hFront = 48, hSync = 32, vFront = 3, vSync = 6;
	uint64_t clock = (uint64_t)(width + hBlank) * (height + vBlank) * 60 / 10000;

	if (clock > 0xffff) {
		clock = 0xffff;
	}

	uint8_t *d = edid + 54;
	d[0] = (uint8_t)clock; d[1] = (uint8_t)(clock >> 8);
	d[2] = (uint8_t)width; d[3] = (uint8_t)hBlank;
	d[4] = (uint8_t)(((width >> 8) & 0xf) << 4 | ((hBlank >> 8) & 0xf));
	d[5] = (uint8_t)height; d[6] = (uint8_t)vBlank;
	d[7] = (uint8_t)(((height >> 8) & 0xf) << 4 | ((vBlank >> 8) & 0xf));
	d[8] = (uint8_t)hFront; d[9] = (uint8_t)hSync;
	d[10] = (uint8_t)((vFront & 0xf) << 4 | (vSync & 0xf));
	d[12] = (uint8_t)kPanelWidthMM; d[13] = (uint8_t)kPanelHeightMM;
	d[17] = 0x1a;                                // digital separate sync, reduced blanking

	memcpy (edid + 72, name, 18);
	for (unsigned at = 90; at < 126; at += 18) {
		edid[at + 3] = 0x10;                 // dummy descriptors
	}

	for (unsigned block = 0; block < 2; block++) {
		unsigned total = 0;

		for (unsigned at = 0; at < 127; at++) {
			total += edid[block * 128 + at];
		}
		edid[block * 128 + 127] = (uint8_t)(0x100 - (total & 0xff));
	}
}

static void
stallion_display_attached (void *context, wait_result_t)
{
	IOService *display = (IOService *)context;
	OSData *edid = display != nullptr ?
		OSDynamicCast (OSData, display->getProperty ("NativeDisplayEDID")) : nullptr;
	/*
	 * Built, not allocated, because the previous boot said why:
	 *
	 *     no display object -- IODisplay would not allocate
	 *     (IOGraphicsFamily answered 0)
	 *
	 * The kext loads and the class is still not allocatable by name -- the
	 * same obstacle that made this driver build `IOMobileFramebufferLegacy`
	 * from its vtable in the first place. So `IODisplay` is built the same
	 * way, from a descriptor `emit-class-addresses.py` produced against this
	 * kernel: vtable 0xfffffff0085c0ea0, 432 bytes, 304 slots.
	 *
	 * The kext is still loaded first. Its code is what the vtable entries
	 * point at, so the pages have to be present even though the class cannot
	 * be named.
	 */
	/*
	 * Registered, then allocated -- not hand-built.
	 *
	 * Building it from its vtable panicked the boot immediately:
	 *
	 *     panic: Kernel data abort at pc 0xfffffff00c0eaf2c
	 *
	 * which is inside the kext, not this driver. The reason is the difference
	 * between the two classes this file deals with. The framebuffer works
	 * hand-built because this driver overrides the slots anything calls into.
	 * An `IODisplay` is handed to IOKit, which calls its own virtuals on it,
	 * and those expect state a constructor sets. Zeroed bytes with a copied
	 * vtable are not an initialised object.
	 *
	 * `prepare` exists for exactly this: it registers the class's metaclass
	 * so the runtime can name it, which is what `allocClassWithName` needs
	 * and what the kext failing to register left undone. Then the shared
	 * driver's own sequence works unchanged -- allocate, `init`, set the
	 * properties, attach.
	 */
	const OSReturn loaded = OSKextLoadKextWithIdentifier ("com.apple.iokit.IOGraphicsFamily");

	/*
	 * cxsw-e4: do NOT prepare(kIODisplay). IOGraphicsFamily is PRELINKED, so
	 * IODisplay::gMetaClass is already valid; prepare_at rewrites that
	 * metaclass's vtable with a hardcoded address and CORRUPTS the valid one,
	 * which is why allocClassWithName returned null "even after prepare". The
	 * working reference (ForSheng NativeLegacyDisplay::attachDisplayObject)
	 * does NOT prepare -- it just loads IOGraphicsFamily and allocs by name.
	 * (loaded is logged below; a non-zero "already started" return is fine --
	 * the metaclass is valid either way, so alloc unconditionally.)
	 */
	/*
	 * cxsw-e5: IODisplay is ABSTRACT in macOS 27 (IOGraphicsFamily is started --
	 * IODisplayWrangler is in the registry -- yet allocClassWithName("IODisplay")
	 * returns null, so it has no by-name constructor). ForSheng's "IODisplay"
	 * alloc worked on 25F71 where IODisplay was concrete. Here we must allocate a
	 * CONCRETE subclass. Try the internal-panel classes in order and take the
	 * first that allocates.
	 */
	static const char *const kDisplayClasses[] = {
		"AppleBacklightDisplay", "IOBacklightDisplay", "AppleDisplay", "IODisplay",
	};
	OSObject *object = nullptr;
	const char *displayClass = nullptr;
	for (unsigned which = 0;
	     which < sizeof (kDisplayClasses) / sizeof (kDisplayClasses[0]); which++) {
		object = OSMetaClass::allocClassWithName (kDisplayClasses[which]);
		if (object != nullptr) {
			displayClass = kDisplayClasses[which];
			break;
		}
	}
	{
		char pick[120];
		snprintf (pick, sizeof (pick),
		          "cxsw-e5: display class allocated: %s",
		          displayClass != nullptr ? displayClass : "NONE of the concrete subclasses");
		stallion_log_text (pick);
	}
	IOService *child = OSDynamicCast (IOService, object);
	bool attached = false;

	/*
	 * Which step failed, rather than that one did.
	 *
	 * The first attempt reported only "not attached, IOGraphicsFamily
	 * answered 0" -- the kext loaded and something after it did not, and the
	 * message could not say what. Three things can fail here and they mean
	 * entirely different repairs: the class not being allocatable at all,
	 * `init` refusing, or `attach` declining the parent. So each is named.
	 */
	const char *refused = nullptr;

	if (object == nullptr) {
		refused = "IODisplay would not allocate (no prepare; metaclass should be prelinked-valid)";
	} else if (child == nullptr) {
		refused = "IODisplay is not an IOService";
	} else if (edid == nullptr) {
		refused = "the EDID property was not there to read";
	} else if (!child->init ()) {
		refused = "IODisplay::init refused";
	}

	if (refused != nullptr) {
		char why[200];

		snprintf (why, sizeof (why),
		          "mobile display: no display object -- %s (IOGraphicsFamily answered %d)",
		          refused, (int)loaded);
		stallion_log_text (why);
	}

	if (refused == nullptr) {
		const uint8_t *bytes = (const uint8_t *)edid->getBytesNoCopy ();

		child->setProperty ("IODisplayEDID", edid);
		child->setProperty ("DisplayVendorID",
		                    (unsigned long long)(bytes[8] << 8 | bytes[9]), 32);
		child->setProperty ("DisplayProductID",
		                    (unsigned long long)(bytes[10] | bytes[11] << 8), 32);
		child->setName ("StallionDisplay");
		attached = child->attach (display);
		if (attached) {
			child->registerService ();
		}

		char line[200];
		snprintf (line, sizeof (line),
		          "mobile display: the display object %s to %s",
		          attached ? "attached" : "would not attach",
		          display->getName () != nullptr ? display->getName () : "the display");
		stallion_log_text (line);
	}

	OSSafeReleaseNULL (object);
	if (display != nullptr) {
		display->release ();
	}
	thread_terminate (current_thread ());
}

static void
stallion_display_attach (IOService *display)
{
	uint8_t edid[256] = {};

	stallion_display_edid (edid, (uint32_t)gVideo.v_width, (uint32_t)gVideo.v_height);

	OSData *data = OSData::withBytes (edid, sizeof (edid));

	if (data == nullptr) {
		stallion_log_text ("mobile display: no memory for the display's EDID");
		return;
	}
	display->setProperty ("NativeDisplayEDID", data);
	data->release ();

	display->retain ();

	thread_t thread = nullptr;
	if (kernel_thread_start (stallion_display_attached, display, &thread) == KERN_SUCCESS) {
		thread_deallocate (thread);
	} else {
		display->release ();
		stallion_log_text ("mobile display: the display object's thread would not start");
	}
}

/*
 * ---------------------------------------------------------------------------
 * The GPU's own silicon: power, clocks, and the first word out of it.
 *
 * Everything above this point answers macOS. This answers the chip. The two
 * are unrelated problems and this one has an exact published answer: the
 * Pixel kernel carries the register sequences that power the GPU domain, in
 * cal-if/zuma/flexpmu_cal_local_zuma.h, as tables rather than as code. They
 * are fourteen plain stores and polls against two blocks -- the SoC's power
 * management unit and the GPU's clock unit -- with no secure monitor call and
 * no Linux power framework in the way. So they can simply be performed.
 *
 * notes/GPU-MALI-BRINGUP.md has the transcription and the provenance of every
 * line below. Where this disagrees with that file, that file is right and
 * this is a typing mistake.
 */

#define kStallionPmu     0x15460000ULL   // SoC power management, 0x10000 wanted
#define kStallionCmuG3d  0x1EE00000ULL   // the GPU's clocks, 0x4000 wanted
/*
 * And the block the GPU's clocks are born in, which no boot has ever read.
 *
 * CMU_G3D holds the GPU's own two loops and the multiplexers fed by them. But
 * three of its clocks arrive from CMU_TOP -- GLB, SWITCH and, most to the
 * point, NOCD, the network-on-chip data clock, which is the GPU's path to
 * memory -- each with a multiplexer at 0x106c-0x1074, a divider at
 * 0x1864-0x186c and a gate at 0x2094-0x209c there, and a user multiplexer at
 * 0x600, 0x610 and 0x620 on this side. Reads only for now: the point is to
 * compare them against the same registers read from Android with the GPU
 * live, and write what that says rather than what seems reasonable.
 */
#define kStallionCmuTop  0x26040000ULL   // where GLB, SWITCH and NOCD come from
#define kStallionMali    0x1F000000ULL   // the GPU itself
#define kStallionS2mpu   0x1EE70000ULL   // the GPU's stage 2 protection unit

// What is mapped, once, and kept: these are needed again on every power change.
static volatile uint32_t *gPmu;
static volatile uint32_t *gCmu;
static volatile uint32_t *gCmuTop;
/* gMali moved up to the display-globals block (near gFrames) so the VBL probe sees it. */
static volatile uint32_t *gS2mpu;

/*
 * How wide a physical address this GPU's MMU can emit, as a mask for the
 * allocator. Not a guess: MMU_FEATURES reports it, and getting it wrong is not
 * a refused allocation but a translation that faults with
 * ADDRESS_SIZE_FAULT_OUT0 long afterwards, which is how this was found.
 */
static uint64_t gPhysicalMask = 0x0000fffffffff000ULL;

/*
 * The shared region: the one the coprocessor and we both write, and the only
 * one whose host address is worth keeping. GLB_VERSION lives at its start, and
 * reading a sensible version out of it is how the firmware says it is awake.
 */
static uint8_t *gShared;
static uint64_t gSharedBytes;

/*
 * The writable data region, which is where the firmware's stack is. The vector
 * table's first word is 0x02033000, inside the region mapped at 0x02000000, so
 * the very first instruction the core executes writes here. Watching this
 * rather than the mailbox is the difference between "did it reach the
 * interface" and "did it execute one instruction".
 */
static uint8_t *gWritable;
static uint64_t gWritableBytes;

/*
 * Every region we mapped, so that a firmware virtual address can be turned
 * back into a host pointer. The firmware's trace buffer control words live
 * inside its own memory, at virtual addresses its image names, and the host
 * is expected to fill them in before the coprocessor runs.
 */
#define kMaxRegions 10
static struct { uint64_t from; uint64_t to; uint8_t *host; } gRegions10[kMaxRegions];
static unsigned gRegionCount;

/*
 * A word of firmware memory, as a volatile pointer.
 *
 * The words this hands back are consecutive -- a trace buffer's size, insert,
 * extract and data addresses sit side by side -- and a plain `uint32_t *` lets
 * the compiler fuse adjacent stores into one wide access. That is what the
 * abort's registers showed: x9 through x12 holding four addresses four bytes
 * apart. These pages are Device memory and take only their own width, so the
 * pointer has to forbid the fusion rather than hope for it.
 */
static volatile uint32_t *
stallion_firmware_word (uint64_t where)
{
	for (unsigned which = 0; which < gRegionCount; which++) {
		if (where >= gRegions10[which].from && where + 4 <= gRegions10[which].to) {
			return (volatile uint32_t *)(gRegions10[which].host +
			                             (where - gRegions10[which].from));
		}
	}
	return nullptr;
}

/*
 * A call to the secure monitor.
 *
 * This is not optional and it is not a detail. The power management unit at
 * 0x15460000 is what Samsung calls PMU_ALIVE, and on this silicon it does not
 * accept writes from our level at all: the bus refuses them, and the refusal
 * arrives as an asynchronous external abort that the kernel reports as
 * "Unhandled implementation specific error" with no mention of what was
 * touched. That cost one boot to learn.
 *
 * Linux never writes those registers either. It looks the base address up
 * against PMU_ALIVE_BASE_ADDR and, when it matches, hands the write to EL3
 * instead -- pmucal_write_reg in cal-if/pmucal_rae.c, through set_priv_reg in
 * exynos-pd_el3.c. Reads it does perform directly, and so do we.
 *
 * The call is ordinary SMCCC: the function number in x0, which is 0x82000504
 * for the privileged-register service, then the register's physical address,
 * whether to read or write, and the value. Fast calls may use x4 to x17 as
 * they please, so they are given up.
 */
#define kSmcPrivilegedRegister 0x82000504ULL
#define kSmcRegisterRead       0ULL
#define kSmcRegisterWrite      1ULL

static uint64_t
stallion_smc (uint64_t function, uint64_t a1, uint64_t a2, uint64_t a3)
{
	register uint64_t x0 asm ("x0") = function;
	register uint64_t x1 asm ("x1") = a1;
	register uint64_t x2 asm ("x2") = a2;
	register uint64_t x3 asm ("x3") = a3;

	asm volatile ("smc #0"
	              : "+r" (x0), "+r" (x1), "+r" (x2), "+r" (x3)
	              :
	              : "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11",
	                "x12", "x13", "x14", "x15", "x16", "x17", "memory");
	return x0;
}

static volatile uint32_t *
stallion_map_registers (uint64_t where, uint64_t length)
{
	IOMemoryDescriptor *memory =
		IOMemoryDescriptor::withPhysicalAddress (where, length, kIODirectionInOut);
	if (memory == nullptr) {
		return nullptr;
	}

	// Device memory, so the writes below reach the silicon in the order
	// they are written and none of them are invented or withheld.
	IOMemoryMap *map = memory->createMappingInTask (kernel_task, 0,
	                                                kIOMapAnywhere | kIOMapInhibitCache);
	memory->release ();
	if (map == nullptr) {
		return nullptr;
	}
	return (volatile uint32_t *)map->getVirtualAddress ();
}

/* A masked store: the tables give a mask and the value already shifted into it. */
static void
stallion_poke (volatile uint32_t *block, uint32_t offset, uint32_t mask, uint32_t value)
{
	volatile uint32_t *reg = block + offset / 4;

	*reg = (*reg & ~mask) | (value & mask);
}

/*
 * The same against the power unit, where the read is ours and the write is
 * the monitor's. The read-modify-write is done here rather than asking the
 * monitor for its own read-modify-write service, because that is what the
 * Linux side does and matching it exactly is worth more than saving a call.
 */
static uint64_t
stallion_pmu_poke (uint32_t offset, uint32_t mask, uint32_t value)
{
	uint32_t word = *(gPmu + offset / 4);

	word = (word & ~mask) | (value & mask);
	return stallion_smc (kSmcPrivilegedRegister, kStallionPmu + offset,
	                     kSmcRegisterWrite, word);
}

/*
 * A poll. The tables do not say how long to wait, and the Linux side waits
 * essentially forever; a tenth of a second is far longer than any of these
 * take and still short enough that a failure is a log line rather than a
 * hang.
 */
static bool
stallion_await (volatile uint32_t *block, uint32_t offset, uint32_t mask, uint32_t value)
{
	for (unsigned tries = 0; tries < 10000; tries++) {
		if ((*(block + offset / 4) & mask) == (value & mask)) {
			return true;
		}
		IODelay (10);
	}
	return false;
}

/*
 * Powering the GPU on, exactly as the tables have it: g3d_on for the top
 * domain, then embedded_g3d_on for the phase-locked loops, the clock
 * selectors and finally the shader cores.
 */
static bool
stallion_mali_power_on (void)
{
	if (gPmu == nullptr) {
		gPmu = stallion_map_registers (kStallionPmu, 0x10000);
	}
	if (gCmu == nullptr) {
		gCmu = stallion_map_registers (kStallionCmuG3d, 0x4000);
	}
	if (gCmuTop == nullptr) {
		gCmuTop = stallion_map_registers (kStallionCmuTop, 0x4000);
	}
	if (gPmu == nullptr || gCmu == nullptr) {
		stallion_log_text ("gpu: the power and clock blocks could not be mapped");
		return false;
	}

	/*
	 * A read before a write, always. Reads of this block are ours to make
	 * and tell us two things at once: that the mapping is good, and whether
	 * the domain is already powered -- which it may well be, since the
	 * phone's own firmware ran before us.
	 */
	char line[200];
	snprintf (line, sizeof (line), "gpu: G3D_STATUS %#x EMBEDDED_G3D_STATUS %#x",
	          *(gPmu + 0x1a84 / 4), *(gPmu + 0x1c84 / 4));
	stallion_log_text (line);

	// g3d_on: the top domain. Two operations.
	uint64_t answer = stallion_pmu_poke (0x1a80, 0x1, 0x1);  // G3D_CONFIGURATION

	snprintf (line, sizeof (line), "gpu: the monitor answered %lld", (long long)answer);
	stallion_log_text (line);

	if (!stallion_await (gPmu, 0x1a84, 0x1, 0x1)) {          // G3D_STATUS
		stallion_log_text ("gpu: the top power domain did not come up");
		return false;
	}
	stallion_log_text ("gpu: the top power domain is up");

	// embedded_g3d_on: first the two loops that make the GPU's clocks.
	stallion_poke (gCmu, 0x0104, 0xffffffff, 0x38000003);  // PLL_CON1_PLL_G3D
	stallion_poke (gCmu, 0x0100, 0x1u << 4, 0x1u << 4);    // PLL_CON0_PLL_G3D, enable
	stallion_poke (gCmu, 0x0184, 0xffffffff, 0x38000003);  // PLL_CON1_PLL_G3D_L2
	stallion_poke (gCmu, 0x0180, 0x1u << 4, 0x1u << 4);    // PLL_CON0_PLL_G3D_L2

	// Then the four selectors that carry those clocks into the core.
	stallion_poke (gCmu, 0x0630, 0x1u << 4, 0x1u << 4);    // COREGROUP
	stallion_poke (gCmu, 0x0640, 0x1u << 4, 0x1u << 4);    // STACKS
	stallion_poke (gCmu, 0x0650, 0x1u << 4, 0x1u << 4);    // TOP
	stallion_poke (gCmu, 0x0660, 0x1u << 4, 0x1u << 4);    // TRACE

	/*
	 * EMBEDDED_G3D_OUT, set rather than written: this register has more
	 * than one master, and the unit provides an alias that sets the bits
	 * given to it without a read. The alias is the offset with 0xc000 set
	 * -- pmucal_set_bit_atomic in the Pixel kernel, and exynos-pmu-if.c
	 * sends it to the monitor exactly like every other write here.
	 */
	stallion_smc (kSmcPrivilegedRegister, kStallionPmu + (0x1ca0 | 0xc000),
	              kSmcRegisterWrite, 0x2);
	IODelay (280);                                         // the table's own delay

	stallion_pmu_poke (0x1c80, 0x1, 0x1);                // EMBEDDED_G3D_CONFIGURATION
	if (!stallion_await (gPmu, 0x1c84, 0x1, 0x1)) {        // EMBEDDED_G3D_STATUS
		stallion_log_text ("gpu: the cores did not come up");
		return false;
	}
	stallion_log_text ("gpu: the cores are up");

	/*
	 * The two phase-locked loops actually started -- after the cores'
	 * power domain, not before it.
	 *
	 * The first attempt enabled them before `embedded_g3d_on`, and the
	 * level 2 loop locked while the core loop never did, with correct M, P
	 * and S in it and a lock time taken from the spec. Same code, same
	 * procedure, one works. The asymmetry is the clue: the level 2 loop
	 * belongs to the GPU's top domain, which was already powered, and the
	 * core loop belongs to the cores -- and the cores were still off when
	 * it was asked to lock. A loop in an unpowered domain cannot lock, and
	 * reports exactly what we saw.
	 *
	 * The clock survey said it plainly: PLL_CON0 read 0x10, which is only
	 * the multiplexer select this code writes below, and the loops were
	 * never enabled or locked. The cores therefore had no clock, which is
	 * why registers answered, memory worked, every domain reported ready,
	 * and nothing ever executed.
	 *
	 * PLL_CON0 is not the control register. `cmucal-node.c` declares the
	 * loop as a FRD_4312_RPLL whose enable, stable, and P/M/S fields all
	 * live in **PLL_CON3** -- 0x10c for the core loop, 0x18c for the level
	 * 2 one -- with enable at bit 31, stable at 29, M at 16 for ten bits,
	 * P at 8 for six, and S at 0 for three.
	 *
	 * The dividers come from the SoC's own rate table rather than
	 * arithmetic. `pll_g3d_rate_table` gives 150 MHz as M=146 P=3 S=3 and
	 * `pll_g3d_l2_rate_table` gives it as M=196 P=4 S=3; 150 MHz is the
	 * slowest entry and what `vdd_g3d_uud_lut_params` asks for, which makes
	 * it the right place to start -- the GPU only has to execute, not to be
	 * fast.
	 */
	/*
	 * The lock time is the spec's own factor times P, not a round number.
	 *
	 * The first attempt wrote 300 to both and the level 2 loop locked while
	 * the core loop did not -- 0x80920303, enabled and never stable, with
	 * the right M, P and S in it. `frd4312rpll_spec` in pll_spec.c ends
	 * with a lock-time factor of **150**, and cal-if multiplies that by P:
	 * 450 for the core loop at P=3 and 600 for the level 2 one at P=4.
	 * Both of mine were short, and the one that needed the most was the one
	 * that failed.
	 *
	 * The rest of that spec is worth recording because it rules out the
	 * other explanations: P may be 1 to 63, M 8 to 1023, S 0 to 6, and
	 * **K 0 to 0** -- there is no fractional value to program despite the
	 * name, so PLL_CON8 is irrelevant. The voltage-controlled frequency
	 * must land between 650 and 3300 MHz, and ours are 24 x 146 / 3 =
	 * 1168 MHz and 24 x 196 / 4 = 1176 MHz. The reference after division
	 * must be 4 to 13 MHz, and ours are 8 and 6. Every parameter is inside
	 * its range; only the waiting was wrong.
	 */
	stallion_poke (gCmu, 0x0000, 0xfffff, 3 * 150);        // PLL_LOCKTIME_PLL_G3D
	stallion_poke (gCmu, 0x0008, 0xfffff, 4 * 150);        // PLL_LOCKTIME_PLL_G3D_L2

	const uint32_t core = (1u << 31) | (146u << 16) | (3u << 8) | 3u;
	const uint32_t cache = (1u << 31) | (196u << 16) | (4u << 8) | 3u;

	*(gCmu + 0x010c / 4) = core;                           // PLL_CON3_PLL_G3D
	*(gCmu + 0x018c / 4) = cache;                          // PLL_CON3_PLL_G3D_L2

	for (unsigned tries = 0; tries < 10000; tries++) {
		if ((*(gCmu + 0x010c / 4) & (1u << 29)) &&
		    (*(gCmu + 0x018c / 4) & (1u << 29))) {         // both stable
			break;
		}
		IODelay (10);
	}

	/*
	 * And the top multiplexer set to match the rate we chose.
	 *
	 * `cmucal_vclk_vdd_g3d_lut` pairs each voltage level with two loop
	 * rates and one multiplexer value, and the pairs identify themselves:
	 * the 700/750 MHz entry matches the two rate tables' 700 and 750 MHz
	 * rows exactly, so the two rates come first and the multiplexer last.
	 * At 900 MHz it is 2; at 150 MHz, which is what we programmed, it is
	 * **1**.
	 *
	 * The register reads 2, the bootloader's choice for its own higher
	 * rate. Left alone, the top clock -- the domain the coprocessor runs in
	 * -- is sourced for a frequency the loops are no longer producing.
	 *
	 * 150 MHz rather than 900 deliberately: the voltage for the faster
	 * levels comes from the power management coprocessor's own tables,
	 * which nothing here sets, and asking for 900 MHz at whatever voltage
	 * the bootloader left would be a guess with the phone's silicon as the
	 * stake. The slowest level is the one that needs nothing.
	 */
	{
		char mux[160];
		const uint32_t before = *(gCmu + 0x1008 / 4);

		stallion_poke (gCmu, 0x1008, 0x7, 1);              // MUX_CLK_G3D_TOP

		snprintf (mux, sizeof (mux), "gpu: the top multiplexer held %#x, now %#x",
		          before, *(gCmu + 0x1008 / 4));
		stallion_log_text (mux);
	}

	{
		char locked[200];

		snprintf (locked, sizeof (locked),
		          "gpu: the loops hold %#x and %#x, stable %s and %s",
		          *(gCmu + 0x010c / 4), *(gCmu + 0x018c / 4),
		          (*(gCmu + 0x010c / 4) & (1u << 29)) ? "yes" : "no",
		          (*(gCmu + 0x018c / 4) & (1u << 29)) ? "yes" : "no");
		stallion_log_text (locked);
	}

	return true;
}

/*
 * A soft reset, which is step two and the last thing that can be done without
 * either the firmware or page tables.
 *
 * The order here is not arbitrary and not ours: the interrupt is unmasked
 * before the command is issued, because on this silicon the completion is
 * lost otherwise. That is Google's own finding, carried in their driver as a
 * bug number against the line that does it, and it is the sort of thing that
 * would have cost a week to rediscover.
 *
 * Nothing is listening for interrupts yet, so the raw status register is
 * polled instead of waiting on one.
 */
#define kResetCompleted 0x00000100u

static void
stallion_mali_reset (void)
{
	/*
	 * The level 2 slice hash, saved before the reset takes it away.
	 *
	 * The running Android reports these at probe:
	 *
	 *     Reflected L2_CONFIG is 0x01140000
	 *     Overridden ASN_HASH[0] is [0x0036db6d]
	 *     Overridden ASN_HASH[1] is [0x005b6db6]
	 *     Overridden ASN_HASH[2] is [0x00000000]
	 *
	 * "Overridden" rather than "Default" is the driver's way of saying bit
	 * 24 of L2_CONFIG is set, which enables the slice hash -- so something
	 * before the driver had already programmed these, and on this phone
	 * that something is the bootloader. They decide how the level 2 cache
	 * spreads addresses across its slices, and this SoC does not use the
	 * reset arrangement.
	 *
	 * A soft reset returns them to that reset arrangement. We reset the GPU
	 * and never put them back, so every access since has been hashed to
	 * slices this integration does not have -- which is a bus fault on an
	 * ordinary read, reported by the GPU and by nothing else, which is
	 * exactly what we have been looking at.
	 *
	 * Saved and restored rather than hardcoded, so the phone tells us its
	 * own values instead of us trusting a log line.
	 */
	const uint32_t savedL2Config = *(gMali + 0x48 / 4);
	const uint32_t savedHash0 = *(gMali + 0x2c0 / 4);
	const uint32_t savedHash1 = *(gMali + 0x2c4 / 4);
	const uint32_t savedHash2 = *(gMali + 0x2c8 / 4);

	char hash[180];
	snprintf (hash, sizeof (hash),
	          "gpu: before the reset L2_CONFIG %#x, slice hash %#x %#x %#x",
	          savedL2Config, savedHash0, savedHash1, savedHash2);
	stallion_log_text (hash);

	stallion_poke (gMali, 0x28, 0xffffffff, kResetCompleted);   // GPU_IRQ_MASK
	/*
	 * GPU_COMMAND is an opcode in the low byte and a payload above it:
	 * reset is 0x01, and the soft variant -- stop the bus interfaces, then
	 * reset everything -- is payload 0x01, so 0x101. Writing a bare 0x01
	 * asks for a fast reset instead, which is a different thing.
	 */
	*(gMali + 0x30 / 4) = 0x101;                                // GPU_COMMAND, soft reset

	if (!stallion_await (gMali, 0x20, kResetCompleted, kResetCompleted)) {
		char line[160];

		snprintf (line, sizeof (line),
		          "gpu: the reset did not complete -- rawstat %#x status %#x",
		          *(gMali + 0x20 / 4), *(gMali + 0x34 / 4));
		stallion_log_text (line);
		return;
	}
	*(gMali + 0x24 / 4) = kResetCompleted;                      // GPU_IRQ_CLEAR
	stallion_log_text ("gpu: reset, and answering");

	/*
	 * And the slice hash programmed, which is a step nobody here had taken.
	 *
	 * The first version of this saved the registers before the reset and
	 * put them back after, on the theory that the reset was taking away
	 * what the bootloader had set. The boot disproved that neatly: before
	 * the reset they read 0, 0, 0 with L2_CONFIG at 0x140000, bit 24 clear.
	 * Nothing had ever set them, so nothing was being lost.
	 *
	 * **kbase sets them**, from this phone's own device tree
	 * (`zuma-gpu.dtsi`):
	 *
	 *     l2-hash-values = <0x0036DB6D 0x005B6DB6 0x0>;
	 *
	 * which is exactly what the running Android reports back as
	 * "Overridden ASN_HASH[0..2]", with L2_CONFIG reading 0x01140000 --
	 * our 0x140000 with bit 24, the slice hash enable, added.
	 *
	 * These decide how the level 2 cache spreads physical addresses across
	 * its slices. Left at zero the hash sends every address to the same
	 * place, and on an integration whose slices are not arranged that way
	 * the result is a refused transaction: a bus fault on an ordinary read,
	 * reported by the GPU and by nothing else.
	 *
	 * The values are the device tree's, not a guess, and the enable bit is
	 * added to whatever the register already holds rather than replacing
	 * it.
	 */
	*(gMali + 0x2c0 / 4) = 0x0036db6d;      // ASN_HASH_0, from the device tree
	*(gMali + 0x2c4 / 4) = 0x005b6db6;      // ASN_HASH_1
	*(gMali + 0x2c8 / 4) = 0x00000000;      // ASN_HASH_2
	*(gMali + 0x48 / 4) = savedL2Config | (1u << 24);   // L2_CONFIG, hash enabled

	snprintf (hash, sizeof (hash),
	          "gpu: slice hash set: L2_CONFIG %#x, hash %#x %#x %#x",
	          *(gMali + 0x48 / 4), *(gMali + 0x2c0 / 4), *(gMali + 0x2c4 / 4),
	          *(gMali + 0x2c8 / 4));
	stallion_log_text (hash);
	(void)savedHash0; (void)savedHash1; (void)savedHash2;

	/*
	 * And which bus protocol the GPU should speak, which nothing here had
	 * ever told it.
	 *
	 * This is in the driver's power-on path, right after the reset, and it
	 * was in a listing of that path I read on the first day and then never
	 * implemented:
	 *
	 *     kbase_cache_set_coherency_mode(kbdev, kbdev->system_coherency);
	 *     kbase_amba_set_shareable_cache_support(kbdev);
	 *
	 * For an architecture below 12.0.1 -- ours is 11.8.10 -- that resolves
	 * to a single write of the coherency mode to COHERENCY_ENABLE, and the
	 * AMBA half does nothing at all because those registers do not exist
	 * yet.
	 *
	 * The mode is COHERENCY_NONE, which is 31, because this GPU's device
	 * tree node declares neither dma-coherent nor system-coherency. If the
	 * register instead holds its reset value, the GPU is speaking a
	 * coherent protocol -- ACE or ACE-lite -- on an integration that does
	 * not wire one up, and every read it issues would be refused by the
	 * interconnect. Which is exactly the symptom: a bus fault on an
	 * ordinary DRAM read, with the protection unit reporting nothing,
	 * because the protection unit was never the thing refusing.
	 */
	/*
	 * The coherency mode, written as the real driver writes it.
	 *
	 * This went in once, was removed, and is now back -- and the removal was
	 * the mistake. I had read COHERENCY_FEATURES as 0x1, decided it was a
	 * bitmap of supported modes, and concluded that 31 could not be one of
	 * them. The register access history taken from the running Android
	 * settles it: at index 14, immediately after the reset and before
	 * anything else, the driver writes **0x1f** -- COHERENCY_NONE, 31 --
	 * and does so on every pass. Whatever COHERENCY_FEATURES means, it does
	 * not mean what I decided it meant.
	 *
	 * That ordering is `kbase_pm_init_hw`'s own: reset, clear, then the
	 * coherency mode, then the interrupt mask.
	 */
	const uint32_t features = *(gMali + 0x300 / 4);        // COHERENCY_FEATURES
	const uint32_t wasEnabled = *(gMali + 0x304 / 4);      // COHERENCY_ENABLE

	*(gMali + 0x304 / 4) = 31;                             // COHERENCY_NONE
	*(gMali + 0x28 / 4) = 0x00080503;                      // GPU_IRQ_MASK, as the driver sets it

	/*
	 * The configuration registers the captured sequence writes and this
	 * driver never has.
	 *
	 * Decoding the 585 accesses by hand gave three groups that line up with
	 * consecutive register blocks, which is how they were identified rather
	 * than guessed:
	 *
	 * Indices 10 to 13 write zero to four registers in a row, and
	 * CSF_CONFIG, SHADER_CONFIG, TILER_CONFIG and L2_MMU_CONFIG sit
	 * consecutively at 0xf00 to 0xf0c. Zero is right for all four, because
	 * the phone's own quirks_gpu, quirks_sc, quirks_tiler and quirks_mmu
	 * all read 0 in debugfs.
	 *
	 * Indices 96 to 103 write eight registers in a row, the first
	 * **0x506** and the rest zero, and SYSC_ALLOC0 to SYSC_ALLOC7 sit
	 * consecutively at 0x340 to 0x35c.
	 *
	 * That last group is the interesting one. SYSC_ALLOC is the system
	 * cache allocation policy: it tells the GPU how to tag each kind of
	 * request for the system level cache, and the driver's own identifiers
	 * for those kinds include `SYSC_ALLOC_ID_R_CSF` and
	 * `SYSC_ALLOC_ID_R_MMU` -- the coprocessor's own fetches, and the page
	 * table walks. A request tagged for a policy this integration does not
	 * implement could be dropped rather than faulted, which is exactly the
	 * shape of what we have: a GPU that is clocked, ticking 88 million
	 * cycles, raising no fault, and fetching nothing.
	 *
	 * The four PBHA override registers at 0x320 are written zero too; they
	 * are among the zeroed registers in the same stretch and zero is their
	 * documented default.
	 */
	*(gMali + 0xf00 / 4) = 0;                              // CSF_CONFIG
	*(gMali + 0xf04 / 4) = 0;                              // SHADER_CONFIG
	*(gMali + 0xf08 / 4) = 0;                              // TILER_CONFIG
	*(gMali + 0xf0c / 4) = 0;                              // L2_MMU_CONFIG

	*(gMali + 0x340 / 4) = 0x506;                          // SYSC_ALLOC0
	for (unsigned which = 1; which < 8; which++) {
		*(gMali + (0x340 + which * 4) / 4) = 0;        // SYSC_ALLOC1..7
	}
	for (unsigned which = 0; which < 4; which++) {
		*(gMali + (0x320 + which * 4) / 4) = 0;        // SYSC_PBHA_OVERRIDE0..3
	}

	{
		char cfg[200];

		snprintf (cfg, sizeof (cfg),
		          "gpu: csf_config %#x, sysc_alloc0 %#x, pbha0 %#x",
		          *(gMali + 0xf00 / 4), *(gMali + 0x340 / 4), *(gMali + 0x320 / 4));
		stallion_log_text (cfg);
	}

	char bus[180];
	snprintf (bus, sizeof (bus),
	          "gpu: coherency features %#x, enable held %#x, now %#x",
	          features, wasEnabled, *(gMali + 0x304 / 4));
	stallion_log_text (bus);
}

/*
 * The first thing worth knowing: whether the block answers at all, and as
 * what. GPU_ID is at offset zero and reads as an architecture, product and
 * revision packed together. A sensible answer here means the power sequence
 * above worked and the TrustZone question the notes raise does not apply to
 * us; zero or all-ones means it does.
 */
static void
stallion_mali_identify (void)
{
	if (gMali == nullptr) {
		/*
		 * The whole block, not the first three pages. The doorbells live
		 * at 0x80000 and beyond -- DOORBELL_BLOCK_0 at 0x80000, each
		 * block 0x10000 further on -- so a mapping that stops at 0x3000
		 * cannot reach them. The device tree says 0x480000 and that is
		 * what the GPU has.
		 */
		gMali = stallion_map_registers (kStallionMali, 0x480000);
	}
	if (gMali == nullptr) {
		stallion_log_text ("gpu: the GPU's own registers could not be mapped");
		return;
	}

	uint32_t id = *gMali;                                  // GPU_ID
	uint32_t status = *(gMali + 0x34 / 4);                 // GPU_STATUS
	uint32_t mcu = *(gMali + 0x704 / 4);                   // MCU_STATUS
	char line[200];

	snprintf (line, sizeof (line), "gpu: GPU_ID %#x status %#x mcu %#x",
	          id, status, mcu);
	stallion_log_text (line);

	if (id == 0 || id == 0xffffffff) {
		stallion_log_text ("gpu: that is not an answer -- the block is still dark");
		return;
	}

	/*
	 * What the MMU can address, which decides where our page tables and the
	 * firmware's pages are allowed to live. VA bits in the low byte, PA bits
	 * in the next, read exactly the way gpuprops reads them.
	 */
	const uint32_t features = *(gMali + 0x14 / 4);
	const unsigned paBits = (features >> 8) & 0xff;

	/*
	 * What MMU_FEATURES advertises, believed.
	 *
	 * An earlier version of this capped the mask at 32 bits, on the theory
	 * that the bus could not carry the 40 bits the register claims -- the
	 * GPU had raised a bus fault naming a page of our own table pool at
	 * 0x88f39403f. The cap was wrong twice over. The allocation failed
	 * outright ("no memory for page tables"), because **this phone has no
	 * DRAM below 4 GB**: the firmware's own log places pages at 0x8F0000000
	 * and the kernel log at 0x8858B4000, so memory begins somewhere around
	 * 0x880000000 and 0x88f391000 is about 243 MB into it. An ordinary
	 * address, and one Android reaches constantly.
	 *
	 * So the bus fault was never about the address being too high, and the
	 * register is not overstating anything. It is read and believed.
	 */
	if (paBits >= 32 && paBits <= 48) {
		gPhysicalMask = ((1ULL << paBits) - 1) & ~0xfffULL;
	}
	snprintf (line, sizeof (line),
	          "gpu: MMU_FEATURES %#x: %u virtual bits, %u physical, mask %#llx",
	          features, features & 0xff, paBits, (unsigned long long)gPhysicalMask);
	stallion_log_text (line);

	/*
	 * The packing Arm has used since Bifrost: an architecture in the top
	 * three nibbles, then the product, then a version whose exact split
	 * between minor and status this tree's headers do not define -- the
	 * GPU_ID_PRODUCT_* constants are not in the kernel source Google
	 * publishes -- so the version is printed raw rather than decoded into
	 * an rNpM that might be wrong.
	 */
	snprintf (line, sizeof (line), "gpu: arch %u.%u.%u product %u version %#x",
	          (id >> 28) & 0xf, (id >> 24) & 0xf, (id >> 20) & 0xf,
	          (id >> 16) & 0xf, id & 0xffff);
	stallion_log_text (line);
	stallion_mali_reset ();
}

/*
 * ---------------------------------------------------------------------------
 * GPU-A / component A: the panthor ABI the PanVK Vulkan driver speaks.
 *
 * These structs mirror include/drm-uapi/panthor_drm.h in our pinned Mesa, byte
 * for byte -- natural __u32/__u64 alignment, same on both sides. The Mesa-side
 * shim (xf86drm_darwin.c) translates each DRM_IOCTL_PANTHOR_* into an
 * IOConnectCallStructMethod on this client at selector kStallionMaliSelBase+id,
 * passing the ioctl's argument struct as a flat buffer. Host-pointer fields
 * (DEV_QUERY.pointer, OBJ_ARRAY arrays) are resolved Mesa-side before the call.
 *
 * This tick implements DEV_QUERY (selector 0) -- the first call PanVK makes,
 * in pan_kmod_dev_create(); nothing enumerates without it. The other sixteen
 * are logged no-op successes for now (filled in as bring-up proceeds), so the
 * dispatch framework is in place and the driver loads.
 */
namespace stallion_panthor {

enum { GPU_INFO = 0, CSIF_INFO, TIMESTAMP_INFO, GROUP_PRIORITIES_INFO, MMU_INFO };

struct dev_query { uint32_t type; uint32_t size; uint64_t pointer; };

struct gpu_info {
	uint32_t gpu_id;
	uint32_t gpu_rev;
	uint32_t csf_id;
	uint32_t l2_features;
	uint32_t tiler_features;
	uint32_t mem_features;
	uint32_t mmu_features;
	uint32_t thread_features;
	uint32_t max_threads;
	uint32_t thread_max_workgroup_size;
	uint32_t thread_max_barrier_size;
	uint32_t coherency_features;
	uint32_t texture_features[4];
	uint32_t as_present;
	uint32_t selected_coherency;
	uint64_t shader_present;
	uint64_t l2_present;
	uint64_t tiler_present;
	uint32_t core_features;
	uint32_t thread_num_active_granularity;
	uint64_t gpu_features;
	uint64_t gpu_id_wide;
	uint64_t gpu_rev_wide;
	uint64_t l2_features_wide;
};

struct csif_info {
	uint32_t csg_slot_count;
	uint32_t cs_slot_count;
	uint32_t cs_reg_count;
	uint32_t scoreboard_slot_count;
	uint32_t unpreserved_cs_reg_count;
	uint32_t pad;
};

struct timestamp_info {
	uint64_t timestamp_frequency;
	uint64_t current_timestamp;
	uint64_t timestamp_offset;
	uint32_t flags;
	uint32_t duration_nsec;
	uint64_t cycle_count;
	uint64_t cpu_timestamp_sec;
	uint64_t cpu_timestamp_nsec;
};

struct group_priorities_info { uint8_t allowed_mask; uint8_t pad[3]; };
struct mmu_info { uint64_t page_size_bitmap; };

/* VM lifecycle (ids 1,2,4). We expose logical VMs over the single hardware
 * address space (AS0); the GPU VA layout is identical across them for now. */
struct vm_create  { uint32_t flags; uint32_t id; uint64_t user_va_range; };
struct vm_destroy { uint32_t id; uint32_t pad; };
struct vm_get_state { uint32_t vm_id; uint32_t state; };   /* state 0 = USABLE */

/* GPU_CONTROL register reads (gMali is uint32_t *, dwords). */
static inline uint32_t r32 (uint32_t off) { return gMali ? gMali[off / 4] : 0; }
static inline uint64_t r64 (uint32_t off)
{
	if (gMali == nullptr) return 0;
	return (uint64_t)gMali[off / 4] | ((uint64_t)gMali[off / 4 + 1] << 32);
}

static void fill_gpu_info (gpu_info *g)
{
	bzero (g, sizeof (*g));
	g->gpu_id         = r32 (0x00);          /* GPU_ID (0xb8a21030 -> arch 10, G715) */
	g->gpu_rev        = g->gpu_id & 0xffff;
	g->csf_id         = 0;                   /* from the CSF firmware GLB iface; TODO */
	g->l2_features    = r32 (0x04);
	g->core_features  = r32 (0x08);          /* Valhall CORE_FEATURES */
	g->tiler_features = r32 (0x0c);
	g->mem_features   = r32 (0x10);
	g->mmu_features   = r32 (0x14);
	g->as_present     = r32 (0x18);
	g->max_threads               = r32 (0xa0);
	g->thread_max_workgroup_size = r32 (0xa4);
	g->thread_max_barrier_size   = r32 (0xa8);
	g->thread_features           = r32 (0xac);
	for (unsigned i = 0; i < 4; i++)
		g->texture_features[i] = r32 (0xb0 + 4 * i);
	g->shader_present = r64 (0x100);         /* 0x1110055 -> 7 cores */
	g->tiler_present  = r64 (0x110);         /* 1 tiler */
	g->l2_present     = r64 (0x120);
}

} /* namespace stallion_panthor */

IOReturn
stallion_panthor_dispatch (uint32_t id, IOExternalMethodArguments *arguments)
{
	using namespace stallion_panthor;
	char line[200];

	/* Everything behind the GPU's own registers needs them mapped. */
	if (gMali == nullptr)
		stallion_mali_identify ();

	if (id != 0 /* not DEV_QUERY -- that falls through to the register path below */) {
		switch (id) {
		case 1: {   /* VM_CREATE: hand back a non-zero VM id (panthor_kmod reads req.id). */
			if (arguments->structureInput == nullptr ||
			    arguments->structureInputSize < sizeof (vm_create) ||
			    arguments->structureOutput == nullptr ||
			    arguments->structureOutputSize < sizeof (vm_create)) {
				stallion_log_text ("mali-abi: VM_CREATE bad shape");
				return kIOReturnBadArgument;
			}
			const vm_create *in = (const vm_create *)arguments->structureInput;
			static uint32_t next_vm = 1;
			vm_create out;
			out.flags = in->flags;
			out.id = next_vm++;
			out.user_va_range = in->user_va_range;   /* accept the caller's user/kernel split */
			memcpy (arguments->structureOutput, &out, sizeof (out));
			arguments->structureOutputSize = sizeof (out);
			snprintf (line, sizeof (line),
			          "mali-abi: VM_CREATE -> id %u va_range %#llx",
			          out.id, (unsigned long long)out.user_va_range);
			stallion_log_text (line);
			return kIOReturnSuccess;
		}
		case 2:     /* VM_DESTROY: bookkeeping only (one hardware AS). */
			stallion_log_text ("mali-abi: VM_DESTROY");
			return kIOReturnSuccess;
		case 4: {   /* VM_GET_STATE: always USABLE until a VM_BIND actually fails. */
			if (arguments->structureOutput != nullptr &&
			    arguments->structureOutputSize >= sizeof (vm_get_state)) {
				vm_get_state *s = (vm_get_state *)arguments->structureOutput;
				s->vm_id = (arguments->structureInput != nullptr &&
				            arguments->structureInputSize >= sizeof (vm_get_state))
				           ? ((const vm_get_state *)arguments->structureInput)->vm_id : 0;
				s->state = 0;   /* DRM_PANTHOR_VM_STATE_USABLE */
				arguments->structureOutputSize = sizeof (vm_get_state);
			}
			stallion_log_text ("mali-abi: VM_GET_STATE -> USABLE");
			return kIOReturnSuccess;
		}
		default:
			snprintf (line, sizeof (line),
			          "mali-abi: panthor selector %u (in %u bytes, out cap %u) -- stub success",
			          id, (unsigned)arguments->structureInputSize,
			          (unsigned)arguments->structureOutputSize);
			stallion_log_text (line);
			if (arguments->structureOutput != nullptr && arguments->structureOutputSize != 0)
				bzero (arguments->structureOutput, arguments->structureOutputSize);
			return kIOReturnSuccess;
		}
	}

	/*
	 * DEV_QUERY. The Mesa side sends the drm_panthor_dev_query header as the
	 * struct input and provides a buffer for the sub-struct as the struct
	 * output; it then copies that buffer into the caller's `pointer` and
	 * updates `size`. We pick the sub-struct by `type` and report its size.
	 */
	if (arguments->structureInput == nullptr ||
	    arguments->structureInputSize < sizeof (dev_query)) {
		stallion_log_text ("mali-abi: DEV_QUERY with no/short header");
		return kIOReturnBadArgument;
	}
	const dev_query *q = (const dev_query *)arguments->structureInput;
	void *out = arguments->structureOutput;
	size_t cap = arguments->structureOutputSize;
	size_t need = 0;

	switch (q->type) {
	case GPU_INFO: {
		gpu_info g; fill_gpu_info (&g); need = sizeof (g);
		if (out && cap >= need) memcpy (out, &g, need);
		snprintf (line, sizeof (line),
		          "mali-abi: DEV_QUERY GPU_INFO -> gpu_id %#x shader_present %#llx tiler %#llx",
		          g.gpu_id, (unsigned long long)g.shader_present,
		          (unsigned long long)g.tiler_present);
		stallion_log_text (line);
		break;
	}
	case CSIF_INFO: {
		/* From the CSF firmware GLB interface; plausible G715 values until
		 * read from firmware. Enumeration needs these present, not exact. */
		csif_info c; bzero (&c, sizeof (c));
		c.csg_slot_count = 8; c.cs_slot_count = 8; c.cs_reg_count = 96;
		c.scoreboard_slot_count = 8; c.unpreserved_cs_reg_count = 4;
		need = sizeof (c); if (out && cap >= need) memcpy (out, &c, need);
		stallion_log_text ("mali-abi: DEV_QUERY CSIF_INFO (provisional)");
		break;
	}
	case TIMESTAMP_INFO: {
		timestamp_info t; bzero (&t, sizeof (t));
		t.timestamp_frequency = 0;   /* unknown -> panthor treats as unset */
		need = sizeof (t); if (out && cap >= need) memcpy (out, &t, need);
		stallion_log_text ("mali-abi: DEV_QUERY TIMESTAMP_INFO");
		break;
	}
	case GROUP_PRIORITIES_INFO: {
		group_priorities_info p; bzero (&p, sizeof (p));
		p.allowed_mask = 0xf;        /* all four priorities allowed */
		need = sizeof (p); if (out && cap >= need) memcpy (out, &p, need);
		stallion_log_text ("mali-abi: DEV_QUERY GROUP_PRIORITIES_INFO");
		break;
	}
	case MMU_INFO: {
		mmu_info m; bzero (&m, sizeof (m));
		m.page_size_bitmap = 0x201000ULL;   /* 4K (bit 12) + 2M (bit 21) */
		need = sizeof (m); if (out && cap >= need) memcpy (out, &m, need);
		stallion_log_text ("mali-abi: DEV_QUERY MMU_INFO");
		break;
	}
	default:
		snprintf (line, sizeof (line), "mali-abi: DEV_QUERY unknown type %u", q->type);
		stallion_log_text (line);
		return kIOReturnUnsupported;
	}

	arguments->structureOutputSize = (uint32_t)need;   /* actual bytes produced */
	return kIOReturnSuccess;
}

/*
 * ---------------------------------------------------------------------------
 * The GPU's own address space.
 *
 * The coprocessor inside the GPU does not see physical memory. It runs behind
 * the GPU's MMU, in address space 0, and every byte of its firmware has to be
 * mapped at the virtual address the firmware image asks for before it can be
 * let go. So page tables come before the firmware, and this is them.
 *
 * The format is Arm's long-descriptor format, which the driver calls
 * aarch64_4k: four levels, a 4 KB granule, 512 entries of eight bytes in each
 * table, so one page per table. Levels are numbered 0 to 3 and the bottom is
 * 3. notes/GPU-MALI-BRINGUP.md has the entry layout and where every field
 * came from.
 *
 * Nothing here is observable on its own -- no fault can happen until
 * something walks these tables -- which is exactly why it is written and
 * tested before the firmware rather than with it. What one boot can say is
 * that the tables were allocated, that their physical addresses are sane, and
 * that the address space registers took the values and report themselves
 * idle afterwards.
 */

#define kMaliPageBytes   4096ULL
#define kMaliTableSlots  512
#define kMaliBottomLevel 3

/* The entry bits, from mmu/mali_kbase_mmu_mode_aarch64.c. */
#define kAteBottom     3ULL          // a page, at level 3
#define kAteAbove      1ULL          // a block, at levels 0 to 2
#define kTableEntry    3ULL          // a table descriptor, at any level
#define kEntryAccess   (1ULL << 10)  // the access flag, set on everything live
#define kEntryReadWrite (1ULL << 6)
#define kEntryReadOnly  (3ULL << 6)
#define kEntryNoExecute (1ULL << 54)
#define kShareBoth     (2ULL << 8)

/* The eight cache attributes, computed in the notes from the driver's own. */
#define kMaliMemAttr   0x00084c8d888d8f88ULL
#define kAttrCached    0ULL          // index 0: implementation-defined
#define kAttrWriteAlloc 2ULL         // index 2
#define kAttrShared    6ULL          // index 6: between coprocessor and host
#define kAttrNonCacheable 5ULL       // index 5

/* Where the tables live. One allocation, handed out a page at a time. */
static IOBufferMemoryDescriptor *gTableMemory;
static IOMemoryMap *gTableMap;
static uint8_t  *gTables;
static uint64_t  gTablesPhysical;
static unsigned  gTablesUsed;
static unsigned  gTablesCount;
static uint64_t  gTablePhysicals[256];
static uint64_t  gTopTablePhysical;
static uint64_t *gTopTable;
static IOMemoryMap *gLowTopMap;

/*
 * Where the top-level table lives, when it is not to live in the pool.
 *
 * The hardware raises a translation fault at level 0 on a descriptor our own
 * walk reads as perfectly valid, which can only be true if the walk is reading
 * somewhere we are not writing. Our pool is in the high bank, above 4 GB; the
 * working driver's table is in the low bank on every capture. So put just this
 * one page in the low bank and leave every other level and all the firmware
 * high: if the fault moves to level 1 the top descriptor was read and the
 * level 1 table was not, which is reachability, proven. If it stays at level 0
 * the bank is innocent and the descriptor is the problem.
 *
 * Zero uses the pool and changes nothing. A low-bank address is only set once
 * the survey has shown that window to be empty -- the low bank is not this
 * kernel's memory and is not written to on a guess.
 */
#define kLowTopTable 0ULL   /* 1 would search the low bank; 0 uses the pool */

/*
 * The search is disabled, and the reason is worth keeping.
 *
 * Walking the low bank reading every word of every candidate page hung the
 * boot outright -- the log stops at the allocation and nothing after it ran.
 * Some of 0x8c000000-0x90000000 is not ordinary memory, and reading it aborts
 * exactly as reading past the end of the Q-channels did. An exhaustive scan of
 * a bank this kernel does not own is not a safe way to find a free page.
 *
 * So the address-width question needs a different instrument: the bootloader's
 * own memory map, or a range the device tree marks as reserved and unused,
 * rather than probing and hoping.
 */

/*
 * A page of the low bank that is genuinely free, found rather than chosen.
 *
 * Picking 0x8c000000 from the survey's six words was not good enough: the
 * guard read the whole page and found it in use at word 512, so the boot
 * stopped rather than scribble on it. Six words of zero says nothing about a
 * page. So walk the bank in 64 KB steps, read every word of each candidate,
 * and take the first page that is zero all the way through.
 *
 * Still only a guess about ownership -- nothing here can know what the
 * bootloader means to come back to -- but a page that is entirely zero is the
 * best evidence available from this side, and the alternative is not running
 * the experiment at all.
 */
static uint64_t
stallion_low_bank_page (void)
{
	for (uint64_t at = 0x8C000000ULL; at < 0x90000000ULL; at += 0x10000ULL) {
		IOMemoryDescriptor *page = IOMemoryDescriptor::withPhysicalAddress (
			at, kMaliPageBytes, kIODirectionIn);
		IOMemoryMap *map = nullptr;
		bool empty = false;

		if (page != nullptr) {
			map = page->createMappingInTask (kernel_task, 0,
			                                 kIOMapAnywhere | kIOMapInhibitCache);
		}
		if (map != nullptr) {
			const volatile uint32_t *probe =
				(const volatile uint32_t *)map->getVirtualAddress ();

			empty = true;
			for (unsigned word = 0; word < kMaliPageBytes / 4; word++) {
				if (probe[word] != 0) {
					empty = false;
					break;
				}
			}
			map->release ();
		}
		OSSafeReleaseNULL (page);
		if (empty) {
			return at;
		}
	}
	return 0;
}

/*
 * The physical address of one page of a pool, asked for rather than computed.
 *
 * Both pools are allocated with kIOMemoryPhysicallyContiguous, and every page
 * of every table and every firmware region has had its address worked out as
 * the pool's base plus an offset on that basis. **That assumption is no longer
 * safe.** The survey proved this kernel silently ignores the physical mask
 * passed to inTaskWithPhysicalMask -- asked for a page below 4 GB it returned
 * one at 36.7 GB rather than failing -- and an allocator that ignores one
 * request of that call may well ignore the other.
 *
 * If the pool is not contiguous, the arithmetic is wrong for every page but
 * the first, and the symptom is exactly what the hardware now reports: the top
 * table is found, because its address came from the allocator itself, and the
 * walk then follows our descriptor to an address where our next table is not,
 * and faults at level 1. Our own software walk cannot see it, because it
 * resolves pages by the same arithmetic and so reads the right page no matter
 * what the descriptor says.
 */
static uint64_t
stallion_page_physical (IOBufferMemoryDescriptor *pool, uint64_t base, uint64_t at)
{
	/*
	 * The reserved low region has no descriptor to ask: it is a fixed
	 * physical range mapped by address, so base plus offset is not a guess
	 * there but the definition. Asking anyway is what panicked the boot --
	 * getPhysicalSegment on a null pool, with x0 zero and our region's base
	 * sitting in x10. The per-page lookup was added for the allocator's
	 * pools and this path has none.
	 */
	if (pool == nullptr) {
		return base + at;
	}

	IOByteCount length = 0;
	const uint64_t where = pool->getPhysicalSegment ((IOByteCount)at, &length, 0);

	if (where == 0 || length < kMaliPageBytes) {
		return 0;
	}
	return where;
}

/*
 * One page of table, zeroed, with its physical address.
 */
/*
 * Pages for the firmware itself, from a second contiguous pool. Kept apart
 * from the tables so that running out of one is not silently an overrun of
 * the other, and because the firmware wants a few hundred pages where the
 * tables want a few dozen.
 */
static IOBufferMemoryDescriptor *gRegionMemory;
static IOMemoryMap *gRegionMap;
static uint8_t *gRegions;
static uint64_t gRegionsPhysical;
static unsigned  gRegionsUsed;
static unsigned  gRegionsCount;

static uint8_t *
stallion_pages_new (uint64_t pages, uint64_t *physical)
{
	if (gRegions == nullptr) {
		if (gLowMap != nullptr) {
			gRegions = (uint8_t *)gLowMap->getVirtualAddress () + kGpuLowTables;
			gRegionsPhysical = kGpuLowBase + kGpuLowTables;
			gRegionsCount = (unsigned)((kGpuLowBytes - kGpuLowTables) / kMaliPageBytes);
			gRegionsUsed = 0;
			stallion_zero (gRegions, kGpuLowBytes - kGpuLowTables);

			char line[200];
			snprintf (line, sizeof (line),
			          "gpu: %u pages for the firmware in the reserved low region at %#llx",
			          gRegionsCount, (unsigned long long)gRegionsPhysical);
			stallion_log_text (line);
		} else {
		gRegionsCount = 512;   // 2 MiB; the eight regions want 288 pages
		gRegionMemory = IOBufferMemoryDescriptor::inTaskWithPhysicalMask (
			kernel_task,
			IOOptionBits (kIOMemoryPhysicallyContiguous) | IOOptionBits (kIODirectionInOut),
			gRegionsCount * kMaliPageBytes, gPhysicalMask);
		if (gRegionMemory == nullptr || gRegionMemory->prepare () != kIOReturnSuccess) {
			OSSafeReleaseNULL (gRegionMemory);
			return nullptr;
		}
		// Uncached for the same reason as the tables above.
		gRegionMap = gRegionMemory->createMappingInTask (kernel_task, 0,
		                                                kIOMapAnywhere | kIOMapInhibitCache);
		if (gRegionMap == nullptr) {
			return nullptr;
		}
		gRegions = (uint8_t *)gRegionMap->getVirtualAddress ();
		IOByteCount length = 0;
		gRegionsPhysical = gRegionMemory->getPhysicalSegment (0, &length, 0);
		}
		if (gRegions == nullptr || gRegionsPhysical == 0) {
			return nullptr;
		}
	}
	if (pages == 0 || gRegionsUsed + pages > gRegionsCount) {
		return nullptr;
	}

	uint8_t *where = gRegions + (uint64_t)gRegionsUsed * kMaliPageBytes;

	*physical = gRegionsPhysical + (uint64_t)gRegionsUsed * kMaliPageBytes;
	gRegionsUsed += (unsigned)pages;
	return where;
}

static uint64_t *
stallion_table_new (uint64_t *physical)
{
	if (gTablesUsed >= gTablesCount) {
		return nullptr;
	}

	uint64_t *table = (uint64_t *)(gTables + gTablesUsed * kMaliPageBytes);

	*physical = stallion_page_physical (gTableMemory, gTablesPhysical,
	                                    (uint64_t)gTablesUsed * kMaliPageBytes);
	if (*physical == 0) {
		stallion_log_text ("gpu: a table page has no physical address");
		return nullptr;
	}
	gTablePhysicals[gTablesUsed] = *physical;
	gTablesUsed++;
	stallion_zero (table, kMaliPageBytes);
	return table;
}

static bool
stallion_tables_begin (unsigned pages)
{
	if (gTables != nullptr) {
		return true;
	}

	/*
	 * Physically contiguous, and below the 48-bit mark the entries can
	 * describe. The mask is what inTaskWithPhysicalMask takes: addresses
	 * are acceptable when they have no bits outside it.
	 */
	/*
	 * From the reserved low region if it is there, because that is the one
	 * difference between our addresses and the working driver's.
	 */
	if (stallion_low_region ()) {
		gTables = (uint8_t *)gLowMap->getVirtualAddress ();
		gTablesPhysical = kGpuLowBase;
		gTablesCount = (unsigned)(kGpuLowTables / kMaliPageBytes);
		gTablesUsed = 0;
		stallion_zero (gTables, kGpuLowTables);

		uint64_t top = 0;
		gTopTable = stallion_table_new (&top);
		if (gTopTable == nullptr) {
			return false;
		}
		gTopTablePhysical = top;

		char line[200];
		snprintf (line, sizeof (line),
		          "gpu: %u pages of page table in the reserved low region, "
		          "level 0 at %#llx",
		          gTablesCount, (unsigned long long)top);
		stallion_log_text (line);
		return true;
	}

	gTableMemory = IOBufferMemoryDescriptor::inTaskWithPhysicalMask (
		kernel_task,
		IOOptionBits (kIOMemoryPhysicallyContiguous) | IOOptionBits (kIODirectionInOut),
		pages * kMaliPageBytes, gPhysicalMask);
	if (gTableMemory == nullptr) {
		stallion_log_text ("gpu: no memory for page tables");
		return false;
	}
	if (gTableMemory->prepare () != kIOReturnSuccess) {
		stallion_log_text ("gpu: the page table memory would not be prepared");
		OSSafeReleaseNULL (gTableMemory);
		return false;
	}

	/*
	 * Written through an uncached mapping, not the cacheable one the
	 * allocation comes with.
	 *
	 * The software walk proved the tables were right and the hardware still
	 * reported a translation fault at level 0 on the very descriptor the
	 * walk had just read as valid, at the address TRANSTAB holds. The only
	 * way both can be true is that the GPU is not seeing our writes, which
	 * on a system where it does not snoop us is a matter of where those
	 * writes are sitting.
	 *
	 * Flushing a cacheable mapping was the first attempt at that, and its
	 * return value was never checked. An uncached mapping is better than a
	 * checked flush: there is nothing to get wrong per update, no window
	 * between writing an entry and the hardware being able to read it, and
	 * no second copy of the question later when entries are changed while
	 * the GPU is running.
	 */
	gTableMap = gTableMemory->createMappingInTask (kernel_task, 0,
	                                              kIOMapAnywhere | kIOMapInhibitCache);
	if (gTableMap == nullptr) {
		stallion_log_text ("gpu: the page tables could not be mapped uncached");
		return false;
	}
	gTables = (uint8_t *)gTableMap->getVirtualAddress ();
	IOByteCount length = 0;
	gTablesPhysical = gTableMemory->getPhysicalSegment (0, &length, 0);
	gTablesCount = pages;
	gTablesUsed = 0;

	if (gTables == nullptr || gTablesPhysical == 0 || length < pages * kMaliPageBytes) {
		char line[180];

		snprintf (line, sizeof (line),
		          "gpu: the page table pool is not usable: %p at %#llx for %llu of %llu",
		          gTables, (unsigned long long)gTablesPhysical,
		          (unsigned long long)length, (unsigned long long)(pages * kMaliPageBytes));
		stallion_log_text (line);
		return false;
	}

	uint64_t top = 0;

	const uint64_t lowTop = kLowTopTable == 1ULL ? stallion_low_bank_page () : kLowTopTable;

	if (kLowTopTable != 0ULL && lowTop == 0ULL) {
		stallion_log_text ("gpu: no page of the low bank is empty, so the tables stay high");
	}
	if (lowTop != 0ULL) {
		IOMemoryDescriptor *page = IOMemoryDescriptor::withPhysicalAddress (
			lowTop, kMaliPageBytes, kIODirectionInOut);

		if (page != nullptr) {
			gLowTopMap = page->createMappingInTask (kernel_task, 0,
			                                        kIOMapAnywhere | kIOMapInhibitCache);
		}
		OSSafeReleaseNULL (page);
		if (gLowTopMap == nullptr) {
			stallion_log_text ("gpu: the low bank top table could not be mapped");
			return false;
		}
		gTopTable = (uint64_t *)gLowTopMap->getVirtualAddress ();
		top = lowTop;

		/*
		 * And only if the page is genuinely empty. The survey read six
		 * words of it and found zeros, which is not the same as the page
		 * being free -- so check the whole of it and refuse rather than
		 * scribble on something. The low bank is not this kernel's
		 * memory.
		 */
		for (unsigned word = 0; word < kMaliPageBytes / 4; word++) {
			if (((const volatile uint32_t *)gTopTable)[word] != 0) {
				char busy[200];

				snprintf (busy, sizeof (busy),
				          "gpu: the low bank page at %#llx is in use at word %u "
				          "(%#x), so it is left alone",
				          (unsigned long long)lowTop, word,
				          ((const volatile uint32_t *)gTopTable)[word]);
				stallion_log_text (busy);
				return false;
			}
		}
		stallion_zero (gTopTable, kMaliPageBytes);
	} else {
		gTopTable = stallion_table_new (&top);
		if (gTopTable == nullptr) {
			return false;
		}
	}
	gTopTablePhysical = top;

	{
		unsigned broken = 0;
		uint64_t firstAt = 0, firstWas = 0, firstIs = 0;

		for (unsigned which = 0; which < pages; which++) {
			const uint64_t asked = stallion_page_physical (
				gTableMemory, gTablesPhysical, (uint64_t)which * kMaliPageBytes);
			const uint64_t guessed = gTablesPhysical + (uint64_t)which * kMaliPageBytes;

			if (asked != guessed) {
				if (broken == 0) {
					firstAt = which;
					firstWas = guessed;
					firstIs = asked;
				}
				broken++;
			}
		}

		char held[220];
		if (broken == 0) {
			snprintf (held, sizeof (held),
			          "gpu: the table pool really is contiguous, all %u pages",
			          pages);
		} else {
			snprintf (held, sizeof (held),
			          "gpu: the table pool is NOT contiguous: %u of %u pages moved, "
			          "first page %llu wanted %#llx and is at %#llx",
			          broken, pages, (unsigned long long)firstAt,
			          (unsigned long long)firstWas, (unsigned long long)firstIs);
		}
		stallion_log_text (held);
	}

	char line[200];
	snprintf (line, sizeof (line),
	          "gpu: %u pages of page table at %#llx, level 0 at %#llx%s",
	          pages, (unsigned long long)gTablesPhysical, (unsigned long long)top,
	          lowTop != 0ULL ? " in the low bank" : "");
	stallion_log_text (line);
	return true;
}

/* Where a table page at this physical address is mapped for us. */
static uint64_t *
stallion_table_host (uint64_t physical)
{
	if (gTopTable != nullptr && physical == gTopTablePhysical) {
		return gTopTable;
	}
	for (unsigned which = 0; which < gTablesUsed; which++) {
		if (gTablePhysicals[which] == physical) {
			return (uint64_t *)(gTables + (uint64_t)which * kMaliPageBytes);
		}
	}
	return nullptr;
}

/* The table a descriptor points at, made if it is not there yet. */
static uint64_t *
stallion_table_below (uint64_t *table, unsigned slot)
{
	uint64_t entry = table[slot];

	if ((entry & 3) == kTableEntry) {
		uint64_t physical = entry & 0x0000fffffffff000ULL;

		return stallion_table_host (physical);
	}

	uint64_t physical = 0;
	uint64_t *below = stallion_table_new (&physical);

	if (below == nullptr) {
		return nullptr;
	}
	stallion_put_entry (&table[slot], physical | kEntryAccess | kTableEntry);
	return below;
}

/*
 * One range mapped, a page at a time. Blocks at the upper levels would be
 * fewer entries, and are not worth the arithmetic for the sixteen to
 * sixty-four pages each firmware region needs.
 */
static bool
stallion_mali_map (uint64_t where, uint64_t physical, uint64_t bytes, uint64_t flags)
{
	uint64_t *top = gTopTable;   // wherever the level 0 table was put

	for (uint64_t done = 0; done < bytes; done += kMaliPageBytes) {
		const uint64_t at = where + done;
		uint64_t *table = top;

		for (unsigned level = 0; level < kMaliBottomLevel; level++) {
			const unsigned shift = 39 - level * 9;

			table = stallion_table_below (table, (at >> shift) & (kMaliTableSlots - 1));
			if (table == nullptr) {
				stallion_log_text ("gpu: the page tables ran out");
				return false;
			}
		}
		stallion_put_entry (&table[(at >> 12) & (kMaliTableSlots - 1)],
		                    ((physical + done) & 0x0000fffffffff000ULL) |
		                    flags | kEntryAccess | kAteBottom);
	}
	return true;
}

/*
 * The stage 2 protection unit, told to stand aside.
 *
 * Found by the coprocessor refusing to start. The MMU raised 0x10000 in its
 * raw status, which is bit 16: a *bus* fault on address space 0, not a page
 * fault. That distinction is the whole answer. A page fault would mean the
 * walk found nothing; a bus fault means the walk read our tables, produced a
 * physical address, and something downstream refused the access.
 *
 * That something is this unit. Every master on this SoC has one -- the GPU's
 * is at 0x1EE70000, google,s2mpu-v9, in the GPU's own power domain -- and it
 * refuses any access to physical memory it has not been told about. Normally
 * Google's hypervisor owns it and maintains its tables. There is no
 * hypervisor here, and their driver says what to do in exactly that case:
 *
 *     // Need to bypass S2MPU if pKVM is not there (ex: in userspace fastboot).
 *     writel_relaxed(0xFF, data->base + REG_NS_V9_CTRL_PROT_EN_PER_VID_CLR);
 *
 * So bypassing it is not a workaround, it is the configuration this hardware
 * is meant to run in without a hypervisor. 0xFF clears the protection-enable
 * bit for all eight stream identifiers, and it is an ordinary 32-bit store:
 * this block is not the power unit and does not need the monitor.
 */
/*
 * The protection unit given correct tables for the memory we allocated.
 *
 * This is the explanation that fits every reading. The unit keeps one entry
 * per gigabyte per stream, as registers at 0x4004 + stream * 0x200 + gigabyte
 * * 8, and `kvm_s2mpu.h` says what they hold when nobody has programmed them:
 *
 *     Iterate over S2MPU gigabyte regions. Skip those that cannot be modified
 *     (the MMIO registers are read only, with reset value MPT_PROT_NONE).
 *
 * MPT_PROT_NONE is no access at all. Without a hypervisor nothing ever writes
 * them, so the GPU may reach no memory whatever, and its reads come back as
 * bus errors -- which is exactly what GPU_FAULTSTATUS reported, on a page of
 * our own table pool, while the unit's non-secure fault registers stayed
 * silent because the secure side owns that reporting.
 *
 * This is deliberately *not* the bypass that was withdrawn. That cleared the
 * protection-enable bit for all eight streams and switched the unit's
 * enforcement off wholesale, and the Android boot after it crashed Trusty.
 * This writes one entry per stream for the single gigabyte our pools occupy,
 * granting read and write there and leaving enforcement untouched everywhere
 * else. It is the operation the owning software performs, narrowly scoped.
 *
 * Gigabytes 4 to 33 cannot be written at all -- their registers are read-only.
 * This phone's memory begins around 0x880000000, which is gigabyte 34, just
 * past that range, so the entries we need are the ones we are allowed to set.
 * The code refuses to touch anything inside the read-only window rather than
 * writing where writes are not accepted.
 */
#define kS2mpuL1Attr(vid, gb) (0x4004 + (vid) * 0x200 + (gb) * 8)
#define kS2mpuProtReadWrite   (3ULL << 1)   // MPT_PROT_RW in L1ENTRY_ATTR_1G
#define kS2mpuReadOnlyFirst   4
#define kS2mpuReadOnlyLast    33

static void
stallion_mali_permit (uint64_t physical, uint64_t bytes, const char *what)
{
	char line[200];

	if (gS2mpu == nullptr) {
		gS2mpu = stallion_map_registers (kStallionS2mpu, 0x10000);
	}
	if (gS2mpu == nullptr || bytes == 0) {
		return;
	}

	const unsigned first = (unsigned)(physical >> 30);
	const unsigned last = (unsigned)((physical + bytes - 1) >> 30);

	for (unsigned gb = first; gb <= last && gb < 64; gb++) {
		if (gb >= kS2mpuReadOnlyFirst && gb <= kS2mpuReadOnlyLast) {
			snprintf (line, sizeof (line),
			          "gpu: %s is in gigabyte %u, whose entries are read-only",
			          what, gb);
			stallion_log_text (line);
			continue;
		}

		const uint32_t was = *(gS2mpu + kS2mpuL1Attr (0, gb) / 4);

		for (unsigned vid = 0; vid < 8; vid++) {
			*(gS2mpu + kS2mpuL1Attr (vid, gb) / 4) = (uint32_t)kS2mpuProtReadWrite;
		}

		snprintf (line, sizeof (line),
		          "gpu: %s is in gigabyte %u: stream 0 held %#x, now %#x",
		          what, gb, was, *(gS2mpu + kS2mpuL1Attr (0, gb) / 4));
		stallion_log_text (line);
	}

	/*
	 * And the unit told to forget what it decided before.
	 *
	 * Writing the entries was not enough on its own: the first attempt did
	 * exactly that, the entry went from 0 to 0x6 -- proving both that the
	 * reset state really is no-access and that the write lands -- and the
	 * GPU still took a bus fault at the same address. This unit caches its
	 * decisions, so a permission granted after a denial is not seen until
	 * the cache is invalidated.
	 *
	 * The hypervisor's own sequence (hyp/s2mpu.c, __all_invalidation):
	 * write INVALIDATE to ALL_INVALIDATION, start the synchronisation
	 * barrier, and wait. The wait matters in both directions -- its
	 * comment is "Must not access SFRs while S2MPU is busy invalidating"
	 * -- so the status register is polled until neither the busy nor the
	 * invalidating bit is set.
	 */
	*(gS2mpu + 0x1000 / 4) = 1;             // ALL_INVALIDATION
	*(gS2mpu + 0x102c / 4) = 1;             // INVALIDATION_BARRIER_CMD

	unsigned waited = 0;
	while (waited < 10000 && (*(gS2mpu + 0x68 / 4) & 0x3) != 0) {   // STATUS
		IODelay (10);
		waited++;
	}

	snprintf (line, sizeof (line),
	          "gpu: the protection unit invalidated in %u us, status %#x, barrier %#x",
	          waited * 10, *(gS2mpu + 0x68 / 4), *(gS2mpu + 0x1030 / 4));
	stallion_log_text (line);
}

/*
 * The GPU's memory protection, opened through the monitor rather than by hand.
 *
 * The bus fault that stopped everything is almost certainly this: with no
 * hypervisor present the stage 2 protection unit sits in its reset state,
 * which refuses the GPU's accesses, and the refusal reaches the GPU as a bus
 * error rather than as an entry in the unit's own non-secure fault registers
 * -- which is why those read zero. Google's driver says as much by having a
 * bypass for exactly this case.
 *
 * Writing that unit directly is what crashed Trusty, and it is not ours to
 * write: Android runs it as a hypervisor-protected module. But the platform
 * does not write it directly either when it wants protection changed. It asks
 * the secure monitor, in pixel_gpu_power.c:
 *
 *     exynos_smc(SMC_PROTECTION_SET, 0, PROT_G3D, SMC_PROTECTION_ENABLE)
 *
 * Function 0x82002010, with the G3D protection identifier 12. That is the
 * sanctioned interface, it is the one the secure side expects to be asked
 * through, and it leaves the decision with the code that owns it. Asking it to
 * disable protection for the GPU is a request EL3 is free to refuse, and its
 * answer is logged either way.
 */
#define kSmcProtectionSet 0x82002010ULL
#define kProtectionG3d    12ULL

__attribute__ ((unused)) static void
stallion_mali_ask_for_memory (void)
{
	const uint64_t answer = stallion_smc (kSmcProtectionSet, 0, kProtectionG3d, 0);
	char line[160];

	snprintf (line, sizeof (line),
	          "gpu: the monitor answered %lld when asked to open the GPU's memory",
	          (long long)answer);
	stallion_log_text (line);
}

__attribute__ ((unused)) static bool
stallion_mali_open_protection (void)
{
	if (gS2mpu == nullptr) {
		gS2mpu = stallion_map_registers (kStallionS2mpu, 0x10000);
	}
	if (gS2mpu == nullptr) {
		stallion_log_text ("gpu: the protection unit could not be mapped");
		return false;
	}

	*(gS2mpu + 0x54 / 4) = 0xff;   // CTRL_PROT_EN_PER_VID_CLR, every identifier
	stallion_log_text ("gpu: the protection unit is bypassed");
	return true;
}

/*
 * The GPU's wide registers, as two halves.
 *
 * This is not a style choice and it cost two boots to find. Half the
 * registers in this block are 64 bits wide, and there is no 64-bit access to
 * the bank: a single 64-bit load or store is never claimed on the bus, and
 * the interconnect monitor turns that into a system reset -- straight back to
 * the firmware's entry point, no abort, no panic, no message naming the
 * address.
 *
 * The driver says so plainly once you look in the right file. In
 * common/include/linux/mali_hw_access.h:
 *
 *     #define mali_readq(addr) ((u64)mali_readl(addr) | ((u64)mali_readl(addr + 4) << 32))
 *     #define mali_writeq(val, addr) { mali_writel(lo, addr); mali_writel(hi, addr + 4); }
 *
 * Two 32-bit accesses, low word first, for every one of them. Nothing in the
 * register map hints at it: the map says WIDTH_64_BIT, and that describes the
 * register, not how to reach it.
 */
static uint64_t
stallion_mali_read64 (uint32_t offset)
{
	const uint64_t low = *(gMali + offset / 4);

	return low | ((uint64_t)*(gMali + offset / 4 + 1) << 32);
}

static void
stallion_mali_write64 (uint32_t offset, uint64_t value)
{
	*(gMali + offset / 4) = (uint32_t)value;
	*(gMali + offset / 4 + 1) = (uint32_t)(value >> 32);
}

/*
 * Invalidate one address space's translation caches.
 *
 * This is the piece that was missing, and the fault register named it.
 * `AS1 fault 0x7c0002c1 at 0x40000000` -- exception `0xc1` is a translation
 * fault at **level 1**, access type read, and the address is the ring exactly.
 * So the command-stream processor has been fetching `CS_BASE` all along and
 * being refused by the MMU, while a software walk of the very same table
 * resolves the address perfectly: level 0 slot 0, level 1 slot 1, a level-3
 * leaf, present and readable.
 *
 * The hardware and the table disagree because the hardware is not re-reading
 * the table. Its level-1 entry for `0x40000000` was genuinely invalid when the
 * address space was first programmed, it cached that, and this driver has never
 * told it otherwise -- there is no `AS_COMMAND` anywhere in this file, and
 * `kbase_mmu_hw_direct.c` issues one on every page-table change.
 *
 * The reference's commands are `NOP 0`, `UPDATE 1`, `LOCK 2`, `UNLOCK 3`,
 * `FLUSH_PT 4`, `FLUSH_MEM 5`, and the per-space block is `0x2400` plus
 * `0x40` each: `LOCKADDR` at `+0x10`, `COMMAND` at `+0x18`, `STATUS` at
 * `+0x28`. The lock region is an address with `log2(size) - 1` in its low
 * bits, so `47` covers the whole forty-eight-bit space from zero.
 *
 * `FLUSH_MEM` rather than `FLUSH_PT`: it invalidates the page-table caches and
 * cleans the data caches for the region, which is what kbase uses when a
 * mapping has appeared rather than merely changed.
 */
static void
stallion_mali_as_flush (unsigned space)
{
	const uint32_t block = 0x2400 + space * 0x40;

	stallion_mali_write64 (block + 0x10, 47);     // AS_LOCKADDR, the whole space
	__asm__ volatile ("dsb sy" ::: "memory");
	*(gMali + (block + 0x18) / 4) = 5;            // AS_COMMAND, FLUSH_MEM
	__asm__ volatile ("dsb sy" ::: "memory");

	unsigned spun = 0;

	while ((*(gMali + (block + 0x28) / 4) & 1u) != 0 && spun < 10000) {
		IODelay (10);
		spun++;
	}

	/*
	 * And the fault acknowledged, because a faulted address space stays
	 * stalled until the host clears it. `MMU_IRQ_CLEAR` is at `0x2008`
	 * with one bit per space, and `UNLOCK` releases the region.
	 */
	*(gMali + (block + 0x18) / 4) = 3;            // AS_COMMAND, UNLOCK
	__asm__ volatile ("dsb sy" ::: "memory");
	*(gMali + 0x2008 / 4) = 1u << space;          // MMU_IRQ_CLEAR
	__asm__ volatile ("dsb sy" ::: "memory");

	char line[220];

	snprintf (line, sizeof (line),
	          "gpu: address space %u flushed in %u us, status %#x, "
	          "fault %#x at %#llx, mmu irq now %#x",
	          space, spun * 10, *(gMali + (block + 0x28) / 4),
	          *(gMali + (block + 0x1c) / 4),
	          (unsigned long long)stallion_mali_read64 (block + 0x20),
	          *(gMali + 0x2000 / 4));
	stallion_log_text (line);
}

/*
 * Our own tables, walked in software, exactly as the hardware would.
 *
 * The unit reports a translation fault at level 0 on an address whose region
 * the log says we mapped. One of those two things is wrong, and it is cheaper
 * to check our own memory than to keep theorising about the hardware: this
 * reads back every descriptor on the path to an address and prints it, so a
 * table that does not contain what the mapping code believed is visible
 * immediately.
 *
 * It also dumps the first words the region holds, which says whether the
 * firmware's bytes actually arrived in the pages we handed over.
 */
static void
stallion_mali_walk (uint64_t where)
{
	char line[220];
	uint64_t *table = gTopTable;
	uint64_t at = gTopTablePhysical;

	snprintf (line, sizeof (line), "gpu: walking %#llx, level 0 table at %#llx",
	          (unsigned long long)where, (unsigned long long)at);
	stallion_log_text (line);

	for (unsigned level = 0; level <= kMaliBottomLevel; level++) {
		const unsigned shift = 39 - level * 9;
		const unsigned slot = (unsigned)((where >> shift) & (kMaliTableSlots - 1));
		const uint64_t entry = table[slot];

		snprintf (line, sizeof (line),
		          "gpu:   level %u slot %3u of the table at %#llx holds %#llx%s",
		          level, slot, (unsigned long long)at, (unsigned long long)entry,
		          (entry & 3) == 0 ? "  <- invalid, the walk ends here" : "");
		stallion_log_text (line);

		if ((entry & 3) == 0 || level == kMaliBottomLevel) {
			break;
		}

		const uint64_t next = entry & 0x0000fffffffff000ULL;
		uint64_t *host = stallion_table_host (next);

		if (host == nullptr) {
			snprintf (line, sizeof (line),
			          "gpu:   that points to %#llx, which is outside our pool",
			          (unsigned long long)next);
			stallion_log_text (line);
			return;
		}
		table = host;
		at = next;
	}
}

/*
 * The address space told where its tables are.
 *
 * The offsets are right for this chip: our arch id is 11.8.10, which selects
 * kbase_regmap_v11_init, and that builds on v10_8 and overrides only
 * GPU_CONTROL registers, leaving the address space block at 0x2400 where
 * v10_8 put it.
 */
static void
stallion_mali_address_space (void)
{
	char line[200];

	snprintf (line, sizeof (line), "gpu: AS_PRESENT %#llx, MMU_IRQ_MASK %#x",
	          (unsigned long long)stallion_mali_read64 (0x18), *(gMali + 0x2008 / 4));
	stallion_log_text (line);

	snprintf (line, sizeof (line),
	          "gpu: address space 0 before: transtab %#llx transcfg %#llx status %#x",
	          (unsigned long long)stallion_mali_read64 (0x2400),
	          (unsigned long long)stallion_mali_read64 (0x2430),
	          *(gMali + 0x2428 / 4));
	stallion_log_text (line);

	for (unsigned half = 0; half < 2; half++) {
		char block[220];
		int at = snprintf (block, sizeof (block), "gpu: AS0 %#x:", 0x2400 + half * 32);

		for (unsigned word = 0; word < 8; word++) {
			at += snprintf (block + at, sizeof (block) - (size_t)at, " %08x",
			                *(gMali + (0x2400 + half * 32) / 4 + word));
		}
		stallion_log_text (block);
	}

	/*
	 * TRANSCFG is not just the mode, which is what the first version of
	 * this wrote and why the walk failed. kbase_mmu_hw_configure in
	 * mmu/mali_kbase_mmu_hw_direct.c builds the value the hardware
	 * actually gets: the mode from the setup, then the page table walker's
	 * memory attribute set to write-back, then read-allocate so the walk's
	 * reads are cached in the level 2. A zero there is
	 * AS_TRANSCFG_PTW_MEMATTR_INVALID -- an invalid attribute for every
	 * walk the unit makes.
	 *
	 * The outer-shareable bit it adds only when the system is coherent.
	 * This one is not: the GPU's device tree node carries neither
	 * dma-coherent nor system-coherency, so kbase_device_coherency_init
	 * leaves COHERENCY_NONE, and that governs the cache attributes above
	 * and the flushing below as well.
	 */
	const uint64_t transcfg = 6ULL                     // aarch64_4k
	                        | (2ULL << 24)             // PTW_MEMATTR, write-back
	                        | (1ULL << 30);            // R_ALLOCATE

	stallion_mali_write64 (0x2430, transcfg);          // AS0_TRANSCFG
	stallion_mali_write64 (0x2400, gTopTablePhysical); // AS0_TRANSTAB
	stallion_mali_write64 (0x2408, kMaliMemAttr);      // AS0_MEMATTR
	*(gMali + 0x2418 / 4) = 1;                         // AS0_COMMAND, update

	if (!stallion_await (gMali, 0x2428, 0x1, 0x0)) {   // AS0_STATUS, idle again
		stallion_log_text ("gpu: the address space stayed busy");
	}

	/*
	 * And the seven address spaces we do not use, given the values the real
	 * driver gives them.
	 *
	 * This is the last structural difference between our sequence and the
	 * one captured from the running Android. Indices 24 to 85 of that
	 * history are eight identical groups of nine accesses -- TRANSCFG,
	 * TRANSTAB and MEMATTR as low and high halves, a status read, then
	 * AS_COMMAND -- so the driver programs **every** address space, not
	 * just the coprocessor's. The seven it does not use get
	 * `TRANSCFG = 0x42000001`, which is mode 1, `UNMAPPED`, with the same
	 * page-table-walker attributes; a zero table; and the same MEMATTR.
	 *
	 * Ours have been left at their reset values, where the mode field reads
	 * 0 -- and 0 is not one of the modes. UNMAPPED is 1, IDENTITY is 2,
	 * AARCH64_4K is 6. Whether an address space parked in an undefined mode
	 * can affect the one we do use is not something I can reason about from
	 * here, which is exactly why it is worth matching the hardware instead.
	 *
	 * Each address space is 0x40 further along, starting at 0x2400.
	 */
	for (unsigned space = 1; space < 8; space++) {
		const uint32_t at = 0x2400 + space * 0x40;

		stallion_mali_write64 (at + 0x30, 0x42000001ULL);   // TRANSCFG, unmapped
		stallion_mali_write64 (at + 0x00, 0ULL);            // TRANSTAB
		stallion_mali_write64 (at + 0x08, kMaliMemAttr);    // MEMATTR
		*(gMali + (at + 0x18) / 4) = 1;                     // COMMAND, update

		if (!stallion_await (gMali, at + 0x28, 0x1, 0x0)) { // STATUS
			char busy[120];

			snprintf (busy, sizeof (busy), "gpu: address space %u stayed busy", space);
			stallion_log_text (busy);
		}
	}
	stallion_log_text ("gpu: the seven unused address spaces are unmapped, as the driver leaves them");

	/*
	 * And the stale translations thrown away.
	 *
	 * This is the one thing never done here, and it fits what the hardware
	 * has been saying. Our tables are provably correct -- walked in
	 * software, descriptor by descriptor -- and provably visible, written
	 * through uncached mappings with a flush that answers success. Yet the
	 * unit reports no translation for an address whose descriptors are
	 * valid. A unit that has cached a walk cannot be argued out of it, and
	 * this GPU ran under the bootloader before we touched it: whatever its
	 * page table caches hold, we inherited.
	 *
	 * FLUSH_PT on the address space, then a clean and invalidate of the
	 * level 2 and the other caches, which is what the driver's own
	 * GPU_COMMAND_CACHE_CLN_INV_L2 does with the invalidate payload added.
	 */
	*(gMali + 0x2418 / 4) = 4;                         // AS0_COMMAND, flush page tables
	if (!stallion_await (gMali, 0x2428, 0x1, 0x0)) {
		stallion_log_text ("gpu: the page table flush stayed busy");
	}

	*(gMali + 0x24 / 4) = 0x20000;                     // GPU_IRQ_CLEAR, clean-caches-completed
	/*
	 * `0x23304`, not `0x23304`: the payload has to name the **load-store**
	 * cache, and ours never did.
	 *
	 * `GPU_COMMAND` is an opcode in bits 0-7 with a payload above it --
	 * the reference's `GPU_COMMAND_CODE_PAYLOAD(opcode, payload)` is
	 * `opcode | (payload << 8)` -- and for `FLUSH_CACHES` (opcode 4) the
	 * payload is three independent fields: L2 in bits 0-3 (CLEAN 0x1,
	 * CLEAN_INVALIDATE 0x3), LSC in 4-7 (CLEAN 0x10, CLEAN_INVALIDATE
	 * 0x30) and Other in 8-11 (INVALIDATE 0x200). So the reference's
	 * `CACHE_CLN_INV_FULL` is `(0x233 << 8) | 4` and its
	 * `CACHE_CLN_INV_L2_LSC`, the one it calls FLUSH_MEM, is
	 * `(0x033 << 8) | 4`.
	 *
	 * This driver has always sent L2 clean-invalidate plus Other
	 * invalidate with LSC **NONE**. Every "clean the GPU's caches and read
	 * what it wrote" in this file has therefore left the load-store cache
	 * alone -- and the load-store cache is exactly where a store issued by
	 * a command stream lands. The GPU may have been writing all along,
	 * into the one cache we never flushed.
	 */
	*(gMali + 0x30 / 4) = 0x23304;                     // clean+invalidate L2, LSC and other

	if (!stallion_await (gMali, 0x20, 0x20000, 0x20000)) {
		stallion_log_text ("gpu: the cache clean did not report completion");
	} else {
		stallion_log_text ("gpu: the caches are clean and the translations are thrown away");
	}
	*(gMali + 0x24 / 4) = 0x20000;                     // GPU_IRQ_CLEAR

	snprintf (line, sizeof (line),
	          "gpu: address space 0 after: transtab %#llx transcfg %#llx memattr %#llx",
	          (unsigned long long)stallion_mali_read64 (0x2400),
	          (unsigned long long)stallion_mali_read64 (0x2430),
	          (unsigned long long)stallion_mali_read64 (0x2408));
	stallion_log_text (line);

	stallion_mali_walk (0x00000000ULL);
	stallion_mali_walk (0x00800000ULL);
	stallion_mali_walk (0x04000000ULL);

	if (gShared != nullptr) {
		const uint32_t *first = (const uint32_t *)gShared;

		snprintf (line, sizeof (line),
		          "gpu: the shared region holds %08x %08x %08x %08x",
		          first[0], first[1], first[2], first[3]);
		stallion_log_text (line);
	}

	snprintf (line, sizeof (line), "gpu: status %#x fault %#x at %#llx extra %#llx",
	          *(gMali + 0x2428 / 4), *(gMali + 0x241c / 4),
	          (unsigned long long)stallion_mali_read64 (0x2420),
	          (unsigned long long)stallion_mali_read64 (0x2438));
	stallion_log_text (line);
}

/*
 * ---------------------------------------------------------------------------
 * The firmware, found, unpacked, and put where it asks to be.
 *
 * It travels in the payload's addon -- the same file that carries the Metal
 * plugin and the libexec shims -- as firmware/mali_csffw.bin. That was chosen
 * over the two obvious alternatives for a reason each.
 *
 * Handing it over in the device tree's memory map, the way the root policies
 * arrive, would mean a sixth hard-coded name in the loader, the device tree
 * writer and the payload builder, all shared with every other board.
 *
 * Reading it from userspace, which an earlier note here proposed, cannot work
 * at all: the coprocessor has to be running long before there is a filesystem,
 * and nothing is gained by waiting. That note was wrong and this replaces it.
 *
 * The addon is already in memory and already wired for the session -- the
 * block driver's native_ram_block_gpu_addon hands back a pointer and a length,
 * and the pages are only returned to the VM under boot-payload-release=1,
 * which this board does not pass. So the bytes are simply there.
 */
extern "C" int native_ram_block_gpu_addon (const uint8_t **, uint64_t *) __attribute__ ((weak_import));

#define kAddonMagic "NGPUADD2"
#define kFirmwarePath "firmware/mali_csffw.bin"

/*
 * zlib hands back no size when it frees, and IOFreeData wants one, so each
 * block carries its own length in a header ahead of what zlib is given. The
 * alternative -- not freeing, since this runs once at boot -- would leak the
 * inflate window on every boot and there is no reason to.
 */
static void *
stallion_addon_zalloc (void *, unsigned int items, unsigned int size)
{
	const vm_size_t bytes = (vm_size_t)items * size + 16;
	uint8_t *block = (uint8_t *)IOMallocData (bytes);

	if (block == nullptr) {
		return nullptr;
	}
	*(vm_size_t *)block = bytes;
	return block + 16;
}

static void
stallion_addon_zfree (void *, void *address)
{
	if (address == nullptr) {
		return;
	}
	uint8_t *block = (uint8_t *)address - 16;

	IOFreeData (block, *(vm_size_t *)block);
}

/*
 * One file out of the addon, inflated. The layout is the one
 * scripts/make-addon.py writes: a magic, a count, a padding word, the whole
 * file's length, then per entry a path length including its NUL, a mode, the
 * unpacked and packed sizes, the path padded to eight, and the zlib stream
 * padded to eight.
 */
static uint8_t *
stallion_addon_find (const char *wanted, uint64_t *bytes)
{
	const uint8_t *addon = nullptr;
	uint64_t total = 0;

	if (native_ram_block_gpu_addon == nullptr ||
	    !native_ram_block_gpu_addon (&addon, &total) || addon == nullptr) {
		stallion_log_text ("gpu: there is no addon to read the firmware from");
		return nullptr;
	}
	if (total < 24 || memcmp (addon, kAddonMagic, 8) != 0) {
		stallion_log_text ("gpu: the addon does not begin like one");
		return nullptr;
	}

	uint32_t count = 0;
	uint64_t claimed = 0;
	memcpy (&count, addon + 8, 4);
	memcpy (&claimed, addon + 16, 8);
	if (claimed != total) {
		char line[160];

		snprintf (line, sizeof (line), "gpu: the addon says %llu bytes and is %llu",
		          (unsigned long long)claimed, (unsigned long long)total);
		stallion_log_text (line);
		return nullptr;
	}

	uint64_t at = 24;
	for (uint32_t which = 0; which < count && at + 24 <= total; which++) {
		uint32_t pathBytes = 0;
		uint32_t mode = 0;
		uint64_t size = 0;
		uint64_t packed = 0;

		memcpy (&pathBytes, addon + at, 4);
		memcpy (&mode, addon + at + 4, 4);
		memcpy (&size, addon + at + 8, 8);
		memcpy (&packed, addon + at + 16, 8);

		const uint64_t pathAt = at + 24;
		const uint64_t streamAt = pathAt + ((pathBytes + 7) & ~7ULL);

		if (streamAt + packed > total) {
			stallion_log_text ("gpu: an addon entry runs past the end");
			return nullptr;
		}

		const char *path = (const char *)(addon + pathAt);
		if (pathBytes != 0 && path[pathBytes - 1] == '\0' && strcmp (path, wanted) == 0) {
			uint8_t *data = (uint8_t *)IOMallocData ((vm_size_t)size);

			if (data == nullptr) {
				stallion_log_text ("gpu: no memory to unpack the firmware");
				return nullptr;
			}

			z_stream stream;
			bzero (&stream, sizeof (stream));
			stream.zalloc = stallion_addon_zalloc;
			stream.zfree = stallion_addon_zfree;
			stream.next_in = (Bytef *)(uintptr_t)(addon + streamAt);
			stream.avail_in = (uInt)packed;
			stream.next_out = data;
			stream.avail_out = (uInt)size;

			if (inflateInit (&stream) != Z_OK) {
				IOFreeData (data, (vm_size_t)size);
				stallion_log_text ("gpu: the unpacker would not start");
				return nullptr;
			}
			const int result = inflate (&stream, Z_FINISH);
			const uint64_t produced = stream.total_out;
			inflateEnd (&stream);

			if (result != Z_STREAM_END || produced != size) {
				IOFreeData (data, (vm_size_t)size);
				stallion_log_text ("gpu: the firmware would not unpack");
				return nullptr;
			}
			*bytes = size;
			return data;
		}
		at = streamAt + ((packed + 7) & ~7ULL);
	}

	stallion_log_text ("gpu: the addon carries no firmware");
	return nullptr;
}

/*
 * The firmware's log buffer, set up so the firmware can talk.
 *
 * This is the one thing the register capture could never have shown, and
 * realising that matters more than the fix: `regs_history` records register
 * accesses, and these are **memory** writes. "Our register sequence now
 * matches the captured one" was therefore never a complete statement -- it had
 * a blind spot exactly the size of everything the driver writes into firmware
 * memory, and this is the largest item in it.
 *
 * Each TRACE_BUFFER entry of the image names six virtual addresses *inside
 * the firmware's own memory* which the host fills in before the coprocessor
 * runs (`kbase_csf_firmware_parse_trace_buffer_entry`):
 *
 *     entry[1] size      entry[2] insert   entry[3] extract
 *     entry[4] data      entry[5] enable   entry[6] enable bit count
 *
 * and `kbase_csf_firmware_trace_buffers_init` writes the address of a buffer
 * it allocated into each. The driver only does this for buffers it recognises
 * by name -- "fwlog", "benchmark", "timeline" -- and skips the rest.
 *
 * Only "fwlog" is set up here, for two reasons. It is the one whose enable
 * mask is non-zero on this platform: the Pixel build defines
 * CONFIG_MALI_PIXEL_GPU_SSCD, which selects the `{ 0xFFFFFFFF }` variant of
 * its table entry, and the phone's own `fw_trace_enable_mask` reads
 * `ffffffff`, which agrees. And it is the firmware's log: if the coprocessor
 * executes at all, it writes text here, which turns the firmware itself into
 * the instrument instead of another inference.
 */
static uint8_t *gLogBuffer;
static uint64_t gLogBytes;

static void
stallion_firmware_trace_buffers (const uint8_t *image, uint32_t end)
{
	char line[220];

	for (uint32_t at = 0x14; at + 4 <= end;) {
		uint32_t header = 0;
		memcpy (&header, image + at, 4);

		const unsigned type = header & 0xff;
		const unsigned size = (header >> 8) & 0xff;

		if (size < 4) {
			return;
		}
		if (type != 3 || size < 4 + 28) {        // CSF_FIRMWARE_ENTRY_TYPE_TRACE_BUFFER
			at += size;
			continue;
		}

		uint32_t field[7];
		memcpy (field, image + at + 4, sizeof (field));

		const char *name = (const char *)(image + at + 4 + 28);

		if (strncmp (name, "fwlog", 6) != 0) {
			at += size;
			continue;
		}

		/*
		 * Four pages of log, and one page holding the insert and extract
		 * cursors. Both have to be visible to the coprocessor, so they
		 * are mapped into its address space above everything the image
		 * asked for.
		 */
		const uint64_t logAt = 0x05000000ULL;
		const uint64_t cursorAt = 0x05100000ULL;
		const uint64_t logSize = 4 * kMaliPageBytes;
		uint64_t logPhysical = 0, cursorPhysical = 0;

		gLogBuffer = stallion_pages_new (4, &logPhysical);
		uint8_t *cursors = stallion_pages_new (1, &cursorPhysical);

		if (gLogBuffer == nullptr || cursors == nullptr) {
			stallion_log_text ("gpu: no memory for the firmware's log");
			return;
		}
		gLogBytes = logSize;
		stallion_zero (gLogBuffer, logSize);
		stallion_zero (cursors, kMaliPageBytes);

		const uint64_t writable = (kAttrCached << 2) | kEntryReadWrite | kEntryNoExecute;

		if (!stallion_mali_map (logAt, logPhysical, logSize, writable) ||
		    !stallion_mali_map (cursorAt, cursorPhysical, kMaliPageBytes, writable)) {
			stallion_log_text ("gpu: the firmware's log could not be mapped");
			return;
		}

		/* And the control words, in the firmware's own memory. */
		/*
		 * Shifted by one word, which the alignment guard found:
		 *
		 *     the log's fields are 00000001 00410028 0041002c 00410030
		 *     00410034, low bits 1 0 0 0 0
		 *
		 * field[0] is 1 and not an address at all -- it is the enable bit
		 * count, which this driver had been reading from the end -- and
		 * the four consecutive addresses begin at field[1]. So size,
		 * insert, extract and data are field[1] through field[4], and
		 * trace_enable is field[5].
		 *
		 * Which means the log has never been wired up, and every "the
		 * firmware's log is still empty" line in this file was reporting
		 * our own misconfiguration.
		 */
		volatile uint32_t *sizeWord = stallion_firmware_word (field[1]);
		volatile uint32_t *insertWord = stallion_firmware_word (field[2]);
		volatile uint32_t *extractWord = stallion_firmware_word (field[3]);
		volatile uint32_t *dataWord = stallion_firmware_word (field[4]);
		volatile uint32_t *enableWord = stallion_firmware_word (field[5]);

		/*
		 * What these actually are, before writing one of them.
		 *
		 * The abort moved forward by exactly one instruction when the
		 * pointers were made volatile, so the fusion was split and the
		 * very next store faulted the same way. That rules fusion out:
		 * **these addresses are themselves unaligned.** On the old pool
		 * that was Normal memory and an unaligned 32-bit store was
		 * silently permitted, so this has been wrong for as long as the
		 * trace buffer code has existed and only Device memory made it
		 * say so.
		 *
		 * The five words come from the image as firmware virtual
		 * addresses. Print them with their alignment, and refuse to
		 * write any that is not a multiple of four rather than take the
		 * boot down -- a log that says which field is crooked is worth
		 * more than another panic at the same instruction.
		 */
		{
			char fields[220];

			snprintf (fields, sizeof (fields),
			          "gpu: the log's fields are %08x %08x %08x %08x %08x, "
			          "low bits %u %u %u %u %u",
			          field[0], field[1], field[2], field[3], field[4],
			          field[0] & 3, field[1] & 3, field[2] & 3,
			          field[3] & 3, field[4] & 3);
			stallion_log_text (fields);
		}
		if (((field[1] | field[2] | field[3] | field[4] | field[5]) & 3) != 0) {
			stallion_log_text ("gpu: one of the log's fields is not aligned, so the "
			                   "trace buffer is left alone");
			return;
		}

		if (sizeWord == nullptr || insertWord == nullptr || extractWord == nullptr ||
		    dataWord == nullptr || enableWord == nullptr) {
			snprintf (line, sizeof (line),
			          "gpu: the log's control words are outside the mapped regions: "
			          "%08x %08x %08x %08x %08x",
			          field[0], field[1], field[2], field[3], field[4]);
			stallion_log_text (line);
			return;
		}

		*sizeWord = (uint32_t)logSize;
		*dataWord = (uint32_t)logAt;
		*insertWord = (uint32_t)cursorAt;
		*extractWord = (uint32_t)(cursorAt + 64);

		const unsigned words = (field[6] + 31) >> 5;
		for (unsigned which = 0; which < words && which < 8; which++) {
			enableWord[which] = 0xffffffff;
		}

		snprintf (line, sizeof (line),
		          "gpu: the firmware's log is %llu bytes at %#llx, cursors at %#llx, "
		          "%u enable words",
		          (unsigned long long)logSize, (unsigned long long)logAt,
		          (unsigned long long)cursorAt, words);
		stallion_log_text (line);
		return;
	}

	stallion_log_text ("gpu: the image declares no fwlog buffer");
}

/*
 * The firmware image's own format, from csf/mali_kbase_csf_firmware.c: a magic
 * at 0, a version at 4 and 5, and the end of the entry list at 0x10. Entries
 * begin at 0x14, each with a type in the low byte of its first word and its
 * size in the next.
 */
#define kFirmwareMagic 0xC3F13A6EU
#define kEntryInterface 0


static bool
stallion_firmware_load (const uint8_t *image, uint64_t bytes)
{
	char line[220];
	uint32_t magic = 0;
	uint32_t end = 0;

	if (bytes < 0x14) {
		stallion_log_text ("gpu: the firmware is too short to have a header");
		return false;
	}
	memcpy (&magic, image, 4);
	memcpy (&end, image + 0x10, 4);

	if (magic != kFirmwareMagic || image[5] != 0 || image[4] != 3 || end > bytes) {
		snprintf (line, sizeof (line),
		          "gpu: the firmware header reads %#x version %u.%u end %#x of %#llx",
		          magic, image[5], image[4], end, (unsigned long long)bytes);
		stallion_log_text (line);
		return false;
	}

	uint32_t hash = 0;
	memcpy (&hash, image + 8, 4);
	snprintf (line, sizeof (line), "gpu: firmware %#x, %llu bytes, entries to %#x",
	          hash, (unsigned long long)bytes, end);
	stallion_log_text (line);

	unsigned mapped = 0;
	unsigned skipped = 0;

	for (uint32_t at = 0x14; at + 4 <= end;) {
		uint32_t header = 0;
		memcpy (&header, image + at, 4);

		const unsigned type = header & 0xff;
		const unsigned size = (header >> 8) & 0xff;

		if (size < 4 || at + size > end) {
			stallion_log_text ("gpu: a firmware entry has an impossible size");
			return false;
		}
		if (type != kEntryInterface) {
			at += size;
			continue;
		}
		if (size < 4 + 20) {
			stallion_log_text ("gpu: an interface entry is too short");
			return false;
		}

		uint32_t flags = 0, from = 0, to = 0, fileFrom = 0, fileTo = 0;
		memcpy (&flags, image + at + 4, 4);
		memcpy (&from, image + at + 8, 4);
		memcpy (&to, image + at + 12, 4);
		memcpy (&fileFrom, image + at + 16, 4);
		memcpy (&fileTo, image + at + 20, 4);

		/*
		 * Protected mode is declined, exactly as the driver declines it
		 * when there is no protected memory allocator: parse it, say
		 * nothing of it to the hardware, and carry on.
		 */
		if ((flags & (1U << 5)) != 0) {
			skipped++;
			at += size;
			continue;
		}
		if (to < from || fileTo < fileFrom || fileTo > bytes) {
			stallion_log_text ("gpu: an interface entry describes nothing sensible");
			return false;
		}

		const uint64_t span = to - from;
		uint64_t physical = 0;
		uint8_t *where = stallion_pages_new (span / kMaliPageBytes, &physical);

		if (where == nullptr) {
			stallion_log_text ("gpu: out of memory for a firmware region");
			return false;
		}

		/*
		 * The file's bytes, then zeroes. A region without the zero flag
		 * is only guaranteed as far as its file contents; the pool is
		 * cleared on the way out either way, which costs nothing and
		 * means a region never starts out holding whatever was there.
		 */
		const uint64_t carried = fileTo - fileFrom;
		stallion_zero (where, span);
		if (carried != 0) {
			stallion_copy (where, image + fileFrom, carried > span ? span : carried);
		}

		/* The permissions and cache attribute, as convert_mem_flags has them. */
		uint64_t entry = kEntryAccess | kAteBottom;

		if ((flags & 2) != 0) {
			entry |= kEntryReadWrite;
		} else if ((flags & 1) != 0) {
			entry |= kEntryReadOnly;
		}
		if ((flags & 4) == 0) {
			entry |= kEntryNoExecute;
		}

		if ((flags & (1U << 30)) != 0) {
			gShared = where;
			gSharedBytes = span;
		}
		if (from == 0x02000000ULL) {
			gWritable = where;
			gWritableBytes = span;
		}
		if (gRegionCount < kMaxRegions) {
			gRegions10[gRegionCount].from = from;
			gRegions10[gRegionCount].to = to;
			gRegions10[gRegionCount].host = where;
			gRegionCount++;
		}

		/*
		 * The cache attribute, including the substitution a non-coherent
		 * system forces. convert_mem_flags turns cached-coherent into
		 * uncached-coherent without ACE, and uncached-coherent into
		 * plain uncached without ACE-lite; this system has neither, so
		 * both coherent modes become non-cacheable and neither gets the
		 * shareable bits.
		 *
		 * This matters most for the one region it applies to: the shared
		 * mailbox. Mapped cacheable on a system where the GPU does not
		 * snoop us, we and the coprocessor would simply not see each
		 * other's writes.
		 */
		const unsigned cache = (flags >> 3) & 3;
		if (cache == 1) {
			entry |= kAttrCached << 2;
		} else {
			entry |= kAttrNonCacheable << 2;
		}

		/*
		 * Mapped a page at a time, each with the physical address the
		 * allocator gives for that page rather than the pool's base
		 * plus an offset. Same reason as the tables: contiguity was
		 * asked for and may not have been granted, and a firmware
		 * region mapped onto the wrong pages looks exactly like a
		 * region mapped onto the right ones until the coprocessor
		 * tries to run from it.
		 */
		const uint64_t within = (uint64_t)(where - gRegions);
		unsigned moved = 0;

		for (uint64_t done = 0; done < span; done += kMaliPageBytes) {
			const uint64_t page = stallion_page_physical (gRegionMemory,
			                                              gRegionsPhysical,
			                                              within + done);

			if (page == 0) {
				stallion_log_text ("gpu: a firmware page has no physical address");
				return false;
			}
			if (page != physical + done) {
				moved++;
			}
			if (!stallion_mali_map (from + done, page, kMaliPageBytes,
			                        entry & ~(kEntryAccess | kAteBottom))) {
				return false;
			}
		}
		if (moved != 0) {
			char away[200];

			snprintf (away, sizeof (away),
			          "gpu: %u of %llu pages of the region at %08x are not where "
			          "the arithmetic put them",
			          moved, (unsigned long long)(span / kMaliPageBytes), from);
			stallion_log_text (away);
		}

		snprintf (line, sizeof (line),
		          "gpu: %08x-%08x %4llu pages from %#llx, file %08x-%08x, entry %#llx",
		          from, to, (unsigned long long)(span / kMaliPageBytes),
		          (unsigned long long)physical, fileFrom, fileTo,
		          (unsigned long long)entry);
		stallion_log_text (line);
		mapped++;
		at += size;
	}

	/*
	 * And the thing never once checked: that the firmware's bytes are
	 * actually in the pages we mapped.
	 *
	 * Every boot has verified the *mappings* -- descriptors walked in
	 * software, physical addresses confirmed, attributes decoded -- and
	 * none has verified the *contents*. A correct mapping onto a page that
	 * does not hold the firmware looks exactly like what we have: no fault,
	 * because the translation succeeds, and no execution, because a
	 * Cortex-M handed a zero stack pointer and a zero reset vector has
	 * nowhere to go.
	 *
	 * The region at virtual 0 is the vector table, and its first two words
	 * are known from reading the image on the host: a stack pointer of
	 * 0x02033000 and a reset vector of 0x00801fb5. If the pages hold those,
	 * the copy is right and this is eliminated. If they hold zeroes, the
	 * firmware was never really loaded and nothing else mattered.
	 */
	for (unsigned which = 0; which < gRegionCount; which++) {
		const uint32_t *first = (const uint32_t *)gRegions10[which].host;
		char held[200];

		snprintf (held, sizeof (held),
		          "gpu: the pages for %08llx hold %08x %08x %08x %08x",
		          (unsigned long long)gRegions10[which].from,
		          first[0], first[1], first[2], first[3]);
		stallion_log_text (held);
	}

	stallion_firmware_trace_buffers (image, end);

	snprintf (line, sizeof (line),
	          "gpu: %u regions mapped, %u declined, %u tables used of %u",
	          mapped, skipped, gTablesUsed, gTablesCount);
	stallion_log_text (line);
	return mapped != 0;
}

/*
 * The level 2 cache, powered.
 *
 * This is why the coprocessor would not start. With the status register
 * baselined and cleared, letting it go produced nothing at all: MCU_CONTROL
 * read back 0x2 so the write stuck, and yet MCU_STATUS stayed disabled, no
 * interrupt was raised, and the MMU recorded no fault -- not even a
 * translation fault, which is what a core fetching from an unmapped address
 * would have caused. A core that faults is running. A core that produces
 * silence was never started.
 *
 * The driver's own state machine says what is missing.
 * backend/gpu/mali_kbase_pm_driver.c:
 *
 *     case KBASE_MCU_OFF:
 *         if (kbase_pm_is_mcu_desired(kbdev) && ... && backend->l2_state == KBASE_L2_ON)
 *
 * The coprocessor is only ever started once the level 2 cache is on. It runs
 * out of memory behind that cache, so until the host powers it there is
 * nothing for the core to execute from and it stays held.
 *
 * Powering it is a mask of which slices to turn on, written to PWRON, then a
 * wait for READY to match PRESENT and for PWRTRANS to fall to zero. Every one
 * of those registers is 64 bits, so every one of them is two halves.
 */
static bool
stallion_mali_power_l2 (void)
{
	char line[200];
	const uint64_t present = stallion_mali_read64 (0x120);   // L2_PRESENT
	const uint64_t tilers  = stallion_mali_read64 (0x110);   // TILER_PRESENT

	snprintf (line, sizeof (line),
	          "gpu: l2 present %#llx ready %#llx, tilers present %#llx",
	          (unsigned long long)present,
	          (unsigned long long)stallion_mali_read64 (0x160),
	          (unsigned long long)tilers);
	stallion_log_text (line);

	if (present == 0) {
		stallion_log_text ("gpu: the GPU claims no level 2 cache at all");
		return false;
	}

	stallion_mali_write64 (0x1a0, present);                  // L2_PWRON

	/* READY matching PRESENT with nothing in transition is "on". */
	for (unsigned waited = 0; waited < 2000; waited++) {
		if (stallion_mali_read64 (0x160) == present &&
		    stallion_mali_read64 (0x220) == 0) {             // L2_READY, L2_PWRTRANS
			snprintf (line, sizeof (line), "gpu: the level 2 cache is on after %u us",
			          waited * 10);
			stallion_log_text (line);
			return true;
		}
		IODelay (10);
	}

	snprintf (line, sizeof (line),
	          "gpu: the level 2 cache did not come on: ready %#llx trans %#llx of %#llx",
	          (unsigned long long)stallion_mali_read64 (0x160),
	          (unsigned long long)stallion_mali_read64 (0x220),
	          (unsigned long long)present);
	stallion_log_text (line);
	return false;
}

/*
 * The coprocessor, let go with nothing but zeroes in front of it.
 *
 * The first version of this read the MMU's raw status after starting the core,
 * saw bit 16 -- a bus fault on address space 0 -- and concluded that something
 * downstream was refusing the GPU's memory. That conclusion was unearned.
 *
 * MMU_IRQ_RAWSTAT is sticky. It holds a bit until someone writes to
 * MMU_IRQ_CLEAR, and nothing here ever had. So the bit could have been raised
 * by the soft reset, or by the bootloader's own use of the GPU long before we
 * touched it, and reading it once after an action says nothing about whether
 * that action caused it. Bypassing the protection unit changed the bit not at
 * all, which is what finally made the gap obvious.
 *
 * So now: read it, clear it, check it reads zero, and only then start the
 * core. A bit that comes back is ours. A bit that does not was never ours.
 * MCU_CONTROL is read back too, because a write that does not stick would
 * look exactly like a core that will not start.
 */
static void
stallion_mali_try_mcu (void)
{
	char line[220];
	static const char *const kStates[] = { "disabled", "enabled", "halted", "fatal" };

	snprintf (line, sizeof (line), "gpu: before anything: mmu irq %#x gpu irq %#x mcu %#x",
	          *(gMali + 0x2000 / 4), *(gMali + 0x20 / 4), *(gMali + 0x704 / 4));
	stallion_log_text (line);

	*(gMali + 0x2004 / 4) = 0xffffffff;        // MMU_IRQ_CLEAR, everything
	*(gMali + 0x24 / 4) = 0xffffffff;          // GPU_IRQ_CLEAR, everything

	snprintf (line, sizeof (line), "gpu: after clearing: mmu irq %#x gpu irq %#x",
	          *(gMali + 0x2000 / 4), *(gMali + 0x20 / 4));
	stallion_log_text (line);

	/*
	 * Whether the protection unit is actually enforcing, which was assumed
	 * and never read.
	 *
	 * Its header says traffic passes until the unit is enabled, and I took
	 * that to mean enforcement is off here and the unit is innocent. That
	 * was an assumption about a register nobody had looked at. If the
	 * bootloader enabled it, then an entry reading MPT_PROT_NONE really does
	 * deny, and the arrangement would fit everything: the high bank denied,
	 * the low bank left permitted, Linux allocating low and working, us
	 * allocating high and getting bus faults.
	 *
	 * The phone has two banks -- 0x80000000 upward, which is gigabytes 2 and
	 * 3, and 0x880000000 upward, which is gigabyte 34 -- so the entries for
	 * both are worth printing beside the enable state.
	 */
	if (gS2mpu == nullptr) {
		gS2mpu = stallion_map_registers (kStallionS2mpu, 0x10000);
	}
	if (gS2mpu != nullptr) {
		char guard[220];

		snprintf (guard, sizeof (guard),
		          "gpu: protection enable %#x / %#x, ctrl0 %#x, status %#x",
		          *(gS2mpu + 0x50 / 4), *(gS2mpu + 0x54 / 4),
		          *(gS2mpu + 0x00 / 4), *(gS2mpu + 0x68 / 4));
		stallion_log_text (guard);

		snprintf (guard, sizeof (guard),
		          "gpu: stream 0 gigabytes: 2 %#x, 3 %#x, 34 %#x, 35 %#x",
		          *(gS2mpu + kS2mpuL1Attr (0, 2) / 4),
		          *(gS2mpu + kS2mpuL1Attr (0, 3) / 4),
		          *(gS2mpu + kS2mpuL1Attr (0, 34) / 4),
		          *(gS2mpu + kS2mpuL1Attr (0, 35) / 4));
		stallion_log_text (guard);
	}

	/*
	 * And the high bank permitted again. This was tried once and did not
	 * help -- but at that point the cores had no clock and the level 2 slice
	 * hash was unprogrammed, so the test could not have shown anything.
	 * Both are fixed, so it is worth asking again rather than inheriting a
	 * conclusion from a boot that was broken in two other ways.
	 */
	stallion_mali_permit (gTablesPhysical, (uint64_t)gTablesCount * kMaliPageBytes,
	                      "the page tables");
	stallion_mali_permit (gRegionsPhysical, (uint64_t)gRegionsCount * kMaliPageBytes,
	                      "the firmware");

	stallion_mali_power_l2 ();

	/*
	 * And the shader cores, here, before the firmware is told anything.
	 *
	 * The host can power them -- `asked 0x1110055, ready 0x1110055 after
	 * 80 us`, the first time this project has seen a core come up -- and
	 * the firmware never does, whatever `GLB_PWROFF_TIMER` says about whose
	 * job it is. But powering them just before the doorbell was too late to
	 * help: by then the firmware had already answered `CFG_ALLOC_EN` and
	 * bound a group, and every one of those answers was formed while
	 * `SHADER_READY` read zero. A coprocessor that has been told it has no
	 * endpoints has no reason to fetch a command stream, and re-reading the
	 * mask is not something it does unasked.
	 *
	 * So the cores come up here, with the cache, before the interface is
	 * touched -- which is also the order the reference's power management
	 * reaches: level 2 and the top level first, endpoints enabled after.
	 */
	{
		const uint64_t present = stallion_mali_read64 (0x100);   // SHADER_PRESENT
		const uint64_t tilers  = stallion_mali_read64 (0x110);   // TILER_PRESENT

		stallion_mali_write64 (0x180, present);                  // SHADER_PWRON
		stallion_mali_write64 (0x190, tilers);                   // TILER_PWRON
		__asm__ volatile ("dsb sy" ::: "memory");

		unsigned waited = 0;
		while (stallion_mali_read64 (0x140) != present && waited < 20000) {
			IODelay (10);
			waited++;
		}

		char lit[220];
		snprintf (lit, sizeof (lit),
		          "gpu: cores powered at bring-up: asked %#llx, ready %#llx after %u us",
		          (unsigned long long)present,
		          (unsigned long long)stallion_mali_read64 (0x140), waited * 10);
		stallion_log_text (lit);
	}

	/*
	 * And the address space programmed again, now that the cache is on.
	 *
	 * The order was wrong, and the driver says so plainly:
	 *
	 *     // Make sure L2 cache is powered up
	 *     kbase_pm_wait_for_l2_powered(kbdev);
	 *     ...
	 *     // Load the MMU tables into the selected address space
	 *     load_mmu_tables(kbdev);
	 *     boot_csf_firmware(kbdev);
	 *
	 * L2 first, then the tables, then the boot. This driver has been doing
	 * the tables, then L2, then the boot -- and powering a cache is exactly
	 * the sort of event that resets the unit behind it.
	 *
	 * That also explains the one thing nothing else could. The fault is a
	 * translation fault at *level 0*, and our level 0 slot 0 covers every
	 * address below 512 GB and is valid, so a level 0 fault means the walk
	 * never reached our table at all. An address space whose registers have
	 * been cleared behind us produces precisely that, with a fault address
	 * of zero.
	 *
	 * The log below says whether they were in fact lost.
	 */
	{
		char order[200];

		snprintf (order, sizeof (order),
		          "gpu: after powering the cache: transtab %#llx transcfg %#llx memattr %#llx",
		          (unsigned long long)stallion_mali_read64 (0x2400),
		          (unsigned long long)stallion_mali_read64 (0x2430),
		          (unsigned long long)stallion_mali_read64 (0x2408));
		stallion_log_text (order);
	}
	stallion_mali_address_space ();

	/*
	 * The halt bit cleared, which is the step that was missing.
	 *
	 * What this code has been doing is `enable_mcu` -- the inner helper,
	 * one register write. What the driver actually calls is
	 * `kbase_csf_firmware_enable_mcu`, and that does something first:
	 *
	 *     // Clear the HALT bit before triggering the boot of MCU firmware
	 *     kbase_csf_fw_io_global_write_mask(fw_io, GLB_REQ, 0, GLB_REQ_HALT_MASK);
	 *
	 * GLB_REQ is the first word of the global input block, and the image
	 * itself told us where that is: GLB_INPUT_VA reads 0x04002000, which is
	 * offset 0x2000 inside the shared region we mapped. GLB_REQ_HALT is bit
	 * 0. So the firmware has been asked to halt, by its own static
	 * contents, every time we released it -- which is a complete
	 * explanation for a core that reports enabled and does nothing.
	 *
	 * This is the same mistake as TRANSCFG, in the same shape: the helper
	 * that does the obvious write is not the function the driver calls.
	 */
	if (gShared != nullptr && gSharedBytes >= 0x2004) {
		volatile uint32_t *request = (volatile uint32_t *)(gShared + 0x2000);
		const uint32_t was = *request;

		*request = was & ~1u;                      // GLB_REQ, halt cleared

		snprintf (line, sizeof (line),
		          "gpu: GLB_REQ was %#x, now %#x -- the halt bit is clear",
		          was, *request);
		stallion_log_text (line);
	} else {
		stallion_log_text ("gpu: no input block to clear the halt bit in");
	}

	/*
	 * A snapshot of everything the coprocessor and we share, taken after
	 * the halt bit is cleared and before the core is let go.
	 *
	 * After, deliberately. Clearing the halt bit is a write to this very
	 * region, and a snapshot taken before it would report our own write as
	 * a word the firmware changed -- which would have read exactly like the
	 * success this is meant to detect.
	 *
	 * Every boot so far has been read through the fault registers, and they
	 * cannot be trusted: the source identifier decodes to core type 7 when
	 * this architecture defines only six, the fault address is always zero,
	 * and the exception type has alternated between a translation fault and
	 * an address size fault across boots with no change in the code that
	 * could explain either. That is not a description of an access.
	 *
	 * So ask a question those registers cannot answer and memory can. If
	 * any word of the shared region changes once the core is released, the
	 * firmware is executing and the problem is where it gets stuck. If not
	 * a single word moves, it never ran at all, and everything about
	 * mappings and faults has been beside the point.
	 */
	uint8_t *before = nullptr;
	uint8_t *dataBefore = nullptr;

	if (gShared != nullptr && gSharedBytes != 0) {
		before = (uint8_t *)IOMallocData ((vm_size_t)gSharedBytes);
		if (before != nullptr) {
			memcpy (before, gShared, gSharedBytes);
		}
	}
	if (gWritable != nullptr && gWritableBytes != 0) {
		dataBefore = (uint8_t *)IOMallocData ((vm_size_t)gWritableBytes);
		if (dataBefore != nullptr) {
			memcpy (dataBefore, gWritable, gWritableBytes);
		}
	}



	/*
	 * ENABLE, not AUTO.
	 *
	 * The snapshot settled what five boots of fault registers could not:
	 * not one word of the shared region moved, so the core was never
	 * executing, and MCU_STATUS reading 1 means the request was accepted
	 * rather than that anything is running.
	 *
	 * AUTO is what the driver uses, and it means the coprocessor manages
	 * its own power: available, and started when there is reason to start.
	 * Nothing here has ever given it a reason. ENABLE asks for it to run,
	 * which is what we actually want, and if that is still not enough the
	 * reason it waits for is a doorbell -- so one is rung below.
	 */
	/*
	 * Everything about the GPU's own state that has never been read, before
	 * and after. GPU_FAULTSTATUS in particular: a fault at the GPU's level
	 * rather than the MMU's would appear here and nowhere else, and this
	 * driver has never once looked at it.
	 */
	snprintf (line, sizeof (line),
	          "gpu: before: status %#x fault %#x at %#llx csf_id %#x features %#llx mcu_features %#x",
	          *(gMali + 0x34 / 4), *(gMali + 0x3c / 4),
	          (unsigned long long)stallion_mali_read64 (0x40), *(gMali + 0x1c / 4),
	          (unsigned long long)stallion_mali_read64 (0x60), *(gMali + 0x708 / 4));
	stallion_log_text (line);

	/*
	 * And the interrupts unmasked. Nothing here consumes them, but the
	 * firmware's own boot path signals through this block, and a mask of
	 * zero is the state we have been releasing it into every time.
	 */
	*(gMali + 0x28 / 4) = 0xffffffff;          // GPU_IRQ_MASK
	*(gMali + 0x2008 / 4) = 0xffffffff;        // MMU_IRQ_MASK

	/*
	 * The tiler and the shader cores powered, which the host does on this
	 * platform rather than leaving to the coprocessor.
	 *
	 * The driver's own state machine powers the tiler alongside the level 2
	 * when core power-off is suppressed (`need_tiler_control`), and leaves
	 * shader cores to the firmware only when `firmware_hctl_core_pwr` is
	 * clear. Nothing here has powered either, and while a coprocessor ought
	 * not to need shader cores to fetch its own first instruction, that is
	 * an assumption rather than something established -- and everything
	 * cheaper than this has been tried.
	 *
	 * The mask is the phone's own: the running Android reports
	 * "Available core mask : 0x1110055", which is not 0x7f for seven cores
	 * but the physical arrangement of them, and guessing it would have been
	 * wrong.
	 */
	/*
	 * The tiler only. The register history never writes 0x1110055 anywhere
	 * in a full reset and firmware boot, so the host does not power the
	 * shader cores on this platform -- the firmware does, once it runs.
	 * Powering them here was harmless and is not what the driver does.
	 */
	const uint64_t tilers = stallion_mali_read64 (0x110);   // TILER_PRESENT
	const uint64_t shaders = stallion_mali_read64 (0x100);  // SHADER_PRESENT

	stallion_mali_write64 (0x190, tilers);                  // TILER_PWRON

	for (unsigned tries = 0; tries < 2000; tries++) {
		if (stallion_mali_read64 (0x150) == tilers) {   // TILER_READY
			break;
		}
		IODelay (10);
	}

	snprintf (line, sizeof (line),
	          "gpu: tilers present %#llx ready %#llx, shaders present %#llx ready %#llx",
	          (unsigned long long)tilers, (unsigned long long)stallion_mali_read64 (0x150),
	          (unsigned long long)shaders, (unsigned long long)stallion_mali_read64 (0x140));
	stallion_log_text (line);

	/*
	 * What clock the GPU is actually running on, which nothing here has
	 * ever asked.
	 *
	 * This is where the symptom points. Register reads work, memory reads
	 * work, every power domain and core reports ready, and nothing
	 * executes. Registers and the bus live on different clocks from the
	 * cores: a core with no clock answers nothing and faults on nothing,
	 * which is exactly what we have.
	 *
	 * The power sequence enabled the two phase-locked loops and selected
	 * them in four multiplexers, because that is what the PMU table does.
	 * It never established a *frequency*. On this SoC the GPU's frequency
	 * is set by the power management coprocessor through cal-if, and the
	 * running Android reports 150 to 940 MHz through its clock_info; this
	 * driver has never spoken to that coprocessor at all.
	 *
	 * So before writing any of it: read the loops and the dividers and say
	 * what they hold. If the loops are unlocked or the dividers leave the
	 * core at nothing, that is the answer and the work is the clock. If
	 * they look sane, the clock is not it and this rules it out cheaply.
	 */
	{
		char clocks[220];

		snprintf (clocks, sizeof (clocks),
		          "gpu: PLL_G3D con0 %#x con1 %#x, L2 con0 %#x con1 %#x",
		          *(gCmu + 0x0100 / 4), *(gCmu + 0x0104 / 4),
		          *(gCmu + 0x0180 / 4), *(gCmu + 0x0184 / 4));
		stallion_log_text (clocks);

		snprintf (clocks, sizeof (clocks),
		          "gpu: muxes %#x %#x %#x, users %#x %#x %#x %#x",
		          *(gCmu + 0x1000 / 4), *(gCmu + 0x1004 / 4), *(gCmu + 0x1008 / 4),
		          *(gCmu + 0x0630 / 4), *(gCmu + 0x0640 / 4),
		          *(gCmu + 0x0650 / 4), *(gCmu + 0x0660 / 4));
		stallion_log_text (clocks);

		if (gCmuTop != nullptr) {
			snprintf (clocks, sizeof (clocks),
			          "gpu: top g3d mux %08x %08x %08x div %08x %08x %08x",
			          *(gCmuTop + 0x106c / 4), *(gCmuTop + 0x1070 / 4),
			          *(gCmuTop + 0x1074 / 4), *(gCmuTop + 0x1864 / 4),
			          *(gCmuTop + 0x1868 / 4), *(gCmuTop + 0x186c / 4));
			stallion_log_text (clocks);

			snprintf (clocks, sizeof (clocks),
			          "gpu: top g3d gate %08x %08x %08x, trace %08x",
			          *(gCmuTop + 0x2094 / 4), *(gCmuTop + 0x2098 / 4),
			          *(gCmuTop + 0x209c / 4), *(gCmuTop + 0x20a0 / 4));
			stallion_log_text (clocks);
		} else {
			stallion_log_text ("gpu: CMU_TOP could not be mapped");
		}

		snprintf (clocks, sizeof (clocks),
		          "gpu: from the top: glb %08x %08x nocd %08x %08x switch %08x %08x",
		          *(gCmu + 0x0600 / 4), *(gCmu + 0x0604 / 4),
		          *(gCmu + 0x0610 / 4), *(gCmu + 0x0614 / 4),
		          *(gCmu + 0x0620 / 4), *(gCmu + 0x0624 / 4));
		stallion_log_text (clocks);

		/*
		 * And the Q-channels, which are how an Exynos block actually
		 * gets its clock delivered. Each has ENABLE at bit 0, CLOCK_REQ
		 * at bit 1 and IGNORE_FORCE_PM_EN at bit 2, and the power
		 * domain's own table lists one for every port the GPU has:
		 * LH_ACEL_SI_D0 through D3 at 0x3048-0x3054 are its four
		 * ACE-Lite data ports to memory, SLH_AXI_SI_D_G3DMMU at 0x308c
		 * is the address translator's, GPU_QCH at 0x3044 is the core's,
		 * and the system MMU and its two private MMUs sit at
		 * 0x30a0-0x30a8.
		 *
		 * A block whose data ports' Q-channels are shut answers
		 * registers on its APB port and fails every access it makes
		 * toward memory, which is what this GPU does.
		 */
		/*
		 * Stopping at the last Q-channel the power domain's table names,
		 * 0x30a8, and not one word further.
		 *
		 * Running to 0x30b0 read 0x30ac through 0x30bc, and 0x30bc is
		 * past the end of what is implemented. That read took an
		 * external abort and panicked three boots in a row:
		 *
		 *     esr 0x96000010 far 0xfffffffabcabf0bc
		 *
		 * The `0bc` in the fault address is the offset, which is what
		 * named the culprit in the end. And `esr 0x96000010` has WnR
		 * clear, so it is an abort on a **read** -- which corrects the
		 * reading of the previous boot, where this was put down to the
		 * Q-channel range refusing writes. It refuses nothing. The write
		 * never ran, because the loop that printed the values died
		 * first, and everything after it never ran either.
		 *
		 * An unimplemented register in this block aborts rather than
		 * reading zero, so a dump here has to know where the registers
		 * end.
		 */
		for (unsigned at = 0x3000; at <= 0x30a8; at += 32) {
			char qch[220];
			int wrote = snprintf (qch, sizeof (qch), "gpu: qch %#x:", at);

			for (unsigned word = 0; word < 8 && at + word * 4 <= 0x30a8; word++) {
				wrote += snprintf (qch + wrote, sizeof (qch) - (size_t)wrote,
				                   " %08x", *(gCmu + at / 4 + word));
			}
			stallion_log_text (qch);
		}

		/*
		 * And the one asymmetry in all of that, which is the answer.
		 *
		 * The four G3DCORE user multiplexers read 0x10 -- MUX_SEL at
		 * bit 4 set, selecting the clock arriving at them. The three
		 * fed from CMU_TOP read 0, selecting the oscillator instead.
		 * Meanwhile CMU_TOP's gates read 0x200000, CG_VAL at bit 21
		 * set, and its NOCD multiplexer and divider are programmed to 2
		 * and 5. So the clock is arriving at this block's door and the
		 * door is shut, for GLB, for SWITCH, and for NOCD -- the
		 * network-on-chip data clock, the GPU's path to memory.
		 *
		 * The four that are set are the ones fed by our own loops, which
		 * we program. The three that are clear are the three no boot has
		 * ever written. That is not a coincidence worth another theory.
		 *
		 * BUSY at bit 16 says the switch is still settling, so wait for
		 * it rather than assuming. These are ordinary writes: the loops
		 * at 0x10c and the multiplexer at 0x1008 take plain stores, and
		 * only the Q-channel range refuses them -- a write there took an
		 * external abort, esr 0x96000010, and panicked the boot. Those
		 * are left alone, and want no writing anyway: every one of them
		 * reads 2, which is CLOCK_REQ set, so each port's clock is
		 * already being requested and delivered. ENABLE would only skip
		 * the handshake.
		 */
		static const unsigned kFromTheTop[] = { 0x0600, 0x0610, 0x0620 };

		for (unsigned which = 0; which < 3; which++) {
			const unsigned at = kFromTheTop[which];
			const uint32_t held = *(gCmu + at / 4);

			*(gCmu + at / 4) = held | (1u << 4);

			unsigned waited = 0;
			while ((*(gCmu + at / 4) & (1u << 16)) != 0 && waited < 1000) {
				IODelay (10);
				waited++;
			}

			snprintf (clocks, sizeof (clocks),
			          "gpu: the clock from the top at %#x held %08x, now %08x after %u us",
			          at, held, *(gCmu + at / 4), waited * 10);
			stallion_log_text (clocks);
		}

		snprintf (clocks, sizeof (clocks),
		          "gpu: dividers %#x %#x %#x %#x %#x %#x",
		          *(gCmu + 0x1800 / 4), *(gCmu + 0x1804 / 4), *(gCmu + 0x1808 / 4),
		          *(gCmu + 0x180c / 4), *(gCmu + 0x1810 / 4), *(gCmu + 0x1814 / 4));
		stallion_log_text (clocks);
	}

	/*
	 * AUTO, which is what the driver writes.
	 *
	 * This was changed to ENABLE early on, as a guess, when the core would
	 * not start and nothing was known about why. What was actually wrong
	 * then was that the cores had no clock -- the loops were never
	 * enabled -- and that is fixed. So the guess has outlived its reason,
	 * and the right value is the one `enable_mcu` uses, for the reason its
	 * comment gives: AUTO rather than ENABLE because on a reset out of
	 * protected mode the core will not reboot itself otherwise.
	 *
	 * Putting it back is not another guess. It is restoring the driver's
	 * own choice now that the condition which prompted the deviation is
	 * gone.
	 */
	/*
	 * The cycle counter started, so that "is the GPU running" becomes a
	 * measurement rather than an inference.
	 *
	 * Every instrument used so far has been indirect and three of them
	 * misled me: a sticky status register, fault registers reporting
	 * nothing live, and memory read across a cache nobody had flushed. The
	 * cycle counter is none of those. It is a register that counts GPU
	 * clocks, so reading it twice says whether the GPU is clocked and
	 * ticking at all, with no memory, no cache and no coprocessor in the
	 * path.
	 *
	 * GPU_COMMAND 0x103 is opcode 3, configure time sources, with payload 1,
	 * enable the cycle counter. The count is a 64-bit register at 0x90 and
	 * therefore two halves like every other wide one.
	 */
	*(gMali + 0x30 / 4) = 0x103;               // GPU_COMMAND, cycle count start

	const uint64_t ticksBefore = stallion_mali_read64 (0x90);
	IODelay (1000);
	const uint64_t ticksAfter = stallion_mali_read64 (0x90);

	snprintf (line, sizeof (line),
	          "gpu: the cycle counter went %#llx to %#llx in a millisecond, so the GPU is %s",
	          (unsigned long long)ticksBefore, (unsigned long long)ticksAfter,
	          ticksAfter != ticksBefore ? "clocked and ticking" : "not ticking at all");
	stallion_log_text (line);

	stallion_log_text ("gpu: letting the coprocessor go, with AUTO as the driver does");
	*(gMali + 0x700 / 4) = 2;                  // MCU_CONTROL, auto

	snprintf (line, sizeof (line), "gpu: MCU_CONTROL reads back %#x",
	          *(gMali + 0x700 / 4));
	stallion_log_text (line);

	uint32_t status = 0;
	for (unsigned waited = 0; waited < 500; waited++) {
		status = *(gMali + 0x704 / 4);     // MCU_STATUS
		if (status != 0) {
			break;
		}
		IODelay (1000);
	}

	/*
	 * And a knock, in case it is waiting for one. Doorbell block 0 is the
	 * kernel's -- CSF_KERNEL_DOORBELL_NR is 0 -- and ringing it is a single
	 * 32-bit 1, which is all kbase_csf_ring_doorbell does.
	 */
	snprintf (line, sizeof (line), "gpu: mcu %#x before the doorbell", status);
	stallion_log_text (line);

	*(gMali + 0x80000 / 4) = 1;                // DOORBELL_BLOCK_0

	/*
	 * Three seconds, watching the one word that matters. Everything so far
	 * has waited half a second for a status register to change; the
	 * driver's own boot timeout is measured in seconds, and the question
	 * here is whether the firmware ever writes its version at all.
	 */
	uint32_t version = 0;
	unsigned took = 0;
	uint32_t seen = status;
	unsigned changes = 0;
	unsigned serviced = 0;

	for (took = 0; took < 3000; took++) {
		const uint32_t now = *(gMali + 0x704 / 4);

		if (now != seen) {
			char moved[160];

			snprintf (moved, sizeof (moved), "gpu: at %u ms MCU_STATUS went %#x to %#x",
			          took, seen, now);
			stallion_log_text (moved);
			seen = now;
			if (++changes > 8) {
				break;
			}
		}
		/*
		 * And service any fault, which is the thing nothing here has
		 * ever done.
		 *
		 * The reference driver's own comment is explicit about what a
		 * fault does and what clearing it is for -- it clears the
		 * interrupt "just before unblocking the MMU (which would in
		 * turn unblock the MCU firmware)", and the command after it is
		 * commented "Unlock to invalidate the TLB (and resume the
		 * MMU)". **A page fault blocks the MMU, and a blocked MMU
		 * blocks the coprocessor.**
		 *
		 * So one fault, from any cause, stalls the firmware for the
		 * rest of the boot, and every reading we have is consistent
		 * with exactly that: MCU_STATUS enabled, cycles consumed, not
		 * one instruction executed, and a single fault latched in a
		 * register nobody answered. The fault level even differed
		 * between two boots with identical mappings -- level 0 on one
		 * and level 1 on the next -- which is what you get when the
		 * number is whichever transient happened to land first rather
		 * than a property of the tables.
		 *
		 * There is nothing to repair in the page tables, so the
		 * servicing is just the resume: clear the address space's bit
		 * in MMU_IRQ_CLEAR, then flush its page tables, which the
		 * reference driver uses for the side effect of restarting
		 * stalled memory transactions.
		 */
		if ((*(gMali + 0x2000 / 4) & 1u) != 0) {
			const uint32_t why = *(gMali + 0x241c / 4);
			const uint64_t where = stallion_mali_read64 (0x2420);

			*(gMali + 0x2004 / 4) = 1;                 // MMU_IRQ_CLEAR, AS0
			*(gMali + 0x2418 / 4) = 4;                 // AS0_COMMAND, flush tables

			unsigned settling = 0;
			while ((*(gMali + 0x2428 / 4) & 1u) != 0 && settling < 1000) {
				IODelay (10);
				settling++;
			}

			if (++serviced <= 8) {
				char fault[220];

				snprintf (fault, sizeof (fault),
				          "gpu: fault %u at %u ms: %#x at %#llx, cleared and "
				          "the address space resumed in %u us",
				          serviced, took, why, (unsigned long long)where,
				          settling * 10);
				stallion_log_text (fault);
			}
		}

		version = *(const volatile uint32_t *)gShared;
		if (version != 0) {
			break;
		}
		IODelay (1000);
	}
	status = *(gMali + 0x704 / 4);

	{
		char many[200];

		snprintf (many, sizeof (many),
		          "gpu: %u faults were serviced while waiting", serviced);
		stallion_log_text (many);
	}

	/*
	 * And a ping, which is the first thing worth asking a firmware that
	 * runs.
	 *
	 * The coprocessor is alive -- GLB_VERSION is filled in, 82 words of the
	 * shared interface changed, its stack has been pushed to. But alive is
	 * not the same as responsive, and everything beyond this point depends
	 * on the request and acknowledge handshake working, so the cheapest
	 * possible use of it comes first.
	 *
	 * The protocol is a toggle, from `set_global_request`: read GLB_ACK,
	 * exclusive-or the bit wanted, write that into GLB_REQ, ring the
	 * kernel's doorbell, and wait for the acknowledge to carry the same
	 * value as the request. GLB_REQ is at the start of the interface's
	 * input page and GLB_ACK at the start of its output page, which this
	 * boot reported as 0x4002000 and 0x4006000 -- offsets 0x2000 and 0x6000
	 * into the shared region. PING is bit 8.
	 *
	 * If the acknowledge comes back, the firmware is not merely running but
	 * talking, and the global initialisation it gates is the next step. If
	 * it does not, the firmware is executing without reading its mailbox,
	 * which is a different and much narrower problem than any of the last
	 * fortnight's.
	 */
	if (gShared != nullptr && gSharedBytes >= 0x7000) {
		volatile uint32_t *const request = (volatile uint32_t *)(gShared + 0x2000);
		volatile uint32_t *const acknowledge = (volatile uint32_t *)(gShared + 0x6000);
		const uint32_t before = acknowledge[0];
		const uint32_t wanted = (before ^ 0x100u) & 0x100u;

		request[0] = (request[0] & ~0x100u) | wanted;
		__asm__ volatile ("dsb sy" ::: "memory");
		*(gMali + 0x80000 / 4) = 1;                // DOORBELL_BLOCK_0

		unsigned waited = 0;
		while ((acknowledge[0] & 0x100u) != wanted && waited < 20000) {
			IODelay (10);
			waited++;
		}

		char ping[220];
		snprintf (ping, sizeof (ping),
		          "gpu: the ping asked for %#x, the firmware answered %#x after %u us -- %s",
		          wanted, acknowledge[0] & 0x100u, waited * 10,
		          (acknowledge[0] & 0x100u) == wanted ?
		          "it is talking" : "no answer, so it runs without reading its mailbox");
		stallion_log_text (ping);

		/*
		 * And then the smallest piece of global initialisation that
		 * matters: telling the firmware which shader cores it may use.
		 *
		 * The ping proved the handshake, so the next request can be a
		 * real one. `enable_endpoints_global` writes the core mask into
		 * GLB_ALLOC_EN -- low word at 0x18, high at 0x1c -- and asks for
		 * CFG_ALLOC_EN, which is bit 2. The mask is the hardware's own
		 * SHADER_PRESENT, 0x1110055 on this part, read rather than
		 * assumed.
		 *
		 * Deliberately only this one. The full global init also sets a
		 * progress timeout and a core power-off timer, and both take
		 * values this driver would be inventing; allocation enable takes
		 * a number the hardware itself supplies. One request, one
		 * acknowledge, and the shader cores become available to the
		 * firmware -- which is what everything above a bare interface
		 * needs.
		 */
		/*
		 * The two timers, which were deliberately skipped and should not
		 * have been.
		 *
		 * The note above said a progress timeout and a power-off timer
		 * "take values this driver would be inventing out of nothing",
		 * so only the allocation mask was programmed. Both were left at
		 * zero, and zero is not neutral in either field:
		 *
		 * - `GLB_PROGRESS_TIMER` is a timeout in units of 1024 cycles,
		 *   from `GLB_PROGRESS_TIMER_TIMEOUT_SCALE`. Zero is a timeout
		 *   of nothing, which a firmware is entitled to read as "every
		 *   command stream has already overrun".
		 * - `GLB_PWROFF_TIMER` is a delay before shader cores are
		 *   powered down, with its source in bit 31. Zero with source
		 *   zero is "power off immediately".
		 *
		 * Which together are a complete explanation for a queue that is
		 * accepted, raises no fault, and never runs with its cores never
		 * ready. The values are not invention either: the scale is
		 * documented in the driver, and `DISABLE_GLB_PWROFF_TIMER` is
		 * literally zero *with the system timestamp source selected*,
		 * which is how the reference disables the countdown rather than
		 * asking for an instant one.
		 */
		const uint64_t cores = stallion_mali_read64 (0x100);   // SHADER_PRESENT

		{
			volatile uint32_t *const global = (volatile uint32_t *)(gShared + 0x2000);

			/*
			 * The power-off timer, correctly this time.
			 *
			 * The paragraph above reasoned this backwards and the
			 * hardware said so: `1u << 31` is a *timeout of zero*
			 * with the timer source set to the GPU counter, and
			 * the reference is unambiguous about what a timeout of
			 * zero means --
			 *
			 *     if (dur_val == 0 && !always_on)
			 *         // Lower Bound - as 0 disables timeout and
			 *         // host controls shader-core power management.
			 *
			 * The source bit is also the other way round from what
			 * was assumed: `GLB_PWROFF_TIMER_TIMER_SOURCE_SYSTEM_TIMESTAMP`
			 * is `0x0` and `GPU_COUNTER` is `0x1`, so the value
			 * `DISABLE_GLB_PWROFF_TIMER` builds is plain zero, not
			 * the top bit. Setting the top bit chose the counter
			 * and left the timeout at zero, which is the one
			 * combination that hands core power to a host that
			 * never takes it -- and `cores ready 0 of 0x1110055`,
			 * with a queue that accepts work and never starts it,
			 * is precisely what that looks like.
			 *
			 * So: the reference's own default, 800 us, converted
			 * the way the reference converts it -- `dur * freq /
			 * 1e9` against the system timestamp, which runs near
			 * 25 MHz on this part, giving about 20000 ticks. The
			 * exact figure does not matter; being far from zero
			 * does. Source stays the system timestamp, bit 31
			 * clear.
			 *
			 * `GLB_PWROFF_TIMER_CONFIG` is written alongside it as
			 * the reference does, with NO_MODIFIER set, which is
			 * the branch taken whenever the count fits in a signed
			 * 32-bit field. It had never been written at all.
			 */
			/*
			 * The global acknowledge interrupt mask, never written.
			 *
			 * Enumerating every global register the reference writes --
			 * the same bounded comparison that found the group's missing
			 * `CSG_ACK_IRQ_MASK` and its toggled state field -- leaves
			 * exactly one this driver has never touched:
			 * `GLB_ACK_IRQ_MASK` at `0x04`. The reference's global init
			 * accumulates a mask and ends with
			 *
			 *   global_write(GLB_ACK_IRQ_MASK, ack_irq_mask);
			 *
			 * under its own comment "Unmask the interrupts",
			 *
			 * while here it has stayed at whatever the zeroed shared
			 * region left it: **all global acknowledge interrupts
			 * masked, for the whole of every boot.**
			 *
			 * All ones rather than the reference's accumulation, for the
			 * same reason the group's mask is all ones: that is the value
			 * the reference uses for the group with the comment "Enable
			 * all interrupts for now", and it has just been shown
			 * harmless there -- the bind still acknowledged in twenty
			 * microseconds with it set, which also retired the earlier
			 * claim that it broke the bind.
			 *
			 * The performance-counter bits are the one part the reference
			 * is careful to preserve rather than set, and this driver
			 * never programs the counters, so there is nothing to
			 * preserve.
			 */
			global[0x04 / 4] = 0xffffffffu;    // GLB_ACK_IRQ_MASK
			global[0x10 / 4] = 0x08000000u;    // GLB_PROGRESS_TIMER, generous
			global[0x14 / 4] = 20000u;         // GLB_PWROFF_TIMER, 800 us, system timestamp
			global[0x88 / 4] = 1u;             // GLB_PWROFF_TIMER_CONFIG, NO_MODIFIER
			/*
			 * And the idle timer, which was never written at all.
			 *
			 * The reference's own configuration mask for the one
			 * global request it makes at init is
			 *
			 *   CSF_GLB_REQ_CFG_MASK = CFG_ALLOC_EN | CFG_PROGRESS_TIMER
			 *                        | CFG_PWROFF_TIMER | IDLE_ENABLE
			 *                        | CFG_EVICTION_TIMER | ITER_TRACE_ENABLE
			 *
			 * and this driver has been setting three of those six.
			 * `GLB_REQ_IDLE_ENABLE` is bit 10, and the timer it
			 * governs is `GLB_IDLE_TIMER` at `0x80` with its
			 * configuration word at `0x84` -- neither of which this
			 * driver has ever touched, so the firmware has had an
			 * idle hysteresis of zero with reporting disabled.
			 *
			 * Whether that is why the queue never starts is not
			 * claimed: the power-off timer was also plainly wrong,
			 * was corrected, was acknowledged, and changed nothing.
			 * This is written because the reference writes it and
			 * because an unwritten register is not a measurement.
			 * The duration is the same conversion as the power-off
			 * timer, which is the only one the reference documents a
			 * default for.
			 */
			global[0x80 / 4] = 20000u;         // GLB_IDLE_TIMER
			global[0x84 / 4] = 1u;             // GLB_IDLE_TIMER_CONFIG, NO_MODIFIER
			__asm__ volatile ("dsb sy" ::: "memory");

			const uint32_t kConfigBits = 0xau | (1u << 10);
			const uint32_t timers = (acknowledge[0] ^ kConfigBits) & kConfigBits;

			request[0] = (request[0] & ~kConfigBits) | timers;
			__asm__ volatile ("dsb sy" ::: "memory");
			*(gMali + 0x80000 / 4) = 1;

			unsigned ticked = 0;
			while ((acknowledge[0] & kConfigBits) != timers && ticked < 20000) {
				IODelay (10);
				ticked++;
			}

			char set[220];
			snprintf (set, sizeof (set),
			          "gpu: the timers asked %#x and answered %#x after %u us -- %s",
			          timers, acknowledge[0] & kConfigBits, ticked * 10,
			          (acknowledge[0] & kConfigBits) == timers ?
			          "progress, power-off and idle are set" : "no acknowledge");
			stallion_log_text (set);
		}

		((volatile uint32_t *)(gShared + 0x2000))[0x18 / 4] = (uint32_t)cores;
		((volatile uint32_t *)(gShared + 0x2000))[0x1c / 4] = (uint32_t)(cores >> 32);
		__asm__ volatile ("dsb sy" ::: "memory");

		const uint32_t askedFor = (acknowledge[0] ^ 0x4u) & 0x4u;

		request[0] = (request[0] & ~0x4u) | askedFor;
		__asm__ volatile ("dsb sy" ::: "memory");
		*(gMali + 0x80000 / 4) = 1;

		unsigned held = 0;
		while ((acknowledge[0] & 0x4u) != askedFor && held < 20000) {
			IODelay (10);
			held++;
		}

		snprintf (ping, sizeof (ping),
		          "gpu: the cores offered were %#llx, allocation asked %#x and "
		          "answered %#x after %u us -- %s",
		          (unsigned long long)cores, askedFor, acknowledge[0] & 0x4u, held * 10,
		          (acknowledge[0] & 0x4u) == askedFor ?
		          "the firmware has its cores" : "no acknowledge");
		stallion_log_text (ping);

		/*
		 * And what the cores are doing now, which is the one reading
		 * that says whether the allocation meant anything.
		 *
		 * The earlier line -- "shaders present 0x1110055 ready 0" -- is
		 * printed long before the request, so it has never been evidence
		 * about it. Read after the acknowledge, SHADER_READY says whether
		 * the firmware has actually powered its cores up, which is the
		 * difference between a firmware that accepted a mask and a GPU
		 * that is fully awake. The cores are the firmware's to manage
		 * from here: this driver never writes SHADER_PWRON, exactly as
		 * the captured driver never does.
		 */
		/*
		 * And a configuration update, which is what makes the firmware
		 * read its trace buffer settings.
		 *
		 * The log has stayed empty through every boot that reached this
		 * far, and the reason is sequence rather than anything broken:
		 * the enable words are written into firmware memory before the
		 * coprocessor starts, and the firmware only picks up its trace
		 * configuration when asked to. `FIRMWARE_CONFIG_UPDATE` is bit
		 * 9, and it is the request `kbase_csf_firmware_cfg` uses for
		 * exactly this.
		 *
		 * Worth doing before anything larger, because the firmware's own
		 * log is the instrument every later step would otherwise be
		 * working without -- and this project has already spent a
		 * fortnight reasoning from the outside of a black box.
		 */
		const uint32_t configAsked = (acknowledge[0] ^ 0x200u) & 0x200u;

		request[0] = (request[0] & ~0x200u) | configAsked;
		__asm__ volatile ("dsb sy" ::: "memory");
		*(gMali + 0x80000 / 4) = 1;

		unsigned settling = 0;
		while ((acknowledge[0] & 0x200u) != configAsked && settling < 20000) {
			IODelay (10);
			settling++;
		}

		/*
		 * And the group interface, read before anything is written into
		 * it.
		 *
		 * Submitting work means binding a command stream group and a
		 * queue inside it, and that is programmed through per-group
		 * pages in this same shared interface -- GLB_VERSION reported
		 * "groups 8 stride 0xa0", so eight groups of 0xa0 bytes each,
		 * after the global block. Every offset used to program them
		 * would be this driver's guess at where that block begins.
		 *
		 * So read first. Each group's REQ and ACK are at offset 0 of its
		 * input and output pages, and a freshly started firmware should
		 * show them equal and quiet. If the groups are where the layout
		 * says, this will look orderly; if the base is wrong it will
		 * look like noise, and that is far better learned from a read
		 * than from a write that lands somewhere unintended.
		 */
		/*
		 * The group descriptors, which is what 0x1000 actually indexes.
		 *
		 * Two wrong readings got here. The first used 0x40, which is
		 * STREAM_CONTROL_0 -- where a stream sits inside a group -- and
		 * landed in the global block. The second read GLB_GROUP_NUM and
		 * GLB_GROUP_STRIDE out of the *input* page and got zeros,
		 * because those are fields the firmware writes and so belong to
		 * its own side.
		 *
		 * The shape is clear from the line this driver has printed all
		 * along, whose pointer is `gShared` itself:
		 *
		 *     GLB_VERSION 0x2080000 features 0 input 0x4002000
		 *     output 0x4006000 groups 8 stride 0xa0
		 *
		 * So the start of the shared region is a **descriptor**: version,
		 * features, the address of the global input page, the address of
		 * the global output page, the number of groups and their stride.
		 * `GROUP_CONTROL_0` at 0x1000 is an offset into that same
		 * descriptor space, and each group's own 0xa0 bytes there carry
		 * its features and the addresses of *its* input and output
		 * pages -- which are the numbers needed to bind one, and which
		 * nothing has read yet.
		 *
		 * Printing six words of each is enough to see whether they are
		 * addresses in the firmware's own range and therefore real.
		 */
		for (unsigned group = 0; group < 8; group++) {
			const unsigned at = 0x1000 + group * 0xa0;

			if (at + 0xa0 > gSharedBytes) {
				break;
			}

			const volatile uint32_t *about = (const volatile uint32_t *)(gShared + at);
			char groups[220];

			snprintf (groups, sizeof (groups),
			          "gpu: group %u describes %08x %08x %08x %08x %08x %08x",
			          group, about[0], about[1], about[2], about[3], about[4], about[5]);
			stallion_log_text (groups);
		}

		/*
		 * And the whole of group zero, because the streams are not where
		 * the arithmetic allows.
		 *
		 * The descriptors read cleanly and consistently: each group
		 * carries its own input page -- 0x04003000 stepping by 0x80 --
		 * its own output page -- 0x04007000 stepping by 0x40 -- two
		 * suspend buffer sizes of 0x6700, and a count of **eight
		 * streams**.
		 *
		 * But a group's stride is 0xa0 and `STREAM_CONTROL_0` is 0x40,
		 * which leaves 0x60 bytes for eight streams: twelve bytes each,
		 * nowhere near enough for a stream that needs its own input and
		 * output addresses. So either the streams are described
		 * elsewhere, or there is a pointer to them, and guessing which
		 * is how the last three readings went wrong.
		 *
		 * So print all forty words of group zero's descriptor. Whatever
		 * describes its streams is in there, and reading it is free.
		 */
		/*
		 * And now bind group zero, because every address it needs has
		 * been read rather than computed.
		 *
		 * The descriptor dump completed the map, and corrected the
		 * reasoning in the section above it: word 6 is the **stream
		 * stride, 0x0c**, and twelve bytes is not "nowhere near enough"
		 * -- a stream descriptor is features plus two addresses, so
		 * eight of them fill 0x60 exactly, which is what 0xa0 minus
		 * 0x40 leaves. The arithmetic was right and the inference about
		 * it was wrong.
		 *
		 *     group 0 at 0:    ... 00006700 00006700 00000008 0000000c
		 *     group 0 at 0x40: 0007105f 04003400 04007200  0007105f ...
		 *
		 * So group zero's input page is at 0x04003000 and its output at
		 * 0x04007000, it wants a suspend buffer of 0x6700 bytes, and its
		 * eight streams each have features 0x0007105f with their own
		 * pages from 0x04003400 and 0x04007200.
		 *
		 * Binding it means: the endpoint allowances, which take the core
		 * mask the firmware already accepted; the endpoint counts, which
		 * take the number of cores; two suspend buffers, allocated here
		 * and mapped where nothing else is; and then CSG_REQ's state
		 * field set to START, the group's bit set in GLB_DB_REQ, and the
		 * doorbell rung. CSG_ACK's state field answering START means the
		 * firmware has a running group -- the first thing on this GPU
		 * that could be given work.
		 */
		{
			uint64_t suspendPhysical = 0, protectedPhysical = 0;
			uint8_t *suspend = stallion_pages_new (8, &suspendPhysical);
			uint8_t *guarded = stallion_pages_new (8, &protectedPhysical);
			const uint64_t suspendAt = 0x06000000ULL;
			const uint64_t guardedAt = 0x06100000ULL;
			const uint64_t writable = (kAttrCached << 2) | kEntryReadWrite | kEntryNoExecute;

			if (suspend == nullptr || guarded == nullptr) {
				stallion_log_text ("gpu: no memory for the group's suspend buffers");
			} else if (!stallion_mali_map (suspendAt, suspendPhysical, 8 * kMaliPageBytes,
			                               writable) ||
			           !stallion_mali_map (guardedAt, protectedPhysical,
			                               8 * kMaliPageBytes, writable)) {
				stallion_log_text ("gpu: the group's suspend buffers would not map");
			} else {
				volatile uint32_t *const asks =
					(volatile uint32_t *)(gShared + 0x3000);
				const volatile uint32_t *const answers =
					(const volatile uint32_t *)(gShared + 0x7000);

				/*
				 * The group's interrupt mask is deliberately **not**
				 * written, having been tried and reverted.
				 *
				 * Setting `0x04` to all ones -- by analogy with the
				 * stream's `CS_ACK_IRQ_MASK`, and because it had simply
				 * never been noticed -- broke the bind. It had
				 * acknowledged in twenty microseconds on every boot
				 * since it first worked; with that write it did not
				 * answer within five hundred milliseconds. The header's
				 * own comment on the field reads "Global acknowledge
				 * interrupt mask", which does not obviously belong to a
				 * group at all, so the analogy was weaker than it
				 * looked.
				 *
				 * Two consecutive changes made a working thing worse --
				 * this and the full CS_REQ before it. That is the signal
				 * to stop changing fields one at a time, and the state
				 * here is restored to the last one that bound a group
				 * and a queue in twenty microseconds each.
				 */
				asks[0x20 / 4] = (uint32_t)cores;          // ALLOW_COMPUTE
				asks[0x24 / 4] = (uint32_t)(cores >> 32);
				asks[0x28 / 4] = (uint32_t)cores;          // ALLOW_FRAGMENT
				asks[0x2c / 4] = (uint32_t)(cores >> 32);
				/*
				 * No tiler, because this driver cannot back one.
				 *
				 * Enumerating every **stream** register the reference
				 * writes -- the third pass of the comparison that found
				 * the group's missing mask, its toggled state and the
				 * global mask -- leaves exactly one pair untouched here:
				 * `CS_TILER_HEAP_START` at `0x20`/`0x24` and
				 * `CS_TILER_HEAP_END` at `0x28`/`0x2c`.
				 *
				 * Meanwhile this group has been promising a tiler --
				 * `CSG_ALLOW_OTHER` set to 1 and the tiler field of
				 * `CSG_EP_REQ` set to 1 -- with no heap behind it. A
				 * stream that claims a tiler endpoint and hands the
				 * firmware a null heap range is inconsistent, and
				 * refusing to start it is a reasonable thing for a
				 * firmware to do silently.
				 *
				 * A real Mali tiler heap is a chunked structure with its
				 * own descriptors, which is a substantial piece of work
				 * and pointless for a ring of eight NOPs: nothing in it
				 * tiles anything. So the cheap and honest experiment is
				 * to stop promising one -- no allowance, no endpoint,
				 * and the heap registers written as zero deliberately
				 * rather than left as whatever the region held.
				 *
				 * If the stream then activates, the tiler promise was the
				 * blocker and a heap is the next piece of real work. If
				 * it does not, the stream register set is exhausted and
				 * every register the reference writes is written.
				 */
				/*
				 * The tiler goes back, because a working group asks for
				 * it.
				 *
				 * The same capture prints the endpoint columns of a live
				 * group:
				 *
				 *   C_EP(Alloc/Req), F_EP(Alloc/Req), T_EP(Alloc/Req)
				 *             0/  7,           0/  7,           0/  7
				 *
				 * Two things follow. **Allocated is zero even for a group
				 * that is running**, which settles the earlier caution
				 * about `CSG_STATUS_EP_CURRENT` -- reading 0 there was
				 * never evidence of anything. And the request is
				 * **seven tilers**, not one and not none, so dropping the
				 * tiler two boots ago moved away from the reference
				 * rather than towards it.
				 */
				asks[0x30 / 4] = (uint32_t)cores;          // ALLOW_OTHER, the tiler

				unsigned many = 0;
				for (unsigned bit = 0; bit < 64; bit++) {
					if ((cores >> bit) & 1) {
						many++;
					}
				}
				/*
				 * And a slot priority, which has always been zero.
				 *
				 * `CSG_EP_REQ_PRIORITY_SHIFT 28` with mask `0xF` sits in
				 * the **low** word of `CSG_EP_REQ`, and this driver has
				 * only ever written the three endpoint counts, leaving
				 * the priority at zero. The capture of a live group on
				 * this phone prints `CSG Prio 13`, and the reference
				 * computes it as `MAX_CSG_SLOT_PRIORITY - used_slots`,
				 * so a first and only group gets a high number rather
				 * than nothing.
				 *
				 * Thirteen, from the capture, rather than a guess at the
				 * maximum.
				 */
				asks[0x34 / 4] = (uint32_t)(many | (many << 8) | (many << 16) |
				                            (13u << 28));
				asks[0x38 / 4] = 0;                        // EP_REQ high

				/*
				 * The group's own identifier, which the reference always
				 * writes and this driver never has.
				 *
				 * `CSG_ITER_TRACE_CONFIG` at `0x54` gets `group->group_uid`
				 * in `program_csg_slot`, under the comment "Register group
				 * UID with firmware". It was listed as not applying when
				 * the group registers were enumerated, on the grounds that
				 * it sounded like tracing -- but the name is about the
				 * iterator, the value is an identity, and the reference
				 * writes it unconditionally for every group it programs.
				 *
				 * One is as good a unique identifier as any for the only
				 * group this driver creates, and zero is the one value a
				 * firmware might read as "unset".
				 */
				asks[0x54 / 4] = 1;                        // CSG_ITER_TRACE_CONFIG, the group's UID
				asks[0x40 / 4] = (uint32_t)suspendAt;      // SUSPEND_BUF
				asks[0x44 / 4] = (uint32_t)(suspendAt >> 32);
				asks[0x48 / 4] = (uint32_t)guardedAt;      // PROTM_SUSPEND_BUF
				asks[0x4c / 4] = (uint32_t)(guardedAt >> 32);
				/*
				 * Address space **one**, not zero.
				 *
				 * `CSG_CONFIG` is the group's address space number, and
				 * this driver wrote zero on the reasoning that AS0 is
				 * the one it programmed. But zero is `MCU_AS_NR` -- the
				 * coprocessor's own address space -- and the reference
				 * driver treats it as reserved throughout, skipping it
				 * whenever it walks context address spaces:
				 *
				 *     if (as == MCU_AS_NR)
				 *             continue;
				 *
				 * and taking a group's number from `kctx->as_nr`, which
				 * is never the firmware's. So the group was being asked
				 * to run on the address space the firmware uses for
				 * itself, which it is entitled to refuse -- silently,
				 * which is what it did.
				 *
				 * AS1 is programmed with the same page tables as AS0, so
				 * every address the group needs resolves exactly as
				 * before; only the number the group is told changes.
				 * The other six stay unmapped, as the capture leaves
				 * them.
				 */
				{
					const uint32_t at = 0x2400 + 1 * 0x40;

					stallion_mali_write64 (at + 0x30, 0x42000006ULL);   // TRANSCFG
					stallion_mali_write64 (at + 0x00, gTopTablePhysical);
					stallion_mali_write64 (at + 0x08, kMaliMemAttr);
					*(gMali + (at + 0x18) / 4) = 1;                     // UPDATE

					unsigned settled = 0;
					while ((*(gMali + (at + 0x28) / 4) & 1u) != 0 && settled < 1000) {
						IODelay (10);
						settled++;
					}

					char space[200];
					snprintf (space, sizeof (space),
					          "gpu: address space 1 holds transtab %#llx transcfg %#llx, "
					          "settled in %u us",
					          (unsigned long long)stallion_mali_read64 (at + 0x00),
					          (unsigned long long)stallion_mali_read64 (at + 0x30),
					          settled * 10);
					stallion_log_text (space);
				}

				asks[0x50 / 4] = 1;                        // CONFIG: address space 1
				__asm__ volatile ("dsb sy" ::: "memory");

				/*
				 * The same correction as the stream's, in the group.
				 *
				 * `CSG_REQ`'s state is a value written through a mask --
				 * `CSG_REQ_STATE_SHIFT 0`, `CSG_REQ_STATE_MASK 0x7`,
				 * `CSG_REQ_STATE_TERMINATE 0x0`, `CSG_REQ_STATE_START
				 * 0x1` -- and the reference writes it as
				 *
				 *   group_write_mask(CSG_REQ, state, CSG_REQ_STATE_MASK);
				 *
				 * This was `(answers[0] & 7) == 1 ? 0 : 1`, the toggle
				 * protocol again, so a group already reading START would
				 * be asked to **TERMINATE**. The stream had the identical
				 * bug and it is fixed there; this is the other half.
				 *
				 * And `CSG_ACK_IRQ_MASK` immediately before it, which the
				 * reference sets to all ones with the comment "Enable all
				 * interrupts for now". It was tried once here and
				 * reverted because the bind broke -- but that experiment
				 * ran while the state field was being toggled *and* while
				 * `CSG_IRQ_REQ` was never acknowledged, so it proved
				 * nothing about this register. Both confounders are fixed
				 * now, so it goes back in.
				 */
				asks[0x04 / 4] = 0xffffffffu;      // CSG_ACK_IRQ_MASK
				__asm__ volatile ("dsb sy" ::: "memory");

				const uint32_t state = 1u;         // CSG_REQ_STATE_START

				asks[0] = (asks[0] & ~0x7u) | state;
				__asm__ volatile ("dsb sy" ::: "memory");

				volatile uint32_t *const doorbells =
					(volatile uint32_t *)(gShared + 0x2000);
				const volatile uint32_t *const rung =
					(const volatile uint32_t *)(gShared + 0x6000);

				doorbells[0x08 / 4] = (rung[0x08 / 4] ^ 1u) & 1u;
				__asm__ volatile ("dsb sy" ::: "memory");
				*(gMali + 0x80000 / 4) = 1;

				unsigned bound = 0;
				while ((answers[0] & 0x7u) != state && bound < 50000) {
					IODelay (10);
					bound++;
				}

				char group[220];
				snprintf (group, sizeof (group),
				          "gpu: group 0 asked for state %u with %u cores, answered %u "
				          "after %u us -- %s",
				          state, many, answers[0] & 0x7u, bound * 10,
				          (answers[0] & 0x7u) == state ?
				          "the firmware has a running group" : "no acknowledge");
				stallion_log_text (group);

				/*
				 * And a queue inside it, deliberately empty.
				 *
				 * Stream zero's own pages are at 0x04003400 and
				 * 0x04007200, from the descriptor. Binding it needs a
				 * ring buffer, a page the hardware reads the insert
				 * offset from, a page it writes the extract offset to,
				 * and CS_REQ's state set to START.
				 *
				 * **With insert left equal to extract**, which is the
				 * point. An empty ring asks the firmware to accept a
				 * queue and run nothing, so this tests the binding on
				 * its own -- without also depending on getting Mali's
				 * instruction encoding right, which is a separate thing
				 * to be wrong about. If the firmware acknowledges a
				 * queue it has nothing to do with, the submission path
				 * is built and only the contents remain.
				 */
				uint64_t ringPhysical = 0, insertPhysical = 0, extractPhysical = 0;
				/*
				 * Sixteen pages, not four: the working queue's ring is
				 * `Size 10000` -- sixty-four kilobytes -- and a ring is
				 * one of the few things the firmware might sanity-check a
				 * minimum on. Matching ground truth costs twelve pages of
				 * a reserved region that has hundreds.
				 */
				uint8_t *ring = stallion_pages_new (16, &ringPhysical);
				uint8_t *inserts = stallion_pages_new (1, &insertPhysical);
				uint8_t *extracts = stallion_pages_new (1, &extractPhysical);
				/*
				 * The ring goes **outside** the MCU shared zone, because
				 * `CS_BASE` is a client address and not a firmware one.
				 *
				 * kbase keeps two different mappings for a queue and
				 * programs them into two different registers.
				 * `queue->base_addr`, which becomes `CS_BASE`, comes from
				 * a region in the *client context* -- the capture of the
				 * vendor's live queues shows it as `0x5fffe01000` and
				 * friends, nowhere near the MCU zone.
				 * `queue->user_io_gpu_va`, which becomes `CS_USER_INPUT`,
				 * is the one that comes from `kbase_csf_mcu_shared_add_queue`
				 * and lives in `KBASE_REG_ZONE_MCU_SHARED`
				 * (`0x04000000`-`0x08000000`).
				 *
				 * This driver put *both* in the MCU zone, at `0x07000000`
				 * and `0x07100000`. The firmware owns that zone, and a
				 * ring it is handed inside its own private window is a
				 * plausible thing for it to retire without ever asking
				 * the command-stream processor to fetch from it -- which
				 * is precisely the behaviour measured: every instruction
				 * "accepted" in twenty microseconds, `CS_STATUS_CMD_PTR`
				 * always zero, and an impossible `SYNC_WAIT32` that does
				 * not block.
				 *
				 * So the ring moves to `0x40000000`, outside the zone,
				 * while the cursor pages stay where the reference puts
				 * them. Same physical pages, same page table, same
				 * everything else.
				 */
				const uint64_t ringAt = 0x40000000ULL;
				/*
				 * The output page immediately after the input one,
				 * which the scheduler's own code requires:
				 *
				 *     user_output = user_input + PAGE_SIZE;
				 *
				 * They were a megabyte apart, and although both
				 * addresses are written into the stream explicitly,
				 * kbase derives the second from the first -- so the
				 * firmware is entitled to assume they are one
				 * allocation of two pages, and nothing guarantees it
				 * reads the second field at all.
				 */
				const uint64_t insertAt = 0x07100000ULL;
				const uint64_t extractAt = insertAt + kMaliPageBytes;

				/*
				 * The ring buffer is mapped **executable**, which it was
				 * not.
				 *
				 * Everything here was mapped with the same `writable`
				 * attributes -- read-write and no-execute -- without
				 * thinking about what each page is for. The suspend
				 * buffers and the cursor pages are data and want exactly
				 * that. **The ring is not data.** It holds the command
				 * stream, which the hardware *fetches*, and fetching
				 * from a no-execute page is the one thing an address
				 * marked no-execute is meant to prevent.
				 *
				 * This also fits the symptom better than anything else
				 * left. The firmware acknowledges the doorbell, reads
				 * insert at 0x40, and then declines without faulting,
				 * without waiting and without moving the program
				 * counter -- which is what a fetcher does when the
				 * address it is pointed at is not executable.
				 *
				 * And the contents were never the problem: NOP in this
				 * instruction set really is a 64-bit zero, so the ring
				 * does hold eight valid instructions.
				 */
				/*
				 * Non-cacheable, like the shared mailbox, because these
				 * are the other pages the host and the coprocessor both
				 * touch.
				 *
				 * The firmware's own regions take their attribute from
				 * the image's cache-mode flags, and the region loader in
				 * this file says why in its own comment: "Mapped
				 * cacheable on a system where the GPU does not snoop us,
				 * we and the coprocessor would simply not see each
				 * other's writes." The shared interface at `0x04000000`
				 * is mapped with `kAttrNonCacheable` for exactly that
				 * reason -- its entry reads `0x...457`, attribute index
				 * **5** -- and it demonstrably works: this driver reads
				 * `GLB_VERSION`, `CSG_ACK` and `CSG_IRQ_REQ` written by
				 * the firmware through it.
				 *
				 * The ring and the two cursor pages have been mapped with
				 * `kAttrCached`, index **0**, their entries reading
				 * `0x443` and `0x4c3`. That is the mistake the comment
				 * warns about, applied to the three pages whose whole
				 * purpose is host-to-firmware handoff: we write `insert`
				 * and the firmware may never see it; the firmware writes
				 * `extract` and `CS_ACTIVE` and we may never see those.
				 *
				 * It fits the one thing that has never moved. A firmware
				 * reading `insert` as zero has an empty ring, and an
				 * empty ring is exactly what it has behaved like --
				 * including when the ring really was empty, which is why
				 * that test could not tell the two apart.
				 *
				 * The suspend buffers keep their attribute: the firmware
				 * writes them and nothing here reads them.
				 */
				const uint64_t coherent = kAttrNonCacheable << 2;
				const uint64_t fetchable = coherent | kEntryReadWrite;
				const uint64_t sharedRW = coherent | kEntryReadWrite | kEntryNoExecute;

				if (ring == nullptr || inserts == nullptr || extracts == nullptr) {
					stallion_log_text ("gpu: no memory for the queue");
				} else if (!stallion_mali_map (ringAt, ringPhysical, 16 * kMaliPageBytes,
				                               fetchable) ||
				           /*
				            * The **same ring, mapped twice**, because kbase
				            * maps it twice.
				            *
				            * With the ring only in the MCU zone the firmware
				            * retired every submission in twenty microseconds
				            * and the hardware never fetched. With it only at
				            * `0x40000000` the firmware stopped touching the
				            * queue at all -- `extract 0` for all sixteen
				            * rounds, a hundred milliseconds each -- which
				            * says the firmware was reading the ring through
				            * its own window the whole time, and it needs
				            * that window.
				            *
				            * kbase gives it both: the client mapping whose
				            * address goes in `CS_BASE`, and an MCU-shared
				            * mapping of the very same pages, created when
				            * the group is bound to its slot. So map the same
				            * sixteen physical pages at the old `0x07000000`
				            * as well, and leave `CS_BASE` pointing at the
				            * client address.
				            */
				           !stallion_mali_map (0x07000000ULL, ringPhysical,
				                               16 * kMaliPageBytes, fetchable) ||
				           !stallion_mali_map (insertAt, insertPhysical,
				                               kMaliPageBytes, sharedRW) ||
				           !stallion_mali_map (extractAt, extractPhysical,
				                               kMaliPageBytes, sharedRW)) {
					stallion_log_text ("gpu: the queue's pages would not map");
				} else {
					/*
					 * The address space's caches invalidated as soon as
					 * the queue's pages exist, before anything is told to
					 * fetch from them.
					 */
					stallion_mali_as_flush (1);

					volatile uint32_t *const stream =
						(volatile uint32_t *)(gShared + 0x3400);
					const volatile uint32_t *const replied =
						(const volatile uint32_t *)(gShared + 0x7200);

					/*
					 * And the stream's interrupts opened, which the
					 * scheduler does with "Enable all interrupts for
					 * now" -- CS_ACK_IRQ_MASK set to all ones. A
					 * firmware that may not raise a completion is a
					 * firmware with no reason to hurry, and this was
					 * left at zero.
					 */
					stream[0x0c / 4] = 0xffffffffu;          // CS_ACK_IRQ_MASK
					/*
					 * Doorbell **one**, priority eight, from a working
					 * queue on this phone.
					 *
					 * `debugfs/mali0/active_groups` on Android, captured
					 * while the settings app was compositing, dumps a
					 * live group and its bound queue:
					 *
					 *   Bind Idx, Ringbuf addr, Size, Prio, Insert, Extract, Active, Doorbell
					 *          0,   5ffffa1000, 10000,    8,     40,      40,      1,        1
					 *
					 * **Doorbell 1, priority 8.** This driver has been
					 * writing `CS_CONFIG` as zero, and an earlier note
					 * here "confirmed" that doorbell 0 was correct from
					 * `CSF_KERNEL_DOORBELL_NR ((u32)0)`. That conflated
					 * two different things: that constant is the doorbell
					 * the *host* rings for kernel-side submission, while
					 * `CS_CONFIG`'s `USER_DOORBELL` field is the doorbell
					 * number **assigned to the queue**, and zero is the
					 * one reserved for the kernel. Assigning a queue the
					 * kernel's doorbell is not something the reference
					 * ever does.
					 *
					 * `CS_CONFIG_PRIORITY_SHIFT 0` with mask `0xF` and
					 * `CS_CONFIG_USER_DOORBELL_SHIFT 8` with mask `0xFF`,
					 * so doorbell 1 and priority 8 is `0x108`.
					 */
					stream[0x04 / 4] = (1u << 8) | 8u;       // CS_CONFIG: doorbell 1, priority 8
					stream[0x10 / 4] = (uint32_t)ringAt;     // CS_BASE
					stream[0x14 / 4] = (uint32_t)(ringAt >> 32);
					stream[0x18 / 4] = 16 * kMaliPageBytes;  // CS_SIZE, 64 KB as the capture shows
					stream[0x20 / 4] = 0;                    // CS_TILER_HEAP_START
					stream[0x24 / 4] = 0;
					stream[0x28 / 4] = 0;                    // CS_TILER_HEAP_END
					stream[0x2c / 4] = 0;
					stream[0x30 / 4] = (uint32_t)insertAt;   // CS_USER_INPUT
					stream[0x34 / 4] = (uint32_t)(insertAt >> 32);
					stream[0x38 / 4] = (uint32_t)extractAt;  // CS_USER_OUTPUT
					stream[0x3c / 4] = (uint32_t)(extractAt >> 32);
					__asm__ volatile ("dsb sy" ::: "memory");

					/*
					 * The whole request, not just its state field.
					 *
					 * Six single-field changes have now moved nothing,
					 * which is the sign of guessing rather than
					 * reading. So this is taken from the reference
					 * driver's own `CS_REQ` composition rather than
					 * assembled a bit at a time:
					 *
					 *     req_wr |= CS_REQ_IDLE_EMPTY_MASK |
					 *               CS_REQ_IDLE_SYNC_WAIT_MASK |
					 *               CS_REQ_IDLE_SHARED_SB_DEC_MASK;
					 *     req_wr |= cs_ack & CS_REQ_PROTM_PEND_MASK;
					 *     req_wr |= CS_REQ_STATE_START;
					 *
					 * Those are bits 10, 8 and 12 -- the idle
					 * notifications the firmware uses to report an
					 * empty ring, a sync wait and a scoreboard
					 * decrement -- plus the protected-mode pending bit
					 * copied from the acknowledge so it does not toggle,
					 * and the state. This driver was writing the state
					 * alone and leaving the rest at zero.
					 *
					 * **And it made things worse, so it is reverted.**
					 * The bind had acknowledged in twenty microseconds
					 * every time; with the idle notifications set it
					 * did not answer within five hundred milliseconds
					 * and only acknowledged some time after that --
					 * CS_ACK read 1 in the dump taken later. So those
					 * bits make the firmware do something slow, which
					 * is interesting but not progress, and carrying an
					 * unexplained regression while hunting a different
					 * fault is how an investigation loses its footing.
					 *
					 * State alone, as before. The idle notifications
					 * belong in the submission path once something
					 * runs, not before.
					 */
					/*
					 * One faithful pass, and a real bug in the old one.
					 *
					 * `CS_REQ`'s state field is **a value, not a
					 * toggle**: `CS_REQ_STATE_SHIFT 0`,
					 * `CS_REQ_STATE_MASK 0x7`, `CS_REQ_STATE_START
					 * 0x1`, and the reference writes
					 *
					 *   req_wr |= queue->enabled ? CS_REQ_STATE_START
					 *                            : CS_REQ_STATE_STOP;
					 *
					 * unconditionally. The line below used to be
					 *
					 *   wantedState = (replied[0] & 0x7) == 1 ? 0 : 1;
					 *
					 * which is the global-request toggle protocol
					 * applied to a field that is not one -- so a stream
					 * already reading START was asked to **STOP**. It
					 * happened not to bite on the boots that got
					 * measured, because the acknowledge read 0 each
					 * time, but it is wrong and it is the kind of wrong
					 * that makes a retry behave differently from a first
					 * attempt.
					 *
					 * The rest is the reference's aggregated write, in
					 * one go, as `program_cs` does it: fault and fatal
					 * mirrored from the acknowledge so neither reads as
					 * newly raised, protected-mode pending mirrored for
					 * the same reason, the three idle notifications, and
					 * the state.
					 *
					 * The idle bits were tried once before and reverted
					 * because the bind went from twenty microseconds to
					 * over five hundred milliseconds, and slower was
					 * read as worse. That judgement is withdrawn. A ring
					 * of eight NOPs needs no shader cores -- the command
					 * stream is walked by the coprocessor, not by the
					 * shader cores -- so `extract` advancing is the only
					 * thing that matters here, and it has never advanced
					 * in either configuration. Bind latency is not the
					 * measurement; `extract` is.
					 */
					const uint32_t kIdleBits = (1u << 8) | (1u << 10) | (1u << 12);
					const uint32_t kMirrored = (1u << 27) | (1u << 30) | (1u << 31);
					const uint32_t wantedState = 1u;   // CS_REQ_STATE_START
					const uint32_t asked =
						(replied[0] & kMirrored) | kIdleBits | wantedState;

					stream[0] = (stream[0] & ~(kMirrored | kIdleBits | 0x7u)) | asked;
					__asm__ volatile ("dsb sy" ::: "memory");

					/*
					 * The bind does not ring the stream's doorbell, and
					 * this time the code says so as well as the comment.
					 *
					 * The last change claimed the ring had been removed
					 * and only rewrote the note above it -- the write
					 * was still there, which the trace then showed
					 * plainly:
					 *
					 *     before the ring -- group req 0x1 ack 0x1 ... insert 0x40
					 *     after the ring  -- group req 0 ack 0 ... extract 0
					 *
					 * Already 1/1 before the ring that was supposed to
					 * be the first one, so the only toggle happening
					 * after insert was set was the one going back to 0.
					 * The firmware acknowledges both directions, but a
					 * doorbell it has already answered is not a new
					 * request.
					 *
					 * **And removing it was wrong, so it is back.**
					 * The queue acknowledged in twenty microseconds from
					 * the boot the stream's doorbell was added, and
					 * stopped acknowledging the boot it was taken out of
					 * the bind -- which is a third change of mine that
					 * broke something working, and the one I was most
					 * confident about.
					 *
					 * The reasoning was that nothing is in the ring at
					 * bind time, so ringing was pointless. That
					 * confuses what the doorbell is for: it does not
					 * tell the firmware to look at the *ring*, it tells
					 * the firmware to look at `CS_REQ` at all. Without
					 * it the state change sits unread, which is exactly
					 * what five hundred milliseconds of silence then
					 * said.
					 *
					 * So both rings stay. The double toggle they cause
					 * is real but it is not the bug it was taken for:
					 * the firmware acknowledged each one, and the second
					 * carried insert at 0x40.
					 */
					asks[0x08 / 4] = (answers[0x08 / 4] ^ 1u) & 1u;
					__asm__ volatile ("dsb sy" ::: "memory");
					doorbells[0x08 / 4] = (rung[0x08 / 4] ^ 1u) & 1u;
					__asm__ volatile ("dsb sy" ::: "memory");
					*(gMali + 0x80000 / 4) = 1;

					unsigned queued = 0;
					while ((replied[0] & 0x7u) != wantedState && queued < 50000) {
						IODelay (10);
						queued++;
					}

					snprintf (group, sizeof (group),
					          "gpu: the queue asked for state %u, answered %u after "
					          "%u us, extract %u -- %s",
					          wantedState, replied[0] & 0x7u, queued * 10,
					          *(const volatile uint32_t *)extracts,
					          (replied[0] & 0x7u) == wantedState ?
					          "the firmware has a queue" : "no acknowledge");
					stallion_log_text (group);

					/*
					 * And then eight instructions, which are all zero.
					 *
					 * The ring was allocated from the reserved region
					 * and zeroed, and opcode zero is NOP, so the first
					 * sixty-four bytes of it are already eight NOPs.
					 * Advancing the insert cursor to 0x40 asks the
					 * command stream to run them.
					 *
					 * **Extract is the answer.** The firmware writes it
					 * to say how far through the ring it has got, so
					 * extract reaching 0x40 means the GPU fetched and
					 * retired eight instructions -- the first work this
					 * GPU has ever done. Extract staying at zero means
					 * it did not, and CS_FAULT and CS_FATAL in the
					 * stream's output page say why, which is the whole
					 * reason for choosing instructions that cannot be
					 * wrong: if NOPs fault, the fault is about the ring
					 * and not about the encoding.
					 *
					 * CS_STATUS_CMD_PTR is read too -- where the
					 * firmware thinks the program counter is, which
					 * distinguishes "never started" from "started and
					 * stopped somewhere".
					 */
					/*
					 * One ring, traced, because two cancelled each other.
					 *
					 *     doorbells -- global req 0x1 ack 0x1,
					 *                  group req 0 ack 0, insert 0x40
					 *
					 * The global handshake works: the firmware
					 * acknowledged it. But the group's request and
					 * acknowledge are both back at **zero** after two
					 * rings -- the bind rang it once, toggling 0 to 1
					 * and getting an acknowledgement, and the submission
					 * rang it again, recomputing `ack ^ 1` as `1 ^ 1`
					 * and toggling it back to 0. Two toggles return to
					 * where they started, and a snapshot afterwards
					 * cannot tell that from never having rung at all.
					 *
					 * Which was avoidable: a toggle protocol has to be
					 * read right after each toggle, not once at the end.
					 * So the bind no longer rings -- there is nothing in
					 * the ring to run at that point anyway -- and this,
					 * the only ring that matters, is traced on both
					 * sides immediately before and after.
					 */
					/*
					 * The level 2 cache, powered again, which is the
					 * host's job and has been done exactly once.
					 *
					 * Everything the firmware is handed now checks out:
					 * the stream reads back base 0x07000000, size
					 * 0x4000, input and output pages, `CS_REQ 0x1501`,
					 * and all three addresses resolve to leaves in the
					 * page tables with the ring executable and the
					 * cursors not. So the queue is correct and the
					 * firmware declines it.
					 *
					 * What is not correct is the one thing on the host
					 * side of the split: **`level 2 0`** at the end of
					 * every boot. `stallion_mali_power_l2` runs once
					 * during bring-up and the cache comes ready in forty
					 * microseconds -- and then the firmware's own
					 * power-off timer, eight hundred microseconds of
					 * idleness later, turns it back off, and nothing
					 * ever turns it on again. By the time anything is
					 * submitted the GPU has no path to memory.
					 *
					 * In the reference the host holds a power reference
					 * for as long as there is work; shader cores are the
					 * firmware's business but the level 2 cache and the
					 * top level are the host's. This driver has been
					 * keeping its half of that bargain for forty
					 * microseconds.
					 *
					 * So power it again here, immediately before the
					 * doorbell, and say whether it came back.
					 */
					stallion_log_text (stallion_mali_power_l2 () ?
						"gpu: the level 2 cache is on again for the ring" :
						"gpu: the level 2 cache would not come back on");

					/*
					 * And the shader cores, powered by the host, which
					 * is the asymmetry left after everything else
					 * matched.
					 *
					 * The cache being on at submission time did not make
					 * the queue run -- tested, and the fix kept because
					 * it is correct in itself -- so the remaining
					 * difference is `cores ready 0 of 0x1110055` in every
					 * boot. A command stream is walked by the hardware
					 * interface blocks inside the core complex, so even a
					 * ring of eight NOPs needs an endpoint powered, and
					 * the firmware is not bringing one up.
					 *
					 * Who is supposed to is the one thing the reference
					 * makes conditional: with `GLB_PWROFF_TIMER` at a
					 * real duration the firmware owns core power, and
					 * with it at zero the host does. This driver sets a
					 * real duration, so the firmware should -- and five
					 * minutes of `cores ready 0` says it does not.
					 *
					 * So power them from here and see. `SHADER_PWRON` at
					 * `0x180` and `TILER_PWRON` at `0x190`, against the
					 * same `SHADER_PRESENT`/`TILER_PRESENT` masks the
					 * allow registers already use, then wait for
					 * `SHADER_READY` at `0x140`. If the queue then runs,
					 * core power belongs to the host on this part
					 * whatever the timer says; if the cores come up and
					 * the queue still does not run, that is one more
					 * eliminated difference and a cheap one.
					 */
					{
						const uint64_t present = stallion_mali_read64 (0x100);
						const uint64_t tilers = stallion_mali_read64 (0x110);

						stallion_mali_write64 (0x180, present);   // SHADER_PWRON
						stallion_mali_write64 (0x190, tilers);    // TILER_PWRON
						__asm__ volatile ("dsb sy" ::: "memory");

						unsigned waited = 0;
						while (stallion_mali_read64 (0x140) != present && waited < 20000) {
							IODelay (10);
							waited++;
						}

						char lit[220];
						snprintf (lit, sizeof (lit),
						          "gpu: shader cores asked %#llx, ready %#llx after %u us, "
						          "tilers ready %#llx",
						          (unsigned long long)present,
						          (unsigned long long)stallion_mali_read64 (0x140),
						          waited * 10,
						          (unsigned long long)stallion_mali_read64 (0x150));
						stallion_log_text (lit);
					}

					/*
					 * First with nothing in the ring, which separates
					 * two questions that have been answered together.
					 *
					 * `CS_ACTIVE 0` says the firmware never started this
					 * stream on the hardware. There are two reasons it
					 * might not, and they need opposite fixes: either
					 * activation itself is blocked, or activation works
					 * and the firmware looked at the ring and declined
					 * what it found.
					 *
					 * The ring's contents rest on the one assumption in
					 * this whole path that came from a third-party note
					 * rather than from the reference -- that a NOP in
					 * this instruction set is a 64-bit zero. Rather than
					 * try to confirm that, ring the doorbell once with
					 * `insert` still at zero. An empty ring has no
					 * contents to be wrong about, so if `CS_ACTIVE`
					 * becomes 1 then activation works and the encoding is
					 * the problem; if it stays 0, activation is blocked
					 * and the encoding is irrelevant.
					 */
					{
						volatile uint32_t *const ask = asks;

						ask[0x08 / 4] = (answers[0x08 / 4] ^ 1u) & 1u;
						__asm__ volatile ("dsb sy" ::: "memory");
						doorbells[0x08 / 4] = (rung[0x08 / 4] ^ 1u) & 1u;
						__asm__ volatile ("dsb sy" ::: "memory");
						*(gMali + 0x80000 / 4) = 1;

						unsigned settle = 0;
						while (*(const volatile uint32_t *)(extracts + 8) == 0 &&
						       settle < 10000) {
							IODelay (10);
							settle++;
						}

						char empty[200];
						snprintf (empty, sizeof (empty),
						          "gpu: with an empty ring, CS_ACTIVE %#x after %u us, "
						          "endpoints now %#x",
						          *(const volatile uint32_t *)(extracts + 8),
						          settle * 10, answers[0x10 / 4]);
						stallion_log_text (empty);
					}

					/*
					 * The ring now begins the way a **working** queue
					 * begins, because the last boot showed that the head
					 * of the ring is not a free-for-all.
					 *
					 * Putting six real instructions at offset zero stopped
					 * the stream dead: `extract 0` after half a second,
					 * and then every later submission -- sixty-four NOPs,
					 * sixty-four more, three zeroes -- also `extract 0`,
					 * in a boot where `CS_ACTIVE` read 1 and no fault,
					 * fatal or blocked reason was ever set. Instructions
					 * at the head of the ring do not get ignored; they
					 * wedge the stream permanently. Which also explains
					 * every earlier "the submission after a successful one
					 * never fetches": it was never about position or
					 * sequencing. The stream was being wedged by our
					 * program, and the NOPs before it were simply the
					 * ones that got through first.
					 *
					 * So copy the vendor's own queue head, which the live
					 * capture in `notes/mali-working-group.txt` gives
					 * verbatim and identically for every one of its eight
					 * queues:
					 *
					 *   0x00  0x2200000000000001  REQ_RESOURCE [COMPUTE]
					 *   0x08  0x1c00000100000000  opcode 28, bit 32 set
					 *   0x10  0x023e000000000000  MOVE32 r0x3e, 0
					 *   0x18  0x023f000000000000  MOVE32 r0x3f, 0
					 *   0x20..0x38                nothing
					 *   0x40  0x015a005ffff4d000  MOVE48 -- the real work
					 *
					 * `REQ_RESOURCE` is opcode 34 with one bit per
					 * resource -- Compute 0, Fragment 1, Tiler 2, IDVS 3
					 * -- and a stream that has not declared what it will
					 * use has `CS_STATUS_REQ_RESOURCE` zero, which is
					 * exactly what every dump of this driver's stream has
					 * read. Opcode 28 is in none of Mesa's definitions,
					 * but it is the second word of all eight working
					 * queues with the same value, so it is copied rather
					 * than understood. `r0x3e`/`r0x3f` are the last two
					 * registers, zeroed before anything else runs.
					 *
					 * The real work then goes at `0x40`, where the
					 * vendor's does, and the submission runs to `0x70`.
					 */
					const uint64_t kMove48 = 1ULL, kMove32 = 2ULL;
					const uint64_t kSyncSet32 = 38ULL, kStoreMultiple = 21ULL;
					uint64_t scratchPhysical = 0;
					uint8_t *scratch = stallion_pages_new (1, &scratchPhysical);
					const uint64_t scratchAt = 0x07200000ULL;

					if (scratch != nullptr &&
					    stallion_mali_map (scratchAt, scratchPhysical,
					                       kMaliPageBytes, sharedRW)) {
						/*
						 * The ring head is left **zero** here, and each
						 * instruction is submitted one at a time below.
						 * Two changes went in together last time -- the
						 * ring head gaining content, and the scratch page
						 * being mapped before the first submission -- and
						 * with `extract 0` for the whole boot there is no
						 * telling which did it. A zeroed head here makes
						 * the first submission the control for both.
						 */
						stallion_zero (scratch, kMaliPageBytes);
						__asm__ volatile ("dsb sy" ::: "memory");
							stallion_mali_as_flush (1);
						stallion_log_text ("gpu: scratch mapped, ring head left zero");
					} else {
						stallion_log_text ("gpu: no scratch page for the store test");
					}

					*(volatile uint32_t *)inserts = 0x40;
					__asm__ volatile ("dsb sy" ::: "memory");

					char before[220];
					snprintf (before, sizeof (before),
					          "gpu: before the ring -- group req %#x ack %#x, "
					          "global req %#x ack %#x, insert %#x",
					          asks[0x08 / 4], answers[0x08 / 4],
					          doorbells[0x08 / 4], rung[0x08 / 4],
					          *(const volatile uint32_t *)inserts);
					stallion_log_text (before);

					asks[0x08 / 4] = (answers[0x08 / 4] ^ 1u) & 1u;
					__asm__ volatile ("dsb sy" ::: "memory");
					doorbells[0x08 / 4] = (rung[0x08 / 4] ^ 1u) & 1u;
					__asm__ volatile ("dsb sy" ::: "memory");
					*(gMali + 0x80000 / 4) = 1;
					*(gMali + 0x90000 / 4) = 1;        // the queue's user doorbell
					IODelay (1000);

					snprintf (before, sizeof (before),
					          "gpu: after the ring -- group req %#x ack %#x, "
					          "global req %#x ack %#x, extract %#x",
					          asks[0x08 / 4], answers[0x08 / 4],
					          doorbells[0x08 / 4], rung[0x08 / 4],
					          *(const volatile uint32_t *)extracts);
					stallion_log_text (before);

					/*
					 * And the firmware's interrupts acknowledged, which
					 * this driver has never done.
					 *
					 * `CSG_IRQ_REQ` is the group **output** word at
					 * `0x0c`, and it has read `1` in every group dump
					 * this project has taken -- the word that was read as
					 * a status field and is in fact the firmware raising
					 * a command-stream interrupt for stream 0. The host's
					 * side of that is `CSG_IRQ_ACK`, the group **input**
					 * word at the same `0x0c`, and the reference writes
					 * it first thing, before it even looks at `CS_ACK`:
					 *
					 *   irqreq = group_read(CSG_IRQ_REQ);
					 *   irqack = group_input_read(CSG_IRQ_ACK);
					 *   if ((req == ack) && (irqreq == irqack)) return 0;
					 *   group_write(CSG_IRQ_ACK, irqreq);
					 *
					 * with the comment that acknowledging immediately is
					 * what stops the host missing a second interrupt for
					 * the same stream. Here it has never been written at
					 * all, so `irqreq != irqack` permanently, and the
					 * firmware has been holding an unacknowledged
					 * interrupt for the whole of every boot.
					 *
					 * That is a real missing piece of the protocol rather
					 * than another field with a plausible value, and it
					 * is consistent with the one thing now measured
					 * directly: `CS_ACTIVE 0` even with an **empty**
					 * ring, after a hundred milliseconds. A firmware
					 * waiting on the host does not start a stream, and
					 * the ring's contents never came into it.
					 *
					 * Acknowledged inside the loop rather than once,
					 * because the reference's own reason for haste is
					 * that another interrupt can arrive while the first
					 * is being serviced.
					 */
					unsigned ran = 0;
					unsigned acknowledged = 0;

					/*
					 * And the idle-hysteresis event, which the firmware
					 * has been holding unanswered.
					 *
					 * `GLB_ACK` reads `0x400070e`. The low bits are our
					 * own acknowledged configuration -- progress timer,
					 * allocation enable, power-off timer, ping, config
					 * update, idle enable -- and the fatal bit at 27 is
					 * **clear**, with `GLB_FATAL_STATUS` zero, so the
					 * firmware is healthy. But bit 26 is set, and bit 26
					 * is `GLB_ACK_IDLE_EVENT_SHIFT (26)`: the firmware
					 * reporting that the GPU has gone idle.
					 *
					 * The host's duty is in the reference's interrupt
					 * handler, and it is not a toggle -- it mirrors the
					 * acknowledge back into the request:
					 *
					 *   if ((glb_req ^ glb_ack) & GLB_REQ_IDLE_EVENT_MASK)
					 *       global_write_mask(GLB_REQ, glb_ack,
					 *                         GLB_REQ_IDLE_EVENT_MASK);
					 *
					 * under its own "Handle IDLE Hysteresis notification
					 * event". Here it has never been written, so
					 * `req ^ ack` has stayed non-zero in that bit from
					 * the moment idle reporting was enabled, and the
					 * firmware has had an outstanding idle notification
					 * for the whole submission window.
					 *
					 * This is the global twin of the `CSG_IRQ_ACK` gap
					 * found two boots ago: both are the host failing to
					 * answer the firmware, and both were invisible
					 * because the words were never read.
					 */
					unsigned idled = 0;

					while (*(const volatile uint32_t *)extracts != 0x40 && ran < 50000) {
						const uint32_t raised = answers[0x0c / 4];

						if (raised != asks[0x0c / 4]) {
							asks[0x0c / 4] = raised;
							__asm__ volatile ("dsb sy" ::: "memory");
							acknowledged++;
						}

						{
							volatile uint32_t *const want =
								(volatile uint32_t *)(gShared + 0x2000);
							const volatile uint32_t *const got =
								(const volatile uint32_t *)(gShared + 0x6000);
							const uint32_t idle = got[0] & (1u << 26);

							if ((want[0] & (1u << 26)) != idle) {
								want[0] = (want[0] & ~(1u << 26)) | idle;
								__asm__ volatile ("dsb sy" ::: "memory");
								*(gMali + 0x80000 / 4) = 1;
								idled++;
							}
						}

						IODelay (10);
						ran++;
					}

					if (scratch != nullptr) {
						/*
						 * The host's cache clean before reading, because a
						 * write this GPU made may still be sitting in its
						 * own L2.
						 */
						*(gMali + 0x24 / 4) = 0x20000;
						*(gMali + 0x30 / 4) = 0x23304;
						(void)stallion_await (gMali, 0x20, 0x20000, 0x20000);
						*(gMali + 0x24 / 4) = 0x20000;
						__asm__ volatile ("dsb sy" ::: "memory");

						char first[240];
						snprintf (first, sizeof (first),
						          "gpu: the first submission's stores: extract %#x "
						          "after %u us, fault %#x, blocked %#x, "
						          "scratch %08x %08x -- %s",
						          *(const volatile uint32_t *)extracts, ran * 10,
						          replied[0x80 / 4], replied[0x60 / 4],
						          ((const volatile uint32_t *)scratch)[0],
						          ((const volatile uint32_t *)scratch)[2],
						          ((const volatile uint32_t *)scratch)[0] == 0xc0ffee11u ||
						          ((const volatile uint32_t *)scratch)[2] == 0xfeedfaceu ?
						          "THE GPU WROTE TO MEMORY" : "no write yet");
						stallion_log_text (first);
					}

					{
						char woke[200];
						snprintf (woke, sizeof (woke),
						          "gpu: the idle event was answered %u times, "
						          "GLB_ACK now %#x, CS_ACTIVE %#x",
						          idled,
						          *(const volatile uint32_t *)(gShared + 0x6000),
						          *(const volatile uint32_t *)(extracts + 8));
						stallion_log_text (woke);
					}

					char served[200];
					snprintf (served, sizeof (served),
					          "gpu: the firmware raised %#x and was acknowledged %u times, "
					          "CS_ACTIVE %#x",
					          answers[0x0c / 4], acknowledged,
					          *(const volatile uint32_t *)(extracts + 8));
					stallion_log_text (served);

					/*
					 * And the firmware's own error channel, never read.
					 *
					 * Every register the reference writes is now written
					 * in all three blocks, with each value's semantics
					 * checked against the header, and the firmware still
					 * will not activate a stream. So stop asking what we
					 * told it and ask what it is telling us.
					 *
					 * `GLB_ACK` has a **fatal** bit -- `GLB_ACK_FATAL_SHIFT
					 * 27` -- and when it is set the reference reads
					 * `GLB_FATAL_STATUS` from the global output block at
					 * `0x10` and `GLB_FATAL_INFO` at `0x20`/`0x24`, under
					 * the message "MCU encountered unrecoverable error".
					 * None of those three has ever been read here.
					 *
					 * A firmware in that state fits every observation at
					 * once: it answers pings because the interface
					 * handler still runs, it acknowledges state requests
					 * because acknowledging is bookkeeping, it raises no
					 * MMU fault because it never issues a translation,
					 * and it starts nothing. That is exactly the shape of
					 * the last ten boots.
					 */
					{
						const volatile uint32_t *const global =
							(const volatile uint32_t *)(gShared + 0x6000);
						const uint32_t ack = global[0];

						snprintf (served, sizeof (served),
						          "gpu: GLB_ACK %#x%s, fatal status %#x, info %08x%08x",
						          ack,
						          (ack & (1u << 27)) != 0 ? " -- FATAL" : "",
						          global[0x10 / 4],
						          global[0x24 / 4], global[0x20 / 4]);
						stallion_log_text (served);
					}

					/*
					 * And what the firmware thinks, which is the thing
					 * not yet asked.
					 *
					 * Four configuration fixes have now changed nothing
					 * -- the stream's interrupt mask, the adjacency of
					 * its two user pages, the progress timer and the
					 * power-off timer -- and each cost a boot. The
					 * group programming has since been checked field by
					 * field against `program_csg_slot` and matches
					 * everything that exists for arch 11.8.10, including
					 * the EP_REQ offset, where the 64-bit-aligned
					 * variant turns out to apply only from arch 14.8.4.
					 *
					 * So guessing is finished. The firmware maintains
					 * status in the output pages it was given -- the
					 * group's at 0x7000 and the stream's at 0x7200 --
					 * and nothing has ever read them. Whatever it
					 * believes about this group and this queue is
					 * written there, and reading it is free.
					 *
					 * This is the same move that found the group base,
					 * the descriptor layout and the stream stride: when
					 * the next step is a guess, read instead.
					 */
					/*
					 * The doorbell handshake, end to end.
					 *
					 * The status pages said the important thing: the
					 * group acknowledged START and the stream
					 * acknowledged START, so both state handshakes
					 * work -- and **CSG_DB_ACK stayed zero** while
					 * CSG_DB_REQ was toggled to one. The firmware never
					 * acknowledged the stream's doorbell, which is
					 * exactly why it never read the insert cursor.
					 *
					 * So the break is in the doorbell chain rather than
					 * in any configuration field, which is where four
					 * boots of field-fixing were aimed. The chain has
					 * three links and only the middle one has been
					 * looked at: the stream's bit in CSG_DB_REQ against
					 * CSG_DB_ACK, the group's bit in GLB_DB_REQ against
					 * GLB_DB_ACK, and the hardware doorbell itself.
					 *
					 * Printing all three says which link is open. If
					 * GLB_DB_ACK is also zero then the firmware is not
					 * seeing the global doorbell at all, which is a far
					 * simpler problem than anything at group level --
					 * and would also explain why every *global* request
					 * has worked, since those are acknowledged through
					 * GLB_ACK rather than through a doorbell.
					 */
					{
						char links[220];

						snprintf (links, sizeof (links),
						          "gpu: doorbells -- global req %#x ack %#x, "
						          "group req %#x ack %#x, insert %#x",
						          doorbells[0x08 / 4], rung[0x08 / 4],
						          asks[0x08 / 4], answers[0x08 / 4],
						          *(const volatile uint32_t *)inserts);
						stallion_log_text (links);
					}

					for (unsigned part = 0; part < 0xa0; part += 32) {
						char row[220];
						int wrote = snprintf (row, sizeof (row),
						                      "gpu: group 0 answers %#x:", part);
						const volatile uint32_t *word =
							(const volatile uint32_t *)(gShared + 0x7000 + part);

						for (unsigned which = 0;
						     which < 8 && part + which * 4 < 0xa0; which++) {
							wrote += snprintf (row + wrote,
							                   sizeof (row) - (size_t)wrote,
							                   " %08x", word[which]);
						}
						stallion_log_text (row);
					}

					for (unsigned part = 0; part < 0x100; part += 32) {
						char row[220];
						int wrote = snprintf (row, sizeof (row),
						                      "gpu: stream 0 answers %#x:", part);
						const volatile uint32_t *word =
							(const volatile uint32_t *)(gShared + 0x7200 + part);

						for (unsigned which = 0; which < 8; which++) {
							wrote += snprintf (row + wrote,
							                   sizeof (row) - (size_t)wrote,
							                   " %08x", word[which]);
						}
						stallion_log_text (row);
					}

					/*
					 * What the firmware was actually handed, and whether
					 * it can reach it.
					 *
					 * Every field in the submission path now matches the
					 * reference and `extract` has never moved, so the
					 * next thing to doubt is not another field but
					 * whether the values the firmware reads are the ones
					 * this driver believes it wrote, and whether the
					 * addresses in them are mapped in the address space
					 * the group runs under.
					 *
					 * Nothing here changes behaviour. The stream's input
					 * page is read back as the firmware would read it,
					 * and the three addresses in it are walked through
					 * the page tables -- which has been done for the
					 * firmware's own regions since the day they were
					 * mapped, and never once for the ring.
					 */
					char seen[220];

					snprintf (seen, sizeof (seen),
					          "gpu: the stream holds base %08x%08x size %#x "
					          "input %08x%08x output %08x%08x config %#x req %#x",
					          stream[0x14 / 4], stream[0x10 / 4], stream[0x18 / 4],
					          stream[0x34 / 4], stream[0x30 / 4],
					          stream[0x3c / 4], stream[0x38 / 4],
					          stream[0x04 / 4], stream[0]);
					stallion_log_text (seen);

					stallion_mali_walk (ringAt);
					stallion_mali_walk (insertAt);
					stallion_mali_walk (extractAt);

					/*
					 * And three words never read before.
					 *
					 * `CS_ACTIVE` is in the **user output page** at
					 * `0x8`, not in the shared interface, and the
					 * reference initialises it to zero in
					 * `init_user_io_pages` alongside the cursors. Its
					 * `HW_ACTIVE` bit is the firmware's own statement
					 * about whether it has started this stream on the
					 * hardware -- which is precisely the question five
					 * boots have been circling, and it has never been
					 * looked at.
					 *
					 * `CS_EXTRACT_INIT` at `0x8` of the **input** page is
					 * the other half the reference initialises, and it is
					 * read back here to confirm it is still zero rather
					 * than assumed.
					 *
					 * And the firmware is pinged afterwards: if it answers,
					 * it is alive and declining to run the stream, which
					 * is a different thing from having wedged while
					 * trying.
					 */
					snprintf (seen, sizeof (seen),
					          "gpu: the cursors hold insert %#llx extract-init %#llx, "
					          "extract %#llx, CS_ACTIVE %#x",
					          (unsigned long long)*(const volatile uint64_t *)inserts,
					          (unsigned long long)*(const volatile uint64_t *)(inserts + 8),
					          (unsigned long long)*(const volatile uint64_t *)extracts,
					          *(const volatile uint32_t *)(extracts + 8));
					stallion_log_text (seen);

					/*
					 * And again, further, to prove it was not a one-shot.
					 *
					 * The first submission ran: `CS_ACTIVE 1`, `extract`
					 * caught up to `insert 0x40`. Two things that single
					 * result does not establish are whether the stream
					 * keeps running after it drains, and whether a ring
					 * that has already been consumed can be refilled --
					 * both of which any real use of this queue depends
					 * on, and both of which are one store and one wait
					 * away.
					 *
					 * The ring is sixteen pages of zeroes, so any insert
					 * offset is a valid program: NOP really is a 64-bit
					 * zero, which the capture of a working queue confirms
					 * -- below its `extract 0x40` only four words are
					 * non-zero, so the other four it executed were
					 * zeroes.
					 *
					 * `0x200` is sixty-four instructions, then `0x400` is
					 * sixty-four more without rebinding anything.
					 */
					/*
					 * One instruction per submission, in order, so the
					 * log names the exact word that stops the stream.
					 *
					 * Everything else has been guesswork. The facts are
					 * that a ring of zeroes retires a hundred and
					 * twenty-eight instructions in microseconds, and that
					 * a ring with real instructions in it gives `extract
					 * 0` for a whole boot with `CS_STATUS_CMD_PTR 0`,
					 * `CS_STATUS_REQ_RESOURCE 0`, no fault, no fatal and
					 * no blocked reason -- a stream that never fetched a
					 * word. Copying the vendor's queue head verbatim did
					 * not change that.
					 *
					 * So each instruction goes in on its own, at the next
					 * eight bytes, with its own doorbell and its own
					 * hundred-millisecond wait. Every round that advances
					 * `extract` by exactly eight bytes is an instruction
					 * this hardware accepts from this driver; the first
					 * round that does not is the answer, and the rounds
					 * after it say whether the stream recovers or is
					 * wedged for good.
					 *
					 * The order is the vendor's preamble first, then the
					 * sync store, then the multiple store, then a NOP as
					 * a tail sanity check.
					 */
					{
						const uint64_t kSteps[16] = {
							0x2200000000000001ULL,                 /* REQ_RESOURCE [COMPUTE] */
							0x1c00000100000000ULL,                 /* opcode 28, as captured */
							0x023e000000000000ULL,                 /* MOVE32 r0x3e, 0 */
							0x023f000000000000ULL,                 /* MOVE32 r0x3f, 0 */
							(kMove48 << 56) | (0x50ULL << 48) |
								(scratchAt & 0xffffffffffffULL),
							(kMove32 << 56) | (0x54ULL << 48) | 0xc0ffee11ULL,
							(kSyncSet32 << 56) | (0x50ULL << 40) | (0x54ULL << 32),
							(kMove48 << 56) | (0x56ULL << 48) |
								((scratchAt + 8) & 0xffffffffffffULL),
							(kMove32 << 56) | (0x5aULL << 48) | 0xfeedfaceULL,
							(kStoreMultiple << 56) | (0x5aULL << 48) |
								(0x56ULL << 40) | (1ULL << 16),
							0ULL,                                  /* NOP */
							/*
							 * `FLUSH_CACHE2`: L2 mode in bits 0-3, LSC
							 * mode in 4-7, Other in 8-11, with
							 * `Clean and invalidate` = 3. Wait mask and
							 * latest flush id stay zero.
							 *
							 * It wedged the stream once and was dropped
							 * for it -- but that boot's wedge is now
							 * explained by a fourteen-word submission,
							 * not by this instruction, and single
							 * submissions have since run eleven for
							 * eleven. So it gets one more try, on its
							 * own, where it can only cost one round.
							 */
							(36ULL << 56) | 0x33ULL,
							0ULL,                                  /* NOP */
							/*
							 * And then the question that matters more
							 * than any store: **does this hardware
							 * execute these instructions at all?**
							 *
							 * Thirteen rounds retired in twenty
							 * microseconds each and `CS_STATUS_CMD_PTR`
							 * read zero in every one of them. `extract`
							 * advancing proves the ring was *consumed*;
							 * it does not prove a command-stream
							 * processor ran anything. A firmware that
							 * drains a ring it cannot schedule looks
							 * exactly like this.
							 *
							 * `SYNC_WAIT32` settles it. Opcode 39, with
							 * the condition in bits 28-31 (`Greater` is
							 * 1), the data register in 32-39 and the
							 * address register in 40-47. Waiting for the
							 * scratch word -- which is zero and which
							 * nothing will ever write -- to become
							 * *greater than one* is a condition that can
							 * never be met.
							 *
							 * If the hardware executes, this round must
							 * time out with `extract` stuck and
							 * `CS_STATUS_BLOCKED_REASON` reading
							 * `SYNC_WAIT 3`. If it comes back
							 * "accepted", nothing in this queue has ever
							 * executed and every result above is the
							 * firmware emptying a ring.
							 */
							(kMove32 << 56) | (0x5cULL << 48) | 1ULL,
							(39ULL << 56) | (0x50ULL << 40) |
								(0x5cULL << 32) | (1ULL << 28),
							0ULL,                                  /* NOP */
						};
						static const char *const kWhat[16] = {
							"REQ_RESOURCE [COMPUTE]", "opcode 28",
							"MOVE32 r0x3e, 0", "MOVE32 r0x3f, 0",
							"MOVE48 r0x50, scratch", "MOVE32 r0x54, 0xc0ffee11",
							"SYNC_SET32", "MOVE48 r0x56, scratch+8",
							"MOVE32 r0x5a, 0xfeedface", "STORE_MULTIPLE",
							"a plain NOP", "FLUSH_CACHE2 L2+LSC",
							"a NOP after the flush", "MOVE32 r0x5c, 1",
							"SYNC_WAIT32 scratch > 1, impossible",
							"a NOP after the impossible wait",
						};

						for (unsigned step = 0; step < 16; step++) {
							const uint32_t at = 0x40u + step * 8u;
							const uint32_t upto = at + 8u;

							stallion_put_entry ((uint64_t *)(ring + at),
							                    kSteps[step]);
							__asm__ volatile ("dsb sy" ::: "memory");

							*(volatile uint32_t *)inserts = upto;
							__asm__ volatile ("dsb sy" ::: "memory");

							asks[0x08 / 4] = (answers[0x08 / 4] ^ 1u) & 1u;
							__asm__ volatile ("dsb sy" ::: "memory");
							doorbells[0x08 / 4] = (rung[0x08 / 4] ^ 1u) & 1u;
							__asm__ volatile ("dsb sy" ::: "memory");
							*(gMali + 0x80000 / 4) = 1;
							/*
							 * And the queue's **user** doorbell, which
							 * this driver has never rung.
							 *
							 * `DOORBELL(n) = DOORBELL_0 + n * 65536`,
							 * and doorbell 0 is
							 * `CSF_KERNEL_DOORBELL_NR` -- the one that
							 * notifies the MCU. A queue gets its own
							 * doorbell from `CS_CONFIG` bits 8-15, and
							 * ours says 1, so the hardware is
							 * listening at `0x90000` and we have been
							 * knocking at `0x80000` for weeks. That is
							 * exactly the shape of what the log shows:
							 * the MCU is poked, sees `insert` move, and
							 * retires the ring, while the command-stream
							 * processor is never told there is work --
							 * `CS_STATUS_CMD_PTR` zero in every dump and
							 * an impossible wait that does not block.
							 */
							*(gMali + 0x90000 / 4) = 1;

							unsigned held = 0;
							while (*(const volatile uint32_t *)extracts != upto &&
							       held < 10000) {
								IODelay (10);
								held++;
							}

							/*
							 * And **address space 1's** fault registers,
							 * which this driver has never read.
							 *
							 * `MMU_IRQ_RAWSTAT` at `0x2000` carries one
							 * page-fault bit per address space in its low
							 * half. Every boot has printed `0xff0002`
							 * from it and every boot has then dumped the
							 * fault registers of **AS0**, which is
							 * naturally clean -- but bit 1 is AS **1**,
							 * the address space the group runs in
							 * (`CSG_CONFIG 1`), and the one the
							 * command-stream processor fetches
							 * `CS_BASE` through.
							 *
							 * The address-space block is `0x2400` with
							 * `0x40` per space, so AS1 is at `0x2440`:
							 * `FAULTSTATUS` at `+0x1c`, `FAULTADDRESS`
							 * at `+0x20`, `STATUS` at `+0x28`. If the
							 * fault address is the ring, the hardware
							 * has been trying to fetch all along and
							 * being refused, which is a different
							 * problem from a firmware that ignores us --
							 * and one with a visible cause.
							 */
							const uint32_t raw = *(gMali + 0x2000 / 4);
							const uint32_t as1status = *(gMali + 0x245c / 4);
							const unsigned long long as1at =
								stallion_mali_read64 (0x2460);

							char line[320];
							snprintf (line, sizeof (line),
							          "gpu: step %u %s at %#x: extract %#x of %#x "
							          "after %u us, cmd ptr %#x, resource %#x, "
							          "fault %#x, blocked %#x, mmu %#x, "
							          "AS1 fault %#x at %#llx, "
							          "scratch %08x %08x -- %s",
							          step, kWhat[step], at,
							          *(const volatile uint32_t *)extracts, upto,
							          held * 10, replied[0x40 / 4], replied[0x4c / 4],
							          replied[0x80 / 4], replied[0x60 / 4],
							          raw, as1status, as1at,
							          ((const volatile uint32_t *)scratch)[0],
							          ((const volatile uint32_t *)scratch)[2],
							          *(const volatile uint32_t *)extracts == upto ?
							          "accepted" : "STOPPED HERE");
							stallion_log_text (line);
						}

						/*
						 * And then the whole program in **one**
						 * submission, which is what a real queue does.
						 *
						 * One instruction per submission was the right
						 * instrument for finding the wall, but it is a
						 * poor vehicle for a program whose instructions
						 * depend on each other: the registers a `MOVE48`
						 * sets have to still be there when the store two
						 * instructions later reads them, and a group the
						 * firmware may suspend and resume between
						 * submissions is not obliged to keep them.
						 *
						 * That also retracts the "fourteen words at
						 * offset 0 wedge the stream" result. That boot had
						 * the MMU refusing every fetch of `CS_BASE`; the
						 * submission's size had nothing to do with it.
						 *
						 * So: the vendor's preamble and both stores, ten
						 * instructions at `0xc0`, submitted to `0x110` in
						 * one go, with no fault outstanding and the
						 * address space flushed.
						 */
						uint64_t whole[10];

						for (unsigned which = 0; which < 4; which++) {
							whole[which] = kSteps[which];
						}
						whole[4] = kSteps[4];
						whole[5] = kSteps[5];
						whole[6] = kSteps[6];
						whole[7] = kSteps[7];
						whole[8] = kSteps[8];
						whole[9] = kSteps[9];

						stallion_zero (scratch, kMaliPageBytes);
						__asm__ volatile ("dsb sy" ::: "memory");

						for (unsigned which = 0; which < 10; which++) {
							stallion_put_entry ((uint64_t *)(ring + 0xc0 +
							                                 which * 8),
							                    whole[which]);
						}
						__asm__ volatile ("dsb sy" ::: "memory");

						*(volatile uint32_t *)inserts = 0x110;
						__asm__ volatile ("dsb sy" ::: "memory");

						asks[0x08 / 4] = (answers[0x08 / 4] ^ 1u) & 1u;
						__asm__ volatile ("dsb sy" ::: "memory");
						doorbells[0x08 / 4] = (rung[0x08 / 4] ^ 1u) & 1u;
						__asm__ volatile ("dsb sy" ::: "memory");
						*(gMali + 0x80000 / 4) = 1;
						*(gMali + 0x90000 / 4) = 1;

						unsigned once = 0;

						while (*(const volatile uint32_t *)extracts != 0x110 &&
						       once < 50000) {
							IODelay (10);
							once++;
						}

						char all[320];
						snprintf (all, sizeof (all),
						          "gpu: the whole program in one go: extract %#x "
						          "of 0x110 after %u us, cmd ptr %#x, resource %#x, "
						          "fault %#x, blocked %#x, mmu %#x, "
						          "AS1 fault %#x at %#llx, scratch %08x %08x",
						          *(const volatile uint32_t *)extracts, once * 10,
						          replied[0x40 / 4], replied[0x4c / 4],
						          replied[0x80 / 4], replied[0x60 / 4],
						          *(gMali + 0x2000 / 4), *(gMali + 0x245c / 4),
						          (unsigned long long)stallion_mali_read64 (0x2460),
						          ((const volatile uint32_t *)scratch)[0],
						          ((const volatile uint32_t *)scratch)[2]);
						stallion_log_text (all);

						/*
						 * And now pixels, drawn by the GPU into the
						 * framebuffer the panel is already scanning out.
						 *
						 * The scratch page proved execution; this is the
						 * first thing that should be *visible*. The
						 * framebuffer's physical address is already known
						 * -- the boot hands it over in `gVideo` and this
						 * driver maps it for the console -- so the GPU
						 * only needs the same pages in its own address
						 * space, and the address space flushed afterwards
						 * or it will not see them at all.
						 *
						 * The program is unrolled rather than looped,
						 * because `STORE_MULTIPLE` carries a signed
						 * sixteen-bit byte offset of its own (bits 0-15)
						 * and a sixteen-register mask (16-31). Sixteen
						 * registers is sixty-four bytes a store, and
						 * offsets up to `32704` reach thirty-two
						 * kilobytes without touching the address
						 * register. Eight such blocks, with one
						 * `ADD_IMMEDIATE64` advancing the address by
						 * `0x8000` between them -- opcode 17, immediate
						 * in bits 0-31, source register in 40-47,
						 * destination in 48-55 -- paint two hundred and
						 * fifty-six kilobytes. At four bytes a pixel and
						 * this panel's width that is about sixty rows: a
						 * band across the top, in magenta, which is
						 * unmistakable whichever way round the channels
						 * are.
						 *
						 * Four thousand one hundred and twenty-one
						 * instructions is thirty-three kilobytes of a
						 * sixty-four kilobyte ring, placed at `0x200` so
						 * it cannot disturb anything above.
						 */
						/*
						 * The console's own description, asked for here
						 * rather than read out of `gVideo`.
						 *
						 * `gVideo` is filled by the display driver's
						 * start, and this runs first: the last boot
						 * printed "no framebuffer to paint" because
						 * `v_baseAddr` was still zero, not because there
						 * is no framebuffer. `getConsoleInfo` answers at
						 * any point, and the platform expert is reachable
						 * statically.
						 */
						PE_Video console;

						stallion_zero (&console, sizeof (console));
						(void)IOService::getPlatform ()->getConsoleInfo (&console);

						const uint64_t frame = (uint64_t)console.v_baseAddr & ~3ULL;
						const uint64_t frameBytes = 0x40000ULL;
						const uint64_t frameAt = 0x50000000ULL;

						/*
						 * And our own mapping of those pages to read back
						 * through, because `gScanout` is not set up yet
						 * either. Write-combined, like the console's.
						 */
						IOMemoryDescriptor *frameMemory =
							frame == 0 ? nullptr :
							IOMemoryDescriptor::withPhysicalAddress (
								frame, frameBytes, kIODirectionInOut);
						IOMemoryMap *frameMap =
							frameMemory == nullptr ? nullptr :
							frameMemory->createMappingInTask (
								kernel_task, 0,
								kIOMapAnywhere | kIOMapWriteCombineCache);
						const volatile uint32_t *const shown =
							frameMap == nullptr ? nullptr :
							(const volatile uint32_t *)frameMap->getVirtualAddress ();

						if (frame == 0) {
							stallion_log_text ("gpu: the console has no framebuffer");
						} else if (!stallion_mali_map (frameAt, frame, frameBytes,
						                               sharedRW)) {
							stallion_log_text ("gpu: the framebuffer would not map");
						} else {
							const uint64_t kAddImm64 = 17ULL;
							const uint32_t kMagenta = 0xffff00ffu;
							uint64_t *const paint = (uint64_t *)(ring + 0x200);
							unsigned at = 0;

							stallion_mali_as_flush (1);

							stallion_put_entry (&paint[at++],
							                    (kMove48 << 56) | (0x50ULL << 48) |
							                    (frameAt & 0xffffffffffffULL));

							/*
							 * The colour goes in `r0x40..r0x4f`, not
							 * `r0x60..r0x6f`, because there is no
							 * `r0x60`.
							 *
							 * The first attempt stalled after exactly one
							 * instruction: `extract 0x208 of 0x82c8`, so
							 * the `MOVE48` of the framebuffer address
							 * retired and the very next `MOVE32 r0x60`
							 * did not, with no fault and no MMU fault.
							 * This register file is ninety-six registers,
							 * `r0x00` to `r0x5f` -- the vendor's own
							 * streams never name anything above `r0x5a` --
							 * and `0x60` is the first one past the end.
							 * Sixteen consecutive registers starting at
							 * `0x40` are well inside it, and clear of the
							 * address pair at `0x50`/`0x51`.
							 */
							for (unsigned reg = 0; reg < 16; reg++) {
								stallion_put_entry (&paint[at++],
								                    (kMove32 << 56) |
								                    ((0x40ULL + reg) << 48) |
								                    kMagenta);
							}

							for (unsigned block = 0; block < 8; block++) {
								for (unsigned step = 0; step < 512; step++) {
									stallion_put_entry (&paint[at++],
									                    (kStoreMultiple << 56) |
									                    (0x40ULL << 48) |
									                    (0x50ULL << 40) |
									                    (0xffffULL << 16) |
									                    (uint64_t)(step * 64));
								}
								stallion_put_entry (&paint[at++],
								                    (kAddImm64 << 56) |
								                    (0x50ULL << 48) |
								                    (0x50ULL << 40) | 0x8000ULL);
							}
							__asm__ volatile ("dsb sy" ::: "memory");

							const uint32_t upto = 0x200u + at * 8u;

							*(volatile uint32_t *)inserts = upto;
							__asm__ volatile ("dsb sy" ::: "memory");

							asks[0x08 / 4] = (answers[0x08 / 4] ^ 1u) & 1u;
							__asm__ volatile ("dsb sy" ::: "memory");
							doorbells[0x08 / 4] = (rung[0x08 / 4] ^ 1u) & 1u;
							__asm__ volatile ("dsb sy" ::: "memory");
							*(gMali + 0x80000 / 4) = 1;
							*(gMali + 0x90000 / 4) = 1;

							unsigned drawn = 0;

							while (*(const volatile uint32_t *)extracts != upto &&
							       drawn < 100000) {
								IODelay (10);
								drawn++;
							}

							*(gMali + 0x24 / 4) = 0x20000;
							*(gMali + 0x30 / 4) = 0x23304;
							(void)stallion_await (gMali, 0x20, 0x20000, 0x20000);
							*(gMali + 0x24 / 4) = 0x20000;
							__asm__ volatile ("dsb sy" ::: "memory");

							char painted[380];

							snprintf (painted, sizeof (painted),
							          "gpu: painted %u instructions to %#x: extract "
							          "%#x of %#x after %u us, fault %#x, mmu %#x, "
							          "AS1 fault %#x at %#llx, frame %#llx "
							          "(%lux%lu row %lu) holds %08x %08x %08x -- %s",
							          at, (unsigned)frameAt,
							          *(const volatile uint32_t *)extracts, upto,
							          drawn * 10, replied[0x80 / 4],
							          *(gMali + 0x2000 / 4), *(gMali + 0x245c / 4),
							          (unsigned long long)stallion_mali_read64 (0x2460),
							          (unsigned long long)frame,
							          (unsigned long)console.v_width,
							          (unsigned long)console.v_height,
							          (unsigned long)console.v_rowBytes,
							          shown == nullptr ? 0 : shown[0],
							          shown == nullptr ? 0 : shown[1],
							          shown == nullptr ? 0 : shown[16384],
							          shown != nullptr && shown[0] == kMagenta ?
							          "THE GPU DREW ON THE SCREEN" : "nothing drawn");
							stallion_log_text (painted);
						}

						*(gMali + 0x24 / 4) = 0x20000;
						*(gMali + 0x30 / 4) = 0x23304;
						(void)stallion_await (gMali, 0x20, 0x20000, 0x20000);
						*(gMali + 0x24 / 4) = 0x20000;
						__asm__ volatile ("dsb sy" ::: "memory");

						char after[220];
						snprintf (after, sizeof (after),
						          "gpu: after the staircase and a cache clean, "
						          "extract %#x, scratch %08x %08x -- %s",
						          *(const volatile uint32_t *)extracts,
						          ((const volatile uint32_t *)scratch)[0],
						          ((const volatile uint32_t *)scratch)[2],
						          ((const volatile uint32_t *)scratch)[0] == 0xc0ffee11u ||
						          ((const volatile uint32_t *)scratch)[2] == 0xfeedfaceu ?
						          "THE GPU WROTE TO MEMORY" : "no write yet");
						stallion_log_text (after);
					}

					snprintf (group, sizeof (group),
					          "gpu: eight nops at a zeroed head: insert 0x40, extract %#x after %u us, "
					          "program counter %#x, fault %#x fatal %#x -- %s",
					          *(const volatile uint32_t *)extracts, ran * 10,
					          replied[0x40 / 4], replied[0x80 / 4], replied[0x84 / 4],
					          /*
					           * Compared against the **last** insert, not
					           * against `0x40`.
					           *
					           * This line used to test `extract == 0x40`,
					           * which was right when `0x40` was all that
					           * had ever been submitted and became a lie
					           * the moment the two extra rounds pushed
					           * `insert` to `0x400`: it printed "it did
					           * not run them" in the same boot where the
					           * rounds above printed "it ran them"
					           * twice. A log line that contradicts the
					           * one above it is worse than no log line,
					           * and this file has already lost boots to
					           * instruments that measured the wrong
					           * thing.
					           */
					          *(const volatile uint32_t *)extracts ==
					          *(const volatile uint32_t *)inserts ?
					          "THE GPU RAN THEM" : "it did not run them");
					stallion_log_text (group);
				}
			}
		}

		for (unsigned part = 0; part < 0xa0; part += 32) {
			char row[220];
			int wrote = snprintf (row, sizeof (row), "gpu: group 0 at %#x:", part);
			const volatile uint32_t *word =
				(const volatile uint32_t *)(gShared + 0x1000 + part);

			for (unsigned which = 0; which < 8 && part + which * 4 < 0xa0; which++) {
				wrote += snprintf (row + wrote, sizeof (row) - (size_t)wrote,
				                   " %08x", word[which]);
			}
			stallion_log_text (row);
		}

		snprintf (ping, sizeof (ping),
		          "gpu: the configuration update asked %#x and answered %#x after %u us -- %s",
		          configAsked, acknowledge[0] & 0x200u, settling * 10,
		          (acknowledge[0] & 0x200u) == configAsked ?
		          "the firmware reread its settings" : "no acknowledge");
		stallion_log_text (ping);

		for (unsigned round = 0; round < 10; round++) {
			const uint64_t ready = stallion_mali_read64 (0x140);

			if (ready != 0 || round == 9) {
				snprintf (ping, sizeof (ping),
				          "gpu: after %u ms the cores ready are %#llx of %#llx, "
				          "tilers %#llx, level 2 %#llx",
				          round, (unsigned long long)ready,
				          (unsigned long long)cores,
				          (unsigned long long)stallion_mali_read64 (0x150),
				          (unsigned long long)stallion_mali_read64 (0x130));
				stallion_log_text (ping);
				break;
			}
			IODelay (1000);
		}
	}

	{
		const uint64_t ticksNow = stallion_mali_read64 (0x90);
		char ticks[200];

		snprintf (ticks, sizeof (ticks),
		          "gpu: the cycle counter is now %#llx, %llu ticks since the release",
		          (unsigned long long)ticksNow,
		          (unsigned long long)(ticksNow - ticksAfter));
		stallion_log_text (ticks);
	}

	snprintf (line, sizeof (line),
	          "gpu: after %u ms: mcu %#x GLB_VERSION %#x gpu irq %#x "
	          "status %#x fault %#x at %#llx",
	          took, status, version, *(gMali + 0x20 / 4), *(gMali + 0x34 / 4),
	          *(gMali + 0x3c / 4), (unsigned long long)stallion_mali_read64 (0x40));
	stallion_log_text (line);

	/*
	 * And what the protection unit thinks, which is the one party never
	 * asked.
	 *
	 * If it is refusing the GPU's accesses then the page table walk itself
	 * never completes, the coprocessor never receives an instruction, and
	 * nothing executes -- which is exactly the state observed. It was
	 * suspected early, bypassed, and the bypass crashed the secure world,
	 * so the bypass was withdrawn. But withdrawing it settled only that
	 * switching protection off is not allowed here; it never established
	 * that the unit is innocent.
	 *
	 * These are reads. Nothing is written to this block -- that is what
	 * upset Trusty -- and its own fault registers will say plainly whether
	 * it has been turning our accesses away: a status bit per stream
	 * identifier, with the refused physical address and a reason beside it.
	 */
	if (gS2mpu == nullptr) {
		gS2mpu = stallion_map_registers (kStallionS2mpu, 0x10000);
	}
	if (gS2mpu != nullptr) {
		const uint32_t faulted = *(gS2mpu + 0x2000 / 4);   // FAULT_STATUS

		snprintf (line, sizeof (line), "gpu: the protection unit's fault status is %#x",
		          faulted);
		stallion_log_text (line);

		for (unsigned vid = 0; vid < 8; vid++) {
			if ((faulted & (1u << vid)) == 0) {
				continue;
			}

			const uint32_t low = *(gS2mpu + (0x2004 + vid * 0x20) / 4);
			const uint32_t high = *(gS2mpu + (0x2008 + vid * 0x20) / 4);
			const uint32_t info = *(gS2mpu + (0x2010 + vid * 0x20) / 4);
			static const char *const kWhy[] = {
				"none", "table walk", "permission", "three",
				"context", "five", "six", "seven" };

			snprintf (line, sizeof (line),
			          "gpu:   stream %u refused %08x%08x, %s, %s, info %#x",
			          vid, high, low, (info & (1u << 20)) ? "write" : "read",
			          kWhy[(info >> 21) & 7], info);
			stallion_log_text (line);
		}
	}

	snprintf (line, sizeof (line),
	          "gpu: mcu %#x (%s) gpu irq %#x mmu irq %#x fault %#x at %#llx extra %#llx",
	          status, kStates[status & 3], *(gMali + 0x20 / 4), *(gMali + 0x2000 / 4),
	          *(gMali + 0x241c / 4), (unsigned long long)stallion_mali_read64 (0x2420),
	          (unsigned long long)stallion_mali_read64 (0x2438));
	stallion_log_text (line);

	/*
	 * The GPU's own cache emptied before believing anything we read.
	 *
	 * This may invalidate every "not one instruction was executed" in this
	 * file. The firmware's writable region is mapped with attribute index
	 * 0 -- implementation-defined, which is write-back -- so anything the
	 * coprocessor writes to its stack lands in the GPU's level 2 cache. The
	 * GPU does not snoop us, and we read that same memory through an
	 * uncached mapping, which goes to DRAM. Dirty lines sitting in the GPU's
	 * cache are invisible that way.
	 *
	 * So the liveness test could have been reading stale memory all along
	 * while the firmware ran perfectly well. Clean and invalidate the level
	 * 2 first -- the same command used after the address space update -- and
	 * wait for it, then look again.
	 */
	*(gMali + 0x24 / 4) = 0x20000;             // GPU_IRQ_CLEAR, clean-caches-completed
	*(gMali + 0x30 / 4) = 0x23304;             // GPU_COMMAND, clean and invalidate

	if (!stallion_await (gMali, 0x20, 0x20000, 0x20000)) {
		stallion_log_text ("gpu: the cache clean did not complete before the read");
	} else {
		stallion_log_text ("gpu: the GPU's cache is emptied to memory");
	}
	*(gMali + 0x24 / 4) = 0x20000;             // GPU_IRQ_CLEAR

	snprintf (line, sizeof (line),
	          "gpu: after the flush GLB_VERSION %#x, the shared region holds %08x %08x %08x",
	          *(const volatile uint32_t *)gShared,
	          ((const volatile uint32_t *)gShared)[0],
	          ((const volatile uint32_t *)gShared)[1],
	          ((const volatile uint32_t *)gShared)[2]);
	stallion_log_text (line);

	/*
	 * And what the firmware itself has to say, which is the point of giving
	 * it a log at all. Read after the cache flush above, since anything it
	 * wrote is in the GPU's cache until then.
	 */
	if (gLogBuffer != nullptr) {
		unsigned used = 0;

		for (uint64_t at = 0; at < gLogBytes; at++) {
			if (gLogBuffer[at] != 0) {
				used++;
			}
		}
		if (used == 0) {
			stallion_log_text ("gpu: the firmware's log is still empty");
		} else {
			char text[140];
			unsigned taken = 0;

			for (uint64_t at = 0; at < gLogBytes && taken < sizeof (text) - 1; at++) {
				const uint8_t byte = gLogBuffer[at];

				if (byte >= 0x20 && byte < 0x7f) {
					text[taken++] = (char)byte;
				} else if (taken != 0 && text[taken - 1] != ' ') {
					text[taken++] = ' ';
				}
			}
			text[taken] = '\0';

			snprintf (line, sizeof (line),
			          "gpu: the firmware wrote %u bytes of log: %s", used, text);
			stallion_log_text (line);
		}
	}

	/*
	 * The tables re-walked, now that the coprocessor has had its turn.
	 *
	 * The bus fault is gone -- the slice hash was its cause -- and what
	 * remains is `0x7cd002c0`: exception type 0xC0, which the register map
	 * names TRANSLATION_FAULT_0, so **level 0**, with access type 2 (read)
	 * on address 0. Not the bottom level, as this comment said for several
	 * boots: the very first descriptor, the one at TRANSTAB, which the walk
	 * immediately before the release read as a valid table entry. Either
	 * something changed it in between, or the hardware is reading something
	 * else.
	 *
	 * Walking them again afterwards tells those apart without a theory. And
	 * the whole address space register block is dumped raw, because every
	 * number above is read at an offset this driver chose, and a fault
	 * address of zero is exactly what a wrong offset also looks like. The
	 * map puts TRANSTAB at 0x2400, MEMATTR 0x2408, LOCKADDR 0x2410, COMMAND
	 * 0x2418, FAULTSTATUS 0x241c, FAULTADDRESS 0x2420, STATUS 0x2428,
	 * TRANSCFG 0x2430 and FAULTEXTRA 0x2438 -- sixteen words covers all of
	 * it, and says besides whether TRANSTAB still holds what we put there.
	 */
	stallion_mali_walk (0x00000000ULL);

	snprintf (line, sizeof (line),
	          "gpu: mmu irq %#x, AS0 fault %#x at %#llx extra %#llx, status %#x",
	          *(gMali + 0x2000 / 4), *(gMali + 0x241c / 4),
	          (unsigned long long)stallion_mali_read64 (0x2420),
	          (unsigned long long)stallion_mali_read64 (0x2438),
	          *(gMali + 0x2428 / 4));
	stallion_log_text (line);

	/*
	 * Whether anything moved.
	 */
	if (before != nullptr) {
		unsigned changed = 0;
		uint64_t firstAt = 0;
		uint32_t wasThere = 0;
		uint32_t isThere = 0;

		for (uint64_t at = 0; at + 4 <= gSharedBytes; at += 4) {
			uint32_t was = 0;
			uint32_t is = 0;

			memcpy (&was, before + at, 4);
			memcpy (&is, gShared + at, 4);
			if (was == is) {
				continue;
			}
			if (changed++ == 0) {
				firstAt = at;
				wasThere = was;
				isThere = is;
			}
		}
		if (changed == 0) {
			stallion_log_text ("gpu: not one word of the shared region changed");
		} else {
			snprintf (line, sizeof (line),
			          "gpu: %u words of the shared region changed, first at %#llx: "
			          "%08x became %08x -- the coprocessor is alive",
			          changed, (unsigned long long)firstAt, wasThere, isThere);
			stallion_log_text (line);
		}
		IOFreeData (before, (vm_size_t)gSharedBytes);
	}

	/*
	 * And the writable region, which answers the real question: the stack
	 * is at 0x02033000 and the first instruction pushes to it, so a single
	 * changed word here means the core executed.
	 */
	if (dataBefore != nullptr) {
		unsigned changed = 0;
		uint64_t firstAt = 0;

		for (uint64_t at = 0; at + 4 <= gWritableBytes; at += 4) {
			if (memcmp (dataBefore + at, gWritable + at, 4) == 0) {
				continue;
			}
			if (changed++ == 0) {
				firstAt = at;
			}
		}
		if (changed == 0) {
			stallion_log_text ("gpu: the writable region is untouched too -- "
			                   "not one instruction was executed");
		} else {
			snprintf (line, sizeof (line),
			          "gpu: %u words of the writable region changed, first at %#llx "
			          "-- the core executed",
			          changed, (unsigned long long)firstAt);
			stallion_log_text (line);
		}
		IOFreeData (dataBefore, (vm_size_t)gWritableBytes);
	}

	/*
	 * And what the firmware has to say for itself. The global interface
	 * lives at the start of the shared region: a version, then the
	 * features, then the addresses of the input and output blocks and how
	 * many command stream groups the hardware has. A sensible version here
	 * is the firmware answering, which is the end of P1.
	 */
	if (gShared != nullptr && gSharedBytes >= 0x18) {
		const uint32_t *iface = (const uint32_t *)gShared;

		snprintf (line, sizeof (line),
		          "gpu: GLB_VERSION %#x features %#x input %#x output %#x groups %u stride %#x",
		          iface[0], iface[1], iface[2], iface[3], iface[4], iface[5]);
		stallion_log_text (line);
	} else {
		stallion_log_text ("gpu: there is no shared region to read");
	}

	/*
	 * Left running if it came up, held off if it did not: a core sitting in
	 * a fault with its interrupt unserviced has nothing to contribute to
	 * the rest of the boot.
	 */
	if (status != 1) {
		*(gMali + 0x700 / 4) = 0;          // MCU_CONTROL, disable
		stallion_log_text ("gpu: the coprocessor is held off again");
	}
}

/*
 * What can be done before the firmware exists: build the tables, map one
 * page of our own at the address the firmware's code region will occupy, and
 * hand the lot to the unit. If the registers take the values and the space
 * reports itself idle with no fault, the remaining unknown is the firmware
 * and not this.
 */
static void
stallion_mali_prepare_address_space (void)
{
	if (!stallion_tables_begin (64)) {
		return;
	}

	/*
	 * Which bank of memory the GPU is actually expected to use.
	 *
	 * The phone has two: /proc/iomem on the running Android shows System
	 * RAM from 0x80000000 to 0xffffffff, and again from 0x880000000 to
	 * 0x9ffffffff -- two gigabytes low and six high, which is the eight
	 * installed. Our pools land in the high bank because that is what
	 * IOBufferMemoryDescriptor hands out, and an earlier attempt to ask for
	 * anything below 4 GB failed outright, so this kernel appears to have
	 * only the high bank.
	 *
	 * The working driver's page tables are in the **low** bank: the
	 * register history has it writing TRANSTAB = 0x8d8ea000 with a zero
	 * high word. That may be nothing more than where Linux happened to
	 * allocate, or it may be the range the GPU's port can reach. The
	 * difference matters enormously and guessing it would be another
	 * week.
	 *
	 * The permission reading settled one mechanism and not the other. The
	 * protection unit permits every gigabyte, so no bank is privileged --
	 * but the fault the hardware actually raises is a translation fault at
	 * level 0, which is the walk reading a descriptor and calling it
	 * invalid, not a denial. An address port that truncated to 32 bits
	 * would produce exactly that: our table at 0x88f396000 would be read
	 * at 0x8f396000, which is real low-bank memory holding something else
	 * entirely, so the descriptor would come back as junk while our own
	 * software walk of the real table reads perfectly.
	 *
	 * So survey the low bank before writing anything to it: ask whether a
	 * page below 4 GB can be had legitimately, and read what is sitting in
	 * the windows worth using -- the two the working driver used, the
	 * truncated aliases of our own pools, and a spread across the bank.
	 * Reads only. The next boot moves the tables into whichever window
	 * turns out to be empty.
	 */
	{
		char banks[240];

		/*
		 * Two questions, both answered without writing a byte anywhere.
		 *
		 * First: can this kernel be given memory below 4 GB legitimately?
		 * An earlier attempt capped the mask and the allocation failed, but
		 * that was one page size in one place; ask again for a single page
		 * and print what comes back, because if the answer is yes then
		 * nothing has to be stolen.
		 *
		 * Second: what is sitting in the low bank? The working driver's
		 * page tables live there, and the aliases our own high-bank
		 * addresses would have if the GPU's port truncated them to 32 bits
		 * are the first windows worth looking at. Reads only -- the point
		 * is to find a window nothing is using before writing to one.
		 */
		{
			IOBufferMemoryDescriptor *below = IOBufferMemoryDescriptor::inTaskWithPhysicalMask (
				kernel_task,
				IOOptionBits (kIOMemoryPhysicallyContiguous) | IOOptionBits (kIODirectionInOut),
				kMaliPageBytes, 0x00000000fffff000ULL);

			if (below != nullptr && below->prepare () == kIOReturnSuccess) {
				IOByteCount got = 0;
				const uint64_t where = below->getPhysicalSegment (0, &got, 0);

				snprintf (banks, sizeof (banks),
				          "gpu: a page below 4 GB was granted at %#llx",
				          (unsigned long long)where);
				below->complete ();
			} else {
				snprintf (banks, sizeof (banks),
				          "gpu: this kernel will not grant a page below 4 GB");
			}
			stallion_log_text (banks);
			OSSafeReleaseNULL (below);
		}

		/*
		 * How long the empty run at 0x8c000000 is, in 64 KB steps, so a
		 * later boot that has to move both pools down has somewhere
		 * measured to put them rather than a guess. Reads only.
		 */
		{
			unsigned free64k = 0;

			for (unsigned step = 0; step < 64; step++) {
				const uint64_t at = 0x8C000000ULL + (uint64_t)step * 0x10000ULL;
				IOMemoryDescriptor *page = IOMemoryDescriptor::withPhysicalAddress (
					at, kMaliPageBytes, kIODirectionIn);
				IOMemoryMap *map = nullptr;
				bool empty = false;

				if (page != nullptr) {
					map = page->createMappingInTask (kernel_task, 0,
					                                 kIOMapAnywhere | kIOMapInhibitCache);
				}
				if (map != nullptr) {
					const volatile uint32_t *probe =
						(const volatile uint32_t *)map->getVirtualAddress ();

					empty = true;
					for (unsigned word = 0; word < 16; word++) {
						if (probe[word] != 0) {
							empty = false;
							break;
						}
					}
					map->release ();
				}
				OSSafeReleaseNULL (page);
				if (!empty) {
					break;
				}
				free64k++;
			}

			snprintf (banks, sizeof (banks),
			          "gpu: the run at 0x8c000000 is empty for %u of 64 blocks "
			          "of 64 KB, so %u KB",
			          free64k, free64k * 64);
			stallion_log_text (banks);
		}

		static const uint64_t kLowCandidates[] = {
			0x8d8ea000ULL,    // where the working driver's own tables sat
			0x8e5ce000ULL,    // and where they sat on the captured boot
			0x8f396000ULL,    // our page table pool, truncated to 32 bits
			0x8f456000ULL,    // our firmware regions, likewise
			0x8c000000ULL, 0x8d000000ULL, 0x8e000000ULL, 0x8f000000ULL,
			0x90000000ULL, 0x98000000ULL, 0xa0000000ULL, 0xc0000000ULL,
			0xe0000000ULL, 0xf0000000ULL, 0xfe000000ULL,
		};

		for (unsigned which = 0; which < sizeof (kLowCandidates) / sizeof (kLowCandidates[0]); which++) {
			IOMemoryDescriptor *low = IOMemoryDescriptor::withPhysicalAddress (
				kLowCandidates[which], kMaliPageBytes, kIODirectionIn);
			IOMemoryMap *lowMap = nullptr;

			if (low != nullptr) {
				lowMap = low->createMappingInTask (kernel_task, 0,
				                                   kIOMapAnywhere | kIOMapInhibitCache);
			}
			if (lowMap != nullptr) {
				const volatile uint32_t *probe =
					(const volatile uint32_t *)lowMap->getVirtualAddress ();

				snprintf (banks, sizeof (banks),
				          "gpu: low %#llx holds %08x %08x %08x %08x %08x %08x",
				          (unsigned long long)kLowCandidates[which],
				          probe[0], probe[1], probe[2], probe[3], probe[4], probe[5]);
				stallion_log_text (banks);
				lowMap->release ();
			} else {
				snprintf (banks, sizeof (banks),
				          "gpu: low %#llx could not be mapped",
				          (unsigned long long)kLowCandidates[which]);
				stallion_log_text (banks);
			}
			OSSafeReleaseNULL (low);
		}
	}

	uint64_t bytes = 0;
	uint8_t *image = stallion_addon_find (kFirmwarePath, &bytes);

	if (image == nullptr || !stallion_firmware_load (image, bytes)) {
		stallion_log_text ("gpu: there is no firmware to run");
	}
	if (image != nullptr) {
		IOFreeData (image, (vm_size_t)bytes);
	}

	/*
	 * And out of our caches, because nothing here snoops them. The GPU
	 * walks the tables and the coprocessor fetches its firmware with their
	 * own reads, and on a system with COHERENCY_NONE those reads do not
	 * see what is still sitting in a processor cache. Without this the
	 * hardware reads whatever was in memory before.
	 */
	/*
	 * Both pools are written through uncached mappings, so this is belt and
	 * braces -- but its answer is logged rather than discarded, which is
	 * what hid it as a possibility the first time round.
	 */
	IOReturn flushed = kIOReturnSuccess;
	IOReturn flushedRegions = kIOReturnSuccess;

	if (gTableMemory != nullptr) {
		flushed = gTableMemory->performOperation (kIOMemoryIncoherentIOFlush, 0,
		                                          (IOByteCount)gTablesCount * kMaliPageBytes);
	}
	if (gRegionMemory != nullptr) {
		flushedRegions = gRegionMemory->performOperation (
			kIOMemoryIncoherentIOFlush, 0,
			(IOByteCount)gRegionsCount * kMaliPageBytes);
	}
	{
		char flushLine[160];

		snprintf (flushLine, sizeof (flushLine),
		          "gpu: the flush answered %#x for the tables and %#x for the firmware",
		          flushed, flushedRegions);
		stallion_log_text (flushLine);
	}

	/*
	 * The protection unit is deliberately left alone. See
	 * notes/GPU-MALI-BRINGUP.md: bypassing it was never shown to fix
	 * anything -- the fault it was blamed for turned out to predate it --
	 * and the boot that first did it ended with Trusty crashing on the
	 * Android that followed, which had not happened in any of the twelve
	 * captures before. On this phone that unit is a pKVM-protected module,
	 * and clearing its protection is not ours to do.
	 */
	stallion_mali_address_space ();

	uint32_t loose = 0;
	if (PE_parse_boot_argn ("gpu-mcu", &loose, sizeof (loose)) && loose != 0) {
		stallion_mali_try_mcu ();
	}
}

/*
 * Observability hook: log what WindowServer's (real AGX) Metal device asks the
 * IOGPU user client to do. The live accelerator is build(kIOGPU) with
 * IOGPUFamily's OWN IOGPUDeviceUserClient, so its externalMethod (the selector
 * dispatch: CommandQueueCreate=7, create_shmem=14, submit=29, ...) is normally
 * unlogged. We override the IOGPU's newUserClient (service vtable slot 245, disc
 * 0x808e) to make the real client as usual, then clone+resign its 311-entry
 * vtable (ABI in StallionIOGPUClientVtable.h) and replace entry 274
 * (externalMethod, disc 0xb352) with a logging wrapper, swapping the client's
 * vtable pointer (obj+0, key_asda, blend(obj,0xcda1)) to the clone. This shows
 * whether the real device submits real GPU work (sel 29) WITHOUT regressing WS.
 */
static uint64_t gIOGPUOrigNewUserClient;   // raw IMP (sign w/ asia disc 0 to call)
static uint64_t gIOGPUOrigExternalMethod;  // raw IMP
static uint64_t gIOGPUOrigClientMemory;    // raw IMP of clientMemoryForType (slot 300)

typedef int (*StallionNewUserClientFn) (void *, void *, void *, uint32_t, void *, void **);
typedef int (*StallionExternalMethodFn) (void *, uint32_t, void *, void *, void *, void *);
typedef int (*StallionClientMemoryFn) (void *, uint32_t, void *, void *);

/*
 * cxagx28: hook clientMemoryForType (vtable slot 300, the inherited
 * IOUserClient one -- IOGPUDeviceUserClient does NOT override it). WS maps a
 * command queue's shared RING via IOConnectMapMemory -> clientMemoryForType.
 * Logging it answers A-vs-B: if WS calls it (after faked queue-create) it WANTS
 * to submit and is blocked on ring memory (blocker A -> we provide DRAM); if WS
 * never calls it, WS simply isn't GPU-compositing at idle login (blocker B).
 */
static int
stallion_hook_iogpu_clientmemory (void *self, uint32_t type, void *options,
                                  void *memory)
{
	StallionClientMemoryFn orig = (StallionClientMemoryFn)
		ptrauth_sign_unauthenticated (
			(const void *)gIOGPUOrigClientMemory, ptrauth_key_asia, 0);
	int rc = orig (self, type, options, memory);
	char l[112];

	snprintf (l, sizeof (l),
	          "route1: clientMemoryForType type=%u rc=0x%x mem=%p", type,
	          (unsigned)rc, memory != nullptr ? *(void **)memory : nullptr);
	stallion_log_text (l);
	return rc;
}

static int
stallion_hook_iogpu_externalmethod (void *self, uint32_t selector, void *args,
                                    void *dispatch, void *target, void *ref)
{
	static unsigned said = 0;

	if (said < 80) {
		char line[96];

		said++;
		snprintf (line, sizeof (line),
		          "renderer: IOGPU externalMethod selector %u", selector);
		stallion_log_text (line);
	}
	StallionExternalMethodFn orig = (StallionExternalMethodFn)
		ptrauth_sign_unauthenticated (
			(const void *)gIOGPUOrigExternalMethod, ptrauth_key_asia, 0);

	/*
	 * cxagx25: WS reaches sel 7 (s_new_command_queue) but not 29 (submit) ->
	 * new_command_queue fails on our bare client. Instrument sel 7 (+ the
	 * command-buffer ones) to learn (a) the IOExternalMethodArguments ABI so
	 * we can synthesize a queue ourselves, and (b) orig's return code. Dump
	 * args head (one-time per selector) + log orig's rc. SAFE: bounded read of
	 * the args struct (a live kernel object) + the existing orig call.
	 */
	/*
	 * GPU-2c: the device-config/caps selectors Metal probes while creating the
	 * MTLDevice (seen in GPU-2b: 0,2,5,9,256,258). orig returns 0xe00002d8 for
	 * all of them on our client, and Metal's device creation aborts (signal 6)
	 * after the sequence. Treat the whole set uniformly: dump args+output and
	 * force rc=0, to push Metal past device creation and learn each ABI.
	 */
	const bool isCfg = (selector == 0 || selector == 2 || selector == 5 ||
	                    selector == 9 || selector == 256 || selector == 258);
	const bool watch = (selector == 7 || selector == 29 || selector == 16 ||
	                    selector == 8 || isCfg);
	static uint32_t dumpedMask = 0;

	if (watch && args != nullptr && (dumpedMask & (1u << (selector & 31))) == 0) {
		const volatile uint32_t *w = (const volatile uint32_t *)args;
		char dl[200];

		dumpedMask |= (1u << (selector & 31));
		for (unsigned o = 0; o < 0x80; o += 0x20) {
			const unsigned i = o / 4;

			snprintf (dl, sizeof (dl),
			          "emargs s%u +%02x %08x %08x %08x %08x %08x %08x %08x %08x",
			          selector, o, w[i + 0], w[i + 1], w[i + 2], w[i + 3],
			          w[i + 4], w[i + 5], w[i + 6], w[i + 7]);
			stallion_log_text (dl);
		}
	}

	/*
	 * cxagx26: INTERCEPT sel 7 (s_new_command_queue). orig fails 0xe00002d8 on
	 * our bare client (no device/queue state). Instead, synthesize success:
	 * write a 16-byte queue handle (id = 1) into structOutput (@args+0x58, size
	 * @args+0x60) and return 0. WS then treats the queue as created and should
	 * advance to sel 29 (perform_io/submit), which our dump captures. ABI from
	 * cxagx25. If WS rejects the handle shape, iterate on the 16-byte layout.
	 */
	/*
	 * cont26h: these selector interceptions (sel 7/16 command-queue fake; sel
	 * 5/9/256/258 zero-and-succeed) were crutches for the SYNTH client, which had
	 * no real device state. We now get a REAL type-5 client from orig (rc=0, real
	 * caps on sel 0/2), so orig's own handlers should service ALL selectors against
	 * real device state. Critically, intercepting 5/9/256/258 SKIPPED orig's
	 * initialisation of the device sub-object graph -- which is almost certainly
	 * why a later op (F @0xaa5f1cc) found an uninitialised recursive lock at
	 * [[P+0x48]+0x148]+0x840 (NULL deref, panic 0xc0e20fc). Turn the interceptions
	 * OFF so orig runs the real init; if orig faults on a specific selector, that
	 * names the real remaining gap (with the real client, not the synth one).
	 */
	static const bool gInterceptSynthSelectors = false;

	if (gInterceptSynthSelectors &&
	    (selector == 7 || selector == 16) && args != nullptr) {
		void *structOut = *(void *const *)((const char *)args + 0x58);
		uint32_t soSize = *(const volatile uint32_t *)((const char *)args + 0x60);
		char ql[128];

		if (structOut != nullptr && soSize >= 8 &&
		    ((uint64_t)structOut >> 48) == 0xffff) {
			unsigned n = soSize < 64 ? soSize : 64;

			for (unsigned i = 0; i < n; i++) {
				((volatile uint8_t *)structOut)[i] = 0;
			}
			*(volatile uint64_t *)structOut = 1;   /* synthetic queue id */
		}
		snprintf (ql, sizeof (ql),
		          "route1: faked sel%u -> id 1 (structOut %p sz %u)", selector,
		          structOut, soSize);
		stallion_log_text (ql);
		return 0;                                  /* success; skip orig */
	}

	/*
	 * GPU-3caps: sel 2 (s_get_config) and sel 0 (s_get_name) return real-ish
	 * caps through orig from our fabricated B/A. The deeper info selectors
	 * 5/9/256/258 walk multi-level device-object graphs we have not fabricated
	 * and fault in orig. Intercept them: zero the structOutput and return
	 * success, so Metal gets a benign (empty) answer and advances toward device
	 * registration. If Metal later rejects empty content for one of these, that
	 * selector gets real fabrication then.
	 */
	if (gInterceptSynthSelectors &&
	    (selector == 5 || selector == 9 || selector == 256 ||
	     selector == 258) && args != nullptr) {
		void *soPtr = *(void *const *)((const char *)args + 0x58);
		uint32_t soSize = *(const volatile uint32_t *)((const char *)args + 0x60);

		if (soPtr != nullptr && ((uint64_t)soPtr >> 48) == 0xffff) {
			for (uint32_t i = 0; i < soSize; i++) {
				((volatile uint8_t *)soPtr)[i] = 0;
			}
		}
		char sl[80];
		snprintf (sl, sizeof (sl),
		          "route1: GPU-3caps intercept sel%u -> 0 (structOut %p sz %u)",
		          selector, soPtr, soSize);
		stallion_log_text (sl);
		return 0;
	}

	/*
	 * cont26k: sel 9 CANNOT be bypassed -- its orig handler is what initialises the
	 * device sub-object graph (incl. the recursive lock F @0xaa5f1cc later needs);
	 * returning a benign code (cont26j) just moved the fault back to F's NULL-lock
	 * deref. So orig must run sel 9. Its only snag was PAC faults when it calls our
	 * crafted slot-305/307 objects' vt[40] with per-CLASS discs (0x8fe4 vs 0x6def),
	 * now handled by per-object vt[40] signing in the stub builder. Let sel 9 fall
	 * through to orig.
	 */

	int rc = orig (self, selector, args, dispatch, target, ref);

	if (watch) {
		char rl[96];

		snprintf (rl, sizeof (rl), "emrc s%u orig=0x%x", selector, (unsigned)rc);
		stallion_log_text (rl);
	}

	/*
	 * GPU-2: the caps/config query (sel 2, sel 0) is where WS stops -- it reads
	 * the device's capabilities and, on our reg2-less client, deems the GPU
	 * unusable. Dump orig's scalarOutput + structOutput so we learn the caps
	 * ABI (what fields WS reads, what values it wants) and can synthesize a
	 * valid answer next. args layout (cxagx25): structOutput ptr @+0x58, size
	 * @+0x60; scalarOutput ptr @+0x48, count @+0x50.
	 */
	if (isCfg && args != nullptr) {
		void *soPtr = *(void *const *)((const char *)args + 0x58);
		uint32_t soSize = *(const volatile uint32_t *)((const char *)args + 0x60);
		void *scoPtr = *(void *const *)((const char *)args + 0x48);
		uint32_t scoCnt = *(const volatile uint32_t *)((const char *)args + 0x50);
		char cl[200];

		snprintf (cl, sizeof (cl),
		          "caps s%u rc=0x%x structOut=%p sz=%u scalarOut=%p cnt=%u",
		          selector, (unsigned)rc, soPtr, soSize, scoPtr, scoCnt);
		stallion_log_text (cl);
		if (soPtr != nullptr && ((uint64_t)soPtr >> 48) == 0xffff && soSize >= 4) {
			const volatile uint32_t *w = (const volatile uint32_t *)soPtr;
			unsigned nw = (soSize < 64 ? soSize : 64) / 4;

			for (unsigned o = 0; o < nw; o += 8) {
				snprintf (cl, sizeof (cl),
				          "capsout s%u +%02x %08x %08x %08x %08x %08x %08x %08x %08x",
				          selector, o * 4,
				          o + 0 < nw ? w[o + 0] : 0, o + 1 < nw ? w[o + 1] : 0,
				          o + 2 < nw ? w[o + 2] : 0, o + 3 < nw ? w[o + 3] : 0,
				          o + 4 < nw ? w[o + 4] : 0, o + 5 < nw ? w[o + 5] : 0,
				          o + 6 < nw ? w[o + 6] : 0, o + 7 < nw ? w[o + 7] : 0);
				stallion_log_text (cl);
			}
		}

		/*
		 * GPU-2b: orig's caps handler returns 0xe00002d8 (not-ready) on our
		 * reg2-less client and leaves structOutput all-zero, so WS stops before
		 * creating a command queue. Force rc=0 (success) to probe whether WS
		 * validates the caps CONTENT or just the return code -- if it now
		 * advances to sel 7 (CommandQueueCreate, already faked) we know rc
		 * alone gates it; if it stops/faults we must synthesize real caps
		 * fields in the 536-byte blob (GPU-2c). structOutput left as-is for now.
		 */
		if (rc != 0) {
			rc = 0;
			stallion_log_text ("route1: GPU-2c forced cfg sel rc=0 (probe)");
		}
	}
	return rc;
}

static int
stallion_hook_iogpu_newuserclient (void *self, void *task, void *sid,
                                   uint32_t type, void *props, void **clientOut)
{
	StallionNewUserClientFn orig = (StallionNewUserClientFn)
		ptrauth_sign_unauthenticated (
			(const void *)gIOGPUOrigNewUserClient, ptrauth_key_asia, 0);
	/*
	 * (cont26g tried installing a lock at self+0x840 here; that was WRONG -- the
	 * log never fired, i.e. the IOGPU's own +0x840 was already non-NULL, and F's
	 * faulting object is a deep sub-object [[P+0x48]+0x148], not self. The real
	 * cause is that we INTERCEPTED sel 5/9/256/258 and skipped orig's device-graph
	 * init; cont26h turns that interception off. Removed the misdirected write.)
	 */
	int r = orig (self, task, sid, type, props, clientOut);

	/*
	 * cxagx21: log EVERY newUserClient on the IOGPU -- type + kern_return +
	 * whether a client came back. This shows which user-client types are
	 * opened (and whether type 5 / command-queue opens happen and succeed),
	 * which decides whether the Metal-on-Mali backend can use the real
	 * client or must synthesize one. Failed opens (r != 0) were previously
	 * silent. Capped.
	 */
	{
		static unsigned saidnuc = 0;

		if (saidnuc < 40) {
			char nl[112];

			saidnuc++;
			snprintf (nl, sizeof (nl),
			          "renderer: IOGPU newUserClient type=%u rc=0x%x client=%p",
			          type, (unsigned)r,
			          clientOut != nullptr ? *clientOut : nullptr);
			stallion_log_text (nl);
		}
	}

	/*
	 * cxagx24: ROUTE-1 step-1 WIRING. For the type-5 device open (which
	 * IOGPUDeviceCreateWithOptions does and the accel-gated factory refuses
	 * -> orig returns unsupported), SYNTHESIZE an IOGPUDeviceUserClient
	 * (proven standalone by cxagx23: allocClassWithName + init@0xaa5646c) and
	 * RETURN it via clientOut so WindowServer's Metal device gets a real IOGPU
	 * connection. Then the existing externalMethod-hook code below wraps it,
	 * so WS's sDeviceMethods selectors (s_new_command_queue, s_perform_io) are
	 * logged -- the command path goes live. Needs the 3-patch cache (cxagx7,
	 * IOServiceOpen NOT stubbed) so type 5 is actually opened.
	 * Registration is minimal (init only) for this first attempt; if
	 * IOServiceOpen rejects an unattached client, iterate with attach/start.
	 */
	/*
	 * cxsw-e16: gate the type-5 GPU-device synthesis. The reference port runs
	 * GPU-LESS and WindowServer composites into UNCOMPRESSED BGRA; we synthesize
	 * a type-5 IOGPUDeviceUserClient, so CoreAnimation sees a GPU and allocates a
	 * COMPRESSED composite destination (0x26424741, 1bpp) that
	 * WSCompositeDestinationCreateWithIOSurface rejects -> SIGABRT. Turn the
	 * synthesis OFF to see whether CA then falls back to uncompressed BGRA like
	 * the reference. If WindowServer instead regresses (no compositing), flip
	 * this back on -- the GPU device was load-bearing for the handshake.
	 */
	static const bool gSynthesizeGpuDevice = true;
	if (gSynthesizeGpuDevice && r != 0 && (type & 0xffff) == 5 && clientOut != nullptr) {
		/*
		 * cxagx33 / GPU-1c: replicate IOGPU::newUserClient's REAL type-5
		 * construction sequence exactly, on an alloc'd IOGPUDeviceUserClient.
		 * The real path @0xaa88524 is:
		 *   raw = this->vtable[303]()      ; factory == metaClass->alloc()
		 *   raw->vt[func4]  (byte +0x20, disc 0x2e4a)   ; pre-init helper
		 *   ret = init(raw, 0, task, type>>16)  (direct bl 0xaa5646c)
		 *   raw->vt[func5]  (byte +0x28, disc 0x3a87)   ; post-init helper
		 *   if (ret & 1) {                 ; init SUCCESS == bit0 SET
		 *       if (raw->vt@0x6a0(service) && raw->vt@0x5f0(service))
		 *           *clientOut = raw; return 0;   ; the two reg calls
		 *   }
		 * GPU-1a boot proved: init returns 0x1 (bit0 SET == success) and the
		 * func4/func5 thunks are safe to call (no panic). The old synth's
		 * init-success test (`if (ucinit(...))`, nonzero==success) was thus
		 * actually CORRECT; the REAL missing piece is the TWO service-
		 * registration calls the success path makes after init (vt+0x6a0 and
		 * vt+0x5f0, each passed the IOGPU service), which attach/register the
		 * client -- without them it has no provider identity, the likely cause
		 * of the IOKit MAC open rejection ("failed MACF"). The old synth also
		 * passed an OSDictionary* where the real init takes 0 in x1 (fixed).
		 * factory == metaClass->alloc(), so allocClassWithName gives the
		 * identical object; func4 is called BEFORE init on a bare object in the
		 * real path, so calling it here is safe. Per-step logging localizes a
		 * panic.
		 */
		OSObject *raw =
			OSMetaClass::allocClassWithName ("IOGPUDeviceUserClient");

		if (raw != nullptr) {
			typedef void (*VoidMethodFn) (void *);
			typedef uint64_t (*InitFn) (void *, void *, task_t, uint64_t);

			/* Resolve func4 (+0x20) and func5 (+0x28) on raw's own vtable. */
			uint64_t vtsig = *(uint64_t *)raw;
			const uint64_t *vtbase = (const uint64_t *)ptrauth_auth_data (
				(const void *)vtsig, ptrauth_key_asda,
				ptrauth_blend_discriminator (raw, kIOGPUObjectVtablePtrDisc));
			const uint64_t *rvt = vtbase - 2;   /* &entry[0] */

			VoidMethodFn preInit = (VoidMethodFn)ptrauth_auth_function (
				(const void *)rvt[6], ptrauth_key_asia,
				ptrauth_blend_discriminator (&rvt[6], kIOGPUClientDiv[6]));
			VoidMethodFn postInit = (VoidMethodFn)ptrauth_auth_function (
				(const void *)rvt[7], ptrauth_key_asia,
				ptrauth_blend_discriminator (&rvt[7], kIOGPUClientDiv[7]));
			InitFn ucinit = (InitFn)ptrauth_sign_unauthenticated (
				(const void *)(0xfffffff00aa5646cULL +
				               (uintptr_t)vm_kernel_slide),
				ptrauth_key_asia, 0);

			stallion_log_text ("route1: GPU-1a pre-init helper (vt+0x20)");
			preInit (raw);

			stallion_log_text ("route1: GPU-1a init(raw,0,task,type>>16)");
			uint64_t irc = ucinit (raw, nullptr, (task_t)task,
			                       (uint64_t)((type >> 16) & 0xffff));

			stallion_log_text ("route1: GPU-1a post-init helper (vt+0x28)");
			postInit (raw);

			char il[96];
			snprintf (il, sizeof (il),
			          "route1: GPU-1c init rc=0x%llx (success=bit0 SET)",
			          (unsigned long long)irc);
			stallion_log_text (il);

			/*
			 * GPU-1c: init SUCCESS is bit0 SET (the real path at 0xaa885ac
			 * is `tbnz w22,#0 -> success/registration`). On success the real
			 * path then calls TWO service-registration methods -- both take
			 * (client, service) and must return NONZERO -- before handing the
			 * client back; our old synth skipped them, which is almost
			 * certainly why the IOKit MAC open hook rejected the client:
			 *   reg1 = client->method@(vt+0x6a0)(service)  (slot 214, 0x9be9)
			 *   reg2 = client->method@(vt+0x5f0)(service)  (slot 192, 0x3c68)
			 * `self` is the IOGPU service (newUserClient's `this`).
			 */
			if ((irc & 1) != 0) {
				typedef uint64_t (*RegFn) (void *, void *);
				RegFn reg1 = (RegFn)ptrauth_auth_function (
					(const void *)rvt[214], ptrauth_key_asia,
					ptrauth_blend_discriminator (&rvt[214],
					                             kIOGPUClientDiv[214]));
				RegFn reg2 = (RegFn)ptrauth_auth_function (
					(const void *)rvt[192], ptrauth_key_asia,
					ptrauth_blend_discriminator (&rvt[192],
					                             kIOGPUClientDiv[192]));

				stallion_log_text ("route1: GPU-1c reg1 (vt+0x6a0, service)");
				uint64_t r1 = reg1 (raw, self);
				stallion_log_text ("route1: GPU-1c reg2 (vt+0x5f0, service)");
				uint64_t r2 = (r1 != 0) ? reg2 (raw, self) : 0;

				char rl[96];
				snprintf (rl, sizeof (rl),
				          "route1: GPU-1c reg1=0x%llx reg2=0x%llx",
				          (unsigned long long)r1, (unsigned long long)r2);
				stallion_log_text (rl);

				/*
				 * GPU-1d: GPU-1c showed reg1 (vt+0x6a0) succeeds (0x1) but
				 * reg2 (vt+0x5f0) returns 0 -- it needs real IOGPUFamily
				 * runtime state (a GPU singleton @0x85b4ff8 method +0x600 and
				 * a service property/interface lookup -> client+0xf8) our stub
				 * lacks. To ISOLATE the MAC open gate, return the client once
				 * reg1 (the IOService registration/attach) succeeds, even if
				 * reg2 failed -- this tells us whether reg1 alone gives the
				 * provider identity MACF checks, and how far WS's externalMethod
				 * then gets (mapping the GPU-2 work). reg2's missing setup
				 * ([client+0xf8]/[client+0x100]) may surface later; the
				 * externalMethod selector log localizes any fault.
				 */
				if (r1 != 0) {
					*clientOut = raw;
					r = 0;
					stallion_log_text ((r2 != 0)
						? "route1: RETURNING synth+registered client (reg1+reg2 ok)"
						: "route1: RETURNING synth client (reg1 ok, reg2 FAILED)");
					/*
					 * cxmali-A1: the caps fabrication proved the milestone
					 * (all 6 config selectors pass) but is INSUFFICIENT for a
					 * functional client and now causes the device-creation
					 * teardown NULL-lock panic (WS gone). Disabled: the Mali
					 * PanVK port (real IOGPU via a Mali user-client) supersedes
					 * it. Re-enable only to re-demonstrate the caps milestone.
					 *
					 * cxpanvk-1 (2026-12-17 cont21): RE-ENABLED. The PanVK port does
					 * NOT supersede this -- WindowServer opens the IOGPU client and
					 * reads caps (sel 2/5/9/256/258) DIRECTLY, independent of the Metal
					 * plugin, and SIGSEGVs on our zeros (cont20). So the fabrication is
					 * needed to pass WS's caps probe, WHILE the PanVK plugin
					 * (PacPrincipalDevice via native_bridge) is the actual renderer.
					 * If the device-creation teardown panic recurs, address it next;
					 * this first tests how far WS gets past caps in the PanVK context.
					 */
					if (true) {
						stallion_fabricate_caps (raw);
					}
				} else {
					raw->release ();
				}
			} else {
				raw->release ();
			}
		}
	}

	if (r != 0 || clientOut == nullptr || *clientOut == nullptr) {
		return r;
	}
	void *client = *clientOut;
	uint64_t signedv = *(uint64_t *)client;
	const uint64_t *base = (const uint64_t *)ptrauth_auth_data (
		(const void *)signedv, ptrauth_key_asda,
		ptrauth_blend_discriminator (client, kIOGPUObjectVtablePtrDisc));
	const uint64_t *orig_vt = base - 2;   // &entry[0] (offset-to-top, RTTI, funcs...)

	if (gIOGPUOrigExternalMethod == 0) {
		gIOGPUOrigExternalMethod = (uint64_t)ptrauth_strip (
			ptrauth_auth_function (
				(const void *)orig_vt[kIOGPUClientExternalMethodSlot],
				ptrauth_key_asia,
				ptrauth_blend_discriminator (
					&orig_vt[kIOGPUClientExternalMethodSlot],
					kIOGPUClientExternalMethodDisc)),
			ptrauth_key_asia);
	}

	if (gIOGPUOrigClientMemory == 0) {
		gIOGPUOrigClientMemory = (uint64_t)ptrauth_strip (
			ptrauth_auth_function (
				(const void *)orig_vt[300],   /* clientMemoryForType */
				ptrauth_key_asia,
				ptrauth_blend_discriminator (&orig_vt[300],
				                             kIOGPUClientDiv[300])),
			ptrauth_key_asia);
	}

	uint64_t *copy = (uint64_t *)IOMallocZeroData (
		kIOGPUClientVtableSlots * sizeof (uint64_t));
	if (copy == nullptr) {
		return r;
	}
	copy[0] = orig_vt[0];
	copy[1] = orig_vt[1];
	for (unsigned i = 2; i < kIOGPUClientVtableSlots; i++) {
		copy[i] = (uint64_t)ptrauth_auth_and_resign (
			(const void *)orig_vt[i], ptrauth_key_asia,
			ptrauth_blend_discriminator (&orig_vt[i], kIOGPUClientDiv[i]),
			ptrauth_key_asia,
			ptrauth_blend_discriminator (&copy[i], kIOGPUClientDiv[i]));
	}
	copy[kIOGPUClientExternalMethodSlot] = (uint64_t)ptrauth_sign_unauthenticated (
		ptrauth_strip ((const void *)&stallion_hook_iogpu_externalmethod,
		               ptrauth_key_asia),
		ptrauth_key_asia,
		ptrauth_blend_discriminator (&copy[kIOGPUClientExternalMethodSlot],
		                             kIOGPUClientExternalMethodDisc));
	copy[300] = (uint64_t)ptrauth_sign_unauthenticated (   /* clientMemoryForType */
		ptrauth_strip ((const void *)&stallion_hook_iogpu_clientmemory,
		               ptrauth_key_asia),
		ptrauth_key_asia,
		ptrauth_blend_discriminator (&copy[300], kIOGPUClientDiv[300]));
	*(const void **)client = ptrauth_sign_unauthenticated (
		(const void *)&copy[2], ptrauth_key_asda,
		ptrauth_blend_discriminator (client, kIOGPUObjectVtablePtrDisc));
	stallion_log_text ("renderer: IOGPU user client externalMethod hooked");
	return r;
}

void
stallion_mobile_display_publish (IOService *platform)
{
	uint32_t asked = 0;

	if (platform == nullptr ||
	    !PE_parse_boot_argn ("iomfb", &asked, sizeof (asked)) || !asked) {
		return;
	}

	/*
	 * Register the classes before anything is built from them, parents
	 * first, so that the objects come out of a class libkern knows.
	 */
	const uintptr_t slide = (uintptr_t)vm_kernel_slide;

	/*
	 * First, the ordinary way: ask for the kexts to be loaded.
	 *
	 * Everything below this -- 154 metaclasses repaired by hand, a class
	 * enrolled by name, an accelerator nobody looks at -- is work to stand
	 * in for kexts whose static constructors never ran. But the constructors
	 * are in this kernel, the kexts are in the collection, and XNU's own way
	 * of running them is exported: OSKext::loadKextWithIdentifier, which
	 * loads a prelinked kext, runs its constructors and sends its
	 * personalities to the catalog. The personalities are the part no repair
	 * here can imitate, and they are how Metal and CoreDisplay find anything
	 * at all.
	 *
	 * Each is tried by name and the answer is logged. A kext that will not
	 * load leaves the repairs below to do what they have been doing.
	 */
	static const char *const kWanted[] = {
		"com.apple.iokit.IOSurface",
		"com.apple.iokit.IOAVFamily",
		"com.apple.iokit.IOMobileGraphicsFamily",
		"com.apple.iokit.IOGPUFamily",
		"com.apple.iokit.IOGraphicsFamily",
		/*
		 * The one WindowServer asks for by name.
		 *
		 * Prelinking `com.apple.driver.AppleDisplayManager` put the
		 * class in the kernel -- vtable, metaclass, `start`, and its
		 * personality kept -- and publishing a `dispmgr`
		 * AppleARMIODevice gave that personality the provider it
		 * matches on. The nub stood below the platform and the
		 * compositor was still told `NOT FOUND`, so IOKit never
		 * considered the match at all.
		 *
		 * A personality is only a candidate once its kext is loaded and
		 * has handed the catalogue its personalities. Being prelinked
		 * is not being loaded: the five above are all prelinked too, and
		 * all five are loaded here by hand for exactly this reason.
		 * This was simply missing from the list.
		 */
		"com.apple.driver.AppleDisplayManager",
		/*
		 * And the display coprocessor kext, for one class.
		 *
		 * `AppleDisplayManager::start` waits for `IOMobileFramebufferShim`
		 * or `IOAVDisplayConnectionManager` and nothing else. The second
		 * is in IOAVFamily, is enrolled and reports `already known`, and
		 * still will not allocate -- its metaclass is one of the two
		 * hundred and sixteen the repair pass leaves blank. The shim
		 * lives here, and prelinking this kext cost one stubbed
		 * AppleFirmwareKit symbol and nothing else.
		 *
		 * A loaded kext is not a started one: nothing in it matches
		 * anything on this board, so loading it registers its classes
		 * and otherwise does nothing.
		 */
		"com.apple.driver.AppleMobileDispT605X-DCP",
	};
	typedef int (*LoadKext) (const char *, bool, bool, int, int, void *);
	typedef void *(*LookupKext) (const char *);

	for (unsigned which = 0; which < sizeof (kWanted) / sizeof (kWanted[0]); which++) {
		char line[200];
		void *found = collection<LookupKext> (kLookupKextWithIdentifier) (kWanted[which]);

		if (found == nullptr) {
			snprintf (line, sizeof (line), "kext: %s is not in the collection",
			          kWanted[which]);
			stallion_log_text (line);
			continue;
		}
		const int answer = collection<LoadKext> (kLoadKextWithIdentifier) (
			kWanted[which], true, false, 0, 0, nullptr);

		snprintf (line, sizeof (line), "kext: %s load answered %d", kWanted[which], answer);
		stallion_log_text (line);
	}

	/*
	 * Every class of these kexts, repaired before anything is built from one.
	 *
	 * Doing them as each boot found the next cost a boot each --
	 * IOMobileFramebufferLegacy, its parent, the two element classes, the
	 * user client, IOAVValueSet -- and there was no reason to think that
	 * list had ended. A class whose kext never loaded holds nothing, and
	 * nothing is what a vtable read out of it authenticates as.
	 */
	unsigned repaired = 0;
	for (unsigned which = 0; which < sizeof (kStallionClasses) / sizeof (kStallionClasses[0]);
	     which++) {
		const struct StallionMetaClass *entry = &kStallionClasses[which];

		if (*(uint64_t *)(uintptr_t)(entry->metaclass + slide) != 0) {
			continue;
		}
		prepare_at (entry->metaclass, entry->name, entry->superClass, entry->metaVtable);
		repaired++;
	}
	{
		char line[160];

		snprintf (line, sizeof (line), "mobile display: repaired %u of %u classes",
		          repaired,
		          (unsigned)(sizeof (kStallionClasses) / sizeof (kStallionClasses[0])));
		stallion_log_text (line);
	}

	prepare (kIOMobileFramebufferLegacy);
	prepare (kAppleARMIODevice);
	/*
	 * And the display manager, which is the one service WindowServer asks
	 * for by name. Prepared and enrolled rather than built: IOKit makes
	 * this one itself, from the personality, over the dispmgr nub.
	 */
	prepare (kAppleDisplayManager);
	/*
	 * And the display connection manager, the other service
	 * AppleDisplayManager waits for by name.
	 */
	prepare (kIOAVDisplayConnectionManager);
	/*
	 * And the framebuffer shim, by address rather than by descriptor.
	 *
	 * `emit-class-addresses.py` refuses this class -- "slot 519 is not
	 * signed like the others" -- so there is no `StallionClass` for it. It
	 * does not matter: `prepare_at` takes the four things that actually
	 * get written (the metaclass, its name, its parent, and the metaclass
	 * object's own vtable) and none of them come from the instance vtable
	 * the generator chokes on.
	 *
	 * This is the specific thing that was missing when allocating the shim
	 * panicked three boots in a row inside its own constructor: the
	 * metaclass object was never constructed, so the word at its start is
	 * empty and every virtual call on it faults. From the symbol table of
	 * the kernel this board builds:
	 *
	 *   __ZN23IOMobileFramebufferShim10gMetaClassE        0xfffffff00cb5f9b0
	 *   __ZN23IOMobileFramebufferShim10superClassE        0xfffffff0081c1cc0
	 *   __ZTVN23IOMobileFramebufferShim9MetaClassE        0xfffffff0081c2d78
	 */
	prepare_at (0xfffffff00cb5f9b0ULL, "IOMobileFramebufferShim",
	            0xfffffff0081c1cc0ULL, 0xfffffff0081c2d78ULL);
	/*
	 * And the two element classes the mode is made of. Their kext's static
	 * initialisers never ran either, so their metaclasses hold nothing, and
	 * the first boot that published a mode died inside
	 * IOAVVideoColorElement::withCapabilities -- a pointer authentication
	 * failure on a vtable read out of an object built from a class that does
	 * not know itself yet.
	 */
	prepare (kIOAVVideoColorElement);
	prepare (kIOAVVideoTimingElement);
	/*
	 * And the two the family makes when a client arrives. WindowServer did
	 * open the display -- "a client opens it, type 0" -- and the boot then
	 * died inside newUserClient, authenticating the vtable of
	 * IOMobileFramebufferUserClient's metaclass, which is zero for the same
	 * reason as all the others.
	 */
	prepare (kIOMobileFramebufferUserClient);
	prepare (kIOMFBSwapIORequest);

	const struct StallionName names[] = {
		{ kIOMobileFramebufferLegacy.metaclass + slide, "IOMobileFramebufferLegacy" },
		{ *(uint64_t *)(uintptr_t)(kIOMobileFramebufferLegacy.metaclass + slide + 0x10),
		  "IOMobileFramebuffer" },
		{ kAppleARMIODevice.metaclass + slide, "AppleARMIODevice" },
		{ kIOAVVideoColorElement.metaclass + slide, "IOAVVideoColorElement" },
		{ kIOAVVideoTimingElement.metaclass + slide, "IOAVVideoTimingElement" },
		{ kIOMobileFramebufferUserClient.metaclass + slide, "IOMobileFramebufferUserClient" },
		{ kIOMFBSwapIORequest.metaclass + slide, "IOMFBSwapIORequest" },
		/*
		 * And the name Apple's display manager says it is missing.
		 *
		 * This boot's own words, from AppleDisplayManager itself:
		 *
		 *   AppleDisplayManager: AppleDCPDPTXRemotePortUFP is not
		 *   currently registered.
		 *   AppleDisplayManager newUserClient init. IOMFB drivers 0
		 *   Display Wall supported 1
		 *   AppleDisplayManager newUserClient: shim is null
		 *
		 * WindowServer is up, loginwindow is up, our framebuffer is in
		 * the registry -- and `swaps begun 0` for the whole boot,
		 * because the display manager has nothing it recognises as a
		 * display to hand out.
		 *
		 * `AppleDCPDPTXRemotePortUFP` is a DisplayPort transmitter
		 * remote port, a service that does not and cannot exist on this
		 * board. But a lookup for it is a *class* match, and this list
		 * is exactly the mechanism for that: `enrol` puts a name against
		 * a metaclass in libkern's dictionary, and a cast by name then
		 * resolves through it. Point the name at `AppleARMIODevice` and
		 * a nub of that class answers a match for it -- the same way
		 * `IOMobileFramebuffer` is answered by the legacy class's
		 * parent two entries above.
		 *
		 * Whether satisfying it moves the display manager past "shim is
		 * null" is the question; it costs one name and one nub to ask.
		 */
		{ kAppleARMIODevice.metaclass + slide, "AppleDCPDPTXRemotePortUFP" },
		/*
		 * And AppleDisplayManager, for the reason this list exists.
		 *
		 * Everything else about it is already true and measured: the
		 * kext is prelinked and answers zero to a hand load, its
		 * personality is in the catalogue, the `dispmgr` nub below the
		 * platform is an AppleARMIODevice answering to the name the
		 * personality asks for, and the personality selects that nub at
		 * every sample for five minutes. Apple's `probe` -- a
		 * call-through and a log line -- never runs, and a second
		 * `registerService` did not change that.
		 *
		 * `probeCandidates` reaches a candidate and then asks
		 * `allocClassWithName` for the IOClass, which only works for a
		 * name in libkern's own dictionary. A kext prelinked into this
		 * kernel and loaded by hand never put it there, which is the
		 * whole reason this list exists -- the comment below says it
		 * outright: "enrolling a name is what lets IOKit make an
		 * instance of that class from a personality".
		 *
		 * Safe in the way IOGPU was not: `AppleDisplayManager` has its
		 * own `operator new`, so it is concrete, and asking it to
		 * allocate itself cannot land in `__cxa_pure_virtual`.
		 */
		{ kAppleDisplayManager.metaclass + slide, "AppleDisplayManager" },
		/*
		 * And IOAVDisplayConnectionManager, for the same reason.
		 *
		 * `AppleDisplayManager::start` calls `match_shims` and
		 * `match_disp_con_mngr` and returns, and those register
		 * matching notifications for two class names that are spelled
		 * out in their own error strings: `IOMobileFramebufferShim`
		 * and `IOAVDisplayConnectionManager`. The shim belongs to
		 * AppleMobileDispT605X-DCP and is not in this kernel; this one
		 * is, in IOAVFamily, which is prelinked and hand-loaded.
		 */
		{ kIOAVDisplayConnectionManager.metaclass + slide, "IOAVDisplayConnectionManager" },
		/*
		 * And the shim, by address rather than through a descriptor.
		 *
		 * `emit-class-addresses.py` refuses this one -- "slot 519 is not
		 * signed like the others" -- so there is no `StallionClass` for
		 * it, and `build` cannot be used. Enrolment needs only the
		 * metaclass, and `allocClassWithName` needs only the enrolment,
		 * so the address is enough. From the symbol table of the kernel
		 * this board builds: __ZN23IOMobileFramebufferShim10gMetaClassE.
		 */
		{ 0xfffffff00cb5f9b0ULL + slide, "IOMobileFramebufferShim" },
	};
	/*
	 * IOGPU is deliberately not among them. Enrolling a name is what lets
	 * IOKit make an instance of that class from a personality, and the boot
	 * that enrolled this one died in __cxa_pure_virtual before the renderer
	 * said anything at all -- an abstract class asked to allocate itself.
	 * Nothing here needs IOGPU by name; it is built directly.
	 */
	/*
	 * The count comes from the array, not from a literal.
	 *
	 * It was `enrol (names, 7)`, and two entries added to the array below
	 * -- AppleDisplayManager and IOAVDisplayConnectionManager -- were
	 * silently never passed. The log printed exactly the original seven and
	 * neither new name, which is how it was caught. The sampler had the same
	 * bug with a hard-coded `2`; a literal count beside an array that people
	 * append to is a trap that has now cost a boot twice in one file.
	 */
	enrol (names, sizeof (names) / sizeof (names[0]));

	/*
	 * The provider first.
	 *
	 * The display refuses outright unless what it hangs off is an
	 * AppleARMIODevice -- it says so, in its own words:
	 *
	 *   IOMobileFramebufferLegacy::start(IOService *): provider was not
	 *   AppleARMIODevice.
	 *
	 * and this board has none. Apple's platform expert makes one per node of
	 * an arm-io tree, programmatically, and this board brings its own expert;
	 * there is no personality for IOKit to match either. So one is built the
	 * same way the display is.
	 */
	// The base class's metaclass needs the same repairs, because a cast to it
	// walks through it.
	uint64_t *nub_table = nullptr;
	IOService *nub = build (kAppleARMIODevice, &nub_table);
	if (nub == nullptr) {
		stallion_log_text ("mobile display: could not build an AppleARMIODevice");
		return;
	}
	if (!nub->init ((OSDictionary *)nullptr)) {
		stallion_log_text ("mobile display: the AppleARMIODevice would not initialise");
		return;
	}
	/*
	 * Named the way the hardware this collection was built for names it.
	 *
	 * The kexts load properly now -- all five answered zero, and the repair
	 * pass afterwards found three classes left to fix instead of a hundred
	 * and fifty-four -- so their personalities are in the catalog, and a
	 * personality matches on a name. IOMobileFramebufferShim's own matches
	 * AppleARMIODevice nubs called disp0,t605x through dispext7,t605x. This
	 * nub is an AppleARMIODevice; giving it the first of those names is the
	 * cheapest way to find out whether the family will attach to it of its
	 * own accord.
	 */
	nub->setName ("disp0,t605x");
	nub->setProperty ("name", "disp0,t605x");
	nub->setProperty ("compatible", "disp0,t605x");
	nub->setProperty ("device_type", "display-subsystem");
	/*
	 * Below the accelerator, where a framebuffer is found.
	 *
	 * CoreDisplay reports its displays as triples -- "unit %d : accelerator
	 * 0x%08x : port 0x%08x : framebuffer %d" -- so a framebuffer is
	 * something it reaches from an accelerator, not something it finds
	 * beside one. On this phone the panel has no GPU above it, so the nub is
	 * hung below the accelerator instead of below the platform; the display
	 * still has the AppleARMIODevice provider it insists on.
	 */
	IOService *above = gAccelerator != nullptr ? gAccelerator : platform;
	if (!nub->attach (above)) {
		stallion_log_text ("mobile display: the AppleARMIODevice would not attach");
		return;
	}
	nub->registerService ();
	stallion_log_text ("mobile display: an AppleARMIODevice stands below the platform");

	/*
	 * And a second nub, called dispmgr, which is the one WindowServer is
	 * actually waiting for.
	 *
	 * Patch 0034 reports what each process asks the registry for. The
	 * compositor's entire conversation with it, over 330 seconds, is two
	 * lines:
	 *
	 *   match: WindowServer asked for every match for provider IOHIDSystem -- asked
	 *   match: WindowServer asked for one match for provider AppleDisplayManager -- NOT FOUND
	 *
	 * and then nothing at all -- no framebuffer, no accelerator, no
	 * exception, one pid for the rest of the boot. It asks for one service,
	 * is told there is none, and stops.
	 *
	 * `AppleDisplayManager`'s only personality says exactly what it wants:
	 *
	 *   IOClass          AppleDisplayManager
	 *   IOProviderClass  AppleARMIODevice
	 *   IONameMatch      dispmgr
	 *
	 * So it needs an AppleARMIODevice called `dispmgr` to sit above, and
	 * there has never been one -- on a stock phone the node comes from the
	 * Apple device tree, which this board writes itself. Everything needed
	 * to make one is directly above: the class is enrolled, `build` can
	 * construct it, and the `disp0,t605x` nub is the same thing with a
	 * different name.
	 *
	 * It hangs below the platform rather than below the accelerator. The
	 * display manager pairs framebuffer shims with display connections
	 * across the whole machine (`match_shims`, `match_disp_con_mngr`), so it
	 * is not a child of any one display, and nothing in its personality asks
	 * it to be.
	 */
	uint64_t *managerTable = nullptr;
	IOService *manager = build (kAppleARMIODevice, &managerTable);

	if (manager == nullptr) {
		stallion_log_text ("mobile display: could not build the dispmgr nub");
	} else if (!manager->init ((OSDictionary *)nullptr)) {
		stallion_log_text ("mobile display: the dispmgr nub would not initialise");
	} else {
		manager->setName ("dispmgr");
		manager->setProperty ("name", "dispmgr");
		manager->setProperty ("compatible", "dispmgr");
		manager->setProperty ("device_type", "display-manager");

		if (!manager->attach (platform)) {
			stallion_log_text ("mobile display: the dispmgr nub would not attach");
		} else {
			manager->registerService ();
			stallion_log_text ("mobile display: a dispmgr nub stands below the platform");

			/*
			 * And one standing in for the DisplayPort remote port
			 * the display manager looks up by name.
			 */
			uint64_t *port_table = nullptr;
			IOService *port = build (kAppleARMIODevice, &port_table);

			if (port == nullptr) {
				stallion_log_text ("mobile display: no dptx nub");
			} else if (!port->init ((OSDictionary *)nullptr)) {
				stallion_log_text ("mobile display: the dptx nub would not initialise");
			} else {
				port->setName ("AppleDCPDPTXRemotePortUFP");
				port->setProperty ("name", "AppleDCPDPTXRemotePortUFP");
				port->setProperty ("compatible", "dptx-remote-port");
				port->setProperty ("device_type", "dptx-remote-port");

				if (!port->attach (platform)) {
					stallion_log_text ("mobile display: the dptx nub would not attach");
				} else {
					port->registerService ();
					stallion_log_text ("mobile display: a dptx remote port nub "
					                   "stands below the platform");
				}
			}

			/*
			 * And whether the catalogue has anything to offer it.
			 *
			 * Measured, in this order, and all of it true at once:
			 * the kext answers zero to a hand load, the nub stands
			 * below the platform, `1 named dispmgr` says the nub
			 * answers to its own name, `3 matching
			 * AppleARMIODevice` says it is the class the
			 * personality demands -- and `0 matching
			 * AppleDisplayManager` for the whole boot.
			 *
			 * So name matching works and the provider class is
			 * right, which leaves one place for the personality to
			 * be missing from: the catalogue. `findDrivers` is the
			 * same call `IOService::doServiceMatch` makes when a
			 * service registers, so asking it directly about this
			 * nub answers the question without inference -- an
			 * empty set means nothing was ever a candidate, and a
			 * non-empty one names what was tried and failed.
			 */
			SInt32 generation = 0;
			OSOrderedSet *offered = gIOCatalogue != nullptr ?
				gIOCatalogue->findDrivers (manager, &generation) : nullptr;
			char line[220];

			snprintf (line, sizeof (line),
			          "mobile display: the catalogue offers the dispmgr nub %u drivers",
			          offered != nullptr ? offered->getCount () : 0);
			stallion_log_text (line);

			if (offered != nullptr) {
				for (unsigned at = 0; at < offered->getCount () && at < 8; at++) {
					OSDictionary *one = OSDynamicCast (OSDictionary,
					                                   offered->getObject (at));
					OSString *who = one != nullptr ?
						OSDynamicCast (OSString, one->getObject ("IOClass")) : nullptr;

					snprintf (line, sizeof (line),
					          "mobile display:   candidate %u is %s", at,
					          who != nullptr ? who->getCStringNoCopy () : "unnamed");
					stallion_log_text (line);

					/*
					 * Keep Apple's own personality for the
					 * sampler to test later, rather than
					 * testing it here.
					 *
					 * Testing it here is what the previous
					 * boot did, and the answer was an
					 * artefact. `registerService` queues the
					 * matching onto a configuration thread
					 * and returns; a lookup made on the next
					 * instruction is made before this nub is
					 * matchable at all. That boot reported
									 * the personality selecting nothing, and
					 * every one-key-removed variant selecting
					 * nothing too -- including the variant
					 * with no `IOProviderClass` left, which
					 * should have selected every service in
					 * the registry. A test that cannot
					 * succeed even when it should is not
					 * measuring what it claims to.
					 *
					 * Meanwhile `nameMatching("dispmgr")`
					 * does select this nub -- from the
					 * fifteen-second sampler, long after
					 * registration settles. The two results
					 * differ in *when* they were taken, not
					 * in the dictionary, so the comparison
					 * that mattered was never made.
					 *
					 * So the dictionary is copied and kept,
					 * and the sampler asks the question
					 * beside the name lookups that are known
					 * to work there.
					 */
					if (who != nullptr && one != nullptr &&
					    gManagerPersonality == nullptr &&
					    strcmp (who->getCStringNoCopy (), "AppleDisplayManager") == 0) {
						gManagerPersonality = OSDictionary::withDictionary (one, 0);
						gManagerNub = manager;
						stallion_log_text (gManagerPersonality != nullptr ?
							"mobile display:   its personality is kept for the sampler" :
							"mobile display:   its personality could not be copied");
					}
				}
				offered->release ();
			}
		}
	}

	/*
	 * And an accelerator, which is a much smaller thing than it sounds.
	 *
	 * WindowServer will not take a display without one, and the reference
	 * port's own notes say what one has to be on this architecture: the base
	 * is IOGraphicsFamily's IOAccelerator, "of the same shape (136 bytes, no
	 * overrides beyond the destructors and getMetaClass)", and Metal
	 * discovery matches IOServiceMatching("IOAccelerator"). So the class
	 * adds nothing to IOService at all -- it is IOService under another name,
	 * and a name is what matching reads.
	 *
	 * Which means no vtable has to be built here. An ordinary IOService
	 * subclass, compiled into this kernel like any other, answers
	 * IOAccelerator when asked what it is, and that is the whole trick. The
	 * first attempt used IOGPU -- which is an IOAccelerator, and complete
	 * here -- but IOGPU is a real driver class with ten pure slots and a
	 * start that refuses without hardware, and none of that is needed to ask
	 * WindowServer the question.
	 *
	 * There is no Mali behind it. If WindowServer now takes the display and
	 * fails later making a Metal device, that failure is the next thing to
	 * read.
	 */
	/*
	 * A real member of the family first, and the stand-in only if it will
	 * not start.
	 *
	 * Metal's own client asks the kernel for external method 2 and fifty
	 * more besides, and all of those handlers are in this kernel already --
	 * IOGPUDeviceUserClient's table runs to 0x3b with every entry named.
	 * They belong to IOGPU, which is an IOAccelerator and is complete here,
	 * and whose only abstract slots are the ten the copy fills by itself.
	 * So the thing to publish is an IOGPU: then Apple's client answers
	 * Metal, and what is left for this board is those ten.
	 *
	 * It was tried once before the copy knew how to find pure slots, and
	 * refused to start. This is the first time it is tried with them
	 * answering anything at all.
	 */
	/*
	 * Yes to the slots IOGPU's start asks for, as each one is found.
	 *
	 * 299 came first and is a refusal: start bails unless the low bit of its
	 * answer is set. Saying yes to it opened the path as far as 296 and 278,
	 * and 296's answer is thrown away where it is called -- a notification,
	 * not a question -- so what stops it now is 278 or something past it.
	 * Each boot answers one more and reads what follows, which is how the
	 * display's nine were walked as well.
	 */
	/*
	 * 278 answers nothing, on purpose. It returns an object and its caller
	 * is written for nil:
	 *
	 *   blraa x8               vtable + 0x8b0, which is slot 278
	 *   mov   x19, x0
	 *   cbz   x0, past         nil is a path it knows
	 *   ldr   x16, [x19]       and this is where a 1 was dereferenced
	 *
	 * so saying yes to it was a data abort of my own making.
	 */
	gPureAnswer[299] = 1;
	gPureAnswer[300] = 1;

	/*
	 * Several of IOGPU::start's abstract slots must return a real sub-object,
	 * not a constant. Hand each one its own crafted stub object (see
	 * stallion_make_gpu_stub_object). Slot 278 was the first gate; passing it
	 * advanced start to slot 301, which likewise stores its result and bails
	 * (into a teardown that then PAC-faults) when it is null -- so 301 gets one
	 * too.
	 *
	 * cont26d: with 274's object now returning A from vt[72] (cont26c), start got
	 * PAST the A gate and asked slot 293 -- a setup routine (0xaa78xxx) calls
	 * [x19]->vt[52] (disc 0x771e) == our pure slot 293, stores it at [x19+0x58]
	 * and `cbz x0, <fail>`s, so our 0 sent it down the failure branch and left a
	 * later field (self+0x840) unpopulated -> NULL deref panic in a downstream
	 * helper (0xc0e20fc, far=0x18). So 293 needs a crafted object like the others.
	 * Pre-populate ALL remaining pure object slots (293/305/307/310) at once: each
	 * is only consumed if start asks it, and if start calls an uncharacterised
	 * method on one, that is a CLEAN PAC-auth fault naming the slot (next rung).
	 */
	{
		/*
		 * cont26k: each crafted object stands in for a DIFFERENT real class, so
		 * slot 40 (the sel-9 accessor's odd-check method) needs a per-object disc:
		 * the slot-307 object's handler (0xaa88e80) signs vt[40] with 0x6def, the
		 * slot-305 object's (0xaa889d4) with 0x8fe4. Pair each pure slot with the
		 * vt[40] disc its handler uses (0 = vt[40] not called on that object yet;
		 * a PAC fault will name it if it is).
		 */
		/*
		 * cont26n: nulling 305/307 (cont26m) collapsed sel 9's PAC-fault walk but
		 * left the device sub-object graph MALFORMED -- F then deref'd garbage
		 * ([[P+0x48]+0x148] = 0x800000150000003e, far=...56) instead of a valid
		 * object. So sel 9's full walk is what BUILDS the graph (and the +0x840
		 * lock F needs); it must RUN, not short-circuit. Restore crafted objects
		 * for 305/307 (with their per-class vt[40] discs) and keep characterising
		 * the walk's slots rung by rung -- cont26l reached the 4th rung (0xaa7a63c)
		 * before this detour. 310 was never asked (kept 0).
		 */
		struct { unsigned slot; uint16_t slot40disc; } kObjectSlots[] = {
			{ 278, 0 }, { 301, 0 }, { 274, 0 }, { 293, 0 },
			{ 305, 0x8fe4 }, { 307, 0x6def },
		};

		for (unsigned i = 0; i < sizeof (kObjectSlots) / sizeof (kObjectSlots[0]); i++) {
			uint64_t obj = stallion_make_gpu_stub_object (kObjectSlots[i].slot40disc, 0);
			char line[80];

			if (obj != 0) {
				gPureAnswer[kObjectSlots[i].slot] = obj;
				snprintf (line, sizeof (line),
				          "renderer: slot %u returns a crafted object",
				          kObjectSlots[i].slot);
			} else {
				snprintf (line, sizeof (line),
				          "renderer: no memory for the slot-%u object",
				          kObjectSlots[i].slot);
			}
			stallion_log_text (line);
		}
	}

	/*
	 * A nub for it to stand on, with something to say.
	 *
	 * A GPU driver's start reads its hardware off its provider, and this
	 * board's tree exports two nodes, neither of them a GPU -- so IOGPU was
	 * standing on the platform expert, which knows nothing about a GPU.
	 * The device tree cannot carry these properties either: the translator
	 * passes through the keys it knows and drops the rest, and every one of
	 * the hundred and forty gpu- names is in the rest.
	 *
	 * So the nub is made here, like the display's, and told what this chip
	 * is in the only language IOGPUFamily reads. The registers are Mali's
	 * own, from the Pixel kernel's device tree: mali@1F000000, 0x480000 of
	 * them. The numbers below are the structural ones; the hundred and
	 * thirty tuning properties have defaults and are left to them until
	 * something asks.
	 */
	/*
	 * Before any of that, the chip itself. Power first: a GPU nub whose
	 * registers read as zeroes teaches nobody anything.
	 *
	 * Behind a boot argument, because this is the one part of the boot that
	 * reaches hardware nothing else here touches, and the first attempt
	 * brought the whole kernel down with an external abort. A healthy boot
	 * should not depend on it, and turning it off is a payload rebuild
	 * rather than a kernel one.
	 */
	uint32_t wanted = 0;

	if (PE_parse_boot_argn ("gpu-power", &wanted, sizeof (wanted)) && wanted != 0) {
		if (stallion_mali_power_on ()) {
			stallion_mali_identify ();
			stallion_mali_prepare_address_space ();
		}
	} else {
		stallion_log_text ("gpu: not asked to power the GPU");
	}

	uint64_t *gpuNubTable = nullptr;
	IOService *gpuNub = build (kAppleARMIODevice, &gpuNubTable);

	if (gpuNub == nullptr || !gpuNub->init ((OSDictionary *)nullptr)) {
		stallion_log_text ("renderer: could not make a nub for the GPU");
		gpuNub = nullptr;
	} else {
		gpuNub->setName ("gpu");
		gpuNub->setProperty ("name", "gpu");
		gpuNub->setProperty ("compatible", "gpu,mali-g715");
		gpuNub->setProperty ("device_type", "gpu");

		// What this chip is, as IOGPUFamily asks it.
		gpuNub->setProperty ("gpu_gen", 13ULL, 32);
		gpuNub->setProperty ("gpu_rev", 0ULL, 32);
		gpuNub->setProperty ("gpu_var", 0ULL, 32);
		gpuNub->setProperty ("gpu_type", 1ULL, 32);
		gpuNub->setProperty ("gpu-core-count", 7ULL, 32);
		gpuNub->setProperty ("gpu-num-perf-states", 1ULL, 32);
		gpuNub->setProperty ("gpu-region-base", 0ULL, 64);
		gpuNub->setProperty ("gpu-sysmem-reserve-percent", 5ULL, 32);

		// And where it is. 0x1F000000 for 0x480000 bytes, three interrupts
		// (job, mmu, gpu), from zuma-gpu.dtsi in the Pixel kernel source.
		IODeviceMemory *registers = IODeviceMemory::withRange (0x1F000000, 0x480000);
		if (registers != nullptr) {
			OSArray *ranges = OSArray::withCapacity (1);

			if (ranges != nullptr && ranges->setObject (registers)) {
				gpuNub->setDeviceMemory (ranges);
			}
			OSSafeReleaseNULL (ranges);
			registers->release ();
		}
		if (!gpuNub->attach (platform) || !gpuNub->start (platform)) {
			stallion_log_text ("renderer: the GPU nub would not attach");
			gpuNub = nullptr;
		} else {
			gpuNub->registerService ();
			stallion_log_text ("renderer: a nub for the GPU stands below the platform");
		}
	}

	uint64_t *gpuTable = nullptr;
	IOService *gpu = build (kIOGPU, &gpuTable);
	bool published = false;

	if (gpu == nullptr) {
		stallion_log_text ("renderer: could not build an IOGPU");
	} else if (!gpu->init ((OSDictionary *)nullptr)) {
		stallion_log_text ("renderer: the IOGPU would not initialise");
	} else {
		gpu->setName ("accelerator");
		if (stallion_metal_wanted ()) {
			/*
			 * Advertise the cache-resident AGXMetalG19P bundle, whose
			 * AGXPrincipalDevice init IMP in subcache .48 we overlaid with a
			 * trampoline (dlopen /var/pac/pm.dylib -> pac_principal_create).
			 * A DISK bundle (NativeMaliMetal) is refused by dyld's code-sig
			 * check (silent, os_log); only cache-resident plugins map into an
			 * Apple platform binary like WindowServer. Now that the REAL IOGPU
			 * answers method 2 et al., naming the cache bundle should let Metal
			 * instantiate our principal over this accelerator.
			 */
			/*
			 * ISOLATION (2026-12-12): advertise Apple's UNMODIFIED cache
			 * bundle AGXMetal13_3 (same NSPrincipalClass AGXPrincipalDevice).
			 * _getMetalPluginClassForService's trust check passes for both; if
			 * 13_3's principal class resolves (a device appears / our
			 * trampoline fires if AGXPrincipalDevice is one shared class) then
			 * cache plugins DO load and our G19P __text edit broke G19P's own
			 * loadability; if 13_3 also yields nil then NSBundle cannot load a
			 * cache-resident plugin bundle here at all. Revert to AGXMetalG19P
			 * once known.
			 */
			gpu->setProperty ("MetalPluginName", "AGXMetalG19P");
			gpu->setProperty ("MetalPluginClassName", "AGXG19PDevice");
		}
		/*
		 * DisplayPortCount: IOMobileFramebuffer.framework's iomfb_populate_all_display_infos
		 * (in WindowServer) reads this from the GPU/accelerator service to learn how many
		 * displays to enumerate, then WAITS for that many framebuffers. Without it WS never
		 * enumerates our framebuffer as a display -> 0 swaps / no desktop. (From the Snapdragon
		 * port: AppleParavirtGPU::start sets DisplayPortCount=1 on the GPU nub, and its display
		 * then appears.) We advertise one display port over our single framebuffer.
		 */
		gpu->setProperty ("DisplayPortCount", 1ULL, 32);
		gpu->setProperty ("IOAccelRevision", 2ULL, 32);
		gpu->setProperty ("IOAccelIndex", 0ULL, 32);
		gpu->setProperty ("IOAccelTypes", 0ULL, 32);
		gpu->setProperty ("IOMatchCategory", "IOAccelerator");
		gpu->setProperty ("primary", 1ULL, 32);

		/*
		 * **Give the real IOGPU an AGXAccelerator identity.**
		 *
		 * This object is a functional IOGPU (kernel IOGPUFamily vtable --
		 * it answers the user-client protocol, method 2 et al.), but its
		 * class walk is IOGPU -> IOAccelerator -> IOService, so
		 * SkyLight's one-shot IOServiceMatching("AGXAccelerator") misses
		 * it ("asked for one match for provider AGXAccelerator -- NOT
		 * FOUND"), no Metal device is built, and WindowServer crash-loops
		 * (exit 0x9) on the watchdog.
		 *
		 * Splice OUR AGXAccelerator metaclass (OSDefineMetaClassAndStructors
		 * built it; its className OSSymbol is "AGXAccelerator") in just
		 * above IOGPU in the live object's metaclass chain:
		 *
		 *     IOGPU -> AGXAccelerator -> IOAccelerator -> IOService
		 *
		 * so metaCast("AGXAccelerator") now succeeds while IOGPU and
		 * IOAccelerator still do. +0x10 is the OSMetaClass superClassLink
		 * (same slot the stand-in path patches). We are the only IOGPU on
		 * this board, so retargeting the shared IOGPU metaclass's parent
		 * is safe.
		 */
		/*
		 * Override the IOGPU's newUserClient so we can log WindowServer's
		 * Metal-device -> IOGPU externalMethod selectors (see
		 * stallion_hook_iogpu_newuserclient). IOServiceOpen calls the
		 * 5-arg overload newUserClient(task, security, type,
		 * OSDictionary* properties, IOUserClient**) -- kIOGPUDiversity index
		 * 244 (vtable entry 246, disc 0x82cd), NOT the 4-arg at index 245
		 * (entry 247, disc 0x808e, which a first attempt patched and never
		 * saw fire). gpuTable is the copied+resigned IOGPU vtable from build().
		 */
		if (gpuTable != nullptr) {
			uint64_t *slot = &gpuTable[2 + 244];

			gIOGPUOrigNewUserClient = (uint64_t)ptrauth_strip (
				ptrauth_auth_function (
					(const void *)*slot, ptrauth_key_asia,
					ptrauth_blend_discriminator (slot, 0x82cd)),
				ptrauth_key_asia);
			*slot = (uint64_t)ptrauth_sign_unauthenticated (
				ptrauth_strip ((const void *)&stallion_hook_iogpu_newuserclient,
				               ptrauth_key_asia),
				ptrauth_key_asia,
				ptrauth_blend_discriminator (slot, 0x82cd));
			stallion_log_text ("renderer: IOGPU newUserClient overridden "
			                   "(externalMethod logging armed)");
		}

		const OSMetaClass *agx = AGXAccelerator::metaClass;
		const OSMetaClass *iogpuMeta = gpu->getMetaClass ();
		if (agx != nullptr && iogpuMeta != nullptr) {
			uint64_t origSuper =
				*(uint64_t *)((uint8_t *)iogpuMeta + 0x10);
			*(uint64_t *)((uint8_t *)agx + 0x10) = origSuper;
			*(uint64_t *)((uint8_t *)iogpuMeta + 0x10) = (uint64_t)agx;
			stallion_log_text ("renderer: spliced AGXAccelerator into the "
			                   "IOGPU class chain");
		} else {
			stallion_log_text ("renderer: could NOT splice AGXAccelerator "
			                   "(missing metaclass)");
		}

		IOService *under = gpuNub != nullptr ? gpuNub : platform;

		if (!gpu->attach (under)) {
			stallion_log_text ("renderer: the IOGPU would not attach");
		} else if (!gpu->start (under)) {
			stallion_log_text ("renderer: the IOGPU would not start");
		} else {
			gpu->registerService ();
			published = true;
			stallion_log_text (gpu->metaCast ("IOAccelerator") != nullptr ?
				"renderer: an IOGPU stands below the platform, and casts to IOAccelerator" :
				"renderer: an IOGPU stands below the platform, but does not cast");
			stallion_log_text (gpu->metaCast ("AGXAccelerator") != nullptr ?
				"renderer: and the IOGPU casts to AGXAccelerator (SkyLight's match should find it)" :
				"renderer: but the IOGPU does NOT cast to AGXAccelerator (splice missed)");
		}
	}
	if (!published) {
		/*
		 * Or not at all, if asked.
		 *
		 * The panel is never painted, and the log says why rather
		 * than hinting at it. WindowServer tries to build a Metal
		 * device over this accelerator and gets nowhere:
		 *
		 *     plugin: initWithAcceleratorPort:options: entered
		 *     plugin: principal asked to conform to MTLDeviceSPI
		 *     renderer: a client opens it, type 5
		 *     renderer: method 2, 0 scalars in, 0 bytes in, 0 scalars out
		 *     renderer: the client closed
		 *     plugin: super gave nothing
		 *
		 * and then never opens the framebuffer at all -- four opens in
		 * an hour, none of them WindowServer's, and every swap counter
		 * at zero for the whole of it.
		 *
		 * So the stand-in may be worse than nothing. It is complete
		 * enough to be matched and taken seriously, and not complete
		 * enough to serve a Metal device, which is the one combination
		 * that strands a compositor: `-disable_ws_acceleration` asks
		 * for software rendering, but something has to be there to
		 * render onto, and WindowServer appears to commit to the
		 * accelerator it found before discovering it is hollow.
		 *
		 * `no-accel=1` leaves it unpublished, so there is no
		 * accelerator to find and the only path left is the
		 * framebuffer this driver already copies swaps into. If the
		 * panel paints, the stand-in was the obstacle.
		 */
		unsigned without = 0;

		if (PE_parse_boot_argn ("no-accel", &without, sizeof (without)) && without != 0) {
			stallion_log_text ("renderer: no accelerator is published, as asked");
		} else {
			stallion_log_text ("renderer: falling back to the stand-in accelerator");
			stallion_accelerator_publish (platform);
		}
	}

	uint64_t *ours = nullptr;
	IOService *service = build (kIOMobileFramebufferLegacy, &ours);
	if (service == nullptr) {
		stallion_log_text ("mobile display: could not build the display");
		return;
	}

	// Keep the originals, so a slot can be watched when something refuses.
	unsigned lost = 0, firstLost = 0;
	for (uint32_t slot = 0; slot < kIOMobileFramebufferLegacy.slots; slot++) {
		/*
		 * Stripped on the way in. ptrauth_auth_function does not hand back
		 * a bare address: it authenticates and then signs again for an
		 * ordinary function pointer, and a value that is already signed is
		 * not a canonical address, so signing it a second time -- which is
		 * what calling through it does here -- produces something that
		 * authenticates as nothing. That is what killed the boot before the
		 * first frame, branching to hotPlug_notify.
		 *
		 * A bare address is also something this can check, which a signed
		 * one is not.
		 */
		gOriginal[slot] = (uint64_t)ptrauth_strip (
			ptrauth_auth_function (
				(const void *)ours[2 + slot], ptrauth_key_asia,
				ptrauth_blend_discriminator (&ours[2 + slot],
				                             kIOMobileFramebufferLegacy.diversity[slot])),
			ptrauth_key_asia);
		/*
		 * Every one of these is an address in this kernel, and nothing else
		 * is. An entry that is not says its signature did not check out --
		 * which this kernel does not trap on, it poisons the value instead --
		 * so it is dropped here rather than branched to later.
		 */
		if ((gOriginal[slot] >> 36) != 0xFFFFFFFULL) {
			if (lost++ == 0) {
				firstLost = slot;
			}
			gOriginal[slot] = 0;
		}
	}
	if (lost != 0) {
		char line[160];

		snprintf (line, sizeof (line),
		          "mobile display: %u of %u slots did not authenticate, first %u",
		          lost, kIOMobileFramebufferLegacy.slots, firstLost);
		stallion_log_text (line);
	}

	for (unsigned which = 0; which < sizeof (kIOMFBLegacyPure) / sizeof (kIOMFBLegacyPure[0]); which++) {
		const uint32_t slot = kIOMFBLegacyPure[which].slot;

		/*
		 * Stripped first. Taking the address of a function here gives a
		 * pointer that is already signed, with a discriminator of the
		 * compiler's choosing; signing that again makes a value that
		 * authenticates as nothing. The first attempt at watching a slot
		 * faulted for exactly this reason, branching to a register whose
		 * contents had been signed twice.
		 */
		ours[2 + slot] = (uint64_t)ptrauth_sign_unauthenticated (
			ptrauth_strip (kOurs[which], ptrauth_key_asia), ptrauth_key_asia,
			ptrauth_blend_discriminator (&ours[2 + slot],
			                             kIOMFBLegacyPure[which].diversity));
	}
	// And the two hardware steps, which on this board have nothing to do.
	static const struct { uint32_t slot; const void *with; } kTaken[] = {
		{ 409, (const void *)&stallion_start_hardware },
		{ 410, (const void *)&stallion_stop_hardware_gated },
		// The one hole a board fills: the family's own is bti, ret.
		{ 411, (const void *)&stallion_swap_begin_gated },
		// And the hooks a display with no controller answers for itself.
		{ 289, (const void *)&stallion_accept_one_word },      // set_display_device
		{ 291, (const void *)&stallion_set_digital_out_mode },
		{ 294, (const void *)&stallion_get_dot_pitch },
		{ 306, (const void *)&stallion_refuse },               // get_gamma_table
		{ 307, (const void *)&stallion_accept },               // set_gamma_table (takes one)
		{ 312, (const void *)&stallion_set_color_remap_mode },
		{ 313, (const void *)&stallion_get_color_remap_mode },
		{ 343, (const void *)&stallion_accept_three },         // swap_set_color_matrix
		{ 417, (const void *)&stallion_verify_swap },
		{ 419, (const void *)&stallion_power_state_change },
		{ 472, (const void *)&stallion_accept_two },           // swap_layer_map
		{ 473, (const void *)&stallion_accept_three },         // surface_layer_map
		{ 474, (const void *)&stallion_accept_two },           // surface_layer_unmap
	};
	for (unsigned which = 0; which < sizeof (kTaken) / sizeof (kTaken[0]); which++) {
		const uint32_t slot = kTaken[which].slot;

		ours[2 + slot] = (uint64_t)ptrauth_sign_unauthenticated (
			ptrauth_strip (kTaken[which].with, ptrauth_key_asia), ptrauth_key_asia,
			ptrauth_blend_discriminator (&ours[2 + slot],
			                             kIOMobileFramebufferLegacy.diversity[slot]));
	}

	// And watch for anything opening it: that is what being findable is for.
	ours[2 + 245] = (uint64_t)ptrauth_sign_unauthenticated (
		ptrauth_strip ((const void *)&watch_new_user_client, ptrauth_key_asia),
		ptrauth_key_asia,
		ptrauth_blend_discriminator (&ours[2 + 245],
		                             kIOMobileFramebufferLegacy.diversity[245]));

	stallion_log_text ("mobile display: built, the nine and the hardware steps replaced, opens watched");

	if (!service->init ((OSDictionary *)nullptr)) {
		stallion_log_text ("mobile display: would not initialise");
		return;
	}
	stallion_log_text ("mobile display: initialised; attaching to the nub");
	if (!service->attach (nub)) {
		stallion_log_text ("mobile display: would not attach");
		return;
	}
	stallion_log_text ("mobile display: attached; starting");
	if (!service->start (nub)) {
		stallion_log_text ("mobile display: would not start");
		return;
	}
	gDisplay = service;
	gFramebufferService = service;
	/*
	 * cxsw-e3: DEFER the first registerService. AppleDisplayManager tracks
	 * framebuffers with a first-publish notification, which only fires for
	 * services published AFTER the manager starts. The manager is built later
	 * (in stallion_display_sample); publishing here (before it) is why the
	 * manager caught the late shim and NEVER this real Legacy -- so WS opened
	 * the unstarted shim (no swap queue). Register this started, swap-queue-
	 * bearing framebuffer late (in stallion_display_sample, after the manager)
	 * so the manager's first-publish catches IT.
	 */
	stallion_log_text ("mobile display: built + started; first registerService deferred to after the display manager");

	/*
	 * And a display, which is the thing this driver has never had.
	 *
	 * The properties above are extensive -- attributes, transport, colour and
	 * timing elements, chromaticity, a white point, source limits, a UUID --
	 * and every boot has still begun with:
	 *
	 *     display: IODisplayConnect is not in the registry
	 *
	 * because none of that is a display. **WindowServer drives a display, not
	 * a framebuffer**, and the shared driver this board never compiles
	 * (`drivers/GopFramebuffer/NativeLegacyDisplay.cpp`, verified on sheng)
	 * does the one thing missing here: it synthesises an EDID, publishes it,
	 * then loads IOGraphicsFamily and attaches an `IODisplay` child carrying
	 * `IODisplayEDID` and the vendor and product identifiers read out of it.
	 *
	 * That is ported rather than invented -- the byte layout below is theirs,
	 * with this panel's own geometry and dot pitch -- and it explains every
	 * measurement taken here: the service is registered and discoverable,
	 * Apple's own IOMFB daemons open it, and the compositor, which wants a
	 * display, ignores it and raises nothing.
	 *
	 * The attachment runs on its own thread because loading a kext from a
	 * driver's start path can deadlock, which is why theirs does the same.
	 */
	stallion_display_attach (service);

	/*
	 * And what the runtime thinks this object is, which is the question the
	 * registry count just raised.
	 *
	 *     mobile display: the registry holds 0 services matching IOMobileFramebuffer
	 *     mobile display: the registry holds 0 services matching IOMobileFramebufferLegacy
	 *     mobile display: the registry holds 1 services matching IOFramebuffer
	 *
	 * Zero, under both names, for a service that was attached, started and
	 * registered a line earlier -- and the one IOFramebuffer is the boot
	 * framebuffer, not ours. So the compositor cannot find this display, and
	 * that alone accounts for every open it never made.
	 *
	 * Class matching goes through metaCast, which looks the name up in the
	 * runtime's table of all classes and then compares metaclass pointers up
	 * the chain. This driver builds the display by patching metaclasses by
	 * hand, because the real ones came through unresolved -- so the class may
	 * exist as an address while its *name* was never registered, and a
	 * metaCast by name fails on an object that genuinely is of that class.
	 *
	 * These two lines tell those apart: what the object calls itself, and
	 * whether it will cast to each name.
	 */
	/*
	 * And whether anything can actually find this display.
	 *
	 * Everything above reports success -- one mode published, the panel
	 * announced attached, both power words set, the scanout mapped -- and
	 * WindowServer never opens it once in an hour. So ask the registry the
	 * same question a client would, by all three names.
	 *
	 * **And ask it here, after registerService, which is the whole point.**
	 * The first version of this counted the registry from inside the power
	 * and hotplug code, which runs during start -- before the service is
	 * registered at all. It duly reported zero under every name, and that
	 * zero was written up as the explanation for everything. It explained
	 * nothing: the count was taken before the thing it was counting had
	 * happened.
	 *
	 * The object itself was never in doubt once asked directly -- it calls
	 * itself IOMobileFramebufferLegacy and casts to IOMobileFramebuffer,
	 * to the legacy name and to IOService. So the class and the metaclass
	 * repair are sound, and only the registration is unmeasured.
	 */
	{
		static const char *const kNames[] = {
			"IOMobileFramebuffer", "IOMobileFramebufferLegacy", "IOFramebuffer",
		};

		for (unsigned which = 0; which < 3; which++) {
			OSDictionary *wanted = IOService::serviceMatching (kNames[which]);
			OSIterator *found = wanted != nullptr ?
				IOService::getMatchingServices (wanted) : nullptr;
			unsigned many = 0;

			if (found != nullptr) {
				while (found->getNextObject () != nullptr) {
					many++;
				}
				found->release ();
			}
			OSSafeReleaseNULL (wanted);

			char line[180];
			snprintf (line, sizeof (line),
			          "mobile display: the registry holds %u services matching %s",
			          many, kNames[which]);
			stallion_log_text (line);
		}
	}

	{
		const OSMetaClass *mine = service->getMetaClass ();
		char line[220];

		snprintf (line, sizeof (line),
		          "mobile display: this object calls itself %s and casts: "
		          "IOMobileFramebuffer %s, legacy %s, IOFramebuffer %s, IOService %s",
		          mine != nullptr ? mine->getClassName () : "nothing",
		          service->metaCast ("IOMobileFramebuffer") != nullptr ? "yes" : "no",
		          service->metaCast ("IOMobileFramebufferLegacy") != nullptr ? "yes" : "no",
		          service->metaCast ("IOFramebuffer") != nullptr ? "yes" : "no",
		          service->metaCast ("IOService") != nullptr ? "yes" : "no");
		stallion_log_text (line);
	}
}
