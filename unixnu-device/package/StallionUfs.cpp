/*
 * The disk, read from inside the kernel.
 *
 * macOS gets as far as waiting for a volume to appear and then waits
 * forever, because nothing in the kernel on this board can read the disk.
 * This is the beginning of the part that can.
 *
 * It is deliberately not a whole storage driver yet. It does the one thing
 * everything else depends on and nothing more: take over the controller the
 * firmware leaves running, read a single sector, and say what came back.
 * Until that works there is no point writing the layers above it, and once
 * it works those layers are ordinary.
 *
 * The controller is left enabled, linked and idle at the handoff, which was
 * measured rather than hoped for: the firmware brings it up with a
 * calibration library for this exact chip and reads the kernel off it
 * moments earlier. So none of the hard, chip-specific half of a storage
 * driver is needed here. No clocks, no power domains, no physical layer, no
 * link start-up. This adopts what is already running: it maps the standard
 * registers, points the controller at a request list of its own, and rings
 * the doorbell.
 *
 * Everything below the register addresses is the host controller interface
 * standard and is the same on any controller that implements it. The
 * descriptor and packet layouts follow the Snapdragon port's driver, which
 * is a working implementation of the same standard on different silicon,
 * and that is why they are written the way they are rather than the way the
 * specification's field order reads.
 *
 * Three addresses are specific to this chip, and all three come from the
 * phone: the register block, which the firmware's own support library for
 * this silicon documents and the stock Android tree agrees with; the
 * logical unit the system is on; and the sector size, which is 4096 bytes
 * here and is what the partition table on this phone is written in.
 */

#include <IOKit/IOService.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <stdint.h>

extern "C" void stallion_log_text (const char *text);

namespace {

// The standard register block of this chip's controller.
constexpr uint64_t kControllerBase = 0x13200000ULL;
constexpr uint64_t kControllerSize = 0x1000ULL;

// Controller registers, at their standard offsets.
enum : uint32_t {
	kRegCapabilities  = 0x00,
	kRegVersion       = 0x08,
	kRegInterruptStat = 0x20,
	kRegHostStatus    = 0x30,
	kRegHostEnable    = 0x34,
	kRegListBaseLow   = 0x50,
	kRegListBaseHigh  = 0x54,
	kRegListDoorbell  = 0x58,
	kRegListClear     = 0x5C,
	kRegListRunStop   = 0x60,
};

// Our one slot's area, inside a single contiguous allocation. The request
// list has to be 1024-byte aligned and the command descriptor 128-byte
// aligned; a page-aligned allocation with these offsets satisfies both.
enum : uint32_t {
	kListOffset     = 0,
	kDescriptorSize = 4096,
	kDescriptor     = 4096,
	kResponse       = 512,   // within the descriptor
	kRegionTable    = 1024,  // within the descriptor
	kData           = 8192,
	kSectorBytes    = 4096,
	// How many sectors one command carries. Eight keeps the whole area
	// inside a single allocation and is more than anything here asks for.
	kDataSectors    = 8,
	kTotalBytes     = kData + kDataSectors * kSectorBytes,
};

// The logical unit the system volume lives on. The stock Android kernel is
// told the same number on its own command line.
constexpr uint8_t kLogicalUnit = 0;

inline uint32_t read32 (uintptr_t base, uint32_t offset)
{
	return *reinterpret_cast<volatile uint32_t *> (base + offset);
}

inline void write32 (uintptr_t base, uint32_t offset, uint32_t value)
{
	*reinterpret_cast<volatile uint32_t *> (base + offset) = value;
	__asm__ volatile ("dsb sy" ::: "memory");
}

inline void putBigEndian32 (uint8_t *where, uint32_t value)
{
	where[0] = uint8_t (value >> 24);
	where[1] = uint8_t (value >> 16);
	where[2] = uint8_t (value >> 8);
	where[3] = uint8_t (value);
}

void report (const char *what)
{
	stallion_log_text (what);
}

}

