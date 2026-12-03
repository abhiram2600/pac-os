/*
 * The display macOS will actually look at.
 *
 * WindowServer is running on this board -- the kernel's own process census
 * says so -- and it ignores the IOFramebuffer published beside it, because
 * macOS 27 on this architecture does not drive IOGraphics. It drives
 * IOMobileFramebuffer, and IOMFB_bics_daemon sitting in that same census is
 * the other half of the proof.
 *
 * IOMobileFramebufferLegacy is in this board's kernelcache with every symbol
 * it was built with, 483 virtual slots of which nine are pure. Those nine are
 * the whole of what a concrete display must supply, and they are named three
 * independent ways in display/README.md. This class supplies them, and
 * nothing else yet: the aim of the first version is to exist, attach, start,
 * and be found -- so that what WindowServer does with a display it can see
 * becomes the next thing we learn rather than the next thing we guess.
 */
#include "IOMobileFramebufferABI.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>

extern "C" {
void stallion_log_text (const char *text);
void stallion_mobile_display_publish (IOService *platform);
boolean_t PE_parse_boot_argn (const char *arg_string, void *arg_ptr, int max_len);
}

class StallionMobileDisplay : public IOMobileFramebufferLegacy {
	OSDeclareDefaultStructors (StallionMobileDisplay)

public:
	bool start (IOService *provider) override;
	void stop (IOService *provider) override;

	/*
	 * The nine. Every one of them answers in the way that asks for nothing:
	 * a notification this board does not deliver is accepted and dropped, a
	 * query it cannot answer says so. The family's own code calls these, so
	 * the first boot with them is also the first boot that says in what
	 * order it calls them.
	 */
	IOReturn set_notify_tag_mask_gated (IOMFB_NotificationType, IOMFBNotifyRequest *, unsigned int) override;
	IOReturn supported_frame_info (unsigned int, unsigned int *, char (*)[64], unsigned int *) override;
	IOReturn factory_portal (void *, task *) override;
	IOReturn executeFactoryConfigurations_gated () override;
	IOReturn set_frame_info_notification_state_gated (IOMFBNotifyRequest *, bool) override;
	IOReturn do_swap_info_notify_gated (IOMFBNotifyRequest *, IOMobileFramebufferLegacy::SwapInfoBlob const *) override;
	IOReturn notify_swap_done_gated (unsigned int, ::SwapInfoBlob *, unsigned int *, unsigned int) override;
	IOReturn notify_crc_ready_gated (unsigned int) override;
	bool are_timings_enabled () const override;
};

OSDefineMetaClassAndStructors (StallionMobileDisplay, IOMobileFramebufferLegacy)

bool
StallionMobileDisplay::start (IOService *provider)
{
	stallion_log_text ("mobile display: start, calling the family's");
	if (!IOMobileFramebufferLegacy::start (provider)) {
		stallion_log_text ("mobile display: the family's start said no");
		return false;
	}
	stallion_log_text ("mobile display: the family's start returned");
	return true;
}

void
StallionMobileDisplay::stop (IOService *provider)
{
	stallion_log_text ("mobile display: stop");
	IOMobileFramebufferLegacy::stop (provider);
}

IOReturn
StallionMobileDisplay::set_notify_tag_mask_gated (IOMFB_NotificationType, IOMFBNotifyRequest *, unsigned int)
{
	stallion_log_text ("mobile display: set_notify_tag_mask_gated");
	return kIOReturnSuccess;
}

IOReturn
StallionMobileDisplay::supported_frame_info (unsigned int, unsigned int *count, char (*)[64], unsigned int *)
{
	stallion_log_text ("mobile display: supported_frame_info");
	if (count != nullptr) {
		*count = 0;
	}
	return kIOReturnSuccess;
}

IOReturn
StallionMobileDisplay::factory_portal (void *, task *)
{
	stallion_log_text ("mobile display: factory_portal");
	return kIOReturnUnsupported;
}

IOReturn
StallionMobileDisplay::executeFactoryConfigurations_gated ()
{
	stallion_log_text ("mobile display: executeFactoryConfigurations_gated");
	return kIOReturnSuccess;
}

IOReturn
StallionMobileDisplay::set_frame_info_notification_state_gated (IOMFBNotifyRequest *, bool)
{
	stallion_log_text ("mobile display: set_frame_info_notification_state_gated");
	return kIOReturnSuccess;
}

IOReturn
StallionMobileDisplay::do_swap_info_notify_gated (IOMFBNotifyRequest *, IOMobileFramebufferLegacy::SwapInfoBlob const *)
{
	return kIOReturnSuccess;
}

IOReturn
StallionMobileDisplay::notify_swap_done_gated (unsigned int, ::SwapInfoBlob *, unsigned int *, unsigned int)
{
	return kIOReturnSuccess;
}

IOReturn
StallionMobileDisplay::notify_crc_ready_gated (unsigned int)
{
	return kIOReturnSuccess;
}

bool
StallionMobileDisplay::are_timings_enabled () const
{
	return true;
}

/*
 * Publish it below the platform, the way everything else on this board is
 * published, and only when asked for: this is the first time anything here
 * has subclassed a class out of the kernelcache, and a wrong slot is a panic.
 */
void
stallion_mobile_display_publish (IOService *platform)
{
	uint32_t asked = 0;

	if (platform == nullptr ||
	    !PE_parse_boot_argn ("iomfb", &asked, sizeof (asked)) || !asked) {
		return;
	}

	StallionMobileDisplay *display = new StallionMobileDisplay;
	if (display == nullptr) {
		stallion_log_text ("mobile display: would not allocate");
		return;
	}
	if (!display->init (nullptr)) {
		display->release ();
		stallion_log_text ("mobile display: would not initialise");
		return;
	}
	stallion_log_text ("mobile display: initialised; attaching");
	if (!display->attach (platform)) {
		display->release ();
		stallion_log_text ("mobile display: would not attach");
		return;
	}
	stallion_log_text ("mobile display: attached; starting");
	if (!display->start (platform)) {
		display->detach (platform);
		display->release ();
		stallion_log_text ("mobile display: would not start");
		return;
	}
	display->registerService ();
	stallion_log_text ("mobile display: registered");
}
