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

extern "C" {

const OSMetaClass *native_source_storage_parent (void);
int stallion_storage_register (void);
void stallion_log_text (const char *text);
bool stallion_publish_block_device (IOService *provider);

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

	// In dependency order: the public device Apple's driver matches, then
	// this board's device which derives from it, then the driver that
	// IOKit matches in order to bring that device up.
	stallion_register_public_device ();
	stallion_register_block_device ();
	stallion_register_storage_driver ();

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
	if (!stallion_publish_block_device (platform)) {
		return 0;
	}
	return 1;
}