/*
 * The controller, once, and the one command this needs.
 *
 * Kept in one place rather than set up per read: the controller is mapped
 * once, the transfer area is allocated once, and every read reuses the same
 * command slot. One slot is enough for everything here, which all happens
 * before the system is doing anything else, and it keeps the part that has
 * to be right small.
 */
namespace {

struct Transport {
	/*
	 * One command slot, one transfer area, and now one lock.
	 *
	 * Everything that reads this disk shares this: the worker thread that
	 * serves the storage stack, the verification that reads the hash table,
	 * and the startup code that reads the partition table. They do not all
	 * run on the same thread, and before this lock existed two of them
	 * could be building a command in the same descriptor at once and
	 * ringing the same doorbell. Nothing about that fails cleanly.
	 */
	IOLock                    *lock;
	uintptr_t                  hc;
	IOMemoryMap               *registerMap;
	IOBufferMemoryDescriptor  *dma;
	uint8_t                   *area;
	uint64_t                   areaPhysical;
	bool                       ready;
};

Transport gTransport;

bool transportStart (char *line, size_t lineSize)
{
	if (gTransport.ready) {
		return true;
	}
	if (gTransport.lock == nullptr) {
		gTransport.lock = IOLockAlloc ();
		if (gTransport.lock == nullptr) {
			return false;
		}
	}

	IODeviceMemory *registers = IODeviceMemory::withRange (kControllerBase, kControllerSize);
	if (registers == nullptr) {
		report ("UFS: could not describe the controller registers");
		return false;
	}
	gTransport.registerMap = registers->map ();
	registers->release ();
	if (gTransport.registerMap == nullptr) {
		report ("UFS: could not map the controller registers");
		return false;
	}
	gTransport.hc = gTransport.registerMap->getVirtualAddress ();

	const uint32_t capabilities = read32 (gTransport.hc, kRegCapabilities);
	const uint32_t version = read32 (gTransport.hc, kRegVersion);
	const uint32_t status = read32 (gTransport.hc, kRegHostStatus);
	const uint32_t enabled = read32 (gTransport.hc, kRegHostEnable);

	snprintf (line, lineSize,
	          "UFS: kernel sees version %x.%x, enable %u, status %08x, capabilities %08x",
	          (version >> 8) & 0xFF, (version >> 4) & 0xF, enabled & 1, status, capabilities);
	report (line);

	// Device present, request list ready, controller enabled. The firmware
	// leaves all three standing; if any is missing then something between
	// it and here has taken the controller down, which is a different
	// problem from anything this code could work around.
	if (((enabled & 1) == 0) || ((status & 1) == 0) || ((status & 2) == 0)) {
		report ("UFS: the controller is not in the state the firmware left it in");
		return false;
	}

	// One contiguous, page-aligned area for the request list, the command
	// descriptor and the data. The controller addresses it physically, and
	// this controller is coherent with the caches, so there is no cache
	// maintenance to do around a transfer.
	gTransport.dma =
		IOBufferMemoryDescriptor::inTaskWithPhysicalMask (kernel_task,
		                                                  uint32_t (kIOMemoryPhysicallyContiguous) |
		                                                  uint32_t (kIODirectionInOut),
		                                                  kTotalBytes, ~4095ULL);
	if (gTransport.dma == nullptr) {
		report ("UFS: could not allocate a transfer area");
		return false;
	}
	if (gTransport.dma->prepare () != kIOReturnSuccess) {
		report ("UFS: could not prepare the transfer area");
		return false;
	}

	gTransport.area = reinterpret_cast<uint8_t *> (gTransport.dma->getBytesNoCopy ());
	IOByteCount segmentLength = 0;
	gTransport.areaPhysical = gTransport.dma->getPhysicalSegment (0, &segmentLength, 0);
	if ((gTransport.area == nullptr) || (gTransport.areaPhysical == 0) || (segmentLength < kTotalBytes)) {
		report ("UFS: the transfer area is not one contiguous piece");
		return false;
	}
	memset (gTransport.area, 0, kTotalBytes);

	// Point the controller at a request list of our own. It has to be
	// stopped while the base changes, and the slot cleared, or it may act on
	// whatever the previous owner left behind.
	write32 (gTransport.hc, kRegListRunStop, 0);
	write32 (gTransport.hc, kRegListBaseLow, uint32_t (gTransport.areaPhysical));
	write32 (gTransport.hc, kRegListBaseHigh, uint32_t (gTransport.areaPhysical >> 32));
	write32 (gTransport.hc, kRegListClear, ~1U);
	write32 (gTransport.hc, kRegListRunStop, 1);
	write32 (gTransport.hc, kRegInterruptStat, read32 (gTransport.hc, kRegInterruptStat));

	snprintf (line, lineSize, "UFS: request list installed at 0x%llx",
	          (unsigned long long)gTransport.areaPhysical);
	report (line);

	gTransport.ready = true;
	return true;
}

// One command: read `sectors` sectors starting at `lba` into the transfer
// area. Returns the controller's outcome and the device's status through
// `outcome` and `scsiStatus`, and true only when both say the transfer
// happened.
bool transportOnce (bool writing, uint64_t lba, uint32_t sectors, uint32_t *outcome, uint32_t *scsiStatus,
                    uint32_t *shortBy, unsigned *microseconds)
{
	*outcome = 0xFF;
	*scsiStatus = 0xFF;
	*shortBy = 0;
	*microseconds = 0;

	if (!gTransport.ready || !sectors || (sectors > kDataSectors) || (lba > 0xFFFFFFFFULL)) {
		return false;
	}

	const uint32_t bytes = sectors * uint32_t (kSectorBytes);
	const uint64_t descriptorPhysical = gTransport.areaPhysical + kDescriptor;
	const uint64_t dataPhysical = gTransport.areaPhysical + kData;
	uint8_t *const descriptor = gTransport.area + kDescriptor;

	memset (descriptor, 0, kDescriptorSize);
	descriptor[0] = 0x01;            // a command
	// Which way the data goes. The same two bits appear again in the request
	// descriptor below, and the controller believes whichever of them it
	// reads first, so both say the same thing or nothing moves.
	descriptor[1] = writing ? 0x20 : 0x40;
	descriptor[2] = kLogicalUnit;
	descriptor[3] = 0;               // task tag: our only slot
	putBigEndian32 (descriptor + 12, bytes);
	descriptor[16] = writing ? 0x2A : 0x28;   // WRITE(10) or READ(10)
	// cont30c: FUA (Force Unit Access, CDB byte 1 bit 3) on writes, so the
	// data is committed to NAND rather than sitting in the device's volatile
	// write cache -- boot2 found a cached-only write gone after the watchdog
	// reset. Reads leave this zero.
	descriptor[16 + 1] = writing ? 0x08 : 0x00;
	descriptor[16 + 2] = uint8_t (lba >> 24);
	descriptor[16 + 3] = uint8_t (lba >> 16);
	descriptor[16 + 4] = uint8_t (lba >> 8);
	descriptor[16 + 5] = uint8_t (lba);
	descriptor[16 + 7] = uint8_t (sectors >> 8);
	descriptor[16 + 8] = uint8_t (sectors);

	// One region of memory per sector, rather than one region for the whole
	// transfer.
	//
	// A single region describing several sectors does not work on this
	// controller: it reports that everything was transferred, declares no
	// shortfall, and writes only the first sector. One region per sector
	// keeps every one of them inside a single page, which is the limit this
	// behaviour points at.
	uint32_t *const table = reinterpret_cast<uint32_t *> (descriptor + kRegionTable);
	for (uint32_t index = 0; index < sectors; index++) {
		const uint64_t where = dataPhysical + uint64_t (index) * uint64_t (kSectorBytes);

		table[index * 4 + 0] = uint32_t (where);
		table[index * 4 + 1] = uint32_t (where >> 32);
		table[index * 4 + 2] = 0;
		// The hardware counts the last byte, not the length.
		table[index * 4 + 3] = uint32_t (kSectorBytes) - 1;
	}

	// The request descriptor. Field order follows a working driver for this
	// standard rather than the specification's prose, which reads the other
	// way round for the two packed pairs below.
	uint32_t *const request = reinterpret_cast<uint32_t *> (gTransport.area + kListOffset);
	request[0] = 0x10000000U | ((writing ? 1U : 2U) << 25);   // a storage command, and which way
	request[1] = 0;
	request[2] = 0x0F;                       // the controller overwrites this with the outcome
	request[3] = 0;
	request[4] = uint32_t (descriptorPhysical);
	request[5] = uint32_t (descriptorPhysical >> 32);
	request[6] = (512U >> 2) | ((kResponse >> 2) << 16);
	// The region table's size, in four-byte words, and where it is, also in
	// words. Its size, not the number of entries in it: this controller
	// counts it the same way it counts the two offsets beside it, which is
	// what the firmware's own driver for this chip does and what lets it
	// read a hundred and thirty nine megabytes. One entry is sixteen bytes,
	// so four words. Giving the count instead asks for a quarter of one
	// entry, and the controller then transfers one sector however many were
	// requested, which is a wrong answer that looks like a right one.
	request[7] = ((sectors * 16U) >> 2) | ((kRegionTable >> 2) << 16);
	__asm__ volatile ("dsb sy" ::: "memory");

	write32 (gTransport.hc, kRegListDoorbell, 1);

	// Polling, not interrupts: these reads all happen before the system is
	// doing anything else, and a command on this controller takes tens of
	// microseconds.
	unsigned waited = 0;
	while ((read32 (gTransport.hc, kRegListDoorbell) & 1) != 0) {
		if (waited >= 2000000) {
			return false;
		}
		IODelay (10);
		waited += 10;
	}
	*microseconds = waited;

	*outcome = reinterpret_cast<volatile uint32_t *> (gTransport.area + kListOffset)[2] & 0xFF;
	const uint8_t *const response = descriptor + kResponse;
	*scsiStatus = response[7];

	// What the device says it did not transfer. A command can succeed and
	// still move less than was asked for, and a caller that only looks at
	// the status sees a short read as a good one, with whatever was already
	// in the buffer standing in for the rest.
	const uint32_t residual = (uint32_t (response[12]) << 24) | (uint32_t (response[13]) << 16) |
	                          (uint32_t (response[14]) << 8) | response[15];
	*shortBy = residual;

	return (*outcome == 0) && (*scsiStatus == 0) && (response[0] == 0x21) && (residual == 0);
}

}

