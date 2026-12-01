/*
 * Checking what the disk returns against what was signed.
 *
 * The policies are authenticated by the file beside this one, but a signed
 * policy on its own says nothing about the disk: it says what the image
 * should contain. This is the part that compares the two, so that when the
 * kernel asks whether its root volume is the one it was signed to boot, the
 * answer is a measurement rather than an opinion.
 *
 * Two steps, and the first is what makes the second cheap.
 *
 * A policy's signed header carries the digest of the whole hash table, and
 * the table itself is on the disk beside the images because it is a hundred
 * and thirteen megabytes. So the table is read once, hashed as it is read,
 * and compared against that digest. Nothing is kept: after that one pass the
 * table on the disk is known to be the table that was signed, and any
 * entry read from it later can be trusted without rereading the whole
 * thing.
 *
 * After that, every block the disk returns is hashed and compared against
 * its entry. The entry is 32 bytes and the table is read in sectors, so one
 * cached sector answers for the next hundred and twenty eight blocks; the
 * cost is a hash per block and roughly one extra read per hundred and
 * twenty eight.
 *
 * If any block fails, the root is not authorised, and it stays that way. A
 * single failure is not something to recover from: it means the volume is
 * not the one that was signed.
 */

#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOBSD.h>
#include <libkern/c++/OSIterator.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/crypto/sha2.h>
#include <string.h>
#include <stdint.h>
#include <sys/types.h>
#include <sys/param.h>
#include <sys/conf.h>

#include "verified_root.h"

extern "C" {

void stallion_log_text (const char *text);
int stallion_ufs_read (unsigned long long lba, unsigned sectors, void *destination);
int stallion_root_policy_for_size (uint64_t imageBytes, struct vr_view *view,
                                   uint8_t tableDigest[32]);
extern const struct vr_crypto vr_xnu_crypto;

int stallion_root_bind (uint64_t imageBytes, uint64_t windowByteBase, uint64_t tableByteBase);
int stallion_root_check_block (uint64_t windowByteBase, uint64_t blockIndex, const void *data);
int native_verified_block_root_authorized (dev_t device);
int native_verified_block_volume_device (const char *volume, dev_t *device,
                                         char *path, size_t pathBytes);

}

namespace {

constexpr uint32_t kSectorBytes = 4096;
constexpr uint32_t kHashBytes = 32;
constexpr uint32_t kHashesPerSector = kSectorBytes / kHashBytes;

struct Bound {
	struct vr_view view;
	uint64_t       windowByteBase;   // where the image begins on the device
	uint64_t       tableByteBase;    // where its hash table begins
	bool           tableAuthentic;
	bool           failed;
	uint64_t       checked;

	// One sector of this image's hash table, so a run of blocks needs one
	// read of it.
	uint8_t        cacheSector[kSectorBytes];
	uint64_t       cacheIndex;
};

/*
 * One of these per image that answers for itself. There are three such
 * images -- the system volume, the system cryptex and the app cryptex --
 * and until this was an array only the first of them was ever checked,
 * so every byte of the other two was taken on trust. The cryptex holds
 * the dyld shared cache, which is the one thing in the system that must
 * be right to the bit: a single wrong byte there is a pointer that was
 * not a pointer.
 */
constexpr uint32_t kBoundMax = 4;
Bound    gBound[kBoundMax];
uint32_t gBoundCount;

Bound *
boundFor (uint64_t windowByteBase)
{
	for (uint32_t index = 0; index < gBoundCount; index++) {
		if (gBound[index].windowByteBase == windowByteBase) {
			return &gBound[index];
		}
	}
	return nullptr;
}

}

/*
 * Read the hash table through, confirm it is the one that was signed, and
 * remember where it and its image are.
 */
