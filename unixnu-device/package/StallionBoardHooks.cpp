/*
 * The symbols the kernel expects a board to define.
 *
 * Each of these is referred to by the kernel and supplied by the board, not
 * by any shared component. A board that defines none of them does not link,
 * which is where this phone was.
 *
 * None of this is a placeholder for work that belongs elsewhere. Two of the
 * three have no behaviour worth having on this board, and the third is
 * answered honestly rather than agreeably.
 */

#include <mach/boolean.h>
#include <sys/types.h>

extern "C" {

/*
 * Called on the way into exit() for every process, so that a board can
 * record the user frames of one it is interested in. Nothing here wants
 * that, and a hook that does nothing costs a call and a return.
 */
void
native_exit_trace(int pid, const char *name, int status)
{
	(void)pid;
	(void)name;
	(void)status;
}

/*
 * A board with a power manager points this at its own sleep routine, and
 * the kernel calls it when a core is parked. This phone has no suspend
 * support in our firmware, so the pointer stays null and the kernel skips
 * the call, which is what a null hook is for.
 */
void (*arm64_platform_sleep_hook)(boolean_t boot_cpu) = 0;

/*
 * Asked whether the device the kernel has chosen as its root is one this
 * board vouches for, after the kernel's own checks have already failed.
 *
 * The answer used to be a flat no, and it had to be: a board with no way to
 * read its disk cannot say anything about what is on it, and saying yes
 * would not have made the root trustworthy, only stopped anyone noticing
 * that nothing had checked it.
 *
 * It is answered properly now, and elsewhere: in SourceRootBinding.cpp,
 * which has the signed policy for the volume, the hash table that policy
 * covers, and a record of whether every block read so far matched. The
 * answer there is a measurement. This note is what remains here so that the
 * absence is not mistaken for an omission.
 */

}

/*
 * The stack allocation alignment shift, read by Apple's own code.
 *
 * Apple's entitlement parser checks it is still inside its stack with
 * sp & ((1 << shift) - 1), and takes an error exit if the result is small.
 * That assumes the stack base is aligned to 1 << shift, which holds on
 * Apple's 16 KiB-page kernels. This kernel uses 4 KiB pages, where the stack
 * starts 8 KiB into a 32 KiB-aligned allocation, so handing that code the
 * page shift makes it decide it has run off a perfectly good stack. It then
 * fails to copy an entitlement dictionary while starting the first user
 * process, and the system stops there.
 *
 * 15 is the allocation alignment, not the page size, which is what the check
 * actually needs: with it, the masked stack pointer stays at least 8 KiB
 * inside any stack. Everything else in the kernel keeps using the page shift
 * for page arithmetic.
 *
 * The prelink step binds Apple's reference to this name rather than to its
 * own constant.
 */
extern "C" int unixnu_kernel_stack_shift = 15;

/*
 * A console log the next boot can read.
 *
 * This board has no serial port, and the kernel clears the memory the
 * firmware's own log lives in long before it has anything to say. So the
 * kernel keeps its output in a buffer inside its own image, which is
 * always mapped and needs no driver, no allocation and no lock ordering.
 * A warm reset leaves DRAM alone, so the firmware that runs next can read
 * what the previous kernel wrote and put it somewhere a host can fetch.
 *
 * The same approach is what the Snapdragon port settled on, for the same
 * reason. Nothing here is specific to this phone except the sizes.
 *
 * Writers may be any core, at any point in startup, including from inside
 * an exception. So this never takes a lock that could be held elsewhere:
 * it masks asynchronous exceptions, claims a single flag, and gives up
 * immediately if another writer holds it, counting the loss instead. Output
 * that is dropped is better than a boot that stops inside its own logger.
 *
 * Every store is written back to DRAM as it is made. The point of the
 * buffer is to be readable after a reset, and a line sitting in a dirty
 * cache line when the core resets is a line that was never written.
 */

#include <stdint.h>
#include <stddef.h>

#define STALLION_LOG_PREFIX 8192u
#define STALLION_LOG_TAIL 24576u