/*
 * Read sectors from the disk into a caller's buffer.
 *
 * Sectors are 4096 bytes here, which is what this phone's partition table is
 * written in. The caller's buffer need not be contiguous or aligned: the
 * transfer lands in this driver's own area and is copied out, which costs a
 * copy and removes every question about what the controller is allowed to
 * write into.
 */
extern "C" int
stallion_ufs_read (uint64_t lba, uint32_t sectors, void *destination)
{
	char line[200];

	if (!destination || !sectors) {
		return 0;
	}
	if (!transportStart (line, sizeof (line))) {
		return 0;
	}

	uint8_t *out = reinterpret_cast<uint8_t *> (destination);

	// Held across the whole request, not each command: a command's
	// descriptor and its data both live in the one transfer area, so the
	// bytes have to be copied out before anything else may use it.
	IOLockLock (gTransport.lock);
	while (sectors) {
		const uint32_t chunk = sectors > uint32_t (kDataSectors) ? uint32_t (kDataSectors) : sectors;
		uint32_t outcome = 0;
		uint32_t scsiStatus = 0;
		uint32_t shortBy = 0;
		unsigned microseconds = 0;

		if (!transportOnce (false, lba, chunk, &outcome, &scsiStatus, &shortBy, &microseconds)) {
			snprintf (line, sizeof (line),
			          "UFS: read of %u sectors at %llu failed, outcome %u, status %02x, short by %u",
			          chunk, (unsigned long long)lba, outcome, scsiStatus, shortBy);
			report (line);
			IOLockUnlock (gTransport.lock);
			return 0;
		}
		memcpy (out, gTransport.area + kData, chunk * size_t (kSectorBytes));
		out += chunk * size_t (kSectorBytes);
		lba += chunk;
		sectors -= chunk;
	}
	IOLockUnlock (gTransport.lock);
	return 1;
}

