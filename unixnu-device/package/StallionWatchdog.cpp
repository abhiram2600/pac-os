/*
 * Keep the firmware's watchdog fed while the kernel is alive.
 *
 * The firmware arms a hardware watchdog before handing over, and that is the
 * only reason this project has been testable at all: every boot that died —
 * and for weeks that was all of them — ended with the phone resetting itself
 * back into a state a host could reach, with the log intact. Nothing had to
 * be unplugged and no button had to be held.
 *
 * It is also now the thing cutting working boots short. The watchdog is
 * already at the longest period its registers can express, a little over two
 * minutes, and macOS takes longer than that to get through its own startup.
 *
 * Turning it off would be the easy answer and the wrong one. A kernel that
 * hangs with no watchdog leaves a phone that only a person in the room can
 * recover, and the whole point of the arrangement is that nobody has to be.
 *
 * So the watchdog stays armed and the kernel feeds it. A live kernel reloads
 * the counter long before it expires; a kernel that hangs stops feeding it
 * within seconds and the phone resets itself exactly as it always has. The
 * safety property is unchanged and the time limit is gone.
 */

#include <IOKit/IOService.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <kern/thread.h>
#include <stdint.h>

extern "C" {
boolean_t PE_parse_boot_argn (const char *arg_string, void *arg_ptr, int max_len);
int stallion_ufs_request_fastboot (void);
void stallion_log_text (const char *text);
void stallion_watchdog_keep_alive (void);
}

namespace {

// The first cluster's watchdog, at the address the firmware uses and the
// stock Android device tree agrees with.
constexpr uint64_t kWatchdogBase = 0x10060000ULL;
constexpr uint64_t kWatchdogSize = 0x1000ULL;
constexpr uint32_t kCountRegister = 0x08;   // WTCNT

// The value the firmware loads, which with its divider and prescaler is the
// longest period these registers can express.
constexpr uint32_t kReload = 0xFFFF;

// Comfortably inside that period, and often enough that a hang is noticed
// quickly rather than after another whole period.
constexpr uint32_t kIntervalMs = 15000;

/*
 * How long this is willing to keep a boot alive, and why there is a limit.
 *
 * Feeding the watchdog forever would reintroduce exactly the problem it was
 * there to prevent, one step further along: a kernel that hangs while still
 * scheduling threads would be fed indefinitely, and the phone would sit
 * there until somebody held a button. This project is worked on without
 * anybody in the room, and a phone in that state costs days.
 *
 * So the feeding stops eventually. When it does the watchdog does what it
 * always did: resets the phone into a state a host can reach, with the log
 * intact. Generous for a working boot, and bounded for every other kind --
 * and what counts as generous has grown, because the boots have.
 */
constexpr uint32_t kFeedMinutesDefault = 45;
constexpr uint32_t kFeedMinutesMost    = 180;

uint32_t
feeds_allowed (void)
{
	uint32_t minutes = kFeedMinutesDefault;

	/*
	 * Five minutes was the original budget, chosen when no boot had ever
	 * lasted that long. They do now -- the last one was still starting
	 * daemons at twenty-two minutes, and this is what ended it, not macOS --
	 * so the budget is forty-five minutes, and wdfeed=<minutes> sets it for
	 * a run that wants longer or shorter. The limit itself stays: a kernel
	 * that hangs while still scheduling threads must not be fed forever,
	 * because then the phone waits for a person.
	 */
	if (PE_parse_boot_argn ("wdfeed", &minutes, sizeof (minutes))) {
		if (minutes == 0 || minutes > kFeedMinutesMost) {
			minutes = kFeedMinutesDefault;
		}
	}
	return minutes * 4;   // four fifteen-second feeds to the minute
}

uintptr_t gWatchdog;
bool      gRunning;

void
feeder (void *, wait_result_t)
{
	const uint32_t allowed = feeds_allowed ();

	for (uint32_t fed = 0; fed < allowed; fed++) {
		*reinterpret_cast<volatile uint32_t *> (gWatchdog + kCountRegister) = kReload;
		__asm__ volatile ("dsb sy" ::: "memory");
		IOSleep (kIntervalMs);
	}
	/*
	 * And the reset has to land somewhere a host can reach. It used to, for
	 * the wrong reason: the boot failed and the firmware dropped into
	 * fastboot. A boot that works comes back up in this firmware and starts
	 * macOS again, so the phone disappears -- which is what happened on the
	 * first boot to outlive its window. Asking the bootloader to stop in
	 * fastboot once makes the reset the end of the experiment rather than
	 * the start of the next one.
	 */
	(void)stallion_ufs_request_fastboot ();
	stallion_log_text ("watchdog: no longer being fed; this phone will reset itself shortly");
	(void)thread_terminate (current_thread ());
}

}

void
stallion_watchdog_keep_alive (void)
{
	char line[160];
	thread_t thread = THREAD_NULL;

	if (gRunning) {
		return;
	}

	IODeviceMemory *registers = IODeviceMemory::withRange (kWatchdogBase, kWatchdogSize);
	if (registers == nullptr) {
		stallion_log_text ("watchdog: could not describe its registers");
		return;
	}
	IOMemoryMap *map = registers->map ();
	registers->release ();
	if (map == nullptr) {
		stallion_log_text ("watchdog: could not map its registers");
		return;
	}
	gWatchdog = map->getVirtualAddress ();

	// Fed once here, so that if the thread cannot be started the boot is no
	// worse off than before this existed.
	*reinterpret_cast<volatile uint32_t *> (gWatchdog + kCountRegister) = kReload;
	__asm__ volatile ("dsb sy" ::: "memory");

	if (kernel_thread_start (feeder, nullptr, &thread) != KERN_SUCCESS) {
		stallion_log_text ("watchdog: could not start the thread that feeds it");
		return;
	}
	thread_deallocate (thread);
	gRunning = true;

	snprintf (line, sizeof (line),
	          "watchdog: fed every %u seconds for the next %u, then left to reset this phone",
	          kIntervalMs / 1000, (kIntervalMs / 1000) * feeds_allowed ());
	stallion_log_text (line);
}
