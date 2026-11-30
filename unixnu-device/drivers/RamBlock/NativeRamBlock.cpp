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
int stallion_root_check_block (uint64_t windowByteBase, uint64_t blockIndex, const void *data);
int stallion_root_bind (uint64_t imageBytes, uint64_t windowByteBase, uint64_t tableByteBase);
}

namespace {

// The sector size of this device, and the unit its partition table uses.
constexpr uint32_t kSectorBytes = 4096;

// How much of the partition the firmware keeps for itself. It holds the
// volume the firmware reads the kernel out of, which is 192 MiB today; a
// round 256 MiB leaves room without having to track the exact size, and
// moving this boundary moves the disk, so it stays put once chosen.
constexpr uint64_t kFirmwareReserveBytes = 256ULL << 20;

// Blocks, as seen by everything above this driver. The images were written
// to be addressed in 512-byte blocks and say so in their own header, and the
// filesystem inside them is laid out on that basis. The device underneath
// reads 4096 bytes at a time, so a request is served by reading the sectors
// that cover it and copying out the part that was asked for.
constexpr uint32_t kBlockBytes = 512;

// How many sectors one read asks for. The transport underneath carries
// eight at a time.
constexpr uint32_t kReadSectors = 8;

}

class NativeRamBlock : public IOBlockStorageDevice {
	OSDeclareDefaultStructors (NativeRamBlock)

	// Where this disk sits on the device and how long it is, in bytes, and
	// what it calls itself. All three are given to it: one of these exists
	// per image inside the region, and a device that located itself could
	// only ever be one of them.
	uint64_t  byteBase = 0;
	uint64_t  byteLength = 0;
	uint64_t  capacity = 0;
	char      label[32] = {};
	bool      online = false;

	// The transport serves one command at a time, so calls are serialised
	// here. The storage family above will issue them from several threads.
	IOLock   *gate = nullptr;
	uint8_t  *scratch = nullptr;

public:
	void configure (uint64_t base, uint64_t length, const char *name);
	bool start (IOService *provider) override;
	void stop (IOService *provider) override;
	void free () override;

	IOReturn doAsyncReadWrite (IOMemoryDescriptor *buffer, UInt64 block, UInt64 count,
	                           IOStorageAttributes *attributes, IOStorageCompletion *completion) override;

	IOReturn doEjectMedia () override { return kIOReturnUnsupported; }
	IOReturn doFormatMedia (UInt64) override { return kIOReturnUnsupported; }
	UInt32 doGetFormatCapacities (UInt64 *, UInt32) const override { return 0; }

	char *getVendorString () override { return const_cast<char *> ("Google"); }
	char *getProductString () override { return label[0] ? label : const_cast<char *> ("stallion storage"); }
	char *getRevisionString () override { return const_cast<char *> ("1.0"); }
	char *getAdditionalDeviceInfoString () override
	{
		return const_cast<char *> ("read-only; the partition carved for macOS");
	}

