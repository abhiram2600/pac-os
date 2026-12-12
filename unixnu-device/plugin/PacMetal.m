// The plugin Metal loads for this board's accelerator.
//
// Metal's contract with a plugin is small at the door and large behind it.
// The door is one method, read off Apple's own plugin on a Mac:
//
//     -[AGXPrincipalDevice initWithAcceleratorPort:]
//
// and nothing else is in that class. What it returns has to answer the
// device protocol, which on that generation is 243 selectors -- far more than
// a desktop at rest actually uses, and there is no list of which.
//
// So this asks. The device here implements nothing and forwards everything:
// every selector Metal sends is written to the kernel log through the
// accelerator's properties, which is the only channel out of a process on
// this board, and then answered with zero. Metal will give up somewhere, and
// where it gives up, and what it asked on the way, is the specification for
// the real thing.
#import <Foundation/Foundation.h>
#include <IOKit/IOKitLib.h>
#include <objc/runtime.h>
#include <objc/message.h>
#include <dlfcn.h>
#include <stdlib.h>

/*
 * The real superclass, captured once.
 *
 * Every `objc_msgSendSuper` here used `gBase`,
 * and that is **wrong whenever `self` is not exactly a `PacPrincipalDevice`.**
 * Metal subclasses device classes at runtime, so for such an instance
 * `object_getClass(self)` is Metal's subclass and its superclass is
 * `PacPrincipalDevice` -- which means `objc_msgSendSuper` re-enters **our own
 * implementation** and recurses to the stack guard page. That is precisely the
 * SIGSEGV the crash report showed, with six `pac_new_queue_with_descriptor`
 * frames stacked up.
 *
 * I noticed this pattern earlier, reasoned that it was "fine in practice
 * because `pac_init_with_port` has always used it", and moved on. It was fine
 * for that one because at `init` time the instance really is a
 * `PacPrincipalDevice`. It is not fine in general, and the difference cost a
 * crash plus several boots of investigating it as though it were Apple's.
 *
 * The superclass is fixed at registration and never changes, so storing it is
 * both correct and simpler than asking at every call.
 */



// Everything this plugin learns has to leave the process somehow, and the
// kernel log is the only thing read back after a boot. A property set on the
// accelerator becomes a line in it.
static void
say (NSString *text)
{
	/*
	 * **Name the process in every line.**
	 *
	 * Every `plugin:` line in every log so far has been ambiguous about
	 * which process produced it, and that ambiguity has now cost real
	 * conclusions. This boot's two `initWithAcceleratorPort:` lines were
	 * both **watchdogd's** -- each immediately preceded by
	 * `renderer: watchdogd read ...` -- so WindowServer never created a
	 * device at all, which would leave its `MTLCopyAllDevices` empty and
	 * null the compositor at the very first `cbz`. Earlier boots were read
	 * as "WindowServer loaded the plugin" on no stronger evidence than
	 * `plugin:` lines appearing somewhere in the same log.
	 *
	 * `getprogname()` is free, cannot fail, and settles it in every line
	 * from here on.
	 */
	text = [NSString stringWithFormat:@"[%s] %@", getprogname(), text];

	/* Cache overlay: no writable globals. Re-find the IOAccelerator each call
	 * (it lives in a read-only cache page; a cached global cannot be written). */
	io_service_t acc = IO_OBJECT_NULL;
	CFMutableDictionaryRef wanted = IOServiceMatching("IOAccelerator");
	io_iterator_t found = IO_OBJECT_NULL;

	if (wanted == NULL ||
	    IOServiceGetMatchingServices(kIOMainPortDefault, wanted, &found) != KERN_SUCCESS) {
		return;
	}
	acc = IOIteratorNext(found);
	IOObjectRelease(found);
	if (acc == IO_OBJECT_NULL) {
		return;
	}
	NSDictionary *line = @{ @"log": text };
	IORegistryEntrySetCFProperties(acc, (__bridge CFDictionaryRef)line);
	IOObjectRelease(acc);
}

@interface PacDevice : NSObject
@end

@implementation PacDevice

/*
 * Both halves of the gate say the same thing, in their own assertions:
 *
 *   IOGPU:  [self conformsToProtocol:@protocol(MTLDeviceSPI)]
 *   Metal:  [newDevice conformsToProtocol:@protocol(MTLDeviceSPI)]
 *
 * MTLDeviceSPI is private and there is no header for it here, so conformance
 * is claimed rather than declared. A device that answers no is refused before
 * it is asked anything, which is what happened to the first one.
 */
- (BOOL)conformsToProtocol:(Protocol *)protocol
{
	say([NSString stringWithFormat:@"device asked to conform to %s",
	     protocol != NULL ? protocol_getName(protocol) : "?"]);
	return YES;
}

- (BOOL)respondsToSelector:(SEL)selector
{
	// Everything, because everything is forwarded. Saying no here is how a
	// device gets skipped rather than asked.
	(void)selector;
	return YES;
}

/*
 * Nothing is implemented, so everything arrives here. The selector is named
 * and the answer is zero, which for a pointer is nil and for a count is none
 * -- wrong for almost everything, and enough to see how far Metal walks
 * before it stops.
 */
- (NSMethodSignature *)methodSignatureForSelector:(SEL)selector
{
	NSMethodSignature *known = [super methodSignatureForSelector:selector];

	if (known != nil) {
		return known;
	}
	// Everything returns a pointer-sized value and takes an object and a
	// selector: enough for the forwarder to run and to answer zero.
	return [NSMethodSignature signatureWithObjCTypes:"@@:"];
}

- (void)forwardInvocation:(NSInvocation *)invocation
{
	say([NSString stringWithFormat:@"device asked %@",
	     NSStringFromSelector([invocation selector])]);
	void *nothing = NULL;
	[invocation setReturnValue:&nothing];
}

@end

/*
 * The principal class is built at load time, because it has to descend from
 * a class whose header does not exist here.
 *
 * IOGPU names the method Metal calls -- -[IOGPUMetalDevice
 * initWithAcceleratorPort:options:] -- and a plugin class that merely
 * answers that selector is loaded and never asked, which is what two boots
 * showed. What the registration wants is a class of that family, so this
 * makes one: objc_allocateClassPair below IOGPUMetalDevice, named as
 * MetalPluginClassName says, with the initializer and the protocol claim
 * added to it. IOGPUMetalDevice itself carries a good deal of a device
 * already -- resource pools, acceleration structures, shared memory -- and
 * whatever its own initializer does is the next thing worth knowing.
 */
