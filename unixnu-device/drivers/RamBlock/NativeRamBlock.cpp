/*
 * A disk, published to macOS, backed by this phone's flash.
 *
 * macOS boots on this board and stops in exactly one place: it waits for a
 * volume to boot from, and nothing publishes a disk for it to find. This
 * publishes one.
 *
 * ## Why it has this name
 *
 * The kernel this runs in is a prelinked collection that already contains
 * Apple's own storage family, and a block device class cannot simply be
 * added to it: a build step has to rewrite the class's method table so it
 * inherits from Apple's, and that step knows a fixed set of class names. So
 * rather than add a name, this stands in for one. The build accepts a local
 * module that takes precedence over everything else, and this file is
 * compiled under the name the machinery already knows.
 *
 * It replaces a driver that serves a disk out of RAM, which is the right
 * thing for a board whose storage driver does not exist yet and the wrong
 * thing for this one, because the system volume is eleven gigabytes and the
 * phone has eight of memory. The two symbols the kernel imports from that
 * driver are still exported here, and refuse: they concern the writable
 * volume and a graphics bundle, both of which are reached long after a root
 * is mounted, and neither is on the way there.
 *
 * ## What it does
 *
 * Finds the partition carved for macOS by name, skips the part of it the
 * firmware uses to hold the kernel, and presents the rest as a disk.
 * Everything above it is Apple's: the storage family turns this into media,
 * the partition scheme and APFS probe that media, and APFS publishes a
 * volume carrying the identifier the kernel is waiting for.
 *
 * Read-only, deliberately. macOS mounts its system volume read-only anyway,
 * and a driver that cannot write cannot damage the phone's own partitions
 * while this is being brought up. Writes are refused rather than quietly
 * dropped.
 *
 * Blocks are 4096 bytes, which is the sector size of this device and the
 * unit this phone's partition table is written in, so nothing here has to
 * read, modify and write a sector to serve a smaller one.
 */

#include <IOKit/storage/IOBlockStorageDevice.h>
#include <IOKit/storage/IOStorageDeviceCharacteristics.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSDictionary.h>
#include <stdint.h>

extern "C" {
int stallion_ufs_read (uint64_t lba, uint32_t sectors, void *destination);
int stallion_ufs_find_partition (const char *wanted, uint64_t *firstLba, uint64_t *lastLba);
void stallion_log_text (const char *text);
}

namespace {

// The sector size of this device, and the unit its partition table uses.
constexpr uint32_t kSectorBytes = 4096;

// How much of the partition the firmware keeps for itself. It holds the
// volume the firmware reads the kernel out of, which is 192 MiB today; a
// round 256 MiB leaves room without having to track the exact size, and
// moving this boundary moves the disk, so it stays put once chosen.
constexpr uint64_t kFirmwareReserveBytes = 256ULL << 20;

// How many sectors one read asks for. The transport underneath carries
// eight at a time.
constexpr uint32_t kReadSectors = 8;

}

class NativeRamBlock : public IOBlockStorageDevice {
	OSDeclareDefaultStructors (NativeRamBlock)

	// Where this disk sits on the device, and how long it is.
	uint64_t  firstSector = 0;
	uint64_t  capacity = 0;
	bool      online = false;

	// The transport serves one command at a time, so calls are serialised
	// here. The storage family above will issue them from several threads.
	IOLock   *gate = nullptr;
	uint8_t  *scratch = nullptr;

public:
	bool start (IOService *provider) override;
	void stop (IOService *provider) override;
	void free () override;

	IOReturn doAsyncReadWrite (IOMemoryDescriptor *buffer, UInt64 block, UInt64 count,
	                           IOStorageAttributes *attributes, IOStorageCompletion *completion) override;

	IOReturn doEjectMedia () override { return kIOReturnUnsupported; }
	IOReturn doFormatMedia (UInt64) override { return kIOReturnUnsupported; }
	UInt32 doGetFormatCapacities (UInt64 *, UInt32) const override { return 0; }

	char *getVendorString () override { return const_cast<char *> ("Google"); }
	char *getProductString () override { return const_cast<char *> ("stallion internal storage"); }
	char *getRevisionString () override { return const_cast<char *> ("1.0"); }
	char *getAdditionalDeviceInfoString () override
	{
		return const_cast<char *> ("read-only; the partition carved for macOS");
	}

