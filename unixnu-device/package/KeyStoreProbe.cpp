// SPDX-License-Identifier: MIT
/*
 * The board half of the keystore.
 *
 * launchd asks for the AppleKeyStore service as it starts and says it cannot
 * find it, and it carries the message "failed to create notification port for
 * AKS" for when that matters. It matters at the end of early boot: every one
 * of launchd's boot tasks succeeds, and then launchd kills itself with
 * abort() instead of printing "Early boot complete", which is the next thing
 * it would have said.
 *
 * There is no secure enclave on this board, so there is no hardware to answer
 * for. The generic component keeps the state and answers the selectors in
 * software; what it needs from here is an identity to derive its key from, a
 * lock state, and someone to publish the service. This is not hardware data
 * protection and does not pretend to be: a board that keeps real secrets
 * needs real hardware, and this one would hand them to anybody.
 */
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/c++/OSData.h>
#include <pexpert/pexpert.h>
#include <string.h>
#include <stdint.h>

extern "C" {

void stallion_log_text (const char *text);

IOService *native_keyevents_allocate (void);

void native_keyevents_open_refused (void);
bool native_aks_state_enabled (void);
uint32_t native_aks_lock_state (void);
void native_aks_call (uint32_t selector, int32_t result);
void native_aks_opened (void);
size_t native_aks_device_id (uint8_t *out, size_t capacity);

}

namespace {

// aks=1 asks for it at all. Without it the component refuses every open and
// the service is never published, which is the behaviour before this existed.
bool
asked_for (void)
{
	static int answer = -1;

	if (answer < 0) {
		uint32_t value = 0;

		answer = PE_parse_boot_argn ("aks", &value, sizeof (value)) && (value == 1);
	}
	return answer > 0;
}

}

bool
native_aks_state_enabled (void)
{
	return asked_for ();
}

/*
 * Unlocked, and it stays unlocked.
 *
 * A lock state belongs to a device that can be locked: one with a passcode,
 * a secure enclave to hold the class keys and a screen to enter it on. This
 * board has none of that yet, so reporting anything else would be describing
 * a mechanism that is not there.
 */
uint32_t
native_aks_lock_state (void)
{
	return 0;
}

/*
 * The identity the software key is derived from.
 *
 * It has to be the same on every boot of this phone, or nothing written to
 * the keychain could be read again, and different from any other phone's.
 * The chip identity the loader puts in the device tree is both: it is this
 * board's own and it does not change.
 */
size_t
native_aks_device_id (uint8_t *out, size_t capacity)
{
	if ((out == nullptr) || (capacity < 16)) {
		return 0;
	}

	IORegistryEntry *chosen = IORegistryEntry::fromPath ("/chosen", gIODTPlane);
	if (chosen == nullptr) {
		return 0;
	}

	OSData *unique = OSDynamicCast (OSData, chosen->getProperty ("unique-chip-id"));
	OSData *chip = OSDynamicCast (OSData, chosen->getProperty ("chip-id"));
	size_t taken = 0;

	if ((unique != nullptr) && (unique->getLength () == 8)) {
		memcpy (out, unique->getBytesNoCopy (), 8);
		taken = 8;
	}
	if ((chip != nullptr) && (chip->getLength () == 4) && (capacity >= taken + 4)) {
		memcpy (out + taken, chip->getBytesNoCopy (), 4);
		taken += 4;
	}
	chosen->release ();

	if (taken < 8) {
		stallion_log_text ("keystore: the device tree carries no chip identity");
		return 0;
	}
	return taken;
}

void
native_aks_opened (void)
{
	/*
	 * Hundreds of processes open this during a boot that gets as far as the
	 * audio drivers, and each one printing filled the console ring and cost
	 * the end of the log. The first open is the one that says the service
	 * works; the rest say it is popular.
	 */
	static bool said = false;

	if (!said) {
		said = true;
		stallion_log_text ("keystore: a client opened it (further opens are not printed)");
	}
}

void
native_keyevents_open_refused (void)
{
	stallion_log_text ("keystore: an open was refused; pass aks=1 to allow it");
}

void
native_aks_call (uint32_t selector, int32_t result)
{
	// Only the refusals, because the successful ones are many and dull, and
	// only the first few of those: a client that is refused asks again.
	static unsigned printed = 0;

	if (result != 0 && printed < 8) {
		char line[120];

		printed++;
		snprintf (line, sizeof (line), "keystore: selector %u answered %d", selector, result);
		stallion_log_text (line);
	}
}

/*
 * Publish it, below the platform, once there is a platform to publish below.
 * Called from the storage registration, which already runs at the point where
 * the registry exists and userspace has not started.
 */
extern "C" void
stallion_keystore_publish (void)
{
	if (!asked_for ()) {
		stallion_log_text ("keystore: not asked for; pass aks=1 to publish it");
		return;
	}

	IOService *platform = (IOService *)IOService::getPlatform ();
	if (platform == nullptr) {
		stallion_log_text ("keystore: no platform to publish below");
		return;
	}

	IOService *keystore = native_keyevents_allocate ();
	if (keystore == nullptr) {
		stallion_log_text ("keystore: could not be allocated");
		return;
	}
	if (!keystore->init (nullptr)) {
		keystore->release ();
		stallion_log_text ("keystore: would not initialise");
		return;
	}
	if (!keystore->attach (platform)) {
		keystore->release ();
		stallion_log_text ("keystore: would not attach");
		return;
	}
	/*
	 * Who may open it without the sandbox's permission.
	 *
	 * The sandbox profiles that ship with macOS name Apple's own keystore
	 * class on Apple's own hardware; ours is a stand-in, so the check that
	 * decides whether a process may open a user client refuses it, and the
	 * log fills with
	 *
	 *     IOUC AppleKeyStoreUserClient failed MACF in process pid 71,
	 *     contextstored
	 *
	 * forty-eight times in one boot. The kernel already has a way to say
	 * "this service grants itself to these processes in place of the
	 * sandbox's verdict" -- it exists for the graphics driver, whose class
	 * no profile names either -- and it takes a list of process names. These
	 * are the ones this board has actually seen refused, plus the daemons
	 * that exist to talk to a keystore. Nothing else is affected: the
	 * property is read only when a process opens this one service.
	 */
	keystore->setProperty ("NativeSandboxGrantProcess",
	                       "contextstored,audiomxd,keybagd,securityd,apsd,opendirectoryd,"
	                       "biometrickitd,coreauthd,seputil,systemkeychain");

	if (!keystore->start (platform)) {
		keystore->detach (platform);
		keystore->release ();
		stallion_log_text ("keystore: would not start");
		return;
	}
	keystore->release ();        // IOKit owns it now.
	stallion_log_text ("keystore: published");
}