static id
pac_init_with_port (id self, SEL selector, io_service_t port, id options)
{
	(void)selector;
	/*
	 * **Log the port, because the compositor searches for it.**
	 *
	 * `CompositorMetal::new_compositor` enumerates `MTLCopyAllDevices()`
	 * and, for each device, sends **`acceleratorPort`** and compares the
	 * 32-bit result against a value it already holds:
	 *
	 *     bl   <"acceleratorPort">
	 *     cmp  w0, w21
	 *     b.eq <found it>
	 *     ...                      ; otherwise keep looking
	 *     cbz  x0, <fail>          ; list exhausted -> null compositor
	 *
	 * So a device that exists, answers when asked for directly, and is in
	 * the list can still produce a null compositor simply by **not
	 * matching**. That fits every symptom: the device is real, the queue is
	 * real, and nothing downstream of the match is ever reached -- which is
	 * why the sampler and library watches never fired.
	 *
	 * This is the port we are handed, logged without calling anything new.
	 * (The stubs were decoded offline: a cache stub's GOT slot holds a
	 * slide-info v3 auth pointer whose low 32 bits are an offset from the
	 * cache base `0x180000000` -- `scratchpad/stub.py`. That is how
	 * `MTLCopyAllDevices` and `acceleratorPort` were identified without
	 * touching the board.)
	 */
	say([NSString stringWithFormat:
	     @"initWithAcceleratorPort: port %u (0x%x), options %@",
	     (unsigned)port, (unsigned)port,
	     options != nil ? NSStringFromClass([options class]) : @"none"]);
	struct objc_super up = { self, objc_getClass("IOGPUMetalDevice") };
	id (*send) (struct objc_super *, SEL, io_service_t, id) =
		(id (*) (struct objc_super *, SEL, io_service_t, id))objc_msgSendSuper;
	id result = send(&up, selector, port, options);

	say(result != nil ? @"super gave a device" : @"super gave nothing");
	if (result != nil) {
		// The exact value `new_compositor` compares against. One message
		// send to an object whose class implements it, inside a method
		// that already returned -- not the kind of call that has broken
		// boots here (those enumerated or loaded).
		unsigned (*ask)(id, SEL) = (unsigned (*)(id, SEL))objc_msgSend;

		say([NSString stringWithFormat:
		     @"principal acceleratorPort answers %u",
		     ask(result, sel_registerName("acceleratorPort"))]);
	}
	return result;
}

static BOOL
pac_conforms (id self, SEL selector, Protocol *protocol)
{
	(void)self;
	(void)selector;
	say([NSString stringWithFormat:@"principal asked to conform to %s",
	     protocol != NULL ? protocol_getName(protocol) : "?"]);
	return YES;
}


/*
 * Anything else that is asked of the principal device.
 *
 * WindowServer aborted three boots running with
 *
 *   *** Terminating app due to uncaught exception 'NSInvalidArgumentException',
 *   reason: '-[PacPrincipalDevice featureProfile]: unrecognized selector sent
 *   to instance 0x7570db8000'
 *
 * and `PacPrincipalDevice` is **ours** -- the only `*PrincipalDevice` class in
 * the whole shared cache is `AGXPrincipalDevice`, so the name in that message
 * could only have come from this file. Our stub answers
 * `initWithAcceleratorPort:options:` and `conformsToProtocol:` and nothing
 * else, and an Objective-C object that does not recognise a selector raises
 * rather than returning zero.
 *
 * `featureProfile` gets a real implementation below because it is the one
 * actually asked for. These two make every *future* unknown selector answer
 * zero instead of killing the process: a method signature generic enough for
 * the runtime to unpack a call, and an invocation handler that logs the name
 * and zero-fills the return.
 *
 * That is a defensible shape for a stub plugin rather than a trick -- it
 * reports what was wanted, so the ones that matter can be written properly,
 * and it costs a log line instead of a boot each time.
 */
static NSMethodSignature *
pac_signature_for (id self, SEL selector, SEL wanted)
{
	/*
	 * **Ask the superclass first.** The old version answered `"Q@:"` for
	 * every selector it was asked about, which was wrong twice over:
	 *
	 *   - it fabricated a signature even for selectors `IOGPUMetalDevice`
	 *     knows perfectly well, so ordinary dispatch was diverted into
	 *     forwarding; and
	 *   - `"Q@:"` describes a two-argument call, so for a selector with
	 *     arguments the `NSInvocation` built from it describes the wrong
	 *     frame, and CoreFoundation's forwarding machinery re-entered --
	 *     the nine repeated return addresses in the kernel's
	 *     `exit frames` line, and the stack overflow.
	 *
	 * Removing the pair proved it was the recursion, and also proved the
	 * pair was **needed**: without it the next boot aborted on an uncaught
	 * `objc_exception_throw` through CoreFoundation's forwarding path --
	 * an unrecognised selector. So the net is real and the net was broken.
	 *
	 * This version only answers for selectors nobody implements, and
	 * **says which one**, because that name is the actual fix: a selector
	 * worth implementing properly rather than absorbing.
	 */
	struct objc_super up = { self, objc_getClass("IOGPUMetalDevice") };
	id (*onward)(struct objc_super *, SEL, SEL) =
		(id (*)(struct objc_super *, SEL, SEL))objc_msgSendSuper;
	const id known = onward(&up, selector, wanted);

	if (known != nil) {
		return known;
	}

	static unsigned long long unknowns = 0;

	unknowns++;
	if (unknowns <= 12) {
		say([NSString stringWithFormat:@"principal has no -%s (unknown %llu)",
		     sel_getName(wanted), unknowns]);
	}
	/*
	 * **The arity, not the return type, was the bug.**
	 *
	 * The comment above diagnosed `"Q@:"` correctly -- "describes a
	 * two-argument call, so for a selector with arguments the
	 * `NSInvocation` built from it describes the wrong frame" -- and then
	 * the fix changed `Q` to `v` and left the arity at two. A forwarded
	 * selector that takes arguments then makes CoreFoundation call
	 * `-[NSInvocation setArgument:atIndex:]` for index 2 or beyond, which
	 * is out of range, and NSInvocation answers an out-of-range index by
	 * trapping:
	 *
	 *     pc  CoreFoundation ___NSI0 + 672
	 *     lr  CoreFoundation -[NSInvocation setArgument:atIndex:] + 304
	 *
	 * which is exactly how WindowServer died under MPS.
	 *
	 * An Objective-C selector carries its own arity: one argument per
	 * colon. The types are not knowable from the name, but every argument
	 * Metal passes is pointer-sized, so `Q` per colon gives a frame of the
	 * right shape and the right size. Void return still promises nothing.
	 */
	const char *const spelling = sel_getName(wanted);
	unsigned colons = 0;

	for (const char *c = spelling; *c != 0; c++) {
		colons += *c == ':';
	}

	char types[80];
	size_t at = 0;

	types[at++] = 'v';
	types[at++] = '@';
	types[at++] = ':';
	while (colons-- != 0 && at < sizeof(types) - 1) {
		types[at++] = 'Q';
	}
	types[at] = 0;
	return [NSMethodSignature signatureWithObjCTypes:types];
}

static void
pac_forward (id self, SEL selector, NSInvocation *invocation)
{
	(void)self;
	(void)selector;

	unsigned long long nothing = 0;

	/*
	 * Only set a return value if the signature has one. The signatures
	 * fabricated above return void, and `setReturnValue:` on a void
	 * signature is the same out-of-range mistake as setting an argument
	 * past the end -- the reason this file now derives arity from the
	 * selector's colons.
	 */
	NSMethodSignature *const shape = [invocation methodSignature];
	const char *const returns = shape != nil ? [shape methodReturnType] : "v";

	say([NSString stringWithFormat:@"principal was asked for -%s (returns %s) and said zero",
	     sel_getName([invocation selector]), returns]);
	if (returns[0] != 'v') {
		[invocation setReturnValue:&nothing];
	}
}