	IOReturn reportBlockSize (UInt64 *value) override { *value = kSectorBytes; return kIOReturnSuccess; }
	IOReturn reportEjectability (bool *value) override { *value = false; return kIOReturnSuccess; }
	IOReturn reportMaxValidBlock (UInt64 *value) override { *value = capacity - 1; return kIOReturnSuccess; }
	IOReturn reportMediaState (bool *present, bool *changed) override
	{
		*present = online;
		if (changed) {
			*changed = false;
		}
		return kIOReturnSuccess;
	}
	IOReturn reportRemovability (bool *value) override { *value = false; return kIOReturnSuccess; }
	IOReturn reportWriteProtection (bool *value) override { *value = true; return kIOReturnSuccess; }

	IOReturn doSynchronizeCache () override { return kIOReturnSuccess; }
	IOReturn doSynchronize (UInt64, UInt64, IOOptionBits) override { return kIOReturnSuccess; }
	IOReturn getWriteCacheState (bool *value) override { *value = false; return kIOReturnSuccess; }
	IOReturn setWriteCacheState (bool) override { return kIOReturnUnsupported; }
};

OSDefineMetaClassAndStructors (NativeRamBlock, IOBlockStorageDevice)

bool
NativeRamBlock::start (IOService *provider)
{
	char line[200];
	uint64_t partitionFirst = 0;
	uint64_t partitionLast = 0;

	if (!IOBlockStorageDevice::start (provider)) {
		return false;
	}

	if (!stallion_ufs_find_partition ("macosroot", &partitionFirst, &partitionLast)) {
		stallion_log_text ("disk: the partition carved for macOS is not on this device");
		return false;
	}

	const uint64_t reserve = kFirmwareReserveBytes / kSectorBytes;
	if ((partitionLast <= partitionFirst) || ((partitionLast - partitionFirst) <= reserve)) {
		stallion_log_text ("disk: the partition carved for macOS is too small to publish");
		return false;
	}

	firstSector = partitionFirst + reserve;
	capacity = partitionLast - firstSector + 1;

	gate = IOLockAlloc ();
	scratch = static_cast<uint8_t *> (IOMallocZero (kReadSectors * size_t (kSectorBytes)));
	if (!gate || !scratch) {
		stallion_log_text ("disk: no memory to publish the partition carved for macOS");
		return false;
	}

	// Flash does not seek. Without this the kernel treats the disk as
	// rotating, which changes its read-ahead, its page-in sizes and the
	// thresholds it uses for paging.
	OSDictionary *characteristics = OSDictionary::withCapacity (1);
	OSString *medium = OSString::withCString (kIOPropertyMediumTypeSolidStateKey);
	if (characteristics && medium && characteristics->setObject (kIOPropertyMediumTypeKey, medium)) {
		setProperty (kIOPropertyDeviceCharacteristicsKey, characteristics);
	}
	OSSafeReleaseNULL (medium);
	OSSafeReleaseNULL (characteristics);

	online = true;

	snprintf (line, sizeof (line),
	          "disk: publishing sectors %llu to %llu of this phone's flash, %llu MiB, read-only",
	          (unsigned long long)firstSector, (unsigned long long)partitionLast,
	          (unsigned long long)((capacity * kSectorBytes) >> 20));
	stallion_log_text (line);

	/*
	 * Is this device one of Apple's block devices, as far as the type
	 * system is concerned?
	 *
	 * Everything rests on that. This class derives from a class compiled
	 * here, whose parent was set at registration to Apple's original, so
	 * Apple's storage driver should match this device by inheritance. If
	 * the cast below fails then the parent was not set the way it was meant
	 * to be, and no amount of waiting will produce a volume. Saying so
	 * costs two lines and distinguishes a broken chain from a driver that
	 * simply has not matched yet.
	 */
	{
		const OSMetaClass *mine = getMetaClass ();
		const OSMetaClass *parent = mine ? mine->getSuperClass () : nullptr;

		snprintf (line, sizeof (line), "disk: this class is %s, its parent is %s",
		          mine ? mine->getClassName () : "unknown",
		          parent ? parent->getClassName () : "nothing");
		stallion_log_text (line);
		stallion_log_text (metaCast ("IOBlockStorageDevice") != nullptr
		                   ? "disk: the type system accepts this as one of Apple's block devices"
		                   : "disk: the type system does NOT accept this as a block device");
	}

	/*
	 * Matched here and now, rather than queued.
	 *
	 * Asked for in the ordinary way, matching is a job for another thread,
	 * and the thread that publishes this device goes straight on to wait
	 * for a root volume. Nothing is wrong with that, but it means a device
	 * that nothing claims looks exactly like a device whose matching has
	 * not happened yet, and the two need different fixes. Doing it
	 * synchronously means the answer is known by the next line.
	 */
	registerService (kIOServiceSynchronous);

	IOService *client = getClient ();
	if (client != nullptr) {
		snprintf (line, sizeof (line), "disk: claimed by %s", client->getName ());
	} else {
		snprintf (line, sizeof (line), "disk: nothing claimed it");
	}
	stallion_log_text (line);

	return true;
}