/*
 * Write sectors from a caller's buffer to the disk.
 *
 * The exact mirror of stallion_ufs_read: the transport (transportOnce) already
 * builds a WRITE(10) when told to write (descriptor[16]=0x2A, direction bits),
 * it was simply never called that way. Each chunk is copied INTO this driver's
 * transfer area first -- the reverse of the read, which copies out afterward --
 * then the command is issued. One region per sector is handled by transportOnce.
 *
 * SAFETY: the caller is responsible for bounding `lba` to a window that is safe
 * to overwrite (the macOS Data region inside macosroot, never a partition the
 * firmware or Android owns). This function trusts the LBA it is given.
 */
extern "C" int
stallion_ufs_write (uint64_t lba, uint32_t sectors, const void *source)
{
	char line[200];

	if (!source || !sectors) {
		return 0;
	}
	if (!transportStart (line, sizeof (line))) {
		return 0;
	}

	const uint8_t *in = reinterpret_cast<const uint8_t *> (source);

	IOLockLock (gTransport.lock);
	while (sectors) {
		const uint32_t chunk = sectors > uint32_t (kDataSectors) ? uint32_t (kDataSectors) : sectors;
		uint32_t outcome = 0;
		uint32_t scsiStatus = 0;
		uint32_t shortBy = 0;
		unsigned microseconds = 0;

		// Into the transfer area before the command (read copies out after).
		memcpy (gTransport.area + kData, in, chunk * size_t (kSectorBytes));

		if (!transportOnce (true, lba, chunk, &outcome, &scsiStatus, &shortBy, &microseconds)) {
			snprintf (line, sizeof (line),
			          "UFS: write of %u sectors at %llu failed, outcome %u, status %02x, short by %u",
			          chunk, (unsigned long long)lba, outcome, scsiStatus, shortBy);
			report (line);
			IOLockUnlock (gTransport.lock);
			return 0;
		}
		in += chunk * size_t (kSectorBytes);
		lba += chunk;
		sectors -= chunk;
	}
	IOLockUnlock (gTransport.lock);
	return 1;
}