/*
 * The feature profile, which is the selector that killed three boots.
 *
 * `AGXPrincipalDevice` answers this with an integer describing what the GPU
 * can do. Zero is the honest answer for a plugin that advertises nothing, and
 * it is a number rather than an exception, which is the whole difference.
 */
/*
 * **Do not count the device list from inside this plugin. Two boots, two
 * different failures, both self-inflicted.**
 *
 *   1. `dlopen("Metal.framework/Metal")` during class registration killed the
 *      process outright -- dyld reentrancy, since Metal is loading this very
 *      bundle.
 *   2. `dlsym(RTLD_DEFAULT, "MTLCopyAllDevices")` plus a call to it on the
 *      first `featureProfile` was no better: `featureProfile` stopped being
 *      called at all, the plugin's log ending at `conformsToProtocol:` where
 *      three `feature profile` lines used to follow. Enumerating devices from
 *      inside a device's own method re-enters the thing being enumerated.
 *
 * The measurement perturbs what it measures, which is the fourth instance of
 * that in this file (the queue override's recursion, the class probe's PAC
 * panic, the sampler/library watches that were never reached, and this). The
 * question -- how many devices WindowServer's process can enumerate -- is
 * real, and the way to answer it is **not** from inside the plugin.
 *
 * `pac_count_the_devices` is kept, uncalled, so the next attempt starts from
 * what is already known rather than rediscovering it.
 */

static void __attribute__((unused))
pac_count_the_devices (void)
{
	id (*copy_all)(void) = (id (*)(void))dlsym(RTLD_DEFAULT, "MTLCopyAllDevices");

	if (copy_all == NULL) {
		say(@"principal: MTLCopyAllDevices is not in this address space");
		return;
	}
	const id all = copy_all();
	unsigned long how_many = 0;

	if (all != nil) {
		unsigned long (*ask)(id, SEL) = (unsigned long (*)(id, SEL))objc_msgSend;

		how_many = ask(all, sel_registerName("count"));
	}
	say([NSString stringWithFormat:
	     @"principal sees %lu Metal device(s) in this process", how_many]);
}

static unsigned long long
pac_feature_profile (id self, SEL selector)
{

	(void)self;
	(void)selector;
	/*
	 * Log the **value**, not just the fact.
	 *
	 * The boot that changed this from 0 to 8 produced a log identical to the
	 * boot before it -- same twelve plugin lines -- because the message said
	 * only "asked for its feature profile" and never what was answered. So
	 * the change could not be distinguished from the bundle not having
	 * loaded at all, and a boot was spent on an unverifiable fix. A probe
	 * that cannot show its own effect is as useless as one that is silent.
	 */
	{
		static unsigned long long asked = 0;

		asked++;
		say([NSString stringWithFormat:
		     @"principal asked for its feature profile (call %llu) and "
		     @"answered 8", asked]);
	}
	/*
	 * **8, not 0.** Zero is not a value this enum has.
	 *
	 * Every AGX Metal plugin on the system volume implements this, and all
	 * sixteen of them are a two-instruction function -- `movz w0, #N; ret`
	 * -- read straight out of the shared cache:
	 *
	 *   AGXG13GFamilyDevice  8     AGXG16GFamilyDevice 11
	 *   AGXG13XFamilyDevice  8     AGXG16XFamilyDevice 11
	 *   AGXG14GFamilyDevice  9     AGXG17FamilyDevice  11
	 *   AGXG14XFamilyDevice  9     AGXG17GFamilyDevice 12
	 *   AGXG15GFamilyDevice 10     AGXG17XFamilyDevice 12
	 *   AGXG15XFamilyDevice 10     AGXG18GFamilyDevice 13
	 *                              AGXG19FamilyDevice  13
	 *
	 * The range is 8 to 13 and nothing answers 0. The previous comment here
	 * said zero was "the honest answer for a plugin that advertises
	 * nothing" -- but this is not a count or a bitfield where zero means
	 * none, it is an enum of GPU generations, and zero is simply outside
	 * it. An out-of-range enum is not modesty, it is an invalid answer.
	 *
	 * This matters because of what the boot showed: our device is created,
	 * conforms to `MTLDevice` and `MTLDeviceSPI`, is asked for its feature
	 * profile three times -- and then Metal **never speaks to it again**.
	 * No further selector, not even through the `forwardInvocation:`
	 * fallback, which would have logged one. Meanwhile
	 * `-[_MTLDevice newCommandQueueWithMaxCommandBufferCount:]` is called
	 * in a loop on some *other* device object. Feature profile is the last
	 * thing Metal learns before giving up on ours.
	 *
	 * 8 rather than 13: it is the oldest generation in the table and so
	 * demands the least of the hardware. Claiming to be an G19 would invite
	 * every feature Apple has added since.
	 */
	return 8;
}

/*
 * The command-queue overrides are gone, and they were the crash.
 *
 * WindowServer's crash report named it outright:
 *
 *   EXC_BAD_ACCESS / SIGSEGV, KERN_PROTECTION_FAILURE
 *   "Could not determine thread index for stack guard region"   <- stack overflow
 *
 *     objc_class::realizeIfNeeded()
 *     _objc_rootAllocWithZone
 *     +[MTLCommandQueueDescriptor allocWithZone:]
 *     -[_MTLDevice newCommandQueueWithMaxCommandBufferCount:]
 *     pac_new_queue_with_descriptor        <- ours
 *     pac_new_queue_with_descriptor        <- ours
 *     pac_new_queue_with_descriptor        <- ours   (six deep and climbing)
 *     invocation function for block in MetalContext::InitCommandQueue()
 *
 * `IOGPUMetalDevice`'s `newCommandQueueWithDescriptor:` routes **through the
 * device wrapper**, and the wrapper calls back down to the device -- so an
 * override that calls `super` inserts itself into a cycle and recurses until
 * the stack guard page is hit. The `alloc` crashing on a "bad class" was never
 * a bad class; it was the last allocation before the stack ran out.
 *
 * Two things follow, and both are mine:
 *
 * 1. **The instrument caused the failure it was investigating.** There was no
 *    SIGSEGV before these overrides existed; earlier boots died by jetsam and
 *    by EXC_GUARD. I then spent boots investigating the crash as if it were
 *    pre-existing, including the whole `IOHIDSystem` detour.
 * 2. **I read "no log line" as "never called".** The `say()` was placed
 *    *after* the `super` call, which never returns -- so an override firing
 *    thousands of times produced no output, and I concluded Metal never asked
 *    our device for a queue. It asked constantly. Log before the call as well
 *    as after, or the absence of a line means nothing.
 *
 * The eleven report-only size getters are removed too: they answered, their
 * values are in the notes, and scaffolding that has reported its number is
 * just more surface for this kind of mistake. `featureProfile` and
 * `maxBufferLength` stay, because they are fixes rather than probes.
 */