int
stallion_root_bind (uint64_t imageBytes, uint64_t windowByteBase, uint64_t tableByteBase)
{
	char line[200];
	struct vr_view view;
	uint8_t wanted[kHashBytes];

	if (!stallion_root_policy_for_size (imageBytes, &view, wanted)) {
		stallion_log_text ("root: no authenticated policy answers for this image");
		return 0;
	}
	if ((windowByteBase % kSectorBytes) || (tableByteBase % kSectorBytes) || !view.block_count) {
		stallion_log_text ("root: the image or its table is not sector aligned");
		return 0;
	}

	const uint64_t tableBytes = view.block_count * kHashBytes;
	const uint32_t tableSectors = uint32_t ((tableBytes + kSectorBytes - 1) / kSectorBytes);

	// Hashed as it is read, a sector at a time: the table is far too large
	// to hold, and it does not need to be held.
	uint8_t *chunk = static_cast<uint8_t *> (IOMallocZero (kSectorBytes));
	if (chunk == nullptr) {
		return 0;
	}

	/*
	 * Hashed a sector at a time, because the table will not fit anywhere.
	 *
	 * The verifier only offers a one-shot hash, which would need the whole
	 * table in one piece. The kernel's own provider has the incremental
	 * form, and it is the same algorithm, so the result is comparable with
	 * the digest the signature covers.
	 */
	SHA256_CTX context;
	uint8_t digest[kHashBytes];

	SHA256_Init (&context);
	int ok = 1;
	uint64_t done = 0;
	for (uint32_t sector = 0; sector < tableSectors; sector++) {
		const uint32_t want = uint32_t ((tableBytes - done) < kSectorBytes ? (tableBytes - done) : kSectorBytes);

		if (!stallion_ufs_read (tableByteBase / kSectorBytes + sector, 1, chunk)) {
			ok = 0;
			break;
		}
		SHA256_Update (&context, chunk, want);
		done += want;
	}
	SHA256_Final (digest, &context);
	IOFree (chunk, kSectorBytes);

	if (!ok) {
		stallion_log_text ("root: the hash table could not be read");
		return 0;
	}
	if (memcmp (digest, wanted, kHashBytes) != 0) {
		stallion_log_text ("root: the hash table on this disk is not the one that was signed");
		return 0;
	}

	if (gBoundCount == kBoundMax) {
		stallion_log_text ("root: no room left to answer for another image");
		return 0;
	}

	Bound *bound = &gBound[gBoundCount++];

	bound->view = view;
	bound->windowByteBase = windowByteBase;
	bound->tableByteBase = tableByteBase;
	bound->tableAuthentic = true;
	bound->failed = false;
	bound->checked = 0;
	bound->cacheIndex = ~0ull;

	snprintf (line, sizeof (line), "root: the hash table of %llu blocks is the one that was signed",
	          (unsigned long long)view.block_count);
	stallion_log_text (line);
	return 1;
}

/*
 * One block, as it comes off the disk.
 *
 * Returns zero the moment anything does not match, and remembers it: the
 * root cannot become authentic again after a block that was not.
 */
int
stallion_root_check_block (uint64_t windowByteBase, uint64_t blockIndex, const void *data)
{
	Bound *bound = boundFor (windowByteBase);

	if (bound == nullptr || !bound->tableAuthentic) {
		return 1;        // no image here answers for itself
	}
	if (bound->failed) {
		return 0;
	}
	if (blockIndex >= bound->view.block_count) {
		bound->failed = true;
		return 0;
	}

	const uint64_t sector = blockIndex / kHashesPerSector;
	if (sector != bound->cacheIndex) {
		if (!stallion_ufs_read (bound->tableByteBase / kSectorBytes + sector, 1, bound->cacheSector)) {
			bound->failed = true;
			stallion_log_text ("root: the hash table became unreadable");
			return 0;
		}
		bound->cacheIndex = sector;
	}

	uint8_t digest[kHashBytes];
	if (!vr_xnu_crypto.sha256 (data, kSectorBytes, digest)) {
		bound->failed = true;
		return 0;
	}
	if (memcmp (digest, bound->cacheSector + (blockIndex % kHashesPerSector) * kHashBytes, kHashBytes) != 0) {
		char line[180];

		bound->failed = true;
		snprintf (line, sizeof (line), "root: block %llu of the image at 0x%llx is not what was signed",
		          (unsigned long long)blockIndex, (unsigned long long)windowByteBase);
		stallion_log_text (line);
		return 0;
	}
	bound->checked++;
	return 1;
}