void
NativeRamBlock::stop (IOService *provider)
{
	online = false;
	IOBlockStorageDevice::stop (provider);
}

void
NativeRamBlock::free ()
{
	if (scratch) {
		IOFree (scratch, kReadSectors * size_t (kSectorBytes));
		scratch = nullptr;
	}
	if (gate) {
		IOLockFree (gate);
		gate = nullptr;
	}
	IOBlockStorageDevice::free ();
}

IOReturn
NativeRamBlock::doAsyncReadWrite (IOMemoryDescriptor *buffer, UInt64 block, UInt64 count,
                                  IOStorageAttributes *, IOStorageCompletion *completion)
{
	if (!buffer || !completion || !completion->action || !count) {
		return kIOReturnBadArgument;
	}
	if ((block >= capacity) || (count > capacity - block)) {
		return kIOReturnBadArgument;
	}
	if (buffer->getLength () < count * kSectorBytes) {
		return kIOReturnBadArgument;
	}
	if (!online || !gate || !scratch) {
		return kIOReturnNotReady;
	}

	// Writes are refused rather than dropped. Reporting success for a write
	// that went nowhere would let a filesystem above believe it had made a
	// change that is not there, which is worse than refusing.
	if (buffer->getDirection () == kIODirectionOut) {
		completion->action (completion->target, completion->parameter, kIOReturnNotWritable, 0);
		return kIOReturnSuccess;
	}

	uint64_t done = 0;
	IOReturn result = kIOReturnSuccess;

	IOLockLock (gate);
	while (done < count) {
		const uint32_t chunk = (count - done) > kReadSectors ? kReadSectors : uint32_t (count - done);
		const size_t bytes = chunk * size_t (kSectorBytes);

		if (!stallion_ufs_read (firstSector + block + done, chunk, scratch)) {
			result = kIOReturnIOError;
			break;
		}
		if (buffer->writeBytes (done * kSectorBytes, scratch, bytes) != bytes) {
			result = kIOReturnIOError;
			break;
		}
		done += chunk;
	}
	IOLockUnlock (gate);

	completion->action (completion->target, completion->parameter, result, done * kSectorBytes);
	return kIOReturnSuccess;
}

/*
 * Create and start one of these on a provider.
 *
 * Nothing matches this class by itself. Under the path this board uses, the
 * personality that IOKit matches belongs to the driver in the same archive,
 * and that driver brings this device up explicitly. So the construction
 * lives here, next to the class, and is offered as one call rather than
 * leaking the class's declaration into another file.
 */
extern "C" bool
stallion_publish_block_device (IOService *provider)
{
	if (provider == nullptr) {
		return false;
	}

	NativeRamBlock *device = OSTypeAlloc (NativeRamBlock);
	if (device == nullptr) {
		stallion_log_text ("disk: could not allocate the block device");
		return false;
	}
	if (!device->init (nullptr)) {
		stallion_log_text ("disk: the block device refused to initialise");
		device->release ();
		return false;
	}
	if (!device->attach (provider)) {
		stallion_log_text ("disk: the block device would not attach");
		device->release ();
		return false;
	}
	if (!device->start (provider)) {
		stallion_log_text ("disk: the block device would not start");
		device->detach (provider);
		device->release ();
		return false;
	}

	// IOKit owns it from here; the reference taken at allocation is given up.
	device->release ();
	return true;
}

/*
 * The two things the kernel imports from the driver this stands in for.
 *
 * Both concern the writable volume and a graphics bundle carried in memory
 * by the loader, and both are reached well after a root volume is mounted.
 * Refusing them is honest: neither exists on this board yet, and saying so
 * is better than returning something invented.
 */
extern "C" int
native_ram_block_volume_seed (const char *uuid, dev_t *device, char *path, size_t size,
                              uint64_t *base, uint64_t *bytes, uint8_t *hash)
{
	(void)uuid; (void)device; (void)path; (void)size; (void)base; (void)bytes; (void)hash;
	return 0;
}

extern "C" int
native_ram_block_gpu_addon (const uint8_t **data, uint64_t *bytes)
{
	(void)data; (void)bytes;
	return 0;
}
