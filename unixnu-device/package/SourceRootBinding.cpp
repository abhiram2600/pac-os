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
#include <libkern/crypto/sha2.h>
#include <string.h>
#include <stdint.h>
#include <sys/types.h>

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
};

Bound gRoot;

// One sector of the hash table, so a run of blocks needs one read of it.
uint8_t  gCacheSector[kSectorBytes];
uint64_t gCacheIndex = ~0ull;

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

	gRoot.view = view;
	gRoot.windowByteBase = windowByteBase;
	gRoot.tableByteBase = tableByteBase;
	gRoot.tableAuthentic = true;
	gRoot.failed = false;
	gRoot.checked = 0;
	gCacheIndex = ~0ull;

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
	if (!gRoot.tableAuthentic || (windowByteBase != gRoot.windowByteBase)) {
		return 1;        // not the volume this answers for
	}
	if (gRoot.failed) {
		return 0;
	}
	if (blockIndex >= gRoot.view.block_count) {
		gRoot.failed = true;
		return 0;
	}

	const uint64_t sector = blockIndex / kHashesPerSector;
	if (sector != gCacheIndex) {
		if (!stallion_ufs_read (gRoot.tableByteBase / kSectorBytes + sector, 1, gCacheSector)) {
			gRoot.failed = true;
			stallion_log_text ("root: the hash table became unreadable");
			return 0;
		}
		gCacheIndex = sector;
	}

	uint8_t digest[kHashBytes];
	if (!vr_xnu_crypto.sha256 (data, kSectorBytes, digest)) {
		gRoot.failed = true;
		return 0;
	}
	if (memcmp (digest, gCacheSector + (blockIndex % kHashesPerSector) * kHashBytes, kHashBytes) != 0) {
		char line[160];

		gRoot.failed = true;
		snprintf (line, sizeof (line), "root: block %llu is not what was signed",
		          (unsigned long long)blockIndex);
		stallion_log_text (line);
		return 0;
	}
	gRoot.checked++;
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

	if (!gRoot.tableAuthentic) {
		stallion_log_text ("root: nothing authenticated answers for the mounted volume");
		return 0;
	}
	if (gRoot.failed) {
		stallion_log_text ("root: the mounted volume did not match what was signed");
		return 0;
	}

	snprintf (line, sizeof (line),
	          "root: authorised; %llu blocks read so far all matched what was signed",
	          (unsigned long long)gRoot.checked);
	stallion_log_text (line);
	return 1;
}
