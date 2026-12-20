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
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <stdint.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/crypto/sha2.h>
#include "SparseDisk.h"

/*
 * Starting a thread at a chosen priority. Declared here because the
 * scheduler's own header is private to the scheduler and this file compiles
 * as a driver; the symbol is in the kernel either way.
 */
extern "C" kern_return_t kernel_thread_start_priority (thread_continue_t, void *, integer_t, thread_t *);

extern "C" {
int stallion_ufs_read (uint64_t lba, uint32_t sectors, void *destination);
int stallion_ufs_write (uint64_t lba, uint32_t sectors, const void *source);
int stallion_ufs_find_partition (const char *wanted, uint64_t *firstLba, uint64_t *lastLba);
// cont30b: write-path + persistence self-test, gated behind boot-arg ufswtest=1,
// writes only unused free space inside macosroot (bounded). See StallionUfs.cpp.
void stallion_ufs_write_selftest (uint64_t partitionFirst, uint64_t partitionLast);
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

	/*
	 * A disk is either a window on the flash, read-only and checked against
	 * what was signed, or the writable Data volume the loader carried in
	 * memory. The second kind has no bytes on the flash at all: its pages
	 * live here, allocated as they are first written, which is why a three
	 * gigabyte volume costs only what is put in it.
	 */
	RamSparseDisk seed = {};
	bool          isSeed = false;
	uint8_t       seedDigest[32] = {};

	/*
	 * cont30d: flash persistence for the Data volume. When set up, each written
	 * 4096-byte page is also written to a direct-mapped page store on flash
	 * (with FUA, proven durable in cont30c) and its bit is set in a dirty
	 * bitmap; on boot the dirty pages are replayed over the fresh seed. All
	 * flash LBAs are bounded strictly inside macosroot. persistBaseLba == 0
	 * means persistence is off and the volume stays RAM-only (today's behaviour).
	 */
	uint64_t persistBaseLba = 0;     // marker sector LBA (partitionFirst + 20GiB/4096)
	uint64_t pageStoreLba = 0;       // first page-store sector LBA
	uint64_t pageCount = 0;          // logical / 4096
	uint32_t bitmapSectors = 0;      // sectors the dirty bitmap occupies
	uint8_t *dirty = nullptr;        // RAM copy of the dirty bitmap (bitmapSectors*4096)

public:
	void configure (uint64_t base, uint64_t length, const char *name);
	bool configureSeed (const char *name);
	// cont30d: set up flash persistence for the Data volume and replay any
	// persisted pages onto the seed. Best-effort: on failure, logs and leaves
	// the volume RAM-only. Call after configureSeed, before start().
	void persistInit (uint64_t partitionFirst, uint64_t partitionLast);
	// cont30d: persist the pages touched by a just-completed write of `bytes`
	// starting at byte `offset` (offset/bytes in the seed's own 0-based space).
	void persistRange (uint64_t offset, uint64_t bytes);
	bool seedIdentity (uint64_t *bytes, uint8_t digest[32]) const
	{
		if (!isSeed || !seed.pages) {
			return false;
		}
		*bytes = seed.bytes;
		memcpy (digest, seedDigest, sizeof (seedDigest));
		return true;
	}
	bool start (IOService *provider) override;
	void stop (IOService *provider) override;
	void free () override;

	IOReturn doAsyncReadWrite (IOMemoryDescriptor *buffer, UInt64 block, UInt64 count,
	                           IOStorageAttributes *attributes, IOStorageCompletion *completion) override;

	// The transfer itself, on the worker's thread rather than the caller's.
	IOReturn serve (IOMemoryDescriptor *buffer, UInt64 block, UInt64 count, UInt64 *done);

	IOReturn doEjectMedia () override { return kIOReturnUnsupported; }
	IOReturn doFormatMedia (UInt64) override { return kIOReturnUnsupported; }
	UInt32 doGetFormatCapacities (UInt64 *, UInt32) const override { return 0; }

	char *getVendorString () override { return const_cast<char *> ("Google"); }
	char *getProductString () override { return label[0] ? label : const_cast<char *> ("stallion storage"); }
	char *getRevisionString () override { return const_cast<char *> ("1.0"); }
	char *getAdditionalDeviceInfoString () override
	{
		return const_cast<char *> (isSeed ? "writable; the Data volume, in memory"
		                                 : "read-only; the partition carved for macOS");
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
	// The Data volume is the one thing here that is written to.
	IOReturn reportWriteProtection (bool *value) override { *value = !isSeed; return kIOReturnSuccess; }

	IOReturn doSynchronizeCache () override { return kIOReturnSuccess; }
	IOReturn doSynchronize (UInt64, UInt64, IOOptionBits) override { return kIOReturnSuccess; }
	IOReturn getWriteCacheState (bool *value) override { *value = false; return kIOReturnSuccess; }
	IOReturn setWriteCacheState (bool) override { return kIOReturnUnsupported; }
};

OSDefineMetaClassAndStructors (NativeRamBlock, IOBlockStorageDevice)

/*
 * The writable Data volume, from the image the loader carried in memory.
 *
 * The loader leaves it at /chosen/memory-map/PackedRAMDisk, packed: only the
 * blocks that hold anything are stored, so three gigabytes of volume arrive
 * as twenty megabytes of payload. Unpacking turns that back into pages, one
 * allocation per page that is not all zeroes, and the rest of the volume
 * costs nothing until something writes to it.
 *
 * The loader's copy is read once, here, and never again; the pages below are
 * this disk's own. The identity the kernel records for the seed is taken over
 * the whole logical volume, zeroes included, so it does not depend on which
 * pages happened to be stored.
 */
bool
NativeRamBlock::configureSeed (const char *name)
{
	IORegistryEntry *map = IORegistryEntry::fromPath ("/chosen/memory-map", gIODTPlane);

	if (map == nullptr) {
		return false;
	}

	OSData *range = OSDynamicCast (OSData, map->getProperty ("PackedRAMDisk"));
	uint64_t physical = 0;
	uint64_t packedBytes = 0;

	if ((range != nullptr) && (range->getLength () == 16)) {
		memcpy (&physical, range->getBytesNoCopy (), 8);
		memcpy (&packedBytes, static_cast<const uint8_t *> (range->getBytesNoCopy ()) + 8, 8);
	}
	map->release ();

	if (!packedBytes || (packedBytes > 0x10000000) || (physical & 4095)) {
		stallion_log_text ("disk: no packed Data volume came with this boot");
		return false;
	}

	const uint8_t *packed = reinterpret_cast<const uint8_t *> (ml_static_ptovirt (physical));
	uint64_t logical = 0;

	if ((packed == nullptr) || !ramPackedLayout (packed, packedBytes, &logical)) {
		stallion_log_text ("disk: the packed Data volume does not describe itself");
		return false;
	}

	seed.bytes = logical;
	seed.pages = static_cast<uint8_t **> (IOMallocZero ((logical / 4096) * sizeof (uint8_t *)));
	if (seed.pages == nullptr) {
		return false;
	}

	struct Allocate {
		uint8_t *allocate () { return static_cast<uint8_t *> (IOMallocZero (4096)); }
	} allocate;

	if (!ramSparseImport (seed, packed, packedBytes, allocate)) {
		stallion_log_text ("disk: the packed Data volume would not unpack");
		return false;
	}

	static const uint8_t zero[4096] = {};
	SHA256_CTX context;

	SHA256_Init (&context);
	for (uint64_t index = 0; index < logical / 4096; index++) {
		SHA256_Update (&context, seed.pages[index] ? seed.pages[index] : zero, 4096);
	}
	SHA256_Final (seedDigest, &context);

	isSeed = true;
	byteBase = 0;
	byteLength = logical;
	capacity = logical / kBlockBytes;
	online = true;
	strlcpy (label, name, sizeof (label));

	char line[180];
	snprintf (line, sizeof (line), "disk: Data is %llu MiB, %llu MiB of it resident, writable",
	          (unsigned long long)(logical >> 20), (unsigned long long)(seed.resident >> 20));
	stallion_log_text (line);
	return true;
}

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
	if (!byteLength || (byteLength % kBlockBytes) || (!isSeed && (byteBase % kSectorBytes))) {
		stallion_log_text ("disk: refusing a window that is not a whole number of blocks");
		return false;
	}

	capacity = byteLength / kBlockBytes;
	gate = IOLockAlloc ();
	if (!isSeed) {
		// Only a window on the flash reads through a sector buffer; the Data
		// volume answers out of its own pages.
		scratch = static_cast<uint8_t *> (IOMallocZero (kReadSectors * size_t (kSectorBytes)));
	}
	if (!gate || (!isSeed && (scratch == nullptr))) {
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

	snprintf (line, sizeof (line), "disk: %s is %llu MiB at byte %#llx, %s",
	          label[0] ? label : "window", (unsigned long long)(byteLength >> 20),
	          (unsigned long long)byteBase, isSeed ? "writable" : "read-only");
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

/*
 * The transfer, on the worker's thread.
 *
 * Reads the sectors covering the request, checks each one against what was
 * signed, and copies out the part that was asked for. Sectors here are
 * exactly the blocks a policy covers, so a block's index is its distance
 * from the start of the image.
 */
IOReturn
NativeRamBlock::serve (IOMemoryDescriptor *buffer, UInt64 block, UInt64 count, UInt64 *doneOut)
{
	const uint64_t wantFirst = byteBase + block * kBlockBytes;
	const uint64_t wantBytes = count * kBlockBytes;
	uint64_t done = 0;
	IOReturn result = kIOReturnSuccess;

	if (isSeed) {
		/*
		 * Both directions, against this disk's own pages. A write to a page
		 * that was never stored allocates it first; a read of one returns
		 * zeroes without allocating anything.
		 */
		struct Transfer {
			IOMemoryDescriptor *buffer;
			uint8_t *allocate () { return static_cast<uint8_t *> (IOMallocZero (4096)); }
			uint64_t read (uint64_t at, void *destination, uint64_t length)
			{
				return buffer->readBytes (at, destination, length);
			}
			uint64_t copy (uint64_t at, const void *source, uint64_t length)
			{
				return buffer->writeBytes (at, source, length);
			}
		} transfer = {buffer};

		const bool writing = (buffer->getDirection () == kIODirectionOut);
		bool noMemory = false;

		IOLockLock (gate);
		done = ramSparseIO (seed, writing, block * kBlockBytes, wantBytes, transfer, noMemory);
		if (writing && done > 0) {
			// cont30d: also push the touched pages to flash so they survive a
			// reboot. Under `gate` so the page contents cannot change mid-write.
			persistRange (block * kBlockBytes, done);
		}
		IOLockUnlock (gate);

		*doneOut = done;
		if (done == wantBytes) {
			return kIOReturnSuccess;
		}
		return noMemory ? kIOReturnNoMemory : kIOReturnIOError;
	}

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

		for (uint32_t index = 0; index < sectors; index++) {
			const uint64_t covered = (sector + index) - byteBase / kSectorBytes;

			if (!stallion_root_check_block (byteBase, covered, scratch + index * size_t (kSectorBytes))) {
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

	*doneOut = done;
	return result;
}

/*
 * cont30d: set up flash persistence for the Data volume, bounded inside
 * macosroot, and replay any previously-persisted pages onto the fresh seed.
 */
void
NativeRamBlock::persistInit (uint64_t partitionFirst, uint64_t partitionLast)
{
	char line[200];

	if (!isSeed || !seed.pages || !seed.bytes) {
		return;
	}

	const uint64_t base = partitionFirst + (20ULL << 30) / kSectorBytes;   // 20 GiB in
	const uint64_t pages = seed.bytes / kSectorBytes;                      // 4096-byte pages
	const uint64_t bmBytes = (pages + 7) / 8;
	const uint32_t bmSectors = uint32_t ((bmBytes + kSectorBytes - 1) / kSectorBytes);
	const uint64_t store = base + 1 + bmSectors;                           // after marker + bitmap
	const uint64_t endExclusive = store + pages;

	if (base < partitionFirst || endExclusive > partitionLast) {
		stallion_log_text ("disk: Data persistence region would leave macosroot -- staying RAM-only");
		return;
	}

	const uint64_t bmAllocBytes = uint64_t (bmSectors) * kSectorBytes;
	uint8_t *bitmap = static_cast<uint8_t *> (IOMallocZero (bmAllocBytes));
	uint8_t *marker = static_cast<uint8_t *> (IOMallocZero (kSectorBytes));
	uint8_t *page = static_cast<uint8_t *> (IOMallocZero (kSectorBytes));

	if (!bitmap || !marker || !page) {
		if (bitmap) IOFree (bitmap, bmAllocBytes);
		if (marker) IOFree (marker, kSectorBytes);
		if (page) IOFree (page, kSectorBytes);
		return;
	}

	static const char kMagic[24] = "STLN-DATA-PERSIST-V1";
	bool initialized = false;
	if (stallion_ufs_read (base, 1, marker) && memcmp (marker, kMagic, sizeof (kMagic)) == 0) {
		uint64_t storedBytes = 0;
		memcpy (&storedBytes, marker + 32, 8);
		initialized = (storedBytes == seed.bytes);
	}

	bool ok = false;
	if (initialized) {
		if (stallion_ufs_read (base + 1, bmSectors, bitmap)) {
			uint64_t restored = 0;
			for (uint64_t i = 0; i < pages; i++) {
				if (!(bitmap[i >> 3] & (1u << (i & 7)))) {
					continue;
				}
				if (!stallion_ufs_read (store + i, 1, page)) {
					continue;
				}
				uint8_t *dst = seed.pages[i];
				if (dst == nullptr) {
					dst = static_cast<uint8_t *> (IOMallocZero (kSectorBytes));
					if (dst == nullptr) {
						continue;
					}
					seed.pages[i] = dst;
					seed.resident += kSectorBytes;
				}
				memcpy (dst, page, kSectorBytes);
				restored++;
			}
			snprintf (line, sizeof (line),
			          "disk: Data persistence ON -- replayed %llu changed pages from flash",
			          (unsigned long long)restored);
			stallion_log_text (line);
			ok = true;
		} else {
			stallion_log_text ("disk: could not read the Data persistence bitmap -- staying RAM-only");
		}
	} else {
		memset (marker, 0, kSectorBytes);
		memcpy (marker, kMagic, sizeof (kMagic));
		memcpy (marker + 32, &seed.bytes, 8);
		memset (bitmap, 0, bmAllocBytes);
		if (stallion_ufs_write (base + 1, bmSectors, bitmap) && stallion_ufs_write (base, 1, marker)) {
			stallion_log_text ("disk: Data persistence initialised (fresh) -- writes will now survive reboot");
			ok = true;
		} else {
			stallion_log_text ("disk: could not initialise the Data persistence region -- staying RAM-only");
		}
	}

	if (ok) {
		persistBaseLba = base;
		pageStoreLba = store;
		pageCount = pages;
		bitmapSectors = bmSectors;
		dirty = bitmap;
		bitmap = nullptr;   // the device owns it now
	}

	if (bitmap) {
		IOFree (bitmap, bmAllocBytes);
	}
	IOFree (marker, kSectorBytes);
	IOFree (page, kSectorBytes);
}

/*
 * cont30d: persist the 4096-byte pages a just-completed write touched. Each page
 * goes to its direct-mapped flash slot (FUA, via stallion_ufs_write); the dirty
 * bitmap sector is re-written only when a bit newly flips, so steady-state
 * rewrites cost one page write, not a bitmap write too.
 */
void
NativeRamBlock::persistRange (uint64_t offset, uint64_t bytes)
{
	if (persistBaseLba == 0 || dirty == nullptr || bytes == 0) {
		return;
	}

	const uint64_t firstPage = offset / kSectorBytes;
	const uint64_t lastPage = (offset + bytes - 1) / kSectorBytes;

	for (uint64_t i = firstPage; i <= lastPage && i < pageCount; i++) {
		const uint8_t *src = seed.pages[i];
		if (src == nullptr) {
			continue;
		}
		if (!stallion_ufs_write (pageStoreLba + i, 1, src)) {
			stallion_log_text ("disk: a Data page failed to persist to flash");
			continue;
		}
		const uint64_t byteIndex = i >> 3;
		const uint8_t bit = uint8_t (1u << (i & 7));
		if (!(dirty[byteIndex] & bit)) {
			dirty[byteIndex] |= bit;
			const uint64_t bmSector = byteIndex / kSectorBytes;
			stallion_ufs_write (persistBaseLba + 1 + bmSector, 1,
			                    dirty + bmSector * kSectorBytes);
		}
	}
}

namespace {

/*
 * One worker, serving every disk this driver publishes.
 *
 * A read must not be served on the thread that asked for it. Apple's
 * storage and filesystem code sometimes calls in with preemption disabled
 * and a few milliseconds before the kernel declares a timeout, and a read
 * here is a command to the device plus a hash of every block it returns, so
 * a large enough request will always take longer than that. The interface
 * is asynchronous precisely so this can happen elsewhere.
 *
 * One worker rather than several because the transport underneath has a
 * single command slot; more threads would only queue against the same lock.
 */
struct Request {
	NativeRamBlock      *device;
	IOMemoryDescriptor  *buffer;
	UInt64               block;
	UInt64               count;
	IOStorageCompletion  completion;
};

constexpr unsigned kQueueDepth = 64;

Request        gQueue[kQueueDepth];
unsigned       gQueued;    // next free slot
unsigned       gServed;    // next slot to serve
IOSimpleLock  *gRingLock;
bool           gWorkerStarted;

/*
 * A spin lock, not a mutex, and the distinction is the whole point.
 *
 * A read can be handed to this driver by code that has disabled preemption,
 * and such code must not block. Taking a mutex may block, and when it did
 * the kernel noticed: it declares a timeout if preemption stays off for
 * more than about five milliseconds, and it fired at nine. A spin lock held
 * for the few instructions it takes to add an entry to a ring cannot block
 * anyone.
 *
 * The worker cannot wait on a spin lock, so it does not: it declares its
 * intent to sleep while holding the lock, releases it, and then sleeps,
 * which is the ordering that makes a wake-up from the producer impossible
 * to miss.
 */

void
worker (void *, wait_result_t)
{
	for (;;) {
		Request request;

		for (;;) {
			const bool held = IOSimpleLockLockDisableInterrupt (gRingLock) != 0;

			if (gQueued != gServed) {
				request = gQueue[gServed % kQueueDepth];
				gServed++;
				IOSimpleLockUnlockEnableInterrupt (gRingLock, held);
				break;
			}
			assert_wait (reinterpret_cast<event_t> (&gQueue), THREAD_UNINT);
			IOSimpleLockUnlockEnableInterrupt (gRingLock, held);
			thread_block (THREAD_CONTINUE_NULL);
		}

		UInt64 done = 0;
		const IOReturn result = request.device->serve (request.buffer, request.block,
		                                               request.count, &done);

		request.completion.action (request.completion.target, request.completion.parameter,
		                           result, done);
		request.buffer->release ();
	}
}

bool
startWorker (void)
{
	thread_t thread = THREAD_NULL;

	if (gWorkerStarted) {
		return true;
	}
	gRingLock = IOSimpleLockAlloc ();
	if (gRingLock == nullptr) {
		return false;
	}
	/*
	 * High priority, because of who waits for it. A read handed to this
	 * driver is answered on this thread, and the code that asked may be
	 * waiting for the answer with preemption disabled -- the kernel allows
	 * about five milliseconds of that before it declares a timeout and
	 * ends the boot. At an ordinary priority this thread took around nine
	 * milliseconds to be scheduled on a busy processor, and about half of
	 * all boots died in the APFS mount for no other reason. The work it
	 * does is short and never waits for anything but the disk.
	 */
	/*
	 * 92 is BASEPRI_PREEMPT, from the scheduler's own header, which is not
	 * available here. Named rather than included because this file compiles
	 * as a driver and that header is private to the scheduler.
	 */
	if (kernel_thread_start_priority (worker, nullptr, 92, &thread) != KERN_SUCCESS) {
		stallion_log_text ("disk: could not start the thread that serves reads");
		return false;
	}
	thread_deallocate (thread);
	gWorkerStarted = true;
	return true;
}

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
	if (!online || !gate || !gWorkerStarted || (!isSeed && (scratch == nullptr))) {
		return kIOReturnNotReady;
	}

	// A window on the flash is what was signed and cannot be altered; a
	// write to one is refused rather than dropped, because reporting success
	// for a write that went nowhere would let a filesystem above believe it
	// had made a change that is not there. The Data volume is the exception:
	// being written to is its whole purpose.
	if (!isSeed && (buffer->getDirection () == kIODirectionOut)) {
		completion->action (completion->target, completion->parameter, kIOReturnNotWritable, 0);
		return kIOReturnSuccess;
	}

	// Retained before the lock is taken, because retaining can be slow and
	// nothing may be slow while this lock is held.
	buffer->retain ();

	const bool held = IOSimpleLockLockDisableInterrupt (gRingLock) != 0;
	if ((gQueued - gServed) >= kQueueDepth) {
		// Refused rather than waited for. The caller may have preemption
		// disabled, where waiting is exactly what must not happen, and a
		// storage request that is declined is retried.
		IOSimpleLockUnlockEnableInterrupt (gRingLock, held);
		buffer->release ();
		return kIOReturnBusy;
	}
	gQueue[gQueued % kQueueDepth] = Request{this, buffer, block, count, *completion};
	gQueued++;
	IOSimpleLockUnlockEnableInterrupt (gRingLock, held);

	thread_wakeup (reinterpret_cast<event_t> (&gQueue));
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

	// cont30b: prove flash writes persist, into unused free space, before we
	// ever back a real volume with them. No-op unless booted with ufswtest=1.
	stallion_ufs_write_selftest (partitionFirst, partitionLast);

	const uint64_t reserve = kFirmwareReserveBytes / kSectorBytes;
	if ((partitionLast <= partitionFirst) || ((partitionLast - partitionFirst) <= reserve)) {
		stallion_log_text ("disk: the partition carved for macOS is too small");
		return false;
	}

	if (!startWorker ()) {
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
		 * Every image that has a hash table beside it answers for itself,
		 * not just the root. The table is the entry of the same name with
		 * ".vroot" appended, which is how the images were written.
		 *
		 * This used to bind the root alone, which left the two cryptexes
		 * unchecked -- and the system cryptex holds the dyld shared cache,
		 * where one wrong byte is a pointer that was never a pointer.
		 */
		{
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
				snprintf (line, sizeof (line), "disk: %s has no hash table beside it", name);
				stallion_log_text (line);
			} else {
				stallion_root_bind (size, regionFirst * kSectorBytes + offset,
				                    regionFirst * kSectorBytes + tableOffset);
			}
		}
	}

	IOFree (header, kHeaderBytes);

	/*
	 * And the Data volume, which is not in the image set at all: the loader
	 * carried it in memory, and it is the one disk here that is written to.
	 * macOS will not finish booting without it -- launchd looks for the
	 * volume with role 8 and everything else served here is read-only.
	 */
	{
		NativeRamBlock *data = OSTypeAlloc (NativeRamBlock);

		if ((data != nullptr) && data->init (nullptr)) {
			const bool seeded = data->configureSeed ("Data");
			if (seeded) {
				// cont30d: back the Data volume with flash persistence (replays
				// persisted pages onto the seed). Best-effort; falls back to
				// RAM-only on failure. Done before start() publishes the disk.
				data->persistInit (partitionFirst, partitionLast);
			}
			if (seeded && data->attach (provider) && data->start (provider)) {
				published++;
			} else {
				data->detach (provider);
			}
			data->release ();
		} else if (data != nullptr) {
			data->release ();
		}
	}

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
/*
 * Which device the Data volume is, and what the seed it came from was.
 *
 * The kernel asks this before it mounts Data, by the volume identifier it was
 * built with. The volume is found the way any volume is -- an IOMedia whose
 * UUID matches -- and then the disk it sits on has to be one of ours and has
 * to be the one holding the seed, because a writable volume on anything else
 * would not be the one that was carried in.
 *
 * Exactly one match is accepted. Two volumes claiming the same identifier is
 * not a thing to choose between.
 */
extern "C" int
native_ram_block_volume_seed (const char *uuid, dev_t *device, char *path, size_t size,
                              uint64_t *base, uint64_t *bytes, uint8_t *hash)
{
	if ((uuid == nullptr) || (device == nullptr) || (path == nullptr) || (size < 16) ||
	    (base == nullptr) || (bytes == nullptr) || (hash == nullptr)) {
		return 0;
	}

	*device = (dev_t)-1;
	*base = 0;
	*bytes = 0;
	path[0] = 0;

	OSDictionary *matching = IOService::serviceMatching ("IOMedia");
	OSDictionary *properties = OSDictionary::withCapacity (1);
	OSString *wanted = OSString::withCString (uuid);

	if ((matching == nullptr) || (properties == nullptr) || (wanted == nullptr)) {
		OSSafeReleaseNULL (wanted);
		OSSafeReleaseNULL (properties);
		OSSafeReleaseNULL (matching);
		return 0;
	}

	const bool ready = properties->setObject ("UUID", wanted) &&
	    matching->setObject (gIOPropertyMatchKey, properties);

	wanted->release ();
	properties->release ();

	OSIterator *found = ready ? IOService::getMatchingServices (matching) : nullptr;
	matching->release ();
	if (found == nullptr) {
		return 0;
	}

	unsigned matches = 0;
	int answered = 0;

	while (OSObject *object = found->getNextObject ()) {
		IOService *media = OSDynamicCast (IOService, object);

		if (media == nullptr) {
			continue;
		}
		if (++matches != 1) {
			answered = 0;
			break;
		}

		OSNumber *major = OSDynamicCast (OSNumber, media->getProperty (gIOBSDMajorKey));
		OSNumber *minor = OSDynamicCast (OSNumber, media->getProperty (gIOBSDMinorKey));
		OSString *name = OSDynamicCast (OSString, media->getProperty (gIOBSDNameKey));

		if ((major == nullptr) || (minor == nullptr) || (name == nullptr) ||
		    (name->getLength () == 0) || (name->getLength () + 6 >= size)) {
			continue;
		}

		unsigned depth = 0;
		for (IOService *provider = media; (provider != nullptr) && (depth++ < 64);
		     provider = provider->getProvider ()) {
			NativeRamBlock *disk = OSDynamicCast (NativeRamBlock, provider);

			if (disk == nullptr) {
				continue;
			}
			if (!disk->seedIdentity (bytes, hash)) {
				continue;
			}
			*device = (dev_t)makedev (major->unsigned32BitValue (), minor->unsigned32BitValue ());
			snprintf (path, size, "/dev/%s", name->getCStringNoCopy ());
			answered = 1;
			break;
		}
	}
	found->release ();

	char line[200];
	if (answered) {
		snprintf (line, sizeof (line), "disk: Data is %s, %llu MiB", path,
		          (unsigned long long)(*bytes >> 20));
	} else {
		snprintf (line, sizeof (line), "disk: no Data volume answers for %s", uuid);
	}
	stallion_log_text (line);
	return answered;
}

/*
 * The addon the loader placed after the trust caches.
 *
 * It is named for the graphics bundle it was invented to carry, and this
 * board has no graphics yet -- but the same addon carries the replacement
 * apfs_boot_util that a read-only root container needs, which the kernel
 * shows over the original when asked with apfs-boot-shim=1. Without it the
 * boot stops: launchd runs mount-phase-1, the original tries to create a VM
 * volume in a container that cannot be written, and fails.
 *
 * Boot memory, like the seed: it belongs to the loader and is never freed
 * here.
 */
extern "C" int
native_ram_block_gpu_addon (const uint8_t **data, uint64_t *bytes)
{
	if ((data == nullptr) || (bytes == nullptr)) {
		return 0;
	}
	*data = nullptr;
	*bytes = 0;

	IORegistryEntry *map = IORegistryEntry::fromPath ("/chosen/memory-map", gIODTPlane);
	if (map == nullptr) {
		return 0;
	}

	OSData *range = OSDynamicCast (OSData, map->getProperty ("GpuAddon"));
	uint64_t physical = 0;
	uint64_t size = 0;

	if ((range != nullptr) && (range->getLength () == 16)) {
		memcpy (&physical, range->getBytesNoCopy (), 8);
		memcpy (&size, static_cast<const uint8_t *> (range->getBytesNoCopy ()) + 8, 8);
	}
	map->release ();

	if (!size || (size > (uint64_t (64) << 20)) || (physical & 4095)) {
		return 0;
	}

	const uint8_t *at = reinterpret_cast<const uint8_t *> (ml_static_ptovirt (physical));
	if (at == nullptr) {
		return 0;
	}

	char line[160];
	snprintf (line, sizeof (line), "disk: the loader carried a %llu KiB addon",
	          (unsigned long long)(size >> 10));
	stallion_log_text (line);

	*data = at;
	*bytes = size;
	return 1;
}
