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

static io_service_t gAccelerator = IO_OBJECT_NULL;

// Everything this plugin learns has to leave the process somehow, and the
// kernel log is the only thing read back after a boot. A property set on the
// accelerator becomes a line in it.
static void
say (NSString *text)
{
	if (gAccelerator == IO_OBJECT_NULL) {
		CFMutableDictionaryRef wanted = IOServiceMatching("IOAccelerator");
		io_iterator_t found = IO_OBJECT_NULL;

		if (wanted == NULL ||
		    IOServiceGetMatchingServices(kIOMainPortDefault, wanted, &found) != KERN_SUCCESS) {
			return;
		}
		gAccelerator = IOIteratorNext(found);
		IOObjectRelease(found);
	}
	if (gAccelerator == IO_OBJECT_NULL) {
		return;
	}
	NSDictionary *line = @{ @"log": text };
	IORegistryEntrySetCFProperties(gAccelerator, (__bridge CFDictionaryRef)line);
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
	say(@"initWithAcceleratorPort:options: entered");
	if (port != IO_OBJECT_NULL) {
		gAccelerator = port;
	}
	struct objc_super up = { self, class_getSuperclass (object_getClass (self)) };
	id (*send) (struct objc_super *, SEL, io_service_t, id) =
		(id (*) (struct objc_super *, SEL, io_service_t, id))objc_msgSendSuper;
	id result = send(&up, selector, port, options);

	say(result != nil ? @"super gave a device" : @"super gave nothing");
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
	(void)self;
	(void)selector;
	(void)wanted;
	/*
	 * `Q@:` is "returns unsigned long long, takes self and a selector".
	 * A call with arguments is still unpacked safely; the handler below
	 * never reads them.
	 */
	return [NSMethodSignature signatureWithObjCTypes:"Q@:"];
}

static void
pac_forward (id self, SEL selector, NSInvocation *invocation)
{
	(void)self;
	(void)selector;

	unsigned long long nothing = 0;

	say([NSString stringWithFormat:@"principal was asked for -%s and said zero",
	     sel_getName([invocation selector])]);
	[invocation setReturnValue:&nothing];
}

/*
 * The feature profile, which is the selector that killed three boots.
 *
 * `AGXPrincipalDevice` answers this with an integer describing what the GPU
 * can do. Zero is the honest answer for a plugin that advertises nothing, and
 * it is a number rather than an exception, which is the whole difference.
 */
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
 * What the device answers when Metal asks it for a command queue.
 *
 * The backtrace that named the loop ends in
 * `-[_MTLDevice newCommandQueueWithMaxCommandBufferCount:]`, which is
 * **Metal's** method, not the device's -- it is nowhere in
 * `IOGPUMetalDevice`'s 92 selectors. What the device offers is
 * `newCommandQueueWithDescriptor:` and
 * `newIOCommandQueueWithDescriptor:error:`, so Metal's wrapper must call one
 * of those, and being inherited they were served without logging anything.
 * That is the invisible path the log could not distinguish from silence.
 *
 * Both overrides change nothing: log, call the inherited implementation, log
 * what came back, return it. Sparse, because the caller has looped sixty-eight
 * thousand times.
 */
static id
pac_new_queue_with_descriptor (id self, SEL selector, id descriptor)
{
	static unsigned long long asked = 0;
	struct objc_super up = { self, class_getSuperclass(object_getClass(self)) };
	id (*onward)(struct objc_super *, SEL, id) =
		(id (*)(struct objc_super *, SEL, id))objc_msgSendSuper;
	const id queue = onward(&up, selector, descriptor);

	asked++;
	if (asked <= 4 || asked % 2048 == 0) {
		say([NSString stringWithFormat:
		     @"principal asked for a queue by descriptor (call %llu) and "
		     @"answered %@", asked,
		     queue == nil ? @"NIL" : NSStringFromClass([queue class])]);
	}
	return queue;
}

static id
pac_new_io_queue_with_descriptor (id self, SEL selector, id descriptor,
                                  NSError **problem)
{
	static unsigned long long asked = 0;
	struct objc_super up = { self, class_getSuperclass(object_getClass(self)) };
	id (*onward)(struct objc_super *, SEL, id, NSError **) =
		(id (*)(struct objc_super *, SEL, id, NSError **))objc_msgSendSuper;
	const id queue = onward(&up, selector, descriptor, problem);

	asked++;
	if (asked <= 4 || asked % 2048 == 0) {
		say([NSString stringWithFormat:
		     @"principal asked for an IO queue (call %llu) and answered %@, "
		     @"error %@", asked,
		     queue == nil ? @"NIL" : NSStringFromClass([queue class]),
		     (problem != NULL && *problem != nil) ? [*problem description]
		                                          : @"none"]);
	}
	return queue;
}

/*
 * What the device answers for every size and count a command queue needs.
 *
 * The 92 selectors include `-_deviceWrapper` and `-_setDeviceWrapper:`, which
 * settles what the backtrace meant: **`_MTLDevice` is a wrapper around an
 * `IOGPUMetalDevice`, not a rival device.** So
 * `-[_MTLDevice newCommandQueueWithMaxCommandBufferCount:]` is the wrapper's
 * method, wrapping *ours* -- and since our overrides of
 * `newCommandQueueWithDescriptor:` and `newIOCommandQueueWithDescriptor:error:`
 * were never called, **the wrapper fails before it reaches the device.**
 *
 * What does it ask for first? The same method list names the candidates, and
 * they are all the shapes a command queue is built out of:
 *
 *   -numCommandBuffers           -cmdBufArgsSize
 *   -initialKernelCommandShmemSize     -initialSegmentListShmemSize
 *   -initialSidebandShmemSize          -initialDebugBufferShmemSize
 *   -initialIOKernelCommandListShmemSize
 *   -hwResourcePoolCount         -sharedMemorySize
 *   -recommendedMaxWorkingSetSize      -maxBufferLength
 *
 * Every one is inherited from `IOGPUMetalDevice`, whose implementations talk
 * to a real accelerator -- and ours is a stub, so a zero or a failure from any
 * of them is a plausible reason the wrapper gives up. Each override logs once:
 * call `super`, print the number, return it unchanged. Nothing is fixed here;
 * this is the list of numbers the next decision depends on.
 */