/*
 * cont30b: prove the write path + flash persistence, with zero risk.
 *
 * Gated behind the boot-arg `ufswtest=1`. Writes to a sector at macosroot-
 * relative 20 GiB -- UNUSED free space, >2 GiB past the last SHNGROOT image and
 * ~44 GiB before the partition end -- so nothing important can be harmed. Every
 * LBA is partitionFirst + relative and is asserted strictly inside
 * [partitionFirst, partitionLast), so the write cannot leave macosroot (sda35),
 * which sits after Android's userdata/super.
 *
 * The sector holds a magic + a counter. Each boot: read it, log whether last
 * boot's write PERSISTED (magic + counter present), increment, write back, and
 * read back to confirm the write took this boot. Seeing the counter advance
 * across reboots is proof that stallion_ufs_write reaches flash and sticks.
 */
extern "C" void
stallion_ufs_write_selftest (uint64_t partitionFirst, uint64_t partitionLast)
{
	char line[200];
	unsigned enabled = 0;

	if (!PE_parse_boot_argn ("ufswtest", &enabled, sizeof (enabled)) || enabled != 1) {
		return;
	}

	// 20 GiB into macosroot, in 4096-byte sectors.
	const uint64_t relativeSector = (20ULL << 30) / kSectorBytes;
	const uint64_t lba = partitionFirst + relativeSector;

	if (lba < partitionFirst || lba + 1 > partitionLast) {
		report ("UFS wtest: refusing -- the test sector is not inside macosroot");
		return;
	}

	static const char kMagic[12] = "STLN-PTEST!";   // 11 chars + NUL
	uint8_t *sector = static_cast<uint8_t *> (IOMallocZero (kSectorBytes));
	if (sector == nullptr) {
		return;
	}

	if (!stallion_ufs_read (lba, 1, sector)) {
		report ("UFS wtest: could not read the test sector");
		IOFree (sector, kSectorBytes);
		return;
	}

	uint64_t counter = 0;
	const bool persisted = (memcmp (sector, kMagic, sizeof (kMagic)) == 0);
	if (persisted) {
		memcpy (&counter, sector + 16, 8);
		snprintf (line, sizeof (line),
		          "UFS wtest: PERSISTED -- last boot's write survived, counter was %llu",
		          (unsigned long long)counter);
	} else {
		snprintf (line, sizeof (line),
		          "UFS wtest: no prior pattern (first run or did not persist); first 8 bytes %02x%02x%02x%02x%02x%02x%02x%02x",
		          sector[0], sector[1], sector[2], sector[3],
		          sector[4], sector[5], sector[6], sector[7]);
	}
	report (line);

	counter++;
	memset (sector, 0, kSectorBytes);
	memcpy (sector, kMagic, sizeof (kMagic));
	memcpy (sector + 16, &counter, 8);

	if (!stallion_ufs_write (lba, 1, sector)) {
		report ("UFS wtest: WRITE FAILED");
		IOFree (sector, kSectorBytes);
		return;
	}

	uint8_t *check = static_cast<uint8_t *> (IOMallocZero (kSectorBytes));
	if (check != nullptr) {
		if (stallion_ufs_read (lba, 1, check) &&
		    memcmp (check, kMagic, sizeof (kMagic)) == 0 &&
		    memcmp (check + 16, &counter, 8) == 0) {
			snprintf (line, sizeof (line),
			          "UFS wtest: wrote + read-back OK this boot, counter now %llu "
			          "(reboot with ufswtest=1 should report PERSISTED counter %llu)",
			          (unsigned long long)counter, (unsigned long long)counter);
		} else {
			snprintf (line, sizeof (line),
			          "UFS wtest: read-back MISMATCH after write (counter %llu)",
			          (unsigned long long)counter);
		}
		report (line);
		IOFree (check, kSectorBytes);
	}
	IOFree (sector, kSectorBytes);
}

