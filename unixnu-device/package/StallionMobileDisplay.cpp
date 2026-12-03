/*
 * The display macOS will look at, built at run time because it cannot be
 * linked at compile time.
 *
 * WindowServer is running on this board and ignores the IOFramebuffer beside
 * it: macOS 27 on this architecture drives IOMobileFramebuffer. The class to
 * subclass is IOMobileFramebufferLegacy, and subclassing it in the ordinary
 * way does not work here -- it lives in a kext, everything this board builds
 * goes into the kernel binary, and the kernel is linked before any kext
 * exists. A C++ subclass asks the linker for the parent's vtable and every
 * method it inherits, and none of that is there to give.
 *
 * So the object is made by hand. Everything needed is in the collection and
 * StallionIOMFBAddresses.h carries it, read out of the kernelcache at build
 * time rather than written down by anyone:
 *
 *   - the vtable's address, and that it has 483 entries,
 *   - that the class is 9120 bytes,
 *   - the nine slots left pure, with the diversity each is signed with,
 *   - and how the constructor signs the object's own vtable pointer.
 *
 * At run time the whole collection is slid by one amount, so every address
 * above needs the same addition, and the kernel knows it.
 *
 * The vtable is copied and nine entries are replaced. Copying is safe because
 * these entries are signed without blending in their own address -- the
 * generator checks that -- so an entry means the same thing wherever it sits.
 */
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <ptrauth.h>
#include "StallionIOMFBAddresses.h"

extern "C" {
void stallion_log_text (const char *text);
void stallion_mobile_display_publish (IOService *platform);
boolean_t PE_parse_boot_argn (const char *arg_string, void *arg_ptr, int max_len);
}

// Declared the way the kernel declares it, which is not as C.
extern vm_offset_t vm_kernel_slide;

namespace {

/*
 * The nine. Each answers in the way that asks for nothing further: a
 * notification this board does not deliver is accepted and dropped, a query
 * it cannot answer says none. They are plain functions rather than methods
 * because there is no class here for them to be methods of; the family calls
 * them through the vtable with the object as the first argument, which is
 * what a method is.
 */
IOReturn
set_notify_tag_mask_gated (void *, uint32_t, void *, unsigned int)
{
	stallion_log_text ("mobile display: set_notify_tag_mask_gated");
	return kIOReturnSuccess;
}

IOReturn
supported_frame_info (void *, unsigned int, unsigned int *count, char (*)[64], unsigned int *)
{
	stallion_log_text ("mobile display: supported_frame_info");
	if (count != nullptr) {
		*count = 0;
	}
	return kIOReturnSuccess;
}

IOReturn
factory_portal (void *, void *, void *)
{
	stallion_log_text ("mobile display: factory_portal");
	return kIOReturnUnsupported;
}

IOReturn
executeFactoryConfigurations_gated (void *)
{
	stallion_log_text ("mobile display: executeFactoryConfigurations_gated");
	return kIOReturnSuccess;
}

IOReturn
set_frame_info_notification_state_gated (void *, void *, bool)
{
	stallion_log_text ("mobile display: set_frame_info_notification_state_gated");
	return kIOReturnSuccess;
}

IOReturn
do_swap_info_notify_gated (void *, void *, const void *)
{
	return kIOReturnSuccess;
}

IOReturn
notify_swap_done_gated (void *, unsigned int, void *, unsigned int *, unsigned int)
{
	return kIOReturnSuccess;
}

IOReturn
notify_crc_ready_gated (void *, unsigned int)
{
	return kIOReturnSuccess;
}

bool
are_timings_enabled (void *)
{
	return true;
}

/*
 * And a way to watch the family's own methods.
 *
 * start returns false and says why only through setBootFailure, whose
 * message the family will print on request -- but the request is a boot
 * argument it reads through iomfb_parse_boot_argn, which begins by asking
 * whether a debugger is allowed and gives up when the answer is no, as it is
 * here. So the message cannot be asked for.
 *
 * The vtable is ours, though. Any slot can be replaced with something that
 * says it was called and then calls what was there, which turns the question
 * from "why did start fail" into "which of the things start does was the
 * last one to run". start_hardware is the first worth watching: it is named
 * in one of the eight refusals, and a board with no display hardware is
 * exactly what it would refuse.
 */
uint64_t gOriginal[kIOMFBLegacySlots];

bool
watch_start_hardware (void *self)
{
	stallion_log_text ("mobile display: start_hardware, calling the family's");

	const uint64_t entry = gOriginal[409];
	bool (*original) (void *) = (bool (*)(void *))entry;
	const bool answer = original (self);

	stallion_log_text (answer ? "mobile display: start_hardware said yes"
	                          : "mobile display: start_hardware said no");
	return answer;
}

const void *const kOurs[] = {
	(const void *)&set_notify_tag_mask_gated,
	(const void *)&supported_frame_info,
	(const void *)&factory_portal,
	(const void *)&executeFactoryConfigurations_gated,
	(const void *)&set_frame_info_notification_state_gated,
	(const void *)&do_swap_info_notify_gated,
	(const void *)&notify_swap_done_gated,
	(const void *)&notify_crc_ready_gated,
	(const void *)&are_timings_enabled,
};

}