extern "C" {

/*
 * The first 128 bytes are a fixed header, so the firmware can recognise the
 * buffer and report the state of the run without understanding the text.
 * The prefix keeps the first bytes of the boot, which is where the useful
 * part of a startup log is, and the tail keeps the most recent bytes, which
 * is where the useful part of a failure is. Between them the middle is lost,
 * and the firmware says how much.
 */
struct stallion_log_record {
	uint8_t  magic[8];
	uint32_t version;
	uint32_t header_bytes;
	uint32_t prefix_bytes;
	uint32_t tail_bytes;
	uint64_t total;
	uint64_t dropped;
	uint32_t writer;
	uint32_t state;
	uint64_t physical_base;
	uint64_t virtual_base;
	uint64_t image_header;
	uint64_t panic_caller;
	uint64_t reserved[6];
	uint8_t  prefix[STALLION_LOG_PREFIX];
	uint8_t  tail[STALLION_LOG_TAIL];
};

static_assert (offsetof (struct stallion_log_record, prefix) == 128, "log header ABI");
static_assert (offsetof (struct stallion_log_record, total) == 24, "log counter ABI");
static_assert (offsetof (struct stallion_log_record, state) == 44, "log state ABI");

/*
 * Aligned to a 16 KiB page so the firmware can reserve it by page address
 * without having to care what the kernel put next to it. The magic and the
 * sizes are built into the image, so the buffer is recognisable even if the
 * kernel never reaches a line of C.
 */
struct stallion_log_record stallion_log_buffer __attribute__((aligned (16384))) = {
	{ 'S', 'T', 'L', 'L', 'O', 'G', '0', '1' },
	1, 128, STALLION_LOG_PREFIX, STALLION_LOG_TAIL,
	0, 0, 0, 0, 0, 0, 0, 0, { 0, 0, 0, 0, 0, 0 }, { 0 }, { 0 }
};

__attribute__((unused)) static void
stallion_log_flush (const volatile void *address, size_t bytes)
{
	uintptr_t line = (uintptr_t)address & ~(uintptr_t)63;
	uintptr_t end  = (uintptr_t)address + bytes;

	for (; line < end; line += 64) {
		__asm__ volatile ("dc cvac, %0" :: "r" (line) : "memory");
	}
	__asm__ volatile ("dsb sy" ::: "memory");
}

static uint64_t
stallion_log_mask (void)
{
	uint64_t state;

	__asm__ volatile ("mrs %0, daif\n\tmsr daifset, #7" : "=r" (state) :: "memory");
	return state;
}

static void
stallion_log_unmask (uint64_t state)
{
	__asm__ volatile ("msr daif, %0" :: "r" (state) : "memory");
}

/*
 * The same bytes, written where they will still be there after a reset.
 *
 * Keeping the log inside the kernel image is not enough on this phone. The
 * reset that ends a failed boot clears DRAM: a page written by the firmware
 * and read back on the next boot comes back zero, which was measured rather
 * than guessed. The one region that does survive is the small zone the
 * stock Android kernel uses for its crash log, because whatever clears
 * memory leaves that alone. The firmware writes its own trace there and a
 * host reads it over USB afterwards.
 *
 * The kernel can write there for as long as the region is mapped. Before
 * its translation tables are on, an address is a physical address and the
 * region is simply reachable. Once they are on, the kernel's own bootstrap
 * tables map the region identically, because one block was added to them
 * for exactly this. That covers startup from the first instruction through
 * to the point where the kernel replaces those tables with its real ones,
 * which is the whole of the part that cannot report itself any other way.
 *
 * Past that point the region is mapped by nothing and a write would fault,
 * so the kernel tells us when it is about to make the switch and the mirror
 * stops there. A flag rather than an inspection of the hardware: what
 * matters is not whether translation is on but which tables are in use, and
 * only the kernel knows that.
 *
 * The layout is the one the Android side expects: a signature, a read
 * cursor left at zero so the log stays linear, a length, and then the text.
 */
#define STALLION_TRACE_BASE 0xFD5FF000ULL
#define STALLION_TRACE_SIG  0x43474244U
#define STALLION_TRACE_MAX  0x001F0000U

/*
 * Set while the region is still mapped, and where to find it.
 *
 * It starts out as the physical address, which is what the region is before
 * the kernel's translation is on and what its bootstrap tables map it to
 * afterwards. That holds until the kernel installs the tables it has built
 * for real, which map it nowhere; the kernel says when, and reporting stops
 * there rather than becoming a fault.
 *
 * It resumes as soon as the kernel can make a mapping of its own, which is
 * the moment its memory initialisation returns. Then the address is a
 * kernel one and the region is device memory, so a write goes straight out
 * and needs no cache maintenance to survive a reset.
 */
volatile uint32_t stallion_mirror_live = 1;
static uintptr_t stallion_trace_at = STALLION_TRACE_BASE;

void
stallion_log_detach (void)
{
	__atomic_store_n (&stallion_mirror_live, 0, __ATOMIC_RELEASE);
}

void
stallion_log_reattach (uintptr_t address)
{
	if (address == 0) {
		return;
	}
	stallion_trace_at = address;
	__atomic_store_n (&stallion_mirror_live, 1, __ATOMIC_RELEASE);
}

static void
stallion_log_mirror (char byte)
{
	volatile uint32_t *header;
	volatile uint8_t *data;
	uint32_t offset;

	if (__atomic_load_n (&stallion_mirror_live, __ATOMIC_ACQUIRE) == 0) {
		return;
	}

	header = (volatile uint32_t *)stallion_trace_at;
	data = (volatile uint8_t *)(stallion_trace_at + 12);
	if (header[0] != STALLION_TRACE_SIG) {
		return;
	}

	offset = header[2];
	if (offset >= STALLION_TRACE_MAX - 1) {
		return;
	}

	/* A zero byte would end the log for every reader that treats it as text. */
	data[offset] = (byte == '\0') ? ' ' : (uint8_t)byte;
	header[1] = 0;
	header[2] = offset + 1;

	/*
	 * No cache maintenance here either. Before the kernel's own
	 * translation is on this is a physical address and the stores go
	 * straight out; afterwards it is device memory, mapped uncached for
	 * exactly this reason. Cleaning a cache that is not holding anything
	 * cost a barrier per character and nothing else.
	 */
}

void
stallion_log_putc (char byte)
{
	struct stallion_log_record *r = &stallion_log_buffer;
	uint64_t interrupts = stallion_log_mask ();
	uint32_t free = 0;
	uint64_t total;

	/*
	 * One writer at a time, and never a wait: a core that cannot have the
	 * buffer counts the byte as lost and returns. A spin here would be a
	 * deadlock the moment an exception handler logged anything.
	 */
	if (!__atomic_compare_exchange_n (&r->writer, &free, 1, 0,
	                                  __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
		__atomic_fetch_add (&r->dropped, 1, __ATOMIC_RELAXED);
		stallion_log_flush (&r->dropped, sizeof (r->dropped));
		stallion_log_unmask (interrupts);
		return;
	}

	total = r->total;
	if (total < STALLION_LOG_PREFIX) {
		r->prefix[total] = (uint8_t)byte;
	}
	r->tail[total % STALLION_LOG_TAIL] = (uint8_t)byte;
	__atomic_store_n (&r->total, total + 1, __ATOMIC_RELEASE);

	/*
	 * Not written back to memory any more, and that is deliberate.
	 *
	 * This buffer was meant to be read by the next boot, which needs it to
	 * have reached DRAM. It cannot be: the reset that ends a failed boot
	 * clears DRAM, measured rather than assumed, and the region below is
	 * what survives and what is actually read. So the buffer is kept for
	 * what it is useful for, which is holding the text while this boot
	 * runs, and the cache maintenance it used to do per character is gone.
	 *
	 * That cost was not small. Every character of every line the kernel
	 * prints was a cache clean and a full barrier, and stretches of
	 * startup that run with preemption disabled have a few milliseconds to
	 * finish in. The kernel began failing that deadline by two orders of
	 * magnitude inside its own lockdown, which is a panic caused entirely
	 * by watching it.
	 */
	__atomic_store_n (&r->writer, 0, __ATOMIC_RELEASE);
	stallion_log_mirror (byte);
	stallion_log_unmask (interrupts);
}

/*
 * One line of plain text, for marking a point in startup that has no
 * console yet. The kernel's own console does not exist for most of the
 * stretch this covers, so this is the only way a stage can report itself.
 */
void
stallion_log_text (const char *text)
{
	unsigned index;

	for (index = 0; (text != 0) && (text[index] != '\0') && (index < 256); index++) {
		stallion_log_putc (text[index]);
	}
	stallion_log_putc ('\n');
}

/*
 * Called from the kernel's first C function, before anything else. It
 * records where the kernel was actually placed, which the firmware only
 * knows as an intention, and it marks the buffer as belonging to this run.
 * If the firmware finds the state still at zero next time, the kernel never
 * reached C at all, which is itself the answer to a question.
 */
void
stallion_log_begin (uint64_t physical_base, uint64_t virtual_base, const void *header)
{
	struct stallion_log_record *r = &stallion_log_buffer;
	static const char hello[] = "stallion: kernel reached arm_init\n";
	unsigned index;

	r->physical_base = physical_base;
	r->virtual_base  = virtual_base;
	r->image_header  = (uint64_t)(uintptr_t)header;
	__atomic_store_n (&r->state, 1, __ATOMIC_RELEASE);
	stallion_log_flush (r, 128);

	for (index = 0; hello[index] != '\0'; index++) {
		stallion_log_putc (hello[index]);
	}
}

/*
 * The panic text, recorded before the kernel's own panic machinery runs. By
 * the time that machinery has finished it may have stopped every other core,
 * taken over the display and given up on returning, so the message is
 * written here where it cannot be lost.
 */
void
stallion_log_panic (uint64_t caller, const char *message)
{
	struct stallion_log_record *r = &stallion_log_buffer;
	static const char label[] = "\nstallion: panic: ";
	unsigned index;

	r->panic_caller = caller;
	__atomic_store_n (&r->state, 2, __ATOMIC_RELEASE);
	stallion_log_flush (r, 128);

	for (index = 0; label[index] != '\0'; index++) {
		stallion_log_putc (label[index]);
	}
	for (index = 0; (message != 0) && (message[index] != '\0') && (index < 512); index++) {
		stallion_log_putc (message[index]);
	}
	stallion_log_putc ('\n');
}

}

/*
 * The GPU's CSF driver masks its job interrupt through armcpu_spi_disable; our
 * ArmCpu exports armcpu_spi_mask (mask/unmask a GIC SPI) but not that name, so
 * provide it here as the mask-on form. IOReturn is int-compatible; declared as
 * int to avoid pulling an IOKit header into this plain board-hooks unit.
 */
extern "C" {
int armcpu_spi_mask (unsigned int intid, bool masked);
void armcpu_spi_disable (unsigned int intid) { (void) armcpu_spi_mask (intid, true); }
}