/*
 * The answer the kernel asks for after mounting.
 *
 * True only when a policy for this volume was authenticated, its hash table
 * on the disk was the one that was signed, and every block read since has
 * matched its entry. The device number is not used to choose between
 * volumes: only one root is bound, and the question is whether that root
 * has held up.
 */
int
native_verified_block_root_authorized (dev_t device)
{
	char line[200];

	(void)device;

	uint64_t checked = 0;

	if (gBoundCount == 0) {
		stallion_log_text ("root: nothing authenticated answers for the mounted volume");
		return 0;
	}
	for (uint32_t index = 0; index < gBoundCount; index++) {
		if (!gBound[index].tableAuthentic || gBound[index].failed) {
			snprintf (line, sizeof (line),
			          "root: the image at 0x%llx did not match what was signed",
			          (unsigned long long)gBound[index].windowByteBase);
			stallion_log_text (line);
			return 0;
		}
		checked += gBound[index].checked;
	}

	snprintf (line, sizeof (line),
	          "root: authorised; %u images, %llu blocks read so far all matched what was signed",
	          gBoundCount, (unsigned long long)checked);
	stallion_log_text (line);
	return 1;
}

/*
 * Find a volume by its identifier, and say which device it is.
 *
 * The kernel asks this when it wants to mount something before there is any
 * userspace to do it: the cryptex carrying the dynamic linker's shared
 * cache, which the first process cannot start without. It knows which
 * volume it wants and needs the device that volume turned out to be.
 *
 * Answered out of the registry rather than from anything remembered here.
 * The filesystem publishes each volume it finds along with its identifier,
 * so this looks for the one that matches and reads back the device numbers
 * and name the kernel's own device layer gave it. That way the answer
 * describes what actually exists, not what was expected to.
 */
int
native_verified_block_volume_device (const char *volume, dev_t *device,
                                     char *path, size_t pathBytes)
{
	char line[200];

	if (!volume || !device || !path || (pathBytes < 16)) {
		return 0;
	}
	*device = (dev_t)-1;   // no device yet; the kernel reads this as none
	path[0] = 0;

	OSDictionary *wanted = IOService::serviceMatching ("IOMedia");
	if (wanted == nullptr) {
		return 0;
	}
	// Matched on the identifier itself, so the filesystem's own answer
	// decides which device this is.
	OSString *identifier = OSString::withCString (volume);
	OSDictionary *properties = OSDictionary::withCapacity (1);
	if (!identifier || !properties || !properties->setObject ("UUID", identifier)) {
		OSSafeReleaseNULL (identifier);
		OSSafeReleaseNULL (properties);
		wanted->release ();
		return 0;
	}
	wanted->setObject (gIOPropertyMatchKey, properties);
	identifier->release ();
	properties->release ();

	OSIterator *found = IOService::getMatchingServices (wanted);
	wanted->release ();
	if (found == nullptr) {
		return 0;
	}

	int answered = 0;
	while (IOService *media = OSDynamicCast (IOService, found->getNextObject ())) {
		OSNumber *major = OSDynamicCast (OSNumber, media->getProperty (kIOBSDMajorKey));
		OSNumber *minor = OSDynamicCast (OSNumber, media->getProperty (kIOBSDMinorKey));
		OSString *name = OSDynamicCast (OSString, media->getProperty (kIOBSDNameKey));

		if (!major || !minor || !name) {
			continue;   // published, but the device layer has not named it yet
		}
		*device = makedev (major->unsigned32BitValue (), minor->unsigned32BitValue ());
		snprintf (path, pathBytes, "/dev/%s", name->getCStringNoCopy ());
		answered = 1;
		break;
	}
	found->release ();

	if (answered) {
		snprintf (line, sizeof (line), "volume: %s is %s", volume, path);
	} else {
		snprintf (line, sizeof (line), "volume: %s is not among the volumes this phone published", volume);
	}
	stallion_log_text (line);
	return answered;
}
