/*
 * Start IOGraphicsFamily's boot framebuffer, which nothing else will.
 *
 * macOS 27.3's IOGraphicsFamily contains IOBootFramebuffer -- the driver for
 * a framebuffer the boot handed over, owning no hardware of its own -- and
 * publishes no personality for it. Its three personalities are AppleDisplay,
 * AppleBacklightDisplay and IODisplayWrangler, all of which want a display
 * connection that something else is supposed to have made. So the class sits
 * in the collection and IOKit never looks for it, and a board whose only
 * screen is the one the firmware set up gets nothing.
 *
 * The same thing was true of the keystore and the answer is the same:
 * allocate the class by name and start it on the platform. If it comes up,
 * this machine has an IOFramebuffer, and the question becomes whether
 * WindowServer will take one; if it refuses, the boot carries on exactly as
 * it did and the log says which step said no.
 */
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <libkern/c++/OSMetaClass.h>

extern "C" {
void stallion_log_text (const char *text);
void stallion_display_publish (IOService *platform);
}

void
stallion_display_publish (IOService *platform)
{
	if (platform == nullptr) {
		return;
	}

	OSObject *object = OSMetaClass::allocClassWithName ("IOBootFramebuffer");
	if (object == nullptr) {
		stallion_log_text ("display: IOGraphicsFamily has no IOBootFramebuffer to allocate");
		return;
	}

	IOService *framebuffer = OSDynamicCast (IOService, object);
	if (framebuffer == nullptr) {
		object->release ();
		stallion_log_text ("display: IOBootFramebuffer is not a service");
		return;
	}

	if (!framebuffer->init (nullptr)) {
		framebuffer->release ();
		stallion_log_text ("display: IOBootFramebuffer would not initialise");
		return;
	}
	if (!framebuffer->attach (platform)) {
		framebuffer->release ();
		stallion_log_text ("display: IOBootFramebuffer would not attach");
		return;
	}
	if (!framebuffer->start (platform)) {
		framebuffer->detach (platform);
		framebuffer->release ();
		stallion_log_text ("display: IOBootFramebuffer would not start");
		return;
	}

	framebuffer->registerService ();
	stallion_log_text ("display: IOBootFramebuffer started on the firmware's framebuffer");
}
