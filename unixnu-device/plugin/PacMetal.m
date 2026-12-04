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
	objc_registerClassPair(made);
	say(@"principal class registered");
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