/*
 * Find a partition by name.
 *
 * The root volume has to be read from somewhere, and the only thing that
 * says where is the partition table on the disk. This reads it the way
 * anything else would: the header, checked by its signature, then the entry
 * array it points at, and the names are compared as the table stores them,
 * sixteen bits to a character.
 *
 * Deliberately not a general parser. It does not check the table's
 * checksums or fall back to the copy at the end of the disk, because the
 * firmware has already read this disk successfully several times by the
 * point this runs; if the table were damaged that would have failed first.
 */
extern "C" int
stallion_ufs_find_partition (const char *wanted, uint64_t *firstLba, uint64_t *lastLba)
{
	// The largest entry array this will look at: the table on this phone
	// holds thirty five entries of a hundred and twenty eight bytes.
	constexpr uint32_t kHeaderLba = 1;
	constexpr uint32_t kMaxEntrySectors = 4;

	uint8_t header[kSectorBytes];
	char line[200];

	if (!wanted || !firstLba || !lastLba) {
		return 0;
	}
	if (!stallion_ufs_read (kHeaderLba, 1, header)) {
		return 0;
	}
	if (memcmp (header, "EFI PART", 8) != 0) {
		report ("UFS: no partition table header where one should be");
		return 0;
	}

	uint64_t entriesLba = 0;
	uint32_t entryCount = 0;
	uint32_t entrySize = 0;
	memcpy (&entriesLba, header + 72, 8);
	memcpy (&entryCount, header + 80, 4);
	memcpy (&entrySize, header + 84, 4);

	if (!entryCount || (entrySize < 128) || (entrySize > kSectorBytes) ||
	    (entryCount > (kMaxEntrySectors * uint32_t (kSectorBytes)) / entrySize)) {
		snprintf (line, sizeof (line), "UFS: partition table has %u entries of %u bytes, which this will not read",
		          entryCount, entrySize);
		report (line);
		return 0;
	}

	const uint32_t entryBytes = entryCount * entrySize;
	const uint32_t entrySectors = (entryBytes + uint32_t (kSectorBytes) - 1) / uint32_t (kSectorBytes);
	uint8_t *entries = reinterpret_cast<uint8_t *> (IOMallocZero (entrySectors * size_t (kSectorBytes)));
	if (entries == nullptr) {
		return 0;
	}
	if (!stallion_ufs_read (entriesLba, entrySectors, entries)) {
		IOFree (entries, entrySectors * size_t (kSectorBytes));
		return 0;
	}

	snprintf (line, sizeof (line),
	          "UFS: table has %u entries of %u bytes at sector %llu",
	          entryCount, entrySize, (unsigned long long)entriesLba);
	report (line);
	for (uint32_t probe = 0; probe < entryCount; probe += 8) {
		// A few entries spread across the array, as plain text. The first
		// sector of it arrived correctly on the first attempt at this, so
		// what matters is whether the later ones did too.
		const uint8_t *entry = entries + probe * entrySize;
		char name[20];
		unsigned at = 0;
		for (; at < sizeof (name) - 1; at++) {
			const uint8_t low = entry[56 + at * 2];
			if (!low || entry[57 + at * 2]) break;
			name[at] = char (low);
		}
		name[at] = 0;
		snprintf (line, sizeof (line), "UFS: entry %u is \"%s\" at sector %llu",
		          probe + 1, name,
		          (unsigned long long)*reinterpret_cast<const uint64_t *> (entry + 32));
		report (line);
	}

	int found = 0;
	for (uint32_t index = 0; index < entryCount; index++) {
		const uint8_t *entry = entries + index * entrySize;
		// The name is stored as sixteen-bit characters. Everything being
		// looked for here is plain, so the high half of each one has to be
		// zero for the character to match.
		unsigned at = 0;
		bool same = true;
		for (; at < 36; at++) {
			const uint8_t low = entry[56 + at * 2];
			const uint8_t high = entry[57 + at * 2];
			const char expected = wanted[at];
			if (high || (low != uint8_t (expected))) {
				same = false;
				break;
			}
			if (!expected) {
				break;
			}
		}
		if (!same || (at == 36)) {
			continue;
		}
		memcpy (firstLba, entry + 32, 8);
		memcpy (lastLba, entry + 40, 8);
		found = 1;
		break;
	}

	IOFree (entries, entrySectors * size_t (kSectorBytes));
	return found;
}