void
stallion_mobile_display_publish (IOService *platform)
{
	uint32_t asked = 0;
	char line[160];

	if (platform == nullptr ||
	    !PE_parse_boot_argn ("iomfb", &asked, sizeof (asked)) || !asked) {
		return;
	}

	const uintptr_t slide = (uintptr_t)vm_kernel_slide;
	const uint64_t *family = (const uint64_t *)(kIOMFBLegacyVtable + slide);
	const size_t words = kIOMFBLegacySlots + 2;

	snprintf (line, sizeof (line), "mobile display: slide 0x%llx, family vtable at %p",
	          (unsigned long long)slide, family);
	stallion_log_text (line);

	uint64_t *ours = (uint64_t *)IOMallocZeroData (words * sizeof (uint64_t));
	if (ours == nullptr) {
		stallion_log_text ("mobile display: no memory for a vtable");
		return;
	}
	// The first two words are the offset-to-top and the type information,
	// neither of which is a signed pointer.
	ours[0] = family[0];
	ours[1] = family[1];

	/*
	 * Every entry has to be signed again, because every entry is signed
	 * against the address it sits at -- bit 48 of each one says so, and it is
	 * set on all 483. A copied table is 483 pointers that are each wrong by
	 * the distance the table moved, and the first virtual call on it faults.
	 * Which it did: a PAC failure with the IA key, branching through the
	 * vtable, on the first attach.
	 *
	 * So each is authenticated where it was and signed for where it now is.
	 * The target never has to be known in the clear.
	 */
	for (uint32_t slot = 0; slot < kIOMFBLegacySlots; slot++) {
		const uint64_t was = (uint64_t)ptrauth_blend_discriminator (
			&family[2 + slot], kIOMFBLegacyDiversity[slot]);
		const uint64_t now = (uint64_t)ptrauth_blend_discriminator (
			&ours[2 + slot], kIOMFBLegacyDiversity[slot]);

		ours[2 + slot] = (uint64_t)ptrauth_auth_and_resign (
			(const void *)family[2 + slot], ptrauth_key_asia, was,
			ptrauth_key_asia, now);
	}

	/*
	 * Keep the originals in the clear, so a watcher can call them. Each is
	 * authenticated out of our own copy, where it is signed against the slot
	 * it sits in.
	 */
	for (uint32_t slot = 0; slot < kIOMFBLegacySlots; slot++) {
		gOriginal[slot] = (uint64_t)ptrauth_auth_function (
			(const void *)ours[2 + slot], ptrauth_key_asia,
			ptrauth_blend_discriminator (&ours[2 + slot], kIOMFBLegacyDiversity[slot]));
	}

	// And watch start_hardware, which one of the eight refusals is named for.
	ours[2 + 409] = (uint64_t)ptrauth_sign_unauthenticated (
		(const void *)&watch_start_hardware, ptrauth_key_asia,
		ptrauth_blend_discriminator (&ours[2 + 409], kIOMFBLegacyDiversity[409]));

	for (unsigned which = 0; which < sizeof (kIOMFBLegacyPure) / sizeof (kIOMFBLegacyPure[0]); which++) {
		const uint32_t slot = kIOMFBLegacyPure[which].slot;

		ours[2 + slot] = (uint64_t)ptrauth_sign_unauthenticated (
			kOurs[which], ptrauth_key_asia,
			ptrauth_blend_discriminator (&ours[2 + slot],
			                             kIOMFBLegacyPure[which].diversity));
	}
	stallion_log_text ("mobile display: vtable copied and the nine replaced");

	void *object = IOMallocZeroData (kIOMFBLegacyBytes);
	if (object == nullptr) {
		IOFreeData (ours, words * sizeof (uint64_t));
		stallion_log_text ("mobile display: no memory for the object");
		return;
	}

	// The vtable pointer, signed the way this class's constructor signs it.
	const void *entries = (const void *)&ours[2];
	*(const void **)object = ptrauth_sign_unauthenticated (
		entries, ptrauth_key_asda,
		ptrauth_blend_discriminator (object, kIOMFBLegacyVptrBlend));

	// Its retain count, which the OSObject constructor would otherwise set.
	*(uint32_t *)((uint8_t *)object + 8) = 1;

	stallion_log_text ("mobile display: object built; initialising");

	/*
	 * And it has to be initialised before it is anything.
	 *
	 * Zeroed memory with a vtable is not yet an IORegistryEntry: there is no
	 * property table, no name, none of what attach walks. The first attempt
	 * went straight to attach and took a data abort inside it, which is what
	 * reading those fields from zeroes looks like. init is a virtual call
	 * like any other and now dispatches through the table into the family's
	 * own.
	 */
	IOService *service = (IOService *)object;
	if (!service->init ((OSDictionary *)nullptr)) {
		stallion_log_text ("mobile display: would not initialise");
		return;
	}
	stallion_log_text ("mobile display: initialised; attaching");
	if (!service->attach (platform)) {
		stallion_log_text ("mobile display: would not attach");
		return;
	}
	stallion_log_text ("mobile display: attached; starting");
	if (!service->start (platform)) {
		stallion_log_text ("mobile display: would not start");
		return;
	}
	service->registerService ();
	stallion_log_text ("mobile display: registered");
}