/*
 * The queue call again -- correctly this time, and saying so before it goes.
 *
 * The previous version of this recursed to death because it took `super` from
 * `object_getClass(self)`; with `gBase` that cannot happen. And the log line
 * now comes **before** the call as well as after, because last time the only
 * `say()` was afterwards, the call never returned, and thousands of
 * invocations produced no output -- from which I concluded the selector was
 * never sent. An absence of output has to be impossible, not merely unlikely.
 *
 * This is still a probe and still changes nothing: log, call the inherited
 * implementation, log the result, return it. The 6.3 GB retry loop is back now
 * that the crash is gone, so this is the call that is failing, and its return
 * value is the next fact needed.
 */
/*
 * **`ns_returns_retained`, because this is a `new...` method.**
 *
 * `newCommandQueueWithDescriptor:` is in the `new` family: the caller owns
 * what comes back, at +1. This IMP is a C function compiled with ARC, and ARC
 * does not know the selector's family -- for a C function returning `id` it
 * inserts `objc_autoreleaseReturnValue`. So the queue went back effectively
 * balanced, Metal released it as its owner, and the object died under it:
 *
 *     SkyLight    WSGetCompositorMetal + 252
 *     SkyLight    CompositorMetal::new_compositor + 660
 *     libdispatch _dispatch_client_callout
 *     SkyLight    MetalContext::InitCommandQueue()_block_invoke + 32
 *     libobjc     objc_release_x0 + 16          <- SIGSEGV
 *
 * A crash *in a release* is the signature of an ownership mismatch, not of a
 * bad queue -- the queue was built, handed over, and then freed twice. The
 * attribute tells ARC the return is +1 and the autorelease goes away.
 */
static id pac_new_queue_with_descriptor (id self, SEL selector, id descriptor)
	__attribute__((ns_returns_retained));

/*
 * Log-and-forward for the calls that build a compositor.
 *
 * `CompositorMetal::new_compositor` ends with six null checks on its own
 * fields (`+0x108` through `+0x128`, plus one more) and a call on `+0xa8`,
 * every one of them bailing out -- and those fields are filled after the
 * device, the command queue and the two dispatch queues. They are Metal
 * libraries, functions and pipeline states.
 *
 * None of those calls is visible to this plugin today: `forwardInvocation:`
 * only fires for selectors **nobody** implements, and `IOGPUMetalDevice`
 * implements a great many, so "Metal stopped talking to us" and "Metal is
 * talking to us through methods we cannot see" look identical. That exact
 * confusion is written up in this file already; these overrides end it for
 * the four calls that matter.
 *
 * Each one asks the superclass and reports what came back, changing nothing.
 * `nil` from any of them names the field `new_compositor` is failing on.
 */
/*
 * `newSamplerStateWithDescriptor:` -- the call that actually fills the fields.
 *
 * The four library/pipeline overrides were **never called once**, which
 * refuted the guess behind them in a single boot. Finding the stores instead
 * of guessing at them:
 *
 *     bl   <"newSamplerStateWithDescriptor:">
 *     str  x0, [x19, #0x108]      ; and 0x110, 0x118, 0x120, 0x128
 *
 * All five of `new_compositor`'s null-checked fields are **sampler states**.
 * No library, no pipeline state, no shader anywhere near them -- which also
 * means the earlier conclusion that "the compositor needs a Metal
 * implementation that can build a library and pipeline states" was reasoning
 * ahead of the evidence. Five sampler states is a far smaller thing.
 *
 * `_MTLSamplerState` exists in Metal with `-initWithDevice:samplerDescriptor:`,
 * the same shape as `IOGPUMetalCommandQueue`'s initialiser, so if the
 * inherited call answers nil there is a known way to build one.
 *
 * Log and forward first. Five calls, so the count distinguishes "all five
 * fail" from "the third one does".
 */
static id
pac_new_sampler_state (id self, SEL selector, id descriptor)
{
	static unsigned asked = 0;
	struct objc_super up = { self, objc_getClass("IOGPUMetalDevice") };
	id (*onward)(struct objc_super *, SEL, id) =
		(id (*)(struct objc_super *, SEL, id))objc_msgSendSuper;
	const id sampler = onward(&up, selector, descriptor);

	asked++;
	if (asked <= 8) {
		say([NSString stringWithFormat:
		     @"principal newSamplerState (%u) -> %@", asked,
		     sampler == nil ? @"NIL" : NSStringFromClass([sampler class])]);
	}
	return sampler;
}

static id
pac_new_default_library (id self, SEL selector)
{
	struct objc_super up = { self, objc_getClass("IOGPUMetalDevice") };
	id (*onward)(struct objc_super *, SEL) =
		(id (*)(struct objc_super *, SEL))objc_msgSendSuper;
	const id library = onward(&up, selector);

	say([NSString stringWithFormat:@"principal newDefaultLibrary -> %@",
	     library == nil ? @"NIL" : NSStringFromClass([library class])]);
	return library;
}

static id
pac_new_library_with_data (id self, SEL selector, id data, id *error)
{
	struct objc_super up = { self, objc_getClass("IOGPUMetalDevice") };
	id (*onward)(struct objc_super *, SEL, id, id *) =
		(id (*)(struct objc_super *, SEL, id, id *))objc_msgSendSuper;
	const id library = onward(&up, selector, data, error);

	say([NSString stringWithFormat:
	     @"principal newLibraryWithData: -> %@",
	     library == nil ? @"NIL" : NSStringFromClass([library class])]);
	return library;
}

static id
pac_new_render_pipeline (id self, SEL selector, id descriptor, id *error)
{
	static unsigned asked = 0;
	struct objc_super up = { self, objc_getClass("IOGPUMetalDevice") };
	id (*onward)(struct objc_super *, SEL, id, id *) =
		(id (*)(struct objc_super *, SEL, id, id *))objc_msgSendSuper;
	const id state = onward(&up, selector, descriptor, error);

	asked++;
	if (asked <= 6) {
		say([NSString stringWithFormat:
		     @"principal newRenderPipelineState (%u) -> %@", asked,
		     state == nil ? @"NIL" : NSStringFromClass([state class])]);
	}
	return state;
}

static id
pac_new_compute_pipeline (id self, SEL selector, id function, id *error)
{
	static unsigned asked = 0;
	struct objc_super up = { self, objc_getClass("IOGPUMetalDevice") };
	id (*onward)(struct objc_super *, SEL, id, id *) =
		(id (*)(struct objc_super *, SEL, id, id *))objc_msgSendSuper;
	const id state = onward(&up, selector, function, error);

	asked++;
	if (asked <= 6) {
		say([NSString stringWithFormat:
		     @"principal newComputePipelineState (%u) -> %@", asked,
		     state == nil ? @"NIL" : NSStringFromClass([state class])]);
	}
	return state;
}

