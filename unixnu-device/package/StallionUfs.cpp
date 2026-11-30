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
	kTotalBytes     = 16384,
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
 * Read one sector and say what happened.
 *
 * Called once, from the point in startup where the kernel has a virtual
 * memory system and IOKit but has not yet started looking for a root
 * volume. Nothing here is on a path anything else depends on, so a failure
 * reports itself and returns rather than stopping the boot: the question
 * being asked is whether this works at all.
 */
extern "C" void
stallion_ufs_probe (void)
{
	char line[220];

	IODeviceMemory *registers = IODeviceMemory::withRange (kControllerBase, kControllerSize);
	if (registers == nullptr) {
		report ("UFS: could not describe the controller registers");
		return;
	}
	IOMemoryMap *registerMap = registers->map ();
	registers->release ();
	if (registerMap == nullptr) {
		report ("UFS: could not map the controller registers");
		return;
	}
	const uintptr_t hc = registerMap->getVirtualAddress ();

	const uint32_t capabilities = read32 (hc, kRegCapabilities);
	const uint32_t version = read32 (hc, kRegVersion);
	const uint32_t status = read32 (hc, kRegHostStatus);
	const uint32_t enabled = read32 (hc, kRegHostEnable);

	snprintf (line, sizeof (line),
	          "UFS: kernel sees version %x.%x, enable %u, status %08x, capabilities %08x",
	          (version >> 8) & 0xFF, (version >> 4) & 0xF, enabled & 1, status, capabilities);
	report (line);

	// Device present, request list ready, and the controller enabled. The
	// firmware leaves all three standing; if any is missing then something
	// between it and here has taken the controller down, and that is a
	// different problem from anything this code could work around.
	if (((enabled & 1) == 0) || ((status & 1) == 0) || ((status & 2) == 0)) {
		report ("UFS: the controller is not in the state the firmware left it in");
		registerMap->release ();
		return;
	}

	// One contiguous, page-aligned area for the request list, the command
	// descriptor and the data. The controller addresses it physically and
	// this chip's controller is coherent with the caches, so there is no
	// cache maintenance to do around a transfer.
	IOBufferMemoryDescriptor *dma =
		IOBufferMemoryDescriptor::inTaskWithPhysicalMask (kernel_task,
		                                                  uint32_t (kIOMemoryPhysicallyContiguous) |
		                                                  uint32_t (kIODirectionInOut),
		                                                  kTotalBytes, ~4095ULL);
	if (dma == nullptr) {
		report ("UFS: could not allocate a transfer area");
		registerMap->release ();
		return;
	}
	if (dma->prepare () != kIOReturnSuccess) {
		report ("UFS: could not prepare the transfer area");
		dma->release ();
		registerMap->release ();
		return;
	}

	uint8_t *const area = reinterpret_cast<uint8_t *> (dma->getBytesNoCopy ());
	IOByteCount segmentLength = 0;
	const uint64_t areaPhysical = dma->getPhysicalSegment (0, &segmentLength, 0);
	if ((area == nullptr) || (areaPhysical == 0) || (segmentLength < kTotalBytes)) {
		report ("UFS: the transfer area is not one contiguous piece");
		dma->complete ();
		dma->release ();
		registerMap->release ();
		return;
	}
	memset (area, 0, kTotalBytes);

	const uint64_t descriptorPhysical = areaPhysical + kDescriptor;
	const uint64_t dataPhysical = areaPhysical + kData;

	// The command packet: read, on the system's logical unit, expecting one
	// sector, with a ten-byte command block addressing sector zero.
	uint8_t *const descriptor = area + kDescriptor;
	descriptor[0] = 0x01;            // a command
	descriptor[1] = 0x40;            // data comes from the device
	descriptor[2] = kLogicalUnit;
	descriptor[3] = 0;               // task tag: our only slot
	putBigEndian32 (descriptor + 12, kSectorBytes);
	descriptor[16] = 0x28;           // READ(10)
	descriptor[16 + 7] = 0;          // one sector
	descriptor[16 + 8] = 1;

	// One region of memory for the data to land in.
	uint32_t *const table = reinterpret_cast<uint32_t *> (descriptor + kRegionTable);
	table[0] = uint32_t (dataPhysical);
	table[1] = uint32_t (dataPhysical >> 32);
	table[2] = 0;
	table[3] = kSectorBytes - 1;     // the hardware counts the last byte, not the length

	// The request descriptor. Field order here follows a working driver for
	// this standard rather than the specification's prose, which reads the
	// other way round for the two packed pairs below.
	uint32_t *const request = reinterpret_cast<uint32_t *> (area + kListOffset);
	request[0] = 0x10000000U | (2U << 25);   // a storage command, data to the host
	request[1] = 0;
	request[2] = 0x0F;                       // the controller overwrites this with the outcome
	request[3] = 0;
	request[4] = uint32_t (descriptorPhysical);
	request[5] = uint32_t (descriptorPhysical >> 32);
	request[6] = (512U >> 2) | ((kResponse >> 2) << 16);
	request[7] = 1U | ((kRegionTable >> 2) << 16);
	__asm__ volatile ("dsb sy" ::: "memory");

	// Point the controller at our list. It has to be stopped while the base
	// changes, and the slot cleared, or it may act on whatever the previous
	// owner left behind.
	write32 (hc, kRegListRunStop, 0);
	write32 (hc, kRegListBaseLow, uint32_t (areaPhysical));
	write32 (hc, kRegListBaseHigh, uint32_t (areaPhysical >> 32));
	write32 (hc, kRegListClear, ~1U);
	write32 (hc, kRegListRunStop, 1);
	write32 (hc, kRegInterruptStat, read32 (hc, kRegInterruptStat));

	snprintf (line, sizeof (line), "UFS: request list installed at 0x%llx, data at 0x%llx",
	          (unsigned long long)areaPhysical, (unsigned long long)dataPhysical);
	report (line);

	write32 (hc, kRegListDoorbell, 1);

	// Wait for the slot to clear. Polling, not interrupts: this runs once,
	// early, and a command on this controller takes microseconds.
	unsigned waited = 0;
	while ((read32 (hc, kRegListDoorbell) & 1) != 0) {
		if (waited >= 2000000) {
			snprintf (line, sizeof (line),
			          "UFS: the command never completed, status %08x, interrupts %08x",
			          read32 (hc, kRegHostStatus), read32 (hc, kRegInterruptStat));
			report (line);
			// The controller may still own the memory, so it is not freed.
			registerMap->release ();
			return;
		}
		IODelay (10);
		waited += 10;
	}

	const uint32_t outcome = reinterpret_cast<volatile uint32_t *> (area + kListOffset)[2] & 0xFF;
	const uint8_t *const response = descriptor + kResponse;
	const uint8_t *const sector = area + kData;

	snprintf (line, sizeof (line),
	          "UFS: command done in %u us, outcome %u, response %02x, status %02x",
	          waited, outcome, response[0], response[7]);
	report (line);

	snprintf (line, sizeof (line),
	          "UFS: sector 0 begins %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x",
	          sector[0], sector[1], sector[2], sector[3],
	          sector[4], sector[5], sector[6], sector[7],
	          sector[8], sector[9], sector[10], sector[11],
	          sector[12], sector[13], sector[14], sector[15]);
	report (line);

	// The partition table of this phone starts with a protective record
	// whose last two bytes are fixed, and the sector after it names itself.
	// Saying so here turns "a command succeeded" into "the right bytes
	// arrived", which is the only version of this worth believing.
	if ((outcome == 0) && (response[7] == 0) && (sector[510] == 0x55) && (sector[511] == 0xAA)) {
		report ("UFS: this is the phone's own partition table. The kernel can read the disk.");
	} else if (outcome == 0) {
		report ("UFS: the command succeeded but the bytes are not a partition table");
	}

	dma->complete ();
	dma->release ();
	registerMap->release ();
}
