/*
 * This board's storage driver, in the place the build expects to find one.
 *
 * The file name and the directory belong to another board. That is
 * deliberate and it is explained in notes/STORAGE-PLAN.md: the build step
 * that loads Apple's storage family, signs the root windows and registers a
 * block device below Apple's original class is attached to that board's
 * component, and it only knows the names it was written with. Substituting
 * the source rather than adding a name keeps all of that machinery, which
 * is generic, and supplies only the part that is ours.
 *
 * What is ours is small, because the controller is already running when the
 * kernel starts: the firmware brings it up with a calibration library for
 * this exact silicon and leaves it enabled, linked and idle. So there are no
 * clocks here, no power domains and no physical layer. The transport that
 * adopts the running controller, reads any sector into any buffer and finds
 * a partition by name already works on the phone and lives in the board's
 * package, next to the kernel hooks.
 *
 * This file is being filled in deliberately slowly, one requirement at a
 * time, because the build states what it needs in a definite order and
 * guessing ahead of it has already cost a day elsewhere in this project.
 */

extern "C" {

// The transport, in the board's package. Reads are in 4096-byte sectors,
// which is this device's own sector size and the unit its partition table
// is written in.
int stallion_ufs_read (unsigned long long lba, unsigned sectors, void *destination);
int stallion_ufs_find_partition (const char *wanted, unsigned long long *firstLba,
                                 unsigned long long *lastLba);

}

/*
 * The driver IOKit matches, and the thing that brings the disk up.
 *
 * The block device beside this one is not matched by IOKit: under the path
 * this board uses, the personality that exists names this class instead, and
 * starting the disk is this driver's job. The kernel declares two
 * personalities for it, on the platform device and on the platform expert,
 * so whichever appears first brings it up; the second finds the work already
 * done and declines.
 */

#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>

extern "C" {
void stallion_log_text (const char *text);
}

class NativeUfs : public IOService {
	OSDeclareDefaultStructors (NativeUfs)

public:
	bool start (IOService *provider) override;
};

OSDefineMetaClassAndStructors (NativeUfs, IOService)

bool
NativeUfs::start (IOService *provider)
{
	if (!IOService::start (provider)) {
		return false;
	}

	/*
	 * Matched, and that is all.
	 *
	 * The kernel declares personalities for this class, so IOKit brings it
	 * up, and for a while this is where the disks were created. They are
	 * not created here any more. The runtime that registers these classes
	 * publishes them itself, immediately, because by the time IOKit gets
	 * round to matching anything the kernel is already waiting for a root
	 * volume and will not come back. Publishing from both places would
	 * offer every image twice.
	 *
	 * It stays because the personalities refer to it and because its
	 * appearing in the log says that matching reached this board at all.
	 */
	stallion_log_text ("storage: this board's storage driver was matched");
	registerService ();
	return true;
}