static id
pac_new_queue_with_descriptor (id self, SEL selector, id descriptor)
{
	static unsigned long long asked = 0;

	(void)selector;
	(void)descriptor;
	asked++;
	if (asked <= 3) {
		say([NSString stringWithFormat:
		     @"principal asked for a queue by descriptor (call %llu); "
		     @"answering nil without entering the superclass", asked]);
	}
	/*
	 * **Do not call `super` here.** `gBase` was not enough.
	 *
	 * The note above this function already records the mechanism and I did
	 * not follow it to its conclusion: `IOGPUMetalDevice`'s
	 * `newCommandQueueWithDescriptor:` *routes through the device wrapper,
	 * and the wrapper calls back down to the device*. With `gBase` the
	 * `super` send reaches Apple's implementation correctly -- and that
	 * implementation comes back through the wrapper to `self`, which is
	 * this class, which re-enters this function. Fixing which superclass
	 * was used never addressed the cycle; it only made the first hop right.
	 *
	 * Measured, in a daemon with no compositor in it:
	 *
	 *     type 99   about to ask for the command queue
	 *     (no type 100)
	 *     type 83   the child was killed by a signal
	 *
	 * A call that never returns and a signal death is the stack running
	 * out, which is the same SIGSEGV WindowServer dies with -- and it is
	 * ours, not Apple's.
	 *
	 * So answer `nil`. A `nil` queue is a failure Metal can see and report,
	 * instead of a stack overflow it cannot; and what Metal does with it is
	 * the next fact worth having. Returning a real queue means building one,
	 * which is the work after this.
	 */
	/*
	 * Name the queue class and its initialisers, once.
	 *
	 * `nil` stops the stack overflow but SkyLight then shuts the server
	 * down on a timer, so a real queue has to be built. The class Apple's
	 * own implementation would build exists in the shared cache --
	 * `IOGPUMetalCommandQueue`, alongside `IOGPUCommandQueue` -- and the
	 * only thing missing is how to initialise one.
	 *
	 * Enumerating it costs nothing and settles it, where guessing an
	 * initialiser costs a boot each time. Still returns `nil` this boot:
	 * one change, one measurement.
	 */
	if (asked == 1) {
		static const char *const names[] = {
			"IOGPUMetalCommandQueue", "IOGPUCommandQueue", "_MTLCommandQueue"
		};

		for (unsigned which = 0; which < 3; which++) {
			Class found = objc_getClass(names[which]);

			if (found == Nil) {
				say([NSString stringWithFormat:@"queue: no class %s", names[which]]);
				continue;
			}
			unsigned count = 0;
			Method *list = class_copyMethodList(found, &count);

			say([NSString stringWithFormat:@"queue: %s has %u methods, superclass %s",
			     names[which], count,
			     class_getSuperclass(found) != Nil
			         ? class_getName(class_getSuperclass(found)) : "none"]);
			for (unsigned m = 0; list != NULL && m < count; m++) {
				const char *spelling = sel_getName(method_getName(list[m]));

				if (strncmp(spelling, "init", 4) == 0) {
					say([NSString stringWithFormat:@"queue:   -%s %s", spelling,
					     method_getTypeEncoding(list[m])]);
				}
			}
			if (list != NULL) {
				free(list);
			}
		}
	}
	/*
	 * Build the queue Apple's own implementation would build.
	 *
	 * The enumeration named it exactly:
	 *
	 *     queue: IOGPUMetalCommandQueue has 25 methods, superclass _MTLCommandQueue
	 *     queue:   -initWithDevice:descriptor:                 @32@0:8@16@24
	 *     queue:   -initWithDevice:descriptor:args:argsSize:   ...
	 *
	 * The two-argument initialiser takes the device and the descriptor and
	 * nothing else, so it is the one to try; the four-argument form wants an
	 * `IOGPUDeviceNewCommandQueueArgs` ([1024c]iCC[2C]) that Apple's device
	 * fills in, and that is the fallback if this is not enough.
	 *
	 * **Re-entry guard.** `initWithDevice:descriptor:` may ask the device
	 * for something that routes back through the wrapper into this very
	 * function -- which is exactly how the stack overflow happened, and the
	 * reason it took several boots to see. A depth counter makes that
	 * impossible rather than unlikely: the inner call answers `nil` and the
	 * log says it happened.
	 */
	static unsigned depth = 0;

	if (depth != 0) {
		say(@"principal re-entered the queue call; answering nil to break the cycle");
		return nil;
	}

	Class made = objc_getClass("IOGPUMetalCommandQueue");
	if (made == Nil) {
		say(@"principal cannot find IOGPUMetalCommandQueue");
		return nil;
	}

	depth++;
	say(@"principal is building an IOGPUMetalCommandQueue (unmanaged locals)");
	/*
	 * **`__unsafe_unretained`, because ARC mismanages both of these.**
	 *
	 * `ns_returns_retained` alone did not fix the over-release -- the boot
	 * after it crashed at the same instruction, `objc_release_x0 + 16`.
	 * The attribute fixes the *return*; the *locals* were the other half.
	 *
	 * `class_createInstance` is a C function, so ARC assumes its result is
	 * unowned: it adds no retain, and still adds a release when the strong
	 * local goes out of scope. The instance is +1 from creation, ARC
	 * releases it once for `raw` and once more for `queue`, and the queue
	 * is freed under Metal -- which is exactly what a crash inside
	 * `objc_release` looks like.
	 *
	 * Unmanaged locals make ARC insert nothing at all, so the +1 from
	 * `class_createInstance` travels untouched to the caller that
	 * `ns_returns_retained` tells ARC owns it.
	 */
	__unsafe_unretained id queue = nil;
	/*
	 * **`+alloc`, not `class_createInstance`.**
	 *
	 * `watchdogd` creates an instance of this exact class with
	 * `class_createInstance` and survives -- codes 101-105 all appear, 104
	 * being "an instance was created" -- in the **same process** that then
	 * dies on the identical call here. So the class is realizable and
	 * "unrealizable class" is dead as an explanation; what differs is
	 * *when*: the probe runs on the main thread before Metal has a device,
	 * this runs inside Metal's `dispatch_once` for
	 * `MetalContext::InitCommandQueue`.
	 *
	 * `class_createInstance` allocates without going through the class's
	 * own `allocWithZone:`, so it does no realization and no cooperation
	 * with whatever Metal is doing to that class concurrently. `+alloc`
	 * does, and it is how every other object of this kind comes into
	 * existence.
	 *
	 * Said before and after, so the next log distinguishes "alloc killed
	 * it" from "alloc was fine and init killed it".
	 */
	say(@"principal is about to +alloc the queue class");
	id (*allocate)(Class, SEL) = (id (*)(Class, SEL))objc_msgSend;
	__unsafe_unretained id raw = allocate(made, sel_registerName("alloc"));

	/*
	 * **Pin it.** The last hand-built attempt died in
	 * `-[_MTLCommandQueue dealloc] -> dispatch_release` with method 7 never
	 * reached, which means the object was torn down *during* construction:
	 * `_MTLCommandQueue`'s own initialiser evidently lets go of it on a
	 * path our device does not satisfy, and its `dealloc` then releases a
	 * dispatch field that was never set.
	 *
	 * An extra retain makes that impossible. It leaks one object per queue
	 * created, which during bring-up is a trade worth making: a leaked
	 * queue is a number in a footprint, a freed one is a dead compositor.
	 */
	/*
	 * **One line per step, because the gap swallowed the answer.**
	 *
	 * Last boot logged `is building` and then the probe child died with
	 * nothing in between -- and the three statements in that gap
	 * (`class_createInstance`, `objc_retain`, asking the descriptor for
	 * `maxCommandBufferCount`) are indistinguishable from the log. The
	 * `maxCommandBufferCount` line was the first thing inside
	 * `if (raw != nil)`, so its absence does not even establish whether
	 * `raw` was nil.
	 *
	 * `say()` writes through to the kernel as it happens, so a line per
	 * step survives the crash and names it.
	 */
	say([NSString stringWithFormat:@"principal made a raw queue at %p", raw]);
	if (raw != nil) {
		// `objc_retain` is not declared by the ObjC headers under ARC.
		extern id objc_retain(id);

		(void)objc_retain(raw);
		say([NSString stringWithFormat:@"principal pinned it; descriptor is %p",
		     descriptor]);
	}

	if (raw != nil) {
		/*
		 * **The two-argument initialiser dies inside itself.**
		 *
		 * Last boot logged `principal is building an
		 * IOGPUMetalCommandQueue`, never logged a result, and the child
		 * was killed by a signal (type 83) -- with **no** `re-entered`
		 * line, so the depth guard never fired and this was not the
		 * recursion again. It died inside
		 * `-initWithDevice:descriptor:`, which evidently expects the
		 * device to supply things ours does not.
		 *
		 * So use the form that takes those things as an argument:
		 *
		 *     -initWithDevice:descriptor:args:argsSize:
		 *      @44@0:8@16@24^{IOGPUDeviceNewCommandQueueArgs=[1024c]iCC[2C]}32I40
		 *
		 * `[1024c] i C C [2C]` is 1024 + 4 + 1 + 1 + 2 = 1032 bytes,
		 * passed by pointer with its size. Zeroed: a queue with no
		 * special requests is the honest starting point, and a wrong
		 * field is a better failure than a missing one.
		 *
		 * `say()` here writes a property the kernel prints as it
		 * happens, so unlike `printf` it survives a signal death; the
		 * two lines bracket the call and localise a crash inside it.
		 */
		/*
		 * **A zero `maxCommandBufferCount` is what kills it.**
		 *
		 * `-[_MTLCommandQueue initWithDevice:descriptor:]`, disassembled:
		 *
		 *     bl   <maxCommandBufferCount>   ; asks the descriptor
		 *     cbz  x0, #0x1940f3cd8          ; zero -> bail
		 *
		 * and the bail path releases `self`, whose `dealloc` then calls
		 * `dispatch_release` on a field it never set -- the exact crash
		 * (`-[_MTLCommandQueue dealloc] + 180 -> _dispatch_release + 4`)
		 * that pinning the object did nothing for, because the release
		 * was never ours: it is Apple's own failure path.
		 *
		 * So read the count, say what it is, and give it a usable one if
		 * it is zero. 64 is what Metal itself passes through
		 * `newCommandQueueWithMaxCommandBufferCount:`.
		 */
		unsigned long (*ask)(id, SEL) = (unsigned long (*)(id, SEL))objc_msgSend;
		void (*tell)(id, SEL, unsigned long) =
			(void (*)(id, SEL, unsigned long))objc_msgSend;
		unsigned long buffers =
			descriptor != nil ? ask(descriptor, sel_registerName("maxCommandBufferCount")) : 0;

		say([NSString stringWithFormat:
		     @"principal descriptor asks for %lu command buffers", buffers]);
		if (buffers == 0 && descriptor != nil) {
			tell(descriptor, sel_registerName("setMaxCommandBufferCount:"), 64);
			buffers = ask(descriptor, sel_registerName("maxCommandBufferCount"));
			say([NSString stringWithFormat:
			     @"principal raised it to %lu, because zero makes Metal "
			     @"release the queue mid-init", buffers]);
		}

		unsigned char args[1032];
		id (*begin4)(id, SEL, id, id, void *, unsigned int) =
			(id (*)(id, SEL, id, id, void *, unsigned int))objc_msgSend;

		memset(args, 0, sizeof(args));
		say(@"principal entering initWithDevice:descriptor:args:argsSize:");
		queue = begin4(raw, sel_registerName("initWithDevice:descriptor:args:argsSize:"),
		               self, descriptor, args, (unsigned int)sizeof(args));
		say(@"principal returned from the four-argument initialiser");
	}
	depth--;

	say([NSString stringWithFormat:@"principal queue came back %@",
	     queue == nil ? @"NIL" : NSStringFromClass([queue class])]);
	return queue;
}