	IOReturn reportBlockSize (UInt64 *value) override { *value = kBlockBytes; return kIOReturnSuccess; }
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

void
NativeRamBlock::configure (uint64_t base, uint64_t length, const char *name)
{
	byteBase = base;
	byteLength = length;
	if (name != nullptr) {
		strlcpy (label, name, sizeof (label));
	}
}

bool
NativeRamBlock::start (IOService *provider)
{
	char line[200];

	if (!IOBlockStorageDevice::start (provider)) {
		return false;
	}
	if (!byteLength || (byteLength % kBlockBytes) || (byteBase % kSectorBytes)) {
		stallion_log_text ("disk: refusing a window that is not a whole number of blocks");
		return false;
	}

	capacity = byteLength / kBlockBytes;
	gate = IOLockAlloc ();
	scratch = static_cast<uint8_t *> (IOMallocZero (kReadSectors * size_t (kSectorBytes)));
	if (!gate || !scratch) {
		stallion_log_text ("disk: no memory to publish a window");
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

	snprintf (line, sizeof (line), "disk: %s is %llu MiB at byte %#llx, read-only",
	          label[0] ? label : "window", (unsigned long long)(byteLength >> 20),
	          (unsigned long long)byteBase);
	stallion_log_text (line);

	/*
	 * Matched here and now, rather than queued.
	 *
	 * Asked for in the ordinary way, matching is a job for another thread,
	 * and the thread that publishes this device goes straight on to wait
	 * for a root volume. Nothing is wrong with that, but a device that
	 * nothing claims then looks exactly like a device whose matching has
	 * not happened yet, and the two need different fixes.
	 */
	registerService (kIOServiceSynchronous);

	IOService *client = getClient ();
	snprintf (line, sizeof (line), "disk: %s %s", label[0] ? label : "window",
	          client ? "claimed" : "was not claimed");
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
	if (buffer->getLength () < count * kBlockBytes) {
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

	/*
	 * Blocks above, sectors below.
	 *
	 * A request is a run of 512-byte blocks; the device reads 4096 bytes at
	 * a time. So each pass reads the sectors covering as much of the
	 * request as the scratch area holds and copies out the part that was
	 * asked for, which is the whole of it except possibly at either end.
	 */
	const uint64_t wantFirst = byteBase + block * kBlockBytes;
	const uint64_t wantBytes = count * kBlockBytes;
	uint64_t done = 0;
	IOReturn result = kIOReturnSuccess;

	IOLockLock (gate);
	while (done < wantBytes) {
		const uint64_t at = wantFirst + done;
		const uint64_t sector = at / kSectorBytes;
		const uint32_t within = uint32_t (at % kSectorBytes);
		uint32_t sectors = uint32_t ((within + (wantBytes - done) + kSectorBytes - 1) / kSectorBytes);

		if (sectors > kReadSectors) {
			sectors = kReadSectors;
		}
		if (!stallion_ufs_read (sector, sectors, scratch)) {
			result = kIOReturnIOError;
			break;
		}

		/*
		 * Every sector checked against what was signed, before any of it
		 * is handed up.
		 *
		 * This is the whole point of the exercise: the kernel asks later
		 * whether its root volume is the one it was signed to boot, and
		 * the only honest way to answer is to have compared the bytes.
		 * Sectors here are exactly the blocks the policy covers, so the
		 * index is simply the sector's distance from the start of the
		 * image.
		 */
		for (uint32_t index = 0; index < sectors; index++) {
			const uint64_t block = (sector + index) - byteBase / kSectorBytes;

			if (!stallion_root_check_block (byteBase, block, scratch + index * size_t (kSectorBytes))) {
				result = kIOReturnNotPermitted;
				break;
			}
		}
		if (result != kIOReturnSuccess) {
			break;
		}

		uint64_t chunk = uint64_t (sectors) * kSectorBytes - within;
		if (chunk > wantBytes - done) {
			chunk = wantBytes - done;
		}
		if (buffer->writeBytes (done, scratch + within, chunk) != chunk) {
			result = kIOReturnIOError;
			break;
		}
		done += chunk;
	}
	IOLockUnlock (gate);

	completion->action (completion->target, completion->parameter, result, done);
	return kIOReturnSuccess;
}

/*
 * Publish one disk per image written into the partition.
 *
 * The images do not sit on the partition as a disk would; they were written
 * as one file that describes itself, with a header naming each image and
 * where in the file it begins. That file is what the partition holds, so a
 * single disk covering the partition shows the header rather than a
 * filesystem, and nothing recognises it. Each image has to be offered
 * separately, as its own disk, and then the filesystem finds a container on
 * the one that holds it.
 *
 * The header is read through the same transport as everything else: it is at
 * the start of the region, which is the partition carved for macOS past the
 * part the firmware keeps.
 */
extern "C" bool
stallion_publish_root_windows (IOService *provider)
{
	// Must match the writer: 'SHNGROOT', then a version, a count, the total
	// size, and then 128 bytes per entry. Entries are images or data
	// objects; only the images become disks.
	constexpr uint32_t kHeaderBytes = 4096;
	constexpr uint32_t kEntryBytes = 128;
	constexpr uint32_t kEntriesAt = 24;
	constexpr uint32_t kFlagImage = 1;

	char line[200];
	uint64_t partitionFirst = 0;
	uint64_t partitionLast = 0;

	if (provider == nullptr) {
		return false;
	}
	if (!stallion_ufs_find_partition ("macosroot", &partitionFirst, &partitionLast)) {
		stallion_log_text ("disk: the partition carved for macOS is not on this device");
		return false;
	}

	const uint64_t reserve = kFirmwareReserveBytes / kSectorBytes;
	if ((partitionLast <= partitionFirst) || ((partitionLast - partitionFirst) <= reserve)) {
		stallion_log_text ("disk: the partition carved for macOS is too small");
		return false;
	}

	const uint64_t regionFirst = partitionFirst + reserve;
	uint8_t *header = static_cast<uint8_t *> (IOMallocZero (kHeaderBytes));
	if (header == nullptr) {
		return false;
	}
	if (!stallion_ufs_read (regionFirst, kHeaderBytes / kSectorBytes, header)) {
		stallion_log_text ("disk: could not read the start of the region");
		IOFree (header, kHeaderBytes);
		return false;
	}
	if (memcmp (header, "SHNGROOT", 8) != 0) {
		stallion_log_text ("disk: nothing describing the root images is written on this phone yet");
		IOFree (header, kHeaderBytes);
		return false;
	}

	uint32_t count = 0;
	memcpy (&count, header + 12, 4);
	if (!count || (count > (kHeaderBytes - kEntriesAt) / kEntryBytes)) {
		stallion_log_text ("disk: the root image header names an impossible number of images");
		IOFree (header, kHeaderBytes);
		return false;
	}

	unsigned published = 0;
	for (uint32_t index = 0; index < count; index++) {
		const uint8_t *entry = header + kEntriesAt + index * kEntryBytes;
		char name[32];
		uint64_t offset = 0;
		uint64_t size = 0;
		uint32_t flags = 0;

		memcpy (name, entry, 31);
		name[31] = 0;
		memcpy (&offset, entry + 32, 8);
		memcpy (&size, entry + 40, 8);
		memcpy (&flags, entry + 52, 4);

		if (flags != kFlagImage) {
			// A data object, not an image. Its flags include the image
			// bit as well, so testing for that bit alone published the
			// hash tables as disks too: harmless, and wrong.
			continue;
		}
		if (!size || !offset) {
			continue;
		}

		NativeRamBlock *device = OSTypeAlloc (NativeRamBlock);
		if (device == nullptr) {
			continue;
		}
		if (!device->init (nullptr)) {
			device->release ();
			continue;
		}
		device->configure (regionFirst * kSectorBytes + offset, size, name);
		if (!device->attach (provider)) {
			device->release ();
			continue;
		}
		if (!device->start (provider)) {
			device->detach (provider);
			device->release ();
			continue;
		}
		// IOKit owns it from here; the reference from allocation is given up.
		device->release ();
		published++;

		/*
		 * The root image is also the one that has to answer for itself, so
		 * its policy and its hash table are bound as soon as it exists. The
		 * table is the entry of the same name with ".vroot" appended, which
		 * is how the image was written.
		 */
		if (strcmp (name, "OS") == 0) {
			char tableName[40];
			uint64_t tableOffset = 0;

			snprintf (tableName, sizeof (tableName), "%s.vroot", name);
			for (uint32_t other = 0; other < count; other++) {
				const uint8_t *row = header + kEntriesAt + other * kEntryBytes;
				char rowName[32];

				memcpy (rowName, row, 31);
				rowName[31] = 0;
				if (strcmp (rowName, tableName) == 0) {
					memcpy (&tableOffset, row + 32, 8);
					break;
				}
			}
			if (tableOffset == 0) {
				stallion_log_text ("disk: the root image has no hash table beside it");
			} else {
				stallion_root_bind (size, regionFirst * kSectorBytes + offset,
				                    regionFirst * kSectorBytes + tableOffset);
			}
		}
	}

	IOFree (header, kHeaderBytes);

	snprintf (line, sizeof (line), "disk: %u of %u entries published as disks", published, count);
	stallion_log_text (line);
	return published != 0;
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
