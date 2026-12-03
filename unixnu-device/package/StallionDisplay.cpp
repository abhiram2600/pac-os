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
void stallion_mobile_framebuffer_try (IOService *platform);
void stallion_mobile_display_publish (IOService *platform);
boolean_t PE_parse_boot_argn (const char *arg_string, void *arg_ptr, int max_len);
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

	stallion_mobile_framebuffer_try (platform);
	stallion_mobile_display_publish (platform);
}

/*
 * And try the one WindowServer actually wants.
 *
 * The census settled it: WindowServer is running, it has not opened the
 * IOFramebuffer above, and IOMFB_bics_daemon is in the process list. macOS 27
 * on this architecture drives IOMobileFramebuffer, and IOGraphics is not the
 * road.
 *
 * IOMobileFramebufferLegacy is in this kernelcache with 483 virtual slots, of
 * which nine are pure virtual, and -- this is the useful part -- it has a
 * working MetaClass::alloc, so it can be built by name like everything else
 * here. A concrete display is supposed to supply those nine. This does not,
 * which means that if the family calls one of them the machine panics.
 *
 * That is the point. Nothing names those nine: the subclass in this
 * collection has a different layout, and pattern-matching the call sites
 * finds false positives. A panic does name one, in its backtrace, at the
 * moment it is needed and in the order the family needs them. Every boot that
 * ends this way is one signature identified, and the phone puts itself back
 * in fastboot afterwards.
 *
 * Off unless iomfb=1 is passed, because it is an experiment that is expected
 * to panic.
 */
void
stallion_mobile_framebuffer_try (IOService *platform)
{
	uint32_t asked = 0;

	if (!PE_parse_boot_argn ("iomfb", &asked, sizeof (asked)) || !asked) {
		return;
	}

	OSObject *object = OSMetaClass::allocClassWithName ("IOMobileFramebufferLegacy");
	if (object == nullptr) {
		stallion_log_text ("display: IOMobileFramebufferLegacy would not allocate");
		return;
	}

	IOService *mobile = OSDynamicCast (IOService, object);
	if (mobile == nullptr) {
		object->release ();
		stallion_log_text ("display: IOMobileFramebufferLegacy is not a service");
		return;
	}

	stallion_log_text ("display: IOMobileFramebufferLegacy allocated; init next");
	if (!mobile->init (nullptr)) {
		mobile->release ();
		stallion_log_text ("display: IOMobileFramebufferLegacy would not initialise");
		return;
	}
	stallion_log_text ("display: IOMobileFramebufferLegacy initialised; attach next");
	if (!mobile->attach (platform)) {
		mobile->release ();
		stallion_log_text ("display: IOMobileFramebufferLegacy would not attach");
		return;
	}
	stallion_log_text ("display: IOMobileFramebufferLegacy attached; start next");
	if (!mobile->start (platform)) {
		mobile->detach (platform);
		mobile->release ();
		stallion_log_text ("display: IOMobileFramebufferLegacy would not start");
		return;
	}
	stallion_log_text ("display: IOMobileFramebufferLegacy started");
	mobile->registerService ();
	stallion_log_text ("display: IOMobileFramebufferLegacy registered");
}