/*
 * `maxBufferLength`: answer 256 MB, because the inherited one answers **0**.
 *
 * The twelve numbers came back and eleven of them are fine. Metal asks our
 * device, in order:
 *
 *   initialKernelCommandShmemSize        16384
 *   initialSegmentListShmemSize          16384
 *   initialSidebandShmemSize             16384
 *   initialDebugBufferShmemSize           4096
 *   initialIOKernelCommandListShmemSize   4096
 *   registryID                          (asked)
 *   maxBufferLength                          0     <--
 *
 * and then stops. `numCommandBuffers`, `cmdBufArgsSize`,
 * `hwResourcePoolCount`, `sharedMemorySize` and
 * `recommendedMaxWorkingSetSize` are **never asked at all**, so the sequence
 * ends exactly here. A device whose largest possible buffer is zero bytes
 * cannot back a command queue, and Metal declines to build one -- which is the
 * whole reason `newCommandQueueWithDescriptor:` is never reached and the
 * wrapper loops instead.
 *
 * Unlike the `featureProfile` guess, this one is positional: it is the last
 * question asked before the silence, and the only zero among the answers.
 *
 * **256 MB, and deliberately not more.** It has to be non-zero to be a legal
 * answer, and large enough for a compositor's buffers, but SkyLight may well
 * size something from it -- and the last fortnight of this file is a 6 GB
 * allocation, so the smallest plausible number is the right one. If a queue is
 * created and something then complains about space, this is the first number
 * to raise.
 *
 * This is a **stopgap in the plugin, not the proper fix.** `maxBufferLength`
 * is inherited from `IOGPUMetalDevice`, which derives it from the
 * accelerator's own properties -- so the real repair is in
 * `StallionMobileDisplay.cpp`, publishing whatever property that getter reads.
 * Overriding here proves the diagnosis for the cost of one boot; finding the
 * property name is the follow-up.
 */
static unsigned long long
pac_max_buffer_length (id self, SEL selector)
{
	static BOOL said = NO;
	struct objc_super up = { self, objc_getClass("IOGPUMetalDevice") };
	unsigned long long (*onward)(struct objc_super *, SEL) =
		(unsigned long long (*)(struct objc_super *, SEL))objc_msgSendSuper;
	const unsigned long long inherited = onward(&up, selector);
	const unsigned long long ours = 256ULL * 1024 * 1024;

	if (!said) {
		said = YES;
		say([NSString stringWithFormat:
		     @"principal maxBufferLength: inherited %llu, answering %llu",
		     inherited, ours]);
	}
	return ours;
}

/*
 * Catch the uncaught exception ourselves.
 *
 * WindowServer aborts through `objc_exception_throw` ->
 * `std::terminate` -> `abort`, with CoreFoundation's forwarding frames
 * underneath -- an unrecognised selector. The **reason** string names the class
 * and the selector, and that name is the fix.
 *
 * Six boots went into trying to read it out of a crash report.
 * `/Library/Logs/DiagnosticReports` is **empty** -- `total 0`, nothing but `.`
 * and `..` -- and `/Library/Logs/CrashReporter` does not exist, so
 * `ReportCrash` writes nothing on this board however long I poll for it. The
 * one report that ever appeared was a `SIGSEGV` and has not recurred.
 *
 * But this bundle is loaded **inside WindowServer**, so it does not need
 * ReportCrash at all: `NSSetUncaughtExceptionHandler` runs in the dying
 * process, before `terminate`, with the exception object in hand. That is the
 * same string the report would have carried, obtained from the place it is
 * raised rather than from a file that is never written.
 *
 * I should have reached for this five boots ago. The report was the obvious
 * route and I kept repairing the route instead of asking whether the
 * information was available closer to hand.
 */