/*
 * Say whether the kernel can read this phone's disk, and where the volume
 * it was given will be found.
 *
 * Called once, from the point in startup just before the kernel goes looking
 * for something to boot from. Nothing else depends on it, so a failure
 * reports itself and returns rather than stopping the boot: the question
 * being asked is whether this works at all.
 */
extern "C" void
stallion_ufs_probe (void)
{
	uint8_t sector[kSectorBytes];
	uint64_t first = 0;
	uint64_t last = 0;
	char line[200];

	if (!stallion_ufs_read (0, 1, sector)) {
		report ("UFS: the kernel could not read sector zero");
		return;
	}

	// The first sector of this phone holds a protective partition record,
	// which ends in two fixed bytes. Checking them turns "a command
	// succeeded" into "the right bytes arrived", which is the only version
	// of this worth believing.
	if ((sector[510] != 0x55) || (sector[511] != 0xAA)) {
		report ("UFS: sector zero came back but it is not a partition record");
		return;
	}
	report ("UFS: the kernel can read this phone's disk");

	if (!stallion_ufs_find_partition ("macosroot", &first, &last)) {
		report ("UFS: the partition carved for macOS is not in the table");
		return;
	}

	snprintf (line, sizeof (line),
	          "UFS: macosroot is sectors %llu to %llu, %llu MiB",
	          (unsigned long long)first, (unsigned long long)last,
	          (unsigned long long)(((last - first + 1) * uint64_t (kSectorBytes)) >> 20));
	report (line);
}