#define PAC_REPORT_NUMBER(fn, sel)                                            \
static unsigned long long                                                     \
fn (id self, SEL selector)                                                    \
{                                                                             \
	static BOOL said = NO;                                                \
	struct objc_super up = { self,                                        \
		class_getSuperclass(object_getClass(self)) };                 \
	unsigned long long (*onward)(struct objc_super *, SEL) =               \
		(unsigned long long (*)(struct objc_super *, SEL))            \
			objc_msgSendSuper;                                    \
	const unsigned long long value = onward(&up, selector);               \
                                                                              \
	if (!said) {                                                          \
		said = YES;                                                   \
		say([NSString stringWithFormat:@"principal %s = %llu",        \
		     sel, value]);                                            \
	}                                                                     \
	return value;                                                         \
}

PAC_REPORT_NUMBER(pac_num_command_buffers, "numCommandBuffers")
PAC_REPORT_NUMBER(pac_cmd_buf_args_size, "cmdBufArgsSize")
PAC_REPORT_NUMBER(pac_kernel_cmd_shmem, "initialKernelCommandShmemSize")
PAC_REPORT_NUMBER(pac_segment_list_shmem, "initialSegmentListShmemSize")
PAC_REPORT_NUMBER(pac_sideband_shmem, "initialSidebandShmemSize")
PAC_REPORT_NUMBER(pac_debug_shmem, "initialDebugBufferShmemSize")
PAC_REPORT_NUMBER(pac_io_cmd_list_shmem, "initialIOKernelCommandListShmemSize")
PAC_REPORT_NUMBER(pac_hw_pool_count, "hwResourcePoolCount")
PAC_REPORT_NUMBER(pac_shared_memory_size, "sharedMemorySize")
PAC_REPORT_NUMBER(pac_working_set, "recommendedMaxWorkingSetSize")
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
	struct objc_super up = { self, class_getSuperclass(object_getClass(self)) };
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
PAC_REPORT_NUMBER(pac_registry_id, "registryID")

@interface PacBootstrap : NSObject
@end

@implementation PacBootstrap

+ (void)load
{
	say(@"bundle loaded");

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
		return;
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
	class_addMethod(made, @selector(newCommandQueueWithDescriptor:),
	                (IMP)pac_new_queue_with_descriptor, "@@:@");
	class_addMethod(made, @selector(newIOCommandQueueWithDescriptor:error:),
	                (IMP)pac_new_io_queue_with_descriptor, "@@:@^@");
	class_addMethod(made, @selector(numCommandBuffers), (IMP)pac_num_command_buffers, "Q@:");
	class_addMethod(made, @selector(cmdBufArgsSize), (IMP)pac_cmd_buf_args_size, "Q@:");
	class_addMethod(made, @selector(initialKernelCommandShmemSize), (IMP)pac_kernel_cmd_shmem, "Q@:");
	class_addMethod(made, @selector(initialSegmentListShmemSize), (IMP)pac_segment_list_shmem, "Q@:");
	class_addMethod(made, @selector(initialSidebandShmemSize), (IMP)pac_sideband_shmem, "Q@:");
	class_addMethod(made, @selector(initialDebugBufferShmemSize), (IMP)pac_debug_shmem, "Q@:");
	class_addMethod(made, @selector(initialIOKernelCommandListShmemSize), (IMP)pac_io_cmd_list_shmem, "Q@:");
	class_addMethod(made, @selector(hwResourcePoolCount), (IMP)pac_hw_pool_count, "Q@:");
	class_addMethod(made, @selector(sharedMemorySize), (IMP)pac_shared_memory_size, "Q@:");
	class_addMethod(made, @selector(recommendedMaxWorkingSetSize), (IMP)pac_working_set, "Q@:");
	class_addMethod(made, @selector(maxBufferLength), (IMP)pac_max_buffer_length, "Q@:");
	class_addMethod(made, @selector(registryID), (IMP)pac_registry_id, "Q@:");
	objc_registerClassPair(made);
	say(@"principal class registered");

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
		unsigned int many = 0;
		Method *list = class_copyMethodList(base != Nil ? base : [NSObject class],
		                                    &many);

		say([NSString stringWithFormat:@"superclass implements %u methods", many]);
		if (list != NULL) {
			for (unsigned int i = 0; i < many; i++) {
				const char *const nm = sel_getName(method_getName(list[i]));

				/*
				 * All of them, not a filtered subset. The
				 * filter matched three selectors and hid
				 * eighty-nine, and the one that mattered --
				 * that `newCommandQueueWithMaxCommandBufferCount:`
				 * is **absent** -- was only visible because
				 * the three that did match were the wrong
				 * ones. Ninety-two short lines is nothing
				 * against a log that carries thousands.
				 */
				say([NSString stringWithFormat:@"superclass has -%s", nm]);
			}
			free(list);
		}
	}
}

@end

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
	if (port != IO_OBJECT_NULL) {
		gAccelerator = port;
	}
	say(@"initWithAcceleratorPort");
	// What Metal does with a device is the question; what it does with this
	// object will say.
	return (id)[[PacDevice alloc] init];
}

@end