static void
pac_uncaught (NSException *trouble)
{
	say([NSString stringWithFormat:@"UNCAUGHT %@: %@",
	     [trouble name], [trouble reason]]);
	{
		NSArray *const where = [trouble callStackSymbols];
		NSUInteger shown = 0;

		for (id line in where) {
			if (shown++ >= 14) {
				break;
			}
			say([NSString stringWithFormat:@"  at %@", line]);
		}
	}
}

@interface PacBootstrap : NSObject
@end

@implementation PacBootstrap

/* Build (once) and return the PacPrincipalDevice class. Shared by +load (disk
 * dylib) and pac_principal_create (cache overlay entry). No writable global:
 * the one-time guard is the runtime's own class table (objc_getClass). */
static Class pac_build_principal(void)
{
	Class already = objc_getClass("PacPrincipalDevice");
	if (already != Nil) return already;
	say(@"bundle loaded");
	NSSetUncaughtExceptionHandler(pac_uncaught);
	say(@"uncaught handler installed");

	/*
	 * IOGPU is asked for by name first. The class this descends from lives
	 * there, and in the process that asked Metal for a device the framework
	 * was not loaded yet when this ran -- objc_getClass answered nil and the
	 * class was built below NSObject instead, which the registration then
	 * ignored.
	 */
	Class base = objc_getClass("IOGPUMetalDevice");

	if (base == Nil) {
		void *iogpu = dlopen("/System/Library/PrivateFrameworks/IOGPU.framework/IOGPU",
		                     RTLD_LAZY);

		say(iogpu != NULL ? @"IOGPU loaded by hand" : @"IOGPU would not load");
		base = objc_getClass("IOGPUMetalDevice");
	}
	say(base != Nil ? @"IOGPUMetalDevice is here" : @"IOGPUMetalDevice is missing");
	Class made = objc_allocateClassPair(base != Nil ? base : [NSObject class],
	                                    "PacPrincipalDevice", 0);
	if (made == Nil) {
		say(@"could not make the principal class");
		return Nil;
	}
	class_addMethod(made, @selector(initWithAcceleratorPort:options:),
	                (IMP)pac_init_with_port, "@@:I@");
	class_addMethod(made, @selector(conformsToProtocol:), (IMP)pac_conforms, "c@:@");
	class_addMethod(made, @selector(featureProfile), (IMP)pac_feature_profile, "Q@:");
	class_addMethod(made, @selector(methodSignatureForSelector:),
	                (IMP)pac_signature_for, "@@::");
	class_addMethod(made, @selector(forwardInvocation:), (IMP)pac_forward, "v@:@");
	/*
	 * The two the superclass actually has.
	 *
	 * `newCommandQueueWithMaxCommandBufferCount:` is **not** one of
	 * `IOGPUMetalDevice`'s 92 methods -- it lives in Metal's own
	 * `_MTLDevice`, which is why the override on it never fired and why
	 * calling `super` on it would have been unsound. What the superclass
	 * has, from its own method list, is `newCommandQueueWithDescriptor:`
	 * and `newIOCommandQueueWithDescriptor:error:`, and those are what
	 * Metal must come down to. Inherited, so invisible until overridden.
	 */
	class_addMethod(made, @selector(maxBufferLength), (IMP)pac_max_buffer_length, "Q@:");
	/*
	 * **The queue override is not registered any more.**
	 *
	 * It was only ever a probe, and every failure in the queue path has
	 * been a consequence of having it:
	 *
	 *   - calling `super` from it recursed, because Apple's
	 *     implementation returns through the device wrapper to `self`
	 *     (the stack overflow, several boots);
	 *   - not calling `super` left Metal with `nil` and SkyLight shut the
	 *     server down on a timer;
	 *   - building the queue by hand got as far as
	 *     `IOGPUCommandQueueCreate` (methods 7, 16, 17 and 8 all reached
	 *     and answered) and then died in `objc_release`, and with ARC's
	 *     locals fixed it died instead in
	 *     `-[_MTLCommandQueue dealloc] -> dispatch_release` -- a
	 *     half-constructed object being torn down, because
	 *     `class_createInstance` plus one `init` is not how that class is
	 *     meant to come into existence.
	 *
	 * The recursion that justified the override was **created by the
	 * override**. Without it there is no cycle: Metal calls
	 * `IOGPUMetalDevice`'s own implementation, which builds the queue the
	 * way its author intended and asks this board's accelerator for
	 * methods 7, 16, 17 and 8 -- all of which the kernel side now answers.
	 *
	 * The function stays in the file, unregistered, with its findings in
	 * the comments; the next thing to debug is whichever accelerator
	 * method Apple's own path is not satisfied by, which is a question
	 * about this driver rather than about Objective-C ownership.
	 */
	/*
	 * **Registered again, because there is no inherited implementation.**
	 *
	 * Unregistering it looked right for one boot and the next boot refuted
	 * it: method 7 was never called, Metal asked our device three things
	 * and stopped, and WindowServer ballooned to 6.35 GB and was killed
	 * (`exit code 0x9`) three times -- the old retry loop, back exactly as
	 * it was before any of this.
	 *
	 * Apple's own method, disassembled, is two lines:
	 *
	 *     -[IOGPUMetalDevice newCommandQueueWithDescriptor:]
	 *         x0 = [descriptor maxCommandBufferCount]
	 *         return [self newCommandQueueWithMaxCommandBufferCount:x0]
	 *
	 * and `-[_MTLDevice newCommandQueueWithMaxCommandBufferCount:]` builds
	 * a descriptor and calls `newCommandQueueWithDescriptor:`. **The two
	 * inherited implementations call each other**; on real hardware the
	 * AGX subclass breaks the loop by actually creating a queue. So the
	 * cycle is Apple's, not ours -- our `super` send merely joined it --
	 * and with no override there is no implementation at all.
	 *
	 * This device is that subclass. It has to build the queue.
	 */
	class_addMethod(made, @selector(newCommandQueueWithDescriptor:),
	                (IMP)pac_new_queue_with_descriptor, "@@:@");
	/*
	 * The four that build a compositor. Each logs and forwards; none of
	 * them calls back through the device wrapper, so the recursion that
	 * the queue override hit cannot apply here.
	 */
	class_addMethod(made, @selector(newSamplerStateWithDescriptor:),
	                (IMP)pac_new_sampler_state, "@@:@");
	class_addMethod(made, @selector(newDefaultLibrary),
	                (IMP)pac_new_default_library, "@@:");
	class_addMethod(made, @selector(newLibraryWithData:error:),
	                (IMP)pac_new_library_with_data, "@@:@^@");
	class_addMethod(made, @selector(newRenderPipelineStateWithDescriptor:error:),
	                (IMP)pac_new_render_pipeline, "@@:@^@");
	class_addMethod(made, @selector(newComputePipelineStateWithFunction:error:),
	                (IMP)pac_new_compute_pipeline, "@@:@^@");
	objc_registerClassPair(made);
	say(@"principal class registered (process named in every line)");
	/*
	 * What the superclass implements, so the silence can be interpreted.
	 *
	 * Metal asks our device three things and then stops. Nothing logs after
	 * that -- but an inherited method does not log: `forwardInvocation:`
	 * only fires for selectors **nobody** implements, and
	 * `IOGPUMetalDevice` implements a great many. So "Metal stopped talking
	 * to us" and "Metal is talking to us through methods we cannot see" are
	 * indistinguishable from the log alone, and I have been reading it as
	 * the first without ruling out the second.
	 *
	 * Printing the superclass's own selector list says which calls could be
	 * happening invisibly. Just the count and the ones whose names matter
	 * here, so this cannot flood the ring buffer.
	 */
	{
		/*
		 * Count only. Printing all ninety-two names was right **once** --
		 * it is how the absent
		 * `newCommandQueueWithMaxCommandBufferCount:` was found -- and
		 * leaving it in flooded the ring buffer on the next boot, which
		 * displaced the crash report this probe exists to read. The list
		 * is in `notes/GPU-MALI-BRINGUP.md`; a measurement that has been
		 * taken should stop taking itself.
		 */
		unsigned int many = 0;
		Method *list = class_copyMethodList(objc_getClass("IOGPUMetalDevice"), &many);

		say([NSString stringWithFormat:@"superclass implements %u methods", many]);
		free(list);
	}
	return made;
}

