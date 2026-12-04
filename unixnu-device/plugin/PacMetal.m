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

@interface PacPrincipalDevice : NSObject
@end

@implementation PacPrincipalDevice

+ (void)load
{
	say(@"bundle loaded");
}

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
