/*
 * Register a block device underneath Apple's own, rather than instead of it.
 *
 * macOS waits for a volume and this board has to publish one. The difficulty
 * is not reading the disk, which works; it is that this kernel is a
 * prelinked collection already containing Apple's IOStorageFamily, and a
 * block device compiled here is a different class from the one Apple's
 * storage driver knows how to match.
 *
 * The build resolves that by compiling Apple's own public
 * IOBlockStorageDevice source alongside this file and rewriting one line of
 * it: the macro that registers the class is replaced by a registration that
 * gives it a different name and asks this file for its parent. The class
 * that ends up in the kernel is therefore a second, differently named class
 * whose parent is Apple's original, and Apple's storage driver matches it
 * because by inheritance it is one of Apple's own block devices.
 *
 * Two jobs here. Answering which class is the parent, and deciding when the
 * classes are registered at all.
 *
 * The second is the subtle one. A class registers itself from a static
 * initialiser, which normally runs before anything else in the kernel. That
 * is too early: the parent lives in a kext inside the collection and is not
 * registered yet, so the registration would find no parent and the class
 * would be useless. The build therefore detaches those initialisers from the
 * list the kernel runs automatically and exports them by name, and this file
 * calls them later, in dependency order, once the parent exists. Until then
 * the classes do not exist, which is visible from outside as IOKit matching
 * a personality and reporting that it cannot allocate the class.
 */

#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSSymbol.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/storage/IOBlockStorageDevice.h>
#include <libkern/OSReturn.h>
#include <libkern/c++/OSKext.h>

extern "C" {

const OSMetaClass *native_source_storage_parent (void);
int stallion_storage_register (void);
void stallion_log_text (const char *text);
bool stallion_publish_root_windows (IOService *provider);
void stallion_keystore_publish (void);
void stallion_display_publish (IOService *platform);
int stallion_root_policies_load (void);
void stallion_watchdog_keep_alive (void);

// The three detached initialisers, named as the linker knows them. They have
// to be reached through an assembler name because the names the compiler
// generates for file-scope initialisers contain a dot.
void stallion_register_public_device (void) __asm__ ("__GLOBAL__sub_I_IOBlockStorageDevice.cpp");
void stallion_register_block_device (void) __asm__ ("__GLOBAL__sub_I_NativeRamBlock.cpp");
void stallion_register_storage_driver (void) __asm__ ("__GLOBAL__sub_I_NativeUfs.cpp");

}

namespace {

// The name Apple's own block device class is registered under.
constexpr const char kOriginalClass[] = "IOBlockStorageDevice";

const OSMetaClass *
lookUp (const char *name)
{
	const OSSymbol *symbol = OSSymbol::withCStringNoCopy (name);
	if (symbol == nullptr) {
		return nullptr;
	}
	const OSMetaClass *found = OSMetaClass::getMetaClassWithName (symbol);
	symbol->release ();
	return found;
}

}

const OSMetaClass *
native_source_storage_parent (void)
{
	const OSMetaClass *original = lookUp (kOriginalClass);

	if (original == nullptr) {
		// Returning nothing is better than returning something else. A
		// wrong parent would produce a class Apple's storage driver quietly
		// declines to match, for a reason that is very hard to see from
		// outside; no parent at least fails where it happens.
		IOLog ("SourceStorage: the original %s is not registered\n", kOriginalClass);
	}
	return original;
}

/*
 * Bring the classes into existence, once, after the family they depend on.
 *
 * Called from the kernel just before it starts looking for something to boot
 * from, which is late enough that the collection's kexts have started and
 * early enough that the disk exists before it is wanted.
 */