/*
 * **Swizzle the REAL AGXPrincipalDevice instead of creating a class.**
 *
 * objc_allocateClassPair/registerClassPair from injected cache code in
 * WindowServer corrupts objc's indexed-class/ptrauth tables -> an autia fault
 * in libobjc on object_getClass of our dynamic class's instances (blob6/7/8).
 * The real AGXPrincipalDevice is already realized and correctly signed; adding
 * our IMPs to IT with class_replaceMethod attaches a method list to its rw
 * (no registerClassPair, no indexed-isa slot), and its instances keep a valid
 * raw isa -> no PAC fault. WindowServer's getMetalPluginClassForService returns
 * this same real class, now carrying our method implementations.
 */
static Class pac_swizzle_principal(void)
{
	Class c = objc_getClass("AGXPrincipalDevice");
	if (c == Nil) {
		dlopen("/System/Library/Extensions/AGXMetalG19P.bundle/Contents/MacOS/AGXMetalG19P",
		       RTLD_LAZY);
		c = objc_getClass("AGXPrincipalDevice");
	}
	if (c == Nil) { say(@"AGXPrincipalDevice missing for swizzle"); return Nil; }
	say(@"swizzling the real AGXPrincipalDevice (no new class)");
	class_replaceMethod(c, @selector(initWithAcceleratorPort:options:),
	                    (IMP)pac_init_with_port, "@@:I@");
	class_replaceMethod(c, @selector(conformsToProtocol:), (IMP)pac_conforms, "c@:@");
	class_replaceMethod(c, @selector(featureProfile), (IMP)pac_feature_profile, "Q@:");
	class_replaceMethod(c, @selector(methodSignatureForSelector:),
	                    (IMP)pac_signature_for, "@@::");
	class_replaceMethod(c, @selector(forwardInvocation:), (IMP)pac_forward, "v@:@");
	class_replaceMethod(c, @selector(maxBufferLength), (IMP)pac_max_buffer_length, "Q@:");
	class_replaceMethod(c, @selector(newCommandQueueWithDescriptor:),
	                    (IMP)pac_new_queue_with_descriptor, "@@:@");
	class_replaceMethod(c, @selector(newSamplerStateWithDescriptor:),
	                    (IMP)pac_new_sampler_state, "@@:@");
	class_replaceMethod(c, @selector(newDefaultLibrary), (IMP)pac_new_default_library, "@@:");
	class_replaceMethod(c, @selector(newLibraryWithData:error:),
	                    (IMP)pac_new_library_with_data, "@@:@^@");
	class_replaceMethod(c, @selector(newRenderPipelineStateWithDescriptor:error:),
	                    (IMP)pac_new_render_pipeline, "@@:@^@");
	class_replaceMethod(c, @selector(newComputePipelineStateWithFunction:error:),
	                    (IMP)pac_new_compute_pipeline, "@@:@^@");
	say(@"real AGXPrincipalDevice swizzled");
	return c;
}

/*
 * Cache-overlay entry for getMetalPluginClassForService(service) -> Class.
 * WindowServer calls this (it reads MetalPluginName every boot); returning the
 * swizzled REAL class runs our device logic in WS, past library validation,
 * with no class creation and thus no objc-PAC fault.
 */
Class pac_get_metal_plugin_class(void *service);
Class pac_get_metal_plugin_class(void *service)
{
	(void)service;
	say(@"getMetalPluginClassForService overlaid -- returning swizzled principal");
	return pac_swizzle_principal();
}

+ (void)load
{
	pac_build_principal();
}

@end

/*
 * Cache-overlay entry: WindowServer's call on the (overlaid) principal class's
 * init lands here. Build our class if needed, make an instance, init it with the
 * accelerator port, and return it.
 */
id pac_principal_create(id self, SEL _cmd, io_service_t port, id options);
id pac_principal_create(id self, SEL _cmd, io_service_t port, id options)
{
	(void)self; (void)_cmd;
	say(@"pac_principal_create entered (cache overlay)");
	Class c = pac_build_principal();
	if (c == Nil) { say(@"no principal class"); return nil; }
	id (*msg)(id, SEL) = (id (*)(id, SEL))objc_msgSend;
	id inst = msg((id)c, sel_registerName("alloc"));
	if (inst == nil) { say(@"alloc gave nil"); return nil; }
	return pac_init_with_port(inst, sel_registerName("initWithAcceleratorPort:options:"), port, options);
}

@interface PacUnusedPrincipal : NSObject
@end

@implementation PacUnusedPrincipal

/*
 * The door, which takes two arguments and not one.
 *
 * Apple's own principal class has -initWithAcceleratorPort: and nothing
 * else, and that is the method AGX adds; the one its superclass declares,
 * and the one Metal calls, is IOGPU's:
 *
 *   -[IOGPUMetalDevice initWithAcceleratorPort:options:]
 *
 * A plugin whose class answers only the first is loaded and never asked for
 * a device, which is exactly what the previous boot showed: the bundle
 * loaded, and nothing else happened.
 */
- (instancetype)initWithAcceleratorPort:(io_service_t)port options:(id)options
{
	(void)options;
	say(@"initWithAcceleratorPort:options:");
	return [self initWithAcceleratorPort:port];
}

- (instancetype)initWithAcceleratorPort:(io_service_t)port
{
	self = [super init];
	if (self == nil) {
		return nil;
	}
	say(@"initWithAcceleratorPort");
	// What Metal does with a device is the question; what it does with this
	// object will say.
	return (id)[[PacDevice alloc] init];
}

@end
