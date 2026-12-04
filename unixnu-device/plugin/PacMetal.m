// The plugin Metal loads for this board's accelerator.
//
// P0 asks one question: will Metal load a plugin of ours at all? The answer
// does not need a renderer in it. The class below is the bundle's principal
// class, which is what Metal instantiates after loading the bundle named by
// the accelerator's MetalPluginName, and its only job is to be visible from
// the other side: on load it opens the accelerator's user client, which the
// kernel logs. Nothing else here is real yet.
#import <Foundation/Foundation.h>
#include <IOKit/IOKitLib.h>

@interface PacPrincipalDevice : NSObject
@end

@implementation PacPrincipalDevice

+ (void)load
{
	io_iterator_t found = IO_OBJECT_NULL;
	CFMutableDictionaryRef wanted = IOServiceMatching("IOAccelerator");

	if (wanted == NULL) {
		return;
	}
	if (IOServiceGetMatchingServices(kIOMainPortDefault, wanted, &found) != KERN_SUCCESS) {
		return;
	}
	for (io_service_t service = IOIteratorNext(found); service != IO_OBJECT_NULL;
	     service = IOIteratorNext(found)) {
		io_connect_t connection = IO_OBJECT_NULL;

		// The open is the signal. The kernel says who asked and for what;
		// what it answers does not matter yet.
		(void)IOServiceOpen(service, mach_task_self(), 0, &connection);
		if (connection != IO_OBJECT_NULL) {
			IOServiceClose(connection);
		}
		IOObjectRelease(service);
	}
	IOObjectRelease(found);
}

@end