int
stallion_storage_register (void)
{
	static bool done;

	if (done) {
		return 1;
	}

	/*
	 * Before anything else at all: take over feeding the firmware's
	 * watchdog. It is armed with the longest period its registers allow,
	 * which is less than macOS needs to start, and everything below here
	 * takes time.
	 */
	stallion_watchdog_keep_alive ();

	/*
	 * Bring Apple's storage family up before anything else, and ask for
	 * its drivers to be offered to devices.
	 *
	 * Loading a kext does not by default put its drivers forward for
	 * matching; that has to be asked for. Without it the family's classes
	 * exist, so a device of ours can be registered and published and look
	 * entirely healthy, and nothing ever matches it, because the driver
	 * that would claim it was never offered. From outside that is
	 * indistinguishable from a device nobody wants.
	 */
	if (OSKext::loadKextWithIdentifier ("com.apple.iokit.IOStorageFamily", true, false,
	                                    kOSKextExcludeNone, kOSKextExcludeNone) != kOSReturnSuccess) {
		stallion_log_text ("storage: Apple's storage family would not load");
		return 0;
	}
	stallion_log_text ("storage: Apple's storage family is loaded and matching");

	/*
	 * Authenticate the root policies before any disk exists.
	 *
	 * They are what will answer, later, for whether the volume the
	 * filesystem mounts is the one that was signed. Doing it here means a
	 * policy that does not verify is reported on its own, well before
	 * anything depends on it, rather than appearing as a volume that
	 * mounted and was then refused.
	 */
	stallion_root_policies_load ();

	const OSMetaClass *original = lookUp (kOriginalClass);
	if (original == nullptr) {
		stallion_log_text ("storage: Apple's block device class is not registered; not publishing a disk");
		return 0;
	}

	/*
	 * Is the class this was compiled against the class that is actually
	 * here?
	 *
	 * This is the check the whole arrangement depends on. The device
	 * registered below reports its own size to the metaclass system, and
	 * Apple's storage driver then calls into it through a method table laid
	 * out according to that size. If the two disagree by even one entry,
	 * every call after the point they diverge goes to the wrong method, and
	 * on this architecture those calls are authenticated: the first one
	 * fails authentication and takes the kernel down.
	 *
	 * That is worth saying precisely because the failure does not explain
	 * itself. What it looks like is a pointer authentication failure deep
	 * inside Apple's code, with the register that should hold a function
	 * pointer holding the first eight characters of a class name instead.
	 * Two numbers here are a much better way to find that out.
	 */
	if (original->getClassSize () != sizeof (IOBlockStorageDevice)) {
		char line[160];

		snprintf (line, sizeof (line),
		          "storage: compiled against a %u-byte block device, the kernel has %u; not publishing",
		          (unsigned)sizeof (IOBlockStorageDevice), (unsigned)original->getClassSize ());
		stallion_log_text (line);
		return 0;
	}

	/*
	 * Registering a class is two halves, and calling the initialiser is
	 * only the first.
	 *
	 * A class constructor does not publish the class. It adds it to a list
	 * belonging to whichever load is in progress, and the second half
	 * moves that list into the live type system, links the classes to
	 * their parents and finishes initialising them. A kext load brackets
	 * its constructors between the two. Doing the first half alone leaves
	 * classes that exist enough to be found and not enough to be used.
	 *
	 * That is what the kernel died of: IOKit, while matching, asked one of
	 * these classes for its name, and the field that should hold a pointer
	 * to the name held the first characters of the name itself. The
	 * initialisers now run inside the bracket, as they would during a real
	 * load.
	 */
	/*
	 * Registered against the kernel itself, which is where these classes
	 * actually live: they are compiled into it, not into a kext.
	 *
	 * The name is not decoration. Finishing a load looks the kext up by
	 * this identifier and refuses the whole load if there is no such kext,
	 * which is what a name of our own choosing produced. The kernel
	 * registers itself under this one.
	 */
	void *load = OSMetaClass::preModLoad ("__kernel__");
	if (load == nullptr) {
		stallion_log_text ("storage: the type system refused a load of these classes");
		return 0;
	}

	// In dependency order: the public device Apple's driver matches, then
	// this board's device which derives from it, then the driver that
	// IOKit matches in order to bring that device up.
	stallion_register_public_device ();
	stallion_register_block_device ();
	stallion_register_storage_driver ();

	if (OSMetaClass::postModLoad (load) != kOSReturnSuccess) {
		stallion_log_text ("storage: these classes would not finish registering");
		return 0;
	}

	done = true;
	stallion_log_text ("storage: the block device classes are registered");

	/*
	 * Start the device here rather than leaving it to be matched.
	 *
	 * There is a personality for the driver, and IOKit does try it, but it
	 * tries during its own matching pass, which is over before these
	 * classes exist: the parent they derive from is only registered once
	 * the collection's kexts have started, and that is later. The result
	 * was IOKit reporting repeatedly that it could not allocate the class,
	 * and then never asking again.
	 *
	 * Registering earlier is not available, for the same reason. So the
	 * device is created on the platform directly, which does not depend on
	 * when a matching pass happens to run.
	 */
	IOService *platform = IOService::getPlatform ();
	if (platform == nullptr) {
		stallion_log_text ("storage: there is no platform to attach the disk to");
		return 0;
	}
	/*
	 * The keystore first, while nothing in userspace has asked for it yet.
	 * launchd asks as it starts and kills itself at the end of early boot
	 * when it is not there.
	 */
	stallion_keystore_publish ();

	/*
	 * And say that this machine's screen is the one the firmware left
	 * running.
	 *
	 * IOGraphicsFamily carries a driver for exactly this situation --
	 * IOBootFramebuffer, which drives whatever framebuffer the boot handed
	 * over, with no hardware of its own -- and it is in this board's
	 * kernelcache already. It has never matched here: nothing in a whole
	 * boot mentions IOGraphics. The name it looks for sits beside it in the
	 * collection's own strings, "AAPL,boot-display", which is how Macs have
	 * named the boot display for twenty years.
	 *
	 * So the platform is given that property and asked to match again. If
	 * the driver attaches, this board has an IOFramebuffer, which is a far
	 * shorter road to a desktop than rebuilding IOMobileFramebuffer; if it
	 * does not, the boot is exactly as it was and the log says nothing new.
	 */
	platform->setProperty ("AAPL,boot-display", kOSBooleanTrue);

	/*
	 * And start the driver by hand, because nothing will start it otherwise.
	 *
	 * The property alone did nothing: a whole boot with it set, and the
	 * registry still held no IOFramebuffer, no IOBootFramebuffer, no
	 * IODisplay. The reason is in the collection's own personalities --
	 * IOGraphicsFamily on 27.3 publishes three, AppleDisplay,
	 * AppleBacklightDisplay and IODisplayWrangler, and none of them is
	 * IOBootFramebuffer. The class is compiled in and has no matching
	 * dictionary at all, so no amount of marking the platform will make
	 * IOKit look for it.
	 *
	 * It can still be built by name, which is how the keystore above gets
	 * published, and it needs no hardware: it draws on whatever framebuffer
	 * the boot left running, which this board has and the console is
	 * already using. If it starts, this machine has an IOFramebuffer.
	 */
	stallion_display_publish (platform);

	if (!stallion_publish_root_windows (platform)) {
		return 0;
	}

	/*
	 * And the filesystem, so that something is there to recognise what is
	 * on the disk once the partitions appear. It loads on its own later
	 * anyway, but by then the root search is already waiting, and asking
	 * for it here also asks for its drivers to be offered.
	 */
	if (OSKext::loadKextWithIdentifier ("com.apple.filesystems.apfs", true, false,
	                                    kOSKextExcludeNone, kOSKextExcludeNone) != kOSReturnSuccess) {
		stallion_log_text ("storage: the filesystem would not load");
	}
	return 1;
}
