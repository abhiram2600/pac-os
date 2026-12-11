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
#include <kern/task.h>
#include <mach/thread_info.h>
#include <mach/thread_act.h>
#include <sys/proc.h>

extern "C" void stallion_ask_mapping (const char *when);
#include <stdint.h>
#include <string.h>

extern "C" {
void stallion_display_sample (void);
boolean_t PE_parse_boot_argn (const char *arg_string, void *arg_ptr, int max_len);
void proc_name (int pid, char *buf, int size);
void stallion_mobile_display_report (void);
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

/*
 * Ask EL3 to write the bootloader's reboot command register.
 *
 * SMC 0x82000504 is Samsung's privileged-register call, taking an address, a
 * one for a write, and the value. The firmware uses it for the watchdog's PMU
 * bits for the same reason: a plain store to this block aborts.
 */
void
stallion_ask_bootloader_to_stop (void)
{
	constexpr uint64_t kPrivilegedRegisterCall = 0x82000504ULL;
	constexpr uint64_t kWrite                  = 1;
	// PMU_ALIVE on this phone, from its own vendor_kernel_boot device tree:
	//   pmu_system_controller: system-controller@15460000
	//   pixel-reboot { syscon = <&pmu>; reboot-cmd-offset = <0x810>; }
	// which is the same block the firmware ungates the watchdog in.
	constexpr uint64_t kRebootCommand          = 0x15460000ULL + 0x810;
	constexpr uint64_t kStopInBootloader       = 0xFC;

	register uint64_t x0 __asm__ ("x0") = kPrivilegedRegisterCall;
	register uint64_t x1 __asm__ ("x1") = kRebootCommand;
	register uint64_t x2 __asm__ ("x2") = kWrite;
	register uint64_t x3 __asm__ ("x3") = kStopInBootloader;

	__asm__ volatile ("smc #0"
	                  : "+r" (x0), "+r" (x1), "+r" (x2), "+r" (x3)
	                  :
	                  : "x4", "x5", "x6", "x7", "memory");

	char line[120];
	snprintf (line, sizeof (line), "watchdog: asked the bootloader to stop in fastboot (EL3 answered %lld)",
	          (long long)x0);
	stallion_log_text (line);
}

void
feeder (void *, wait_result_t)
{
	const uint32_t allowed = feeds_allowed ();

	for (uint32_t fed = 0; fed < allowed; fed++) {
		/*
		 * A minute in, say whether this machine has a screen as far as
		 * IOKit is concerned. Marking the platform with AAPL,boot-display
		 * was meant to bring IOBootFramebuffer out of IOGraphicsFamily,
		 * and a driver that attaches says nothing in the log, so the only
		 * way to know is to look in the registry and report what is there.
		 */
		/*
		 * What is running, three times over the boot.
		 *
		 * Userspace stops talking to the console the moment logd starts,
		 * and logd's own files live on a volume made of memory that the
		 * reset takes with it, so from about ninety seconds in there is no
		 * record of what the system is doing. The kernel can still see the
		 * processes, though, and their names are the whole answer to how
		 * far the boot gets: WindowServer and loginwindow are on-demand
		 * jobs, so whether they are there says whether anything has asked
		 * for a screen yet.
		 */
		/*
		 * And whether the compositor is staying alive, every fifteen
		 * seconds.
		 *
		 * WindowServer appears in one census out of five, which is not
		 * the shape of a process that is running and idle -- it is the
		 * shape of one that keeps being restarted. The registry question
		 * is now settled (the display is discoverable under both names
		 * from the first second), the swap path is not implicated, and
		 * the accelerator is not either, so a compositor that cannot
		 * stay up is the remaining explanation for a panel that is never
		 * painted.
		 *
		 * A name says whether it is there; the **pid** says whether it is
		 * the same one. A pid that climbs is a crash loop, and that is a
		 * different problem from a compositor that is merely waiting.
		 */
		{
			/*
			 * Count them, do not just keep the last.
			 *
			 * Keeping only the highest pid made this print 206 at
			 * 330 s and 191 at 390 s, which reads as impossible --
			 * a pid cannot fall for a later start -- and cost a
			 * round of wondering whether the probe was broken. It
			 * was not: **two WindowServers coexist**, 206 died and
			 * 191, started earlier, lived on. Reporting one number
			 * hid the only fact that distinguishes a crash loop
			 * from a compositor that is merely stuck, which is the
			 * question this probe exists to answer.
			 */
			int wsPid = 0, lwPid = 0, wsCount = 0;
			int wsPids[4] = { 0, 0, 0, 0 };

			for (int pid = 1; pid < 900; pid++) {
				char name[32] = {};

				proc_name (pid, name, sizeof (name));
				if (name[0] == 0) {
					continue;
				}
				if (strcmp (name, "WindowServer") == 0) {
					if (wsCount < 4) {
						wsPids[wsCount] = pid;
					}
					wsCount++;
					wsPid = pid;
				} else if (strcmp (name, "loginwindow") == 0) {
					lwPid = pid;
				}
			}
			if (wsCount != 0) {
				char all[96];

				snprintf (all, sizeof (all),
				          "who: %d WindowServer%s alive: %d %d %d %d",
				          wsCount, wsCount == 1 ? "" : "s",
				          wsPids[0], wsPids[1], wsPids[2], wsPids[3]);
				stallion_log_text (all);
			}

			char line[160];
			snprintf (line, sizeof (line),
			          "who: at %u s WindowServer is %s and loginwindow is %s",
			          (fed * kIntervalMs) / 1000,
			          wsPid != 0 ? "up" : "gone", lwPid != 0 ? "up" : "gone");
			stallion_log_text (line);
			if (wsPid != 0 || lwPid != 0) {
				snprintf (line, sizeof (line),
				          "who: their pids are %d and %d", wsPid, lwPid);
				stallion_log_text (line);
			}
		}

		/*
		 * Every process that is new since the last tick, by name.
		 *
		 * The kernel side of the display is ruled out -- WindowServer
		 * asks it for nothing -- and the one lead left is AMFI refusing
		 * launch constraints nine times a boot without naming anybody.
		 * The XNU patch that would have named them
		 * (0039-say-which-image-failed-to-exec, at `bad_notrans` in
		 * `exec_activate_image`) panicked this board three times with
		 * `PAC failure from kernel with IB key while returning` -- the
		 * same signature as 0035, the syscall tracer, which was disabled
		 * for exactly this. Two patches now, in two different files, say
		 * that adding code to the exec and syscall paths on this board
		 * does not work.
		 *
		 * This gets the same answer from outside. A pid is only ever
		 * handed out once and upwards, so anything with a pid above the
		 * highest seen last tick was spawned in between. A service that
		 * keeps being refused and retried appears here over and over,
		 * which is the thing worth knowing, and it costs a scan of a
		 * range that is empty almost every time.
		 */
		{
			/*
			 * A bitmap, not a high-water mark.
			 *
			 * The first version of this walked pids above the highest
			 * one it had named before, and it quietly lost
			 * processes: a pid whose `proc_name` is still empty
			 * because the process is mid-exec gets skipped, and once
			 * any *higher* pid is named the low one is never looked
			 * at again. The proof it was wrong is that **WindowServer
			 * never appeared in a single `fresh:` line** in a boot
			 * where `who:` reported it up from 135 seconds -- so the
			 * instrument would have supported the conclusion
			 * "WindowServer never spawns", which is false.
			 *
			 * One bit per pid is exact, costs 250 bytes, and cannot
			 * lose anything: every pid is looked at every tick until
			 * it has a name and has been reported once.
			 */
			static uint8_t reported[2048 / 8];
			char line[220];
			size_t used = 0;
			unsigned fresh = 0;

			for (int pid = 1; pid < 2048; pid++) {
				char name[32] = {};

				if ((reported[pid / 8] & (1u << (pid % 8))) != 0) {
					continue;
				}
				proc_name (pid, name, sizeof (name));
				if (name[0] == 0) {
					continue;
				}
				reported[pid / 8] |= (uint8_t)(1u << (pid % 8));
				if (used == 0) {
					used = scnprintf (line, sizeof (line), "fresh:");
				}
				if (used + strlen (name) + 10 >= sizeof (line)) {
					stallion_log_text (line);
					used = scnprintf (line, sizeof (line), "fresh:");
				}
				used += scnprintf (line + used, sizeof (line) - used,
				                   " %s(%d)", name, pid);
				fresh++;
			}
			if (fresh != 0) {
				stallion_log_text (line);
			}
		}

		/*
		 * WindowServer's thread states are NOT reachable from here, and
		 * this is the record of that rather than another attempt.
		 *
		 * The plan was to name what each of its threads waits on, since
		 * the IOKit side is exhausted and its own `os_log` never reaches
		 * any log this board captures. Four builds say it cannot be done
		 * from the driver:
		 *
		 *   `task_threads` is not exported to this link -- "Undefined
		 *   symbols: _task_threads (maybe you meant:
		 *   _task_threads_from_user)".
		 *
		 *   `thread_info` wants a `thread_inspect_t`, and the array
		 *   `task_threads` would have returned is typed as ports here,
		 *   so even with the symbol it needs a cast that only papers
		 *   over the first problem.
		 *
		 *   Walking `task->threads` directly fails because **both**
		 *   `struct task` and `struct thread` are incomplete in this
		 *   compilation unit: `state`, `wait_event`, `continuation`,
		 *   `thread_count` are all in the exported headers and all
		 *   behind MACH_KERNEL_PRIVATE.
		 *
		 *   Defining MACH_KERNEL_PRIVATE before the includes breaks the
		 *   include chain outright -- "osfmk/string.h:54: 'types.h' file
		 *   not found".
		 *
		 * So the rule this file already carries -- instrument from the
		 * driver, not from XNU's hot paths -- has a second half:
		 * **the driver can see IOKit and processes, but not tasks or
		 * threads.** `proc_name` and `proc_find` work; everything past
		 * `proc_task` does not. The remaining way to hear from
		 * WindowServer is its own stderr, which means the seeding
		 * machinery and the sealed system volume, not a kernel change.
		 */

		/*
		 * The display mapping is NOT asked from here.
		 *
		 * It was, at the four- and twelve-second ticks, and it took the
		 * board down three times with no panic text -- a watchdog reset.
		 * The late call did reach the right state first:
		 *
		 *   panel: the manager holds 1 shims; [0] 0xfffffff36bea0000
		 *   AED: get_displays_and_mapping_set starting
		 *   panel: the display manager was given one connection
		 *   HDMI debounce: setting display to zero pipes
		 *   AED: match_display_to_shim starting
		 *   (and then nothing -- it never returned)
		 *
		 * so the *timing* was finally right and the *context* was wrong.
		 * This feeder is a timer callback; the manager takes a recursive
		 * lock at its `+0x440` and allocates, neither of which belongs
		 * in one. It is asked from a kernel thread instead, started by
		 * the display driver.
		 */

		if (fed == 8 || fed == 40) {
			char line[200];
			size_t used = 0;
			unsigned seen = 0;

			used = scnprintf (line, sizeof (line), "census at %u min:", (fed * kIntervalMs) / 60000);
			for (int pid = 1; pid < 900; pid++) {
				char name[32] = {};

				proc_name (pid, name, sizeof (name));
				if (name[0] == 0) {
					continue;
				}
				seen++;
				if (used + strlen (name) + 2 >= sizeof (line)) {
					stallion_log_text (line);
					used = scnprintf (line, sizeof (line), "census:");
				}
				used += scnprintf (line + used, sizeof (line) - used, " %s", name);
			}
			stallion_log_text (line);
			snprintf (line, sizeof (line), "census: %u processes", seen);
			stallion_log_text (line);
		}

		if (fed == 4) {
			static const char *const wanted[] = {
				"IOMobileFramebufferLegacy", "IOMobileFramebuffer", "AppleARMIODevice",
				"IOFramebuffer", "IODisplayConnect", "IOSurfaceRoot"
			};

			char line[160];

			stallion_mobile_display_report ();

			for (unsigned which = 0; which < 6; which++) {
				OSDictionary *match = IOService::serviceMatching (wanted[which]);
				IOService *found = match ? IOService::copyMatchingService (match) : nullptr;

				snprintf (line, sizeof (line), "display: %s is %s",
				          wanted[which], found ? "present" : "not in the registry");
				stallion_log_text (line);
				if (found) {
					found->release ();
				}
			}
		}

		*reinterpret_cast<volatile uint32_t *> (gWatchdog + kCountRegister) = kReload;
		__asm__ volatile ("dsb sy" ::: "memory");
		/*
		 * And a look at the panel while we are here. This loop already
		 * runs every fifteen seconds for the whole boot, which is
		 * exactly the cadence wanted for watching whether anything
		 * paints, and it needs no thread of its own.
		 */
		stallion_display_sample ();
		IOSleep (kIntervalMs);
	}
	/*
	 * And the reset has to land somewhere a host can reach.
	 *
	 * Two ways of asking, because the first one is standard Android and the
	 * second one is what this phone actually reads. The bootloader on a
	 * Pixel takes its reboot reason from one register in the always-on power
	 * management block at 0x15460000 -- 0xFC there means "stop in the
	 * bootloader" -- and
	 * that register cannot be stored to directly from here: it is owned by
	 * EL3, and the firmware already reaches it through the same call to set
	 * the watchdog's own bits. The numbers are Google's: the command sits at
	 * 0x810 in that block, from this phone's own device tree, and
	 * REBOOT_MODE_BOOTLOADER = 0xFC from the kernel module that writes it.
	 *
	 * It used to land there for the wrong reason: the boot failed and the
	 * firmware dropped into fastboot. A boot that works comes back up in
	 * this firmware and starts macOS again, so the phone disappears -- which
	 * is what happened to the first two boots that outlived their window.
	 */
	(void)stallion_ufs_request_fastboot ();
	stallion_ask_bootloader_to_stop ();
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