/*
 * Ask the bootloader to stop in fastboot the next time this phone starts.
 *
 * Every boot of this project has to end somewhere a host can reach, because
 * there is nobody in the room to hold a button. For a year that came free:
 * the boot failed, the firmware gave up, and the phone fell into fastboot by
 * itself. A boot that works does not do that. It runs until the watchdog is
 * no longer fed, resets, comes back up in this firmware, and boots macOS
 * again -- forever, invisibly, with no USB on the far side of it.
 *
 * Android's bootloader already has the hook for this. One partition, `misc`,
 * holds a small structure whose first field is a command the bootloader reads
 * and then clears; `adb reboot bootloader` writes "bootonce-bootloader" into
 * it, and the next start stops in fastboot. So the kernel writes the same
 * word before it lets go of the watchdog.
 *
 * This is the first thing this project writes to the phone's own disk, so it
 * is as narrow as it can be made: the partition is found by name and nothing
 * happens unless the name matched; the sector is read first and only its
 * first thirty-two bytes are changed; exactly one sector is written, inside
 * the partition the table named; and every step that can fail says so and
 * stops. It touches no user data -- `misc` exists for this message and the
 * bootloader empties it.
 */
extern "C" int
stallion_ufs_request_fastboot (void)
{
	static const char kCommand[] = "bootonce-bootloader";
	uint8_t sector[kSectorBytes];
	uint64_t first = 0;
	uint64_t last = 0;
	char line[200];

	if (!stallion_ufs_find_partition ("misc", &first, &last)) {
		report ("UFS: no misc partition, so the next boot cannot be asked to stop in fastboot");
		return 0;
	}
	if (first == 0 || last < first) {
		report ("UFS: the misc partition's place in the table makes no sense; not writing");
		return 0;
	}
	if (!stallion_ufs_read (first, 1, sector)) {
		report ("UFS: could not read the misc partition, so nothing is written to it");
		return 0;
	}

	memset (sector, 0, 32);
	memcpy (sector, kCommand, sizeof (kCommand) - 1);

	uint32_t outcome = 0;
	uint32_t scsiStatus = 0;
	uint32_t shortBy = 0;
	unsigned microseconds = 0;
	int written = 0;

	// Started before the lock is taken, the way the read path does it: the
	// lock is over the transfer area, which the command below fills and the
	// controller then reads.
	if (!transportStart (line, sizeof (line))) {
		report ("UFS: the controller is not ready, so nothing is written");
		return 0;
	}
	IOLockLock (gTransport.lock);
	memcpy (gTransport.area + kData, sector, kSectorBytes);
	__asm__ volatile ("dsb sy" ::: "memory");
	written = transportOnce (true, first, 1, &outcome, &scsiStatus, &shortBy, &microseconds) ? 1 : 0;
	IOLockUnlock (gTransport.lock);

	if (!written) {
		snprintf (line, sizeof (line),
		          "UFS: writing the fastboot request failed, outcome %u, status %02x, short by %u",
		          outcome, scsiStatus, shortBy);
		report (line);
		return 0;
	}
	snprintf (line, sizeof (line), "UFS: the next boot will stop in fastboot (misc sector %llu)",
	          (unsigned long long)first);
	report (line);
	return 1;
}
