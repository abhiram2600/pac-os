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
 * What `newCommandQueueWithMaxCommandBufferCount:` actually returns.
 *
 * A frame-pointer unwind of WindowServer's main thread, with every frame named
 * from the shared cache's symbol tables, lands here:
 *
 *   _PKGForEachManagedMenuSpace
 *     _WSCaptureMenuResolveDesktopChanges_block_invoke
 *       _WSGetCompositorMetal
 *         CompositorMetal::new_compositor
 *           MetalContext::InitCommandQueue_block_invoke
 *             -[_MTLDevice newCommandQueueWithMaxCommandBufferCount:]
 *               -[MTLCommandQueueDescriptorInternal init]
 *
 * SkyLight asks for a compositor per menu space, each needs a command queue
 * from this device, and the loop never stops -- 68,000 autorelease pool pages
 * and 5.5 GB of 112-byte `MTLCommandQueueDescriptorInternal` before jetsam
 * ends it. The descriptor is exactly the object the heap spacing measured.
 *
 * The hypothesis is that this call returns nil. **Do not fix it on a
 * hypothesis.** This override changes nothing: it logs the count asked for,
 * calls the inherited implementation, logs what came back, and returns it
 * unchanged. If the answer is nil, the retry loop is explained and the next
 * change is a real queue. If it is an object, `new_compositor` fails further
 * up and this whole reading is wrong.
 *
 * Counted and logged sparsely, because the caller is a loop that has run
 * sixty-eight thousand times: the first four, then every 4096th.
 */
static id
pac_new_command_queue (id self, SEL selector, unsigned long long most)
{
	static unsigned long long asked = 0;
	struct objc_super up = { self, class_getSuperclass(object_getClass(self)) };
	id (*onward)(struct objc_super *, SEL, unsigned long long) =
		(id (*)(struct objc_super *, SEL, unsigned long long))objc_msgSendSuper;
	const id queue = onward(&up, selector, most);

	asked++;
	if (asked <= 4 || asked % 4096 == 0) {
		say([NSString stringWithFormat:
		     @"principal asked for a command queue (max %llu, call %llu) and "
		     @"answered %@", most, asked,
		     queue == nil ? @"NIL" : NSStringFromClass([queue class])]);
	}
	return queue;
}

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
	class_addMethod(made, @selector(newCommandQueueWithMaxCommandBufferCount:),
	                (IMP)pac_new_command_queue, "@@:Q");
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

				if (strstr(nm, "ommandQueue") != NULL ||
				    strstr(nm, "upportsFamily") != NULL ||
				    strstr(nm, "eatureProfile") != NULL ||
				    strstr(nm, "egistryID") != NULL ||
				    strstr(nm, "ewBuffer") != NULL) {
					say([NSString stringWithFormat:@"superclass has -%s", nm]);
				}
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
