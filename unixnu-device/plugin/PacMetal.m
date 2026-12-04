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
 * The door. Apple's own principal class has this one method and nothing
 * else; the port is the accelerator's, already opened by Metal.
 */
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
