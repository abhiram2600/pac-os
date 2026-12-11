// SPDX-License-Identifier: MIT
// Owner replacement of /usr/libexec/watchdogd for a board with no watchdog kext.
//
// The real program looks for an IOWatchdog service, which is published by
// Apple's AppleARMWatchdogTimer against their own application processors. This
// board's watchdog belongs to the firmware and the kernel feeds it; there is no
// such service, and finding none the program traps: it dies on SIGTRAP, and
// because its launchd job asks for a panic when it crashes twice in a row, the
// kernel panics and the boot is over.
//
// It does have one way out, which it takes when the machine is a virtual one --
// no watchdog hardware to drive, so nothing to do, so exit cleanly -- and its
// job is set not to restart it after a clean exit. That is the behaviour this
// program has, without telling the rest of the system that it is a guest.
//
// The kernel shows it over the original with libexec-boot-shim=1.
//
// It carries one passenger. Nothing on this board has ever asked Metal for a
// device -- WindowServer will not, having no display it will take, and the
// display needs a renderer, each waiting for the other -- so the plugin in
// /Library/GPUBundles is never looked for. This program runs as root, early,
// before any of that, and asking costs it nothing. The answer cannot be
// printed anywhere this board reads, so it is said through the kernel: the
// accelerator's user client is opened with a type that carries it, and the
// kernel logs the type.
//
//   0x50  Metal returned a device
//   0x51  Metal returned nothing
//   0x52  the frameworks would not load at all
//   0x53  Metal made a device and then died asking for more of it
//
// And the asking happens in a child, because the answer stopped being a
// return value. Once the accelerator answered its first external method
// instead of refusing it, `super` handed Metal a device, Metal went on using
// it, and somewhere past construction it aborted -- which killed this program,
// and a watchdogd that dies other than cleanly is a kernel panic by Apple's
// own policy, so the boot ended at two minutes with WindowServer still
// starting. The comment above already said the question is not worth a panic.
// A child makes that true: it can abort as freely as it likes, the parent
// reports how it died and still returns zero.
#include <dlfcn.h>
#include <objc/runtime.h>
#include <objc/message.h>
#include <signal.h>
#include <stdio.h>
#include <libproc.h>

/* In libdyld on the target; no public header for it in this SDK. */
extern const void *_dyld_get_shared_cache_range(size_t *length);

/* Also in libsystem on the target, with no declaration in this SDK. */
extern kern_return_t task_inspect_for_pid(mach_port_t, int, mach_port_t *);
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <sys/proc_info.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <sys/wait.h>
#include <unistd.h>
#include <fcntl.h>
#include <time.h>
#include <pwd.h>
#include <sys/mman.h>
#include <string.h>
#include <errno.h>
#include <CoreFoundation/CoreFoundation.h>
#include <stdlib.h>
#include <IOKit/IOKitLib.h>

/*
 * Report a finding by opening a service with the finding as the connect type.
 *
 * This program's stderr does not reach any log this board captures -- the line
 * it prints at the top of main has never appeared in a boot log -- so a number
 * encoded in an `IOServiceOpen` is the only channel it has. That channel is now
 * much better than it was: patch 0036 logs every open as
 * `open: <who> opens <class> (type N)`, so both the service and the number
 * arrive, and the open does not have to succeed for the attempt to be recorded.
 */
static void ask_the_volumes(const char *when);

static void
say_on(const char *className, unsigned type)
{
	io_iterator_t found = IO_OBJECT_NULL;
	CFMutableDictionaryRef wanted = IOServiceMatching(className);

	if (wanted == NULL ||
	    IOServiceGetMatchingServices(kIOMainPortDefault, wanted, &found) != KERN_SUCCESS) {
		return;
	}
	for (io_service_t service = IOIteratorNext(found); service != IO_OBJECT_NULL;
	     service = IOIteratorNext(found)) {
		io_connect_t connection = IO_OBJECT_NULL;

		(void)IOServiceOpen(service, mach_task_self(), type, &connection);
		if (connection != IO_OBJECT_NULL) {
			IOServiceClose(connection);
		}
		IOObjectRelease(service);
	}
	IOObjectRelease(found);
}

/*
 * What userspace can see of the display, which has never been measured.
 *
 * Everything known about the display so far was measured from inside the
 * kernel: the framebuffer is in the registry, casts to IOMobileFramebuffer,
 * and the display manager has counted a shim. None of that says whether an
 * ordinary userspace process can *see* or *open* it -- sandboxing and
 * entitlements are a different gate entirely, and WindowServer never even
 * attempts a framebuffer open, which is equally consistent with "it knows it
 * would be refused" and with "it never looks".
 *
 * Each answer is reported as a connect type on a service that certainly
 * exists, so the number arrives even when the thing being asked about does
 * not:
 *
 *   0x60 + n   n framebuffers are visible to this process (n capped at 9)
 *   0x6a       IOServiceGetMatchingServices itself failed for them
 *   0x70       a framebuffer opened
 *   0x71       a framebuffer was found and refused the open
 *   0x80 + n   n AppleDisplayManagers are visible
 */
static void
ask_what_userspace_sees(void)
{
	io_iterator_t found = IO_OBJECT_NULL;
	CFMutableDictionaryRef wanted = IOServiceMatching("IOMobileFramebuffer");
	unsigned seen = 0;
	unsigned opened = 0;
	unsigned refused = 0;

	if (wanted == NULL ||
	    IOServiceGetMatchingServices(kIOMainPortDefault, wanted, &found) != KERN_SUCCESS) {
		say_on("IOResources", 0x6a);
		return;
	}
	for (io_service_t service = IOIteratorNext(found); service != IO_OBJECT_NULL;
	     service = IOIteratorNext(found)) {
		io_connect_t connection = IO_OBJECT_NULL;

		seen++;
		if (IOServiceOpen(service, mach_task_self(), 0, &connection) == KERN_SUCCESS &&
		    connection != IO_OBJECT_NULL) {
			opened++;
			IOServiceClose(connection);
		} else {
			refused++;
		}
		IOObjectRelease(service);
	}
	IOObjectRelease(found);

	say_on("IOResources", 0x60 + (seen > 9 ? 9 : seen));
	if (opened != 0) {
		say_on("IOResources", 0x70);
	}
	if (refused != 0) {
		say_on("IOResources", 0x71);
	}

	unsigned managers = 0;

	wanted = IOServiceMatching("AppleDisplayManager");
	found = IO_OBJECT_NULL;
	if (wanted != NULL &&
	    IOServiceGetMatchingServices(kIOMainPortDefault, wanted, &found) == KERN_SUCCESS) {
		for (io_service_t service = IOIteratorNext(found); service != IO_OBJECT_NULL;
		     service = IOIteratorNext(found)) {
			managers++;
			IOObjectRelease(service);
		}
		IOObjectRelease(found);
	}
	say_on("IOResources", 0x80 + (managers > 9 ? 9 : managers));
}

/*
 * Ask the display manager for a display mapping, which is the one thing
 * WindowServer will not do.
 *
 * Everything built on the kernel side is now in place and unused: the
 * framebuffer, the shim the manager counted at its `+0xb0`, the connection
 * source at its `+0x4d8`, and our own function in that source's vtable slot
 * 272. None of it is exercised, because the manager never initiates -- every
 * caller of `match_display_to_shim` is a user-client entry point -- and
 * WindowServer never calls one.
 *
 * So this calls one. `display_resources_mapping_get` is selector 8 of
 * `AppleDisplayManagerUserClient`: nothing in, 705 bytes out, read out of the
 * dispatch table at `0xfffffff00804aa48` (18 entries of 24 bytes, found in
 * `externalMethod` itself). The selector numbers there are inferred from the
 * argument shapes rather than from the handler pointers, which are PAC-signed
 * and do not resolve -- so a wrong guess is possible, and the point of making
 * the call is that it says so immediately.
 *
 * If this works, slot 272 logs "the display manager was given one connection"
 * and every piece of the chain is exercised for the first time. Reported as
 * connect types, since this program's stderr reaches no log:
 *
 *   0x90       the manager opened
 *   0x91       the manager would not open
 *   0x92       no manager to open
 *   0xa0       selector 8 answered success
 *   0xb0 + n   selector 8 failed, n = the low nibble of the return
 *   0xc0       selector 3 (wall enumerate) answered success, as a second point
 */
static void
ask_for_a_display_mapping(void)
{
	io_iterator_t found = IO_OBJECT_NULL;
	CFMutableDictionaryRef wanted = IOServiceMatching("AppleDisplayManager");

	if (wanted == NULL ||
	    IOServiceGetMatchingServices(kIOMainPortDefault, wanted, &found) != KERN_SUCCESS) {
		say_on("IOResources", 0x92);
		return;
	}
	io_service_t manager = IOIteratorNext(found);

	IOObjectRelease(found);
	if (manager == IO_OBJECT_NULL) {
		say_on("IOResources", 0x92);
		return;
	}

	io_connect_t connection = IO_OBJECT_NULL;
	const kern_return_t opened =
		IOServiceOpen(manager, mach_task_self(), 0, &connection);

	IOObjectRelease(manager);
	if (opened != KERN_SUCCESS || connection == IO_OBJECT_NULL) {
		say_on("IOResources", 0x91);
		return;
	}
	say_on("IOResources", 0x90);

	/*
	 * 705 bytes out, and a buffer comfortably larger than that: the
	 * dispatcher enforces the size it was built with, and a short buffer
	 * is refused before the handler runs, which would look like the
	 * handler failing.
	 */
	unsigned char out[1024];
	size_t size = 705;

	const kern_return_t asked =
		IOConnectCallStructMethod(connection, 8, NULL, 0, out, &size);

	if (asked == KERN_SUCCESS) {
		say_on("IOResources", 0xa0);

		/*
		 * And what it actually said, which has never been looked at.
		 *
		 * Selector 8 answering success has been treated as the end of
		 * the question for several boots. It is not: a mapping of all
		 * zeroes is a successful answer meaning "no displays", and that
		 * would place WindowServer's silence exactly where it is -- it
		 * asks the manager what displays exist, is told nothing, and
		 * never goes looking for a framebuffer.
		 *
		 * Reported as the number of non-zero 32-bit words in the 705
		 * bytes, capped at fifteen. Zero is the damning answer; anything
		 * else means the mapping has content and WindowServer's silence
		 * is not the manager's fault.
		 */
		unsigned filled = 0;

		for (size_t at = 0; at + 4 <= 705; at += 4) {
			uint32_t word = 0;

			memcpy(&word, out + at, sizeof(word));
			if (word != 0) {
				filled++;
			}
		}
		say_on("IOResources", 0x40 + (filled > 15 ? 15 : filled));
	} else {
		say_on("IOResources", 0xb0 + (unsigned)(asked & 0xf));
	}

	size = 644;
	if (IOConnectCallStructMethod(connection, 3, NULL, 0, out, &size) == KERN_SUCCESS) {
		say_on("IOResources", 0xc0);
	}

	IOServiceClose(connection);
}

/*
 * The display-manager question asked in a child, because the first attempt did
 * not survive it.
 *
 * That attempt opened the manager -- `open: watchdogd opens
 * AppleDisplayManager (type 0)` is in the log, and the manager's own lines
 * follow it: the DPTX enumeration, "AED Flash reduction is enabled",
 * `AppleDisplayManagerUserClient start`, `newUserClient init. IOMFB drivers 1`.
 * So the open *completed*. But nothing of ours printed afterwards: no 0x90, no
 * 0x91, and the Metal probe that runs next never ran either. The process was
 * gone.
 *
 * Which is the same hazard the Metal probe already guards against, for the
 * same reason and with the same remedy. This program is `watchdogd`: a long
 * blocking call in it is a process launchd may kill, and whatever killed the
 * first attempt took every answer with it, including the ones already earned.
 *
 * So the asking happens in a fork and the parent reports what became of the
 * child. The child's own `say_on` calls still reach the log directly, so a
 * child that gets partway through leaves a trail; and if it dies, the parent
 * says so rather than the whole question going silent.
 *
 *   0xd2  there was no child to ask in
 *   0xd3  a child is asking, and this parent is not waiting for it
 */
static void
ask_in_a_child(void)
{
	const pid_t child = fork();

	if (child == 0) {
		/*
		 * Out of the job's process group first.
		 *
		 * Not waiting was necessary and still not sufficient. With the
		 * parent free, the third attempt got further than either
		 * before: the parent reported `0xd3` and went on to finish the
		 * Metal probe, and the child's open **completed** --
		 * `AppleDisplayManagerUserClient start` and
		 * `newUserClient init. IOMFB drivers 1` are both in the log
		 * eight seconds after the child's `open:` line. And the child
		 * still never reported, so it died between the open returning
		 * and the next line of its own code.
		 *
		 * The reason is the parent exiting. When a launchd job's main
		 * process goes, launchd reaps what is left of its process
		 * group, and a child that is merely orphaned is still in that
		 * group. `setsid` puts this child in a session of its own,
		 * where the job's teardown cannot reach it.
		 */
		(void)setsid();
		ask_for_a_display_mapping();
		_exit(0);
	}
	if (child < 0) {
		say_on("IOResources", 0xd2);
		return;
	}

	/*
	 * And **not** waited for, which is the whole point of the second
	 * attempt.
	 *
	 * Forking was not enough on its own: the child reached the open --
	 * `open: watchdogd opens AppleDisplayManager (type 0)` is in the log --
	 * and then neither it nor the parent reported anything, not even the
	 * parent's own "the child died" line. A parent blocked in `waitpid`
	 * for the fifteen seconds that open takes is just as killable as one
	 * blocked in the open itself, and launchd ends the whole process group
	 * together.
	 *
	 * So the parent does not wait. It says that the asking is in flight,
	 * returns, finishes the Metal probe and exits cleanly, which is what
	 * launchd wants from `watchdogd`; the child is reparented and carries
	 * on, and its own `say_on` calls reach the log on their own account.
	 * The cost is giving up the parent's report of how the child ended --
	 * which is worth nothing if asking for it is what kills them both.
	 */
	say_on("IOResources", 0xd3);
}

static void
say(unsigned type)
{
	io_iterator_t found = IO_OBJECT_NULL;
	CFMutableDictionaryRef wanted = IOServiceMatching("IOAccelerator");

	if (wanted == NULL ||
	    IOServiceGetMatchingServices(kIOMainPortDefault, wanted, &found) != KERN_SUCCESS) {
		return;
	}
	for (io_service_t service = IOIteratorNext(found); service != IO_OBJECT_NULL;
	     service = IOIteratorNext(found)) {
		io_connect_t connection = IO_OBJECT_NULL;

		(void)IOServiceOpen(service, mach_task_self(), type, &connection);
		if (connection != IO_OBJECT_NULL) {
			IOServiceClose(connection);
		}
		IOObjectRelease(service);
	}
	IOObjectRelease(found);
}

/*
 * Metal is asked for through dlopen rather than linked, so that this program
 * still runs on a boot where the framework is missing or refuses: a watchdogd
 * that fails to start is a panic, and the question is not worth that.
 */
static void
ask_metal(void)
{
	/*
	 * Print **before** the first thing that can fail.
	 *
	 * The rewritten probe's first `printf` sat after the `dlopen` check,
	 * and that check `_exit`s with only a `say()` -- which writes no text.
	 * So a boot where `dlopen` failed produced exactly what a boot where
	 * the probe never ran produced: nothing. Eighth instrument failure,
	 * and the same shape as the first of them: a branch that leaves no
	 * trace. The entry line costs one log line and removes the ambiguity
	 * for good.
	 */
	printf("metal: the probe has started\n");
	fflush(stdout);

	void *metal = dlopen("/System/Library/Frameworks/Metal.framework/Metal", RTLD_LAZY);

	if (metal == NULL) {
		const char *why = dlerror();

		printf("metal: Metal.framework would NOT open -- %s\n",
		    why != NULL ? why : "no reason given");
		fflush(stdout);
		say(0x52);
		_exit(0);
	}
	/*
	 * **Print, do not only `say`.**
	 *
	 * `say()` opens a service with a type code; it writes no text. Types
	 * 0x50 to 0x53 have never once appeared in a log -- the only
	 * `watchdogd opens it` line any boot has carried is type 0 -- so every
	 * answer this probe has ever given has been invisible. The `swap:`
	 * lines from this same program prove `printf` reaches the console, so
	 * the Metal probe now prints like the rest of them. (Sixth instance of
	 * an instrument addressed to the wrong channel.)
	 *
	 * And it steps, because the interesting failure is specific:
	 * WindowServer died in `objc_class::realizeIfNeeded()` while
	 * `+[MTLCommandQueueDescriptor allocWithZone:]` allocated a
	 * descriptor, under `-[_MTLDevice newCommandQueueWithMaxCommandBufferCount:]`.
	 * A fault realizing a class is an environment question -- is that class
	 * usable in this process at all? -- and it can be asked without a
	 * device, before anything harder is attempted.
	 */
	printf("metal: Metal.framework opened\n");
	fflush(stdout);

	/*
	 * **Is `IOGPUMetalCommandQueue` instantiable at all?**
	 *
	 * The plugin's hand-built queue dies between two adjacent `say()`
	 * calls, and the only statement between them is
	 * `class_createInstance(IOGPUMetalCommandQueue, 0)`. Creating an
	 * instance realizes the class, and WindowServer's very first crash in
	 * this whole investigation was `objc_class::realizeIfNeeded()` -- so
	 * these are probably one fault, not two.
	 *
	 * This was tested before and the answer was taken for the wrong class:
	 * codes 96/97/98 showed `MTLCommandQueueDescriptor` present and
	 * instantiable, and I read that as "the class realizes fine", when the
	 * class in the crash is `IOGPUMetalCommandQueue`. Asking about the
	 * right one, here, with no plugin and no device in the way:
	 *
	 *   0x65  about to look for IOGPUMetalCommandQueue
	 *   0x66  the class is present
	 *   0x67  about to create an instance of it
	 *   0x68  an instance was created
	 *
	 * No 0x68 after an 0x67 means the class cannot be instantiated in this
	 * environment, and the queue cannot be built out of it by anyone.
	 */
	/*
	 * **Load IOGPU first.** The previous version asked for the class
	 * without it: `type 101` appeared four times and `type 102` never,
	 * which says only that `IOGPUMetalCommandQueue` is absent from a
	 * process that never loaded `IOGPU.framework` -- not that it cannot be
	 * realized. The plugin gets the class because it loads IOGPU by hand
	 * (`plugin: IOGPU loaded by hand`), so this has to as well, or the
	 * test answers a question nobody asked.
	 *
	 *   0x69 (105)  IOGPU.framework opened
	 */
	if (dlopen("/System/Library/PrivateFrameworks/IOGPU.framework/IOGPU",
	    RTLD_LAZY) != NULL) {
		say(0x69);
		printf("metal: IOGPU.framework opened\n");
		fflush(stdout);
	} else {
		printf("metal: IOGPU.framework would NOT open -- %s\n", dlerror());
		fflush(stdout);
	}

	say(0x65);
	Class ioqueue = objc_getClass("IOGPUMetalCommandQueue");
	if (ioqueue != Nil) {
		say(0x66);
		printf("metal: IOGPUMetalCommandQueue is %s\n", class_getName(ioqueue));
		fflush(stdout);
		say(0x67);
		if (class_createInstance(ioqueue, 0) != nil) {
			say(0x68);
		}
	}

	Class descriptor = objc_getClass("MTLCommandQueueDescriptor");
	printf("metal: MTLCommandQueueDescriptor is %s\n",
	    descriptor != Nil ? "present" : "ABSENT");
	fflush(stdout);
	if (descriptor != Nil) {
		printf("metal: it calls itself %s\n", class_getName(descriptor));
		fflush(stdout);
		id made = class_createInstance(descriptor, 0);
		printf("metal: a bare instance %s\n",
		    made != nil ? "was created" : "could NOT be created");
		fflush(stdout);
	}

	void *(*create)(void) = (void *(*)(void))dlsym(metal, "MTLCreateSystemDefaultDevice");
	if (create == NULL) {
		printf("metal: no MTLCreateSystemDefaultDevice\n");
		fflush(stdout);
		say(0x52);
		_exit(0);
	}
	/*
	 * **Is the device *list* empty?**
	 *
	 * `CompositorMetal::new_compositor` has two early returns, each right
	 * after `countByEnumeratingWithState:objects:count:` -- fast
	 * enumeration -- and each taken when the collection yields nothing.
	 * So a compositor is null when something it enumerates is **empty**,
	 * and `render_update`'s `compositor != nullptr` assertion is the
	 * downstream symptom.
	 *
	 * `MTLCreateSystemDefaultDevice` already works here (`say(0x50)`,
	 * logged as `type 80`), but a default device and an enumerable device
	 * list are different things: ours is built by hand in the plugin and
	 * registered as a principal class, which does not by itself put it in
	 * the array `MTLCopyAllDevices` returns.
	 *
	 *   0x6a (106)  MTLCopyAllDevices returned a non-empty array
	 *   0x6b (107)  it returned an empty array or nil
	 */
	unsigned long (*count_devices)(void) = NULL;
	void *(*copy_all)(void) = (void *(*)(void))dlsym(metal, "MTLCopyAllDevices");

	if (copy_all != NULL) {
		id all = (id)copy_all();
		unsigned long how_many = 0;

		if (all != nil) {
			unsigned long (*ask)(id, SEL) = (unsigned long (*)(id, SEL))objc_msgSend;

			how_many = ask(all, sel_registerName("count"));
		}
		printf("metal: MTLCopyAllDevices returned %lu device(s)\n", how_many);
		fflush(stdout);
		say(how_many != 0 ? 0x6a : 0x6b);
	} else {
		printf("metal: no MTLCopyAllDevices to call\n");
		fflush(stdout);
	}
	(void)count_devices;

	printf("metal: asking for the system default device\n");
	fflush(stdout);
	id device = (id)create();
	printf("metal: the default device is %s\n", device != nil ? "there" : "nil");
	fflush(stdout);
	say(device != nil ? 0x50 : 0x51);
	if (device == nil) {
		_exit(0);
	}

	/*
	 * The exact call WindowServer died in. Asked last, so everything above
	 * is already printed if this is what kills the child.
	 */
	/*
	 * **Report with `say()`, not `printf`.**
	 *
	 * `say()` opens our accelerator with a type code and the driver prints
	 * `renderer: a client opens it, type N` -- **in decimal**. That is why
	 * four boots looked silent: the codes were there as `type 80` and
	 * `type 83` while I was grepping for `0x50`. A formatting mismatch in
	 * the reader, not a missing instrument, and the ninth logging failure
	 * recorded here.
	 *
	 * It is also the only channel that works for this program at any
	 * moment: stdout from early in `main` is dropped (launchd attaches it
	 * late), and a child that dies on a signal takes its buffered output
	 * with it. These codes are written by the kernel as they happen.
	 *
	 *   0x60  about to ask whether the descriptor class exists
	 *   0x61  the descriptor class is present
	 *   0x62  a bare descriptor instance was created
	 *   0x63  about to ask for the command queue
	 *   0x64  the command queue came back
	 *
	 * The last code to appear names the step that kills the process. The
	 * two that already appear say a device is obtained (0x50) and the child
	 * dies on a signal (0x53), so the fatal step is between them.
	 */
	say(0x60);
	Class late = objc_getClass("MTLCommandQueueDescriptor");
	if (late != Nil) {
		say(0x61);
		if (class_createInstance(late, 0) != nil) {
			say(0x62);
		}
	}
	printf("metal: device is a %s, asking for a command queue\n",
	    class_getName(object_getClass(device)));
	fflush(stdout);
	say(0x63);
	id (*send)(id, SEL, unsigned long) = (id (*)(id, SEL, unsigned long))objc_msgSend;
	id queue = send(device, sel_registerName("newCommandQueueWithMaxCommandBufferCount:"), 64);
	say(0x64);
	printf("metal: the command queue is %s\n", queue != nil ? "there" : "nil");
	fflush(stdout);
	_exit(0);
}

static void
ask_metal_for_a_device(void)
{
	const pid_t child = fork();

	if (child == 0) {
		ask_metal();
		_exit(0);          /* not reached */
	}
	if (child < 0) {
		printf("metal: could not fork a child to ask in\n");
		fflush(stdout);
		return;
	}
	printf("metal: asking in child %d\n", (int)child);
	fflush(stdout);

	int how = 0;

	if (waitpid(child, &how, 0) != child) {
		return;
	}

	/*
	 * A child that died on a signal got further than one that returned
	 * nothing: it had a device in hand and Metal kept going. That is a
	 * different answer from either of the two this program could give
	 * before, so it gets its own type -- and the child has already
	 * reported 0x50 before whatever killed it, so the log carries both.
	 */
	if (WIFSIGNALED(how)) {
		printf("metal: the child died on signal %d\n", WTERMSIG(how));
		say(0x53);
	} else {
		printf("metal: the child returned %d\n", WEXITSTATUS(how));
	}
	fflush(stdout);
}


/*
 * What a compositor would actually do with the framebuffer.
 *
 * The kernel side is finally complete: the display manager pairs our display
 * to our shim (`count 0` where it was `-1` for weeks), the shim answers every
 * question `shim_service_match` puts to it, and the shim's start gate reports
 * success so `IOMobileFramebufferUserClient::externalMethod` will proceed past
 * its first instruction. Nothing has ever exercised the result, because
 * WindowServer opens the display manager, asks selector 14, and stops.
 *
 * So this asks the framebuffer directly. The selector numbers come from
 * `IOMobileFramebufferUserClient`'s dispatch table at `0xfffffff00861e380`
 * -- 101 entries of **40** bytes, not 24, which is worth writing down because
 * a 24-byte stride decodes into plausible-looking nonsense:
 *
 *   4   swap_start            nothing in, 1 scalar out
 *   5   swap_submit           2096 bytes in
 *   8   get_display_size      nothing in, 2 scalars out
 *   18  is_main_display       nothing in, 1 scalar out
 *   52  swap_cancel           1 scalar in
 *
 * `swap_submit` wants a 2096-byte `IOMFBSwapRec` whose layout is not known
 * here, so it is not attempted. `swap_start` is: it is the call that moves
 * `swaps begun` off the zero it has read in every boot of this project, and
 * it either returns an id or says why not. Whatever it returns is cancelled
 * again, so nothing is left half-open.
 *
 *   0xe0       no IOMobileFramebuffer in the registry
 *   0xe1       it would not open
 *   0xe2       it opened
 *   0xe3/0xe4  is_main_display answered / refused
 *   0xe5/0xe6  get_display_size answered / refused
 *   0xf0       and the size it gave was 1080 x 2424
 *   0xe7       swap_start answered -- the swap path is alive
 *   0xe8 + n   swap_start refused, n = the low nibble of the return
 */
static void
ask_the_framebuffer_to_begin_a_swap(void)
{
	/*
	 * **This function has been reporting into a registry property, not the
	 * log.**
	 *
	 * Every result below goes through `say_on("IOResources", code)`, which
	 * sets a property for the kernel side to notice. I have read dozens of
	 * boot logs looking for what the swap path does and never once seen a
	 * line from here, because there are none -- the codes
	 * (`0xe0`..`0xf0`) are not printed anywhere.
	 *
	 * The new direction is to make `shown` move, and this is the one piece
	 * of code that drives a swap. It cannot be the instrument for that
	 * while its answers are invisible. `tell()` says the same thing to the
	 * console as well, so the next boot's log contains the swap path's
	 * actual returns instead of silence.
	 */
#define tell(code, what)                                                      \
	do {                                                                  \
		say_on("IOResources", (code));                                \
		(void)printf("swap: %s (0x%x)\n", (what), (unsigned)(code));   \
		(void)fflush(stdout);                                         \
	} while (0)

	io_iterator_t found = IO_OBJECT_NULL;
	CFMutableDictionaryRef wanted = IOServiceMatching("IOMobileFramebuffer");

	if (wanted == NULL ||
	    IOServiceGetMatchingServices(kIOMainPortDefault, wanted, &found) != KERN_SUCCESS) {
		tell(0xe0, "no IOMobileFramebuffer in the registry");
		return;
	}

	/*
	 * **Which framebuffer?** There are two, and this took the first.
	 *
	 * The whole chain now reports success -- `framebuffer opened`,
	 * `selector 8 gave 1080x2424`, `swap_start answered`, and
	 * `selector 52 with id 1 answered 0x0 (submitted)` -- while our own
	 * shim's counters read `swaps begun 0 ... done 0`. Both cannot be true
	 * of the same device.
	 *
	 * The panel probe has been printing `the registry holds 2 matching
	 * IOMobileFramebuffer` for weeks. `IOServiceGetMatchingServices` gives
	 * an iterator over both and this code took whichever came first, so a
	 * successful swap on the *other* framebuffer and a silent shim are
	 * exactly consistent -- and that is the kind of thing taking the first
	 * match hides.
	 *
	 * So list them with their class and registry names, and choose
	 * `IOMobileFramebufferShim` -- ours -- if it is among them.
	 */
	/*
	 * Two candidates, and the preference must not be claimed by the
	 * fallback.
	 *
	 * The boot that printed the candidates answered the question outright:
	 *
	 *   swap: candidate 1 is class IOMobileFramebufferLegacy ...
	 *   swap: candidate 2 is class IOMobileFramebufferShim ...
	 *
	 * **Every success in this probe's history was on `Legacy`** -- it took
	 * `IOIteratorNext` once and `Legacy` comes first. Our shim has never
	 * had a swap driven at it from userspace, which is exactly why
	 * `swaps begun` stayed 0 while every call returned `KERN_SUCCESS`.
	 *
	 * And the first attempt to fix that was wrong in a way worth keeping
	 * written down: one variable held both "the preferred device" and "the
	 * fallback", so candidate 1 claimed it as the fallback and candidate 2
	 * -- ours -- was then released untouched. A fallback that is applied
	 * before the preference has been looked for is not a fallback.
	 *
	 * Two variables: `ours` and `first`, decided after the loop.
	 */
	io_service_t ours = IO_OBJECT_NULL;
	io_service_t first = IO_OBJECT_NULL;
	io_service_t candidate = IO_OBJECT_NULL;
	unsigned seen = 0;

	while ((candidate = IOIteratorNext(found)) != IO_OBJECT_NULL) {
		io_name_t klass = "";
		io_name_t named = "";

		(void)IOObjectGetClass(candidate, klass);
		(void)IORegistryEntryGetName(candidate, named);
		seen++;
		(void)printf("swap: candidate %u is class %s named %s\n", seen,
		             klass, named);
		(void)fflush(stdout);
		if (strcmp(klass, "IOMobileFramebufferShim") == 0 &&
		    ours == IO_OBJECT_NULL) {
			ours = candidate;
		} else if (first == IO_OBJECT_NULL) {
			first = candidate;
		} else {
			IOObjectRelease(candidate);
		}
	}

	io_service_t framebuffer = ours != IO_OBJECT_NULL ? ours : first;

	(void)printf("swap: %u framebuffers, using %s\n", seen,
	             ours != IO_OBJECT_NULL ? "IOMobileFramebufferShim (ours)"
	             : (first != IO_OBJECT_NULL ? "the first one (not ours)"
	                                        : "none"));
	(void)fflush(stdout);
	if (ours != IO_OBJECT_NULL && first != IO_OBJECT_NULL) {
		IOObjectRelease(first);
	}

	IOObjectRelease(found);
	if (framebuffer == IO_OBJECT_NULL) {
		tell(0xe0, "no IOMobileFramebuffer in the registry");
		return;
	}

	io_connect_t connection = IO_OBJECT_NULL;

	if (IOServiceOpen(framebuffer, mach_task_self(), 0, &connection) != KERN_SUCCESS ||
	    connection == IO_OBJECT_NULL) {
		tell(0xe1, "could not open the framebuffer");
		IOObjectRelease(framebuffer);
		return;
	}
	IOObjectRelease(framebuffer);
	tell(0xe2, "framebuffer opened");

	uint64_t answer[2] = { 0, 0 };
	uint32_t answers = 1;

	if (IOConnectCallScalarMethod(connection, 18, NULL, 0, answer, &answers)
	    == KERN_SUCCESS) {
		tell(0xe3, "selector 18 answered");
	} else {
		tell(0xe4, "selector 18 refused");
	}

	answers = 2;
	if (IOConnectCallScalarMethod(connection, 8, NULL, 0, answer, &answers)
	    == KERN_SUCCESS) {
		tell(0xe5, "selector 8 answered");
		if (answer[0] == 1080 && answer[1] == 2424) {
			tell(0xf0, "selector 8 gave 1080x2424");
		}
	} else {
		tell(0xe6, "step 0xe6");
	}

	answers = 1;
	answer[0] = 0;

	const kern_return_t begun =
		IOConnectCallScalarMethod(connection, 4, NULL, 0, answer, &answers);

	if (begun == KERN_SUCCESS) {
		tell(0xe7, "step 0xe7");

		/*
		 * **Report this one.** It is the last step and its return has
		 * been thrown away.
		 *
		 * `0xe7` means `swap_start` answered -- the swap path is alive,
		 * which the log now shows. Then this call goes out and its
		 * result is discarded, so the step that decides whether a frame
		 * is actually submitted has never been observed once. That is
		 * the step `shown` depends on.
		 */
		const uint64_t which = answer[0];
		const kern_return_t submitted =
			IOConnectCallScalarMethod(connection, 52, &which, 1, NULL, NULL);

		(void)printf("swap: selector 52 with id %llu answered 0x%x%s\n",
		             (unsigned long long)which, submitted,
		             submitted == KERN_SUCCESS ? " (submitted)" : "");
		(void)fflush(stdout);
	} else {
		tell(0xe8 + (unsigned)(begun & 0x7), "swap_start refused");
	}
	IOServiceClose(connection);
}


/*
 * What macOS's own graphics stack thinks it has.
 *
 * Every measurement so far has been of the kernel, and the kernel side is now
 * demonstrably working: the display manager pairs our display to our shim, its
 * selector 8 answers userspace, the framebuffer user client answers
 * `is_main_display` and `get_display_size` (1080 x 2424), and `swap_start`
 * succeeded -- `swaps begun` read `1 ... done 1` where it has read zero in
 * every boot of this project.
 *
 * And WindowServer still opens the display manager, asks selector 14, and
 * stops. That decision is made in userspace, above IOKit, where this project
 * has never had a single line of evidence.
 *
 * CoreGraphics is the layer that makes it. `CGGetActiveDisplayList` is the
 * question WindowServer's own display discovery reduces to, and a count of
 * zero here would say the failure is in CoreDisplay's view of the registry
 * rather than anywhere in the kernel -- which is a completely different place
 * to look than the one this work has been looking.
 *
 * Asked through dlopen and in a forked child, like the Metal probe: a
 * watchdogd that fails to start is a panic, and CoreGraphics on a boot with no
 * window server is not a safe thing to call on the only thread.
 *
 *   0x10       CoreGraphics would not load
 *   0x11       it loaded but has no CGGetActiveDisplayList
 *   0x12 + n   CGGetActiveDisplayList answered, n displays (capped at 9)
 *   0x1c       it refused
 *   0x1d       CGMainDisplayID is non-zero
 *   0x1e       CGMainDisplayID is zero
 */
static void
ask_coregraphics(void)
{
	void *graphics = dlopen("/System/Library/Frameworks/CoreGraphics.framework/"
	                        "CoreGraphics", RTLD_LAZY);

	if (graphics == NULL) {
		say_on("IOResources", 0x10);
		_exit(0);
	}

	int32_t (*active)(uint32_t, uint32_t *, uint32_t *) =
		(int32_t (*)(uint32_t, uint32_t *, uint32_t *))
		dlsym(graphics, "CGGetActiveDisplayList");

	if (active == NULL) {
		say_on("IOResources", 0x11);
		_exit(0);
	}

	uint32_t many = 0;

	if (active(0, NULL, &many) == 0) {
		say_on("IOResources", 0x12 + (many > 9 ? 9 : many));
	} else {
		say_on("IOResources", 0x1c);
	}

	uint32_t (*main_display)(void) =
		(uint32_t (*)(void))dlsym(graphics, "CGMainDisplayID");

	if (main_display != NULL) {
		say_on("IOResources", main_display() != 0 ? 0x1d : 0x1e);
	}
	_exit(0);
}

static void
ask_coregraphics_in_a_child(void)
{
	const pid_t child = fork();

	if (child == 0) {
		ask_coregraphics();
		_exit(0);          /* not reached */
	}
	if (child < 0) {
		return;
	}

	int how = 0;

	(void)waitpid(child, &how, 0);
}


/*
 * Submit a frame to the one framebuffer whose every slot is ours.
 *
 * `IOMobileFramebufferUserClient::swap_submit` checks the record is exactly
 * `0x830` = 2096 bytes and tail-calls its *provider's* slot at `vptr+0x8e0`.
 * The provider is whichever framebuffer was opened, and every probe so far
 * opened `IOMobileFramebufferLegacy`, whose implementation is Apple's and
 * wants a DCP this board does not have.
 *
 * But `IOMobileFramebufferShim` is itself an `IOMobileFramebuffer`, and
 * userspace can open it -- the log already says
 * `open: watchdogd opens IOMobileFramebufferShim (type 0)`. Opening the shim
 * puts our own `swap_submit` on the other end of selector 5, where the record
 * arrives in code we control and can report.
 *
 * The record is sent zeroed. Its layout is unknown and guessing fields would
 * be worse than useless; the question this answers is whether a submission
 * reaches our slot at all, which a zeroed record answers exactly as well as a
 * correct one.
 *
 *   0x20       no IOMobileFramebufferShim in the registry
 *   0x21       it would not open
 *   0x22       it opened
 *   0x23       selector 5 answered -- a frame reached our swap_submit
 *   0x24 + n   selector 5 refused, n = the low nibble of the return
 */
static void
ask_the_shim_to_take_a_frame(void)
{
	io_iterator_t found = IO_OBJECT_NULL;
	CFMutableDictionaryRef wanted = IOServiceMatching("IOMobileFramebufferShim");

	if (wanted == NULL ||
	    IOServiceGetMatchingServices(kIOMainPortDefault, wanted, &found) != KERN_SUCCESS) {
		say_on("IOResources", 0x20);
		return;
	}

	io_service_t shim = IOIteratorNext(found);

	IOObjectRelease(found);
	if (shim == IO_OBJECT_NULL) {
		say_on("IOResources", 0x20);
		return;
	}

	io_connect_t connection = IO_OBJECT_NULL;

	if (IOServiceOpen(shim, mach_task_self(), 0, &connection) != KERN_SUCCESS ||
	    connection == IO_OBJECT_NULL) {
		say_on("IOResources", 0x21);
		IOObjectRelease(shim);
		return;
	}
	IOObjectRelease(shim);
	say_on("IOResources", 0x22);

	static uint8_t record[2096];
	const kern_return_t taken =
		IOConnectCallStructMethod(connection, 5, record, sizeof(record),
		                          NULL, NULL);

	say_on("IOResources",
	       taken == KERN_SUCCESS ? 0x23 : 0x24 + (unsigned)(taken & 0x7));
	IOServiceClose(connection);
}


/*
 * WindowServer's own words, which this project has never had.
 *
 * Every kernel-side instrument is now exhausted and they all say the same
 * thing: the display manager pairs our display and describes it as one
 * display named `disp0`; the framebuffer reports 1080 x 2424, begins and
 * completes a swap, and routes a 2096-byte submission into our own
 * `swap_submit`. And WindowServer opens the display manager, asks selector 14,
 * and stops -- reading **no** registry properties, matching nothing after
 * those two lookups, and registering no notifications. The `0040` hook proves
 * the property route works, because `watchdogd`'s own reads are logged
 * through it.
 *
 * A process that reads no properties and matches nothing has not *begun*
 * display discovery. Whatever stops it happens before any of the work this
 * project has spent weeks on, and it is not visible from the kernel at all.
 *
 * `log show` is. logd runs -- launchd's own os_log lines reach the console --
 * so asking it for WindowServer's messages and pointing the answer at
 * /dev/console puts them in the pstore log with everything else.
 *
 * In a child that outlives this program: `watchdogd` runs at pid ~58 and
 * WindowServer does not appear until ~114, so there is nothing to ask for yet
 * when main returns. `setsid` first, because an earlier forked child here
 * died with the process group the moment the parent stopped waiting.
 *
 *   0x05       the child could not be forked
 *   0x06       the child is running and will ask in three minutes
 */
/*
 * Watch WindowServer's memory, from the start, for the whole boot.
 *
 * Jetsam reported `6516750KB` for it -- 6.2 GiB, where every other process in
 * those kill lines is one to seven megabytes -- and killed it for
 * `vm-compressor-space-shortage`. Two things about that number are not yet
 * established and have to be measured rather than argued: whether it is real
 * resident memory or an accounting artefact of Metal and IOSurface mappings,
 * and whether it grows steadily or arrives in one step.
 *
 * `sample`, `spindump` and `vmmap` all symbolicate through CoreSymbolication,
 * which is why `sample` hung here and returned SIGALRM. `ps` does not
 * symbolicate anything, so it is the instrument that can actually run.
 *
 * Every two seconds for the whole boot, so the curve covers each instance's
 * short life and the moment jetsam starts. One line per sample, with
 * `vm_stat`'s own view every tenth, because a footprint without the system's
 * free-page count does not say whether the process is the cause or the victim.
 *
 *   0x07       the child could not be forked
 *   0x08       the child is running and will watch for the whole boot
 */
/*
 * Every region of a task, largest first, with the tag that says who made it.
 *
 * `mach_vm_region_recurse` walks the map without needing symbols, a shell or a
 * corpse. The user tag is the whole point: `VM_MEMORY_MALLOC_LARGE`,
 * `VM_MEMORY_MALLOC_NANO`, `VM_MEMORY_COREGRAPHICS*`, `VM_MEMORY_IOSURFACE`
 * and the rest are set by whoever allocated, so a multi-gigabyte region's tag
 * names the allocator outright.
 */
/*
 * Name an address using the target's **own** image list.
 *
 * Three frames were tried for the twelve thread `pc` values and all three
 * failed: unslid cache addresses give bytes that are not code, the slide this
 * process reports puts them below the cache, and the runtime and on-disk
 * caches do not even agree on size. Every one of those attempts needed an
 * outside reference.
 *
 * `dyld_all_image_infos.infoArray` needs none. It is a list of
 * {load address, path} pairs **in the task being measured**, so the image with
 * the greatest load address at or below the `pc` is the one the `pc` is in,
 * and its path comes out of the same process. This is what `dladdr` does, done
 * across tasks, and it is immune to slides and to having the wrong cache file.
 */
static unsigned long long gImageInfos;

static void
name_an_address(mach_port_t task, unsigned long long aii,
                unsigned long long where, const char *what)
{
	unsigned long long head[2];
	mach_vm_size_t got = sizeof(head);
	unsigned long long best = 0, array = 0;
	unsigned count = 0;
	char name[128] = "";

	if (mach_vm_read_overwrite(task, (mach_vm_address_t)aii, sizeof(head),
	                           (mach_vm_address_t)head, &got) != KERN_SUCCESS) {
		(void)printf("mem:   %s 0x%llx: image list unreadable\n", what, where);
		return;
	}
	count = (unsigned)(head[0] >> 32);          /* infoArrayCount */
	array = head[1];                            /* infoArray */
	if (count == 0 || count > 4096 || array == 0) {
		(void)printf("mem:   %s 0x%llx: %u images, array 0x%llx\n", what,
		             where, count, array);
		return;
	}
	for (unsigned i = 0; i < count; i++) {
		unsigned long long entry[3];
		mach_vm_size_t three = sizeof(entry);

		if (mach_vm_read_overwrite(task, (mach_vm_address_t)(array + i * 24),
		                           sizeof(entry), (mach_vm_address_t)entry,
		                           &three) != KERN_SUCCESS) {
			continue;
		}
		if (entry[0] <= where && entry[0] > best) {
			char path[128];
			mach_vm_size_t four = sizeof(path);

			best = entry[0];
			path[0] = '\0';
			if (mach_vm_read_overwrite(task, (mach_vm_address_t)entry[1],
			                           sizeof(path),
			                           (mach_vm_address_t)path,
			                           &four) == KERN_SUCCESS) {
				path[sizeof(path) - 1] = '\0';
				(void)strncpy(name, path, sizeof(name) - 1);
				name[sizeof(name) - 1] = '\0';
			}
		}
	}
	if (best == 0) {
		(void)printf("mem:   %s 0x%llx: below every image (%u checked)\n",
		             what, where, count);
	} else {
		(void)printf("mem:   %s 0x%llx = %s + 0x%llx\n", what, where,
		             name[0] ? name : "(unnamed)", where - best);
	}
}

static void
name_the_regions(mach_port_t task, int pid)
{
	struct { unsigned long long at, size, held; unsigned tag; } big[10];
	unsigned held = 0;
	mach_vm_address_t at = 0;
	unsigned long long total = 0;
	static unsigned long long per_tag[256];
	static unsigned tag_count[256];

	memset(big, 0, sizeof(big));
	memset(per_tag, 0, sizeof(per_tag));
	memset(tag_count, 0, sizeof(tag_count));

	/*
	 * Threads first, region walk second.
	 *
	 * This block used to run *after* the walk, and on a 5 GB process the
	 * walk visits thousands of regions -- long enough that the task was
	 * gone by the time these calls ran, which is exactly what
	 * `dyld info unreadable` and `threads unreadable (4)` were reporting.
	 * The cheap, time-critical reads go first; the expensive survey can
	 * fail on a dying process without costing anything.
	 */
	/*
	 * The frame of reference, from the task whose pointers these are.
	 *
	 * Twelve thread `pc` values came back cleanly, and then resolving them
	 * failed in every frame tried: as unslid cache addresses the bytes in
	 * the cache file are not instructions, and with the slide this process
	 * reported (`0x19610000`) they fall below the cache entirely. The two
	 * caches do not even agree on size -- the runtime says 7361 MB, the
	 * mounted file 5738 MB -- so the file may not be the cache that booted.
	 *
	 * Guessing the frame has now cost two decodes (a class pointer that
	 * resolved to instructions, and these). So ask the task: dump its
	 * `dyld_all_image_infos` and decode the fields offline, where the
	 * struct layout can be checked against the version field instead of
	 * assumed. `sharedCacheBaseAddress` and `sharedCacheSlide` live in
	 * there, as does dyld's own load address, and all three are recognisable
	 * by eye.
	 */
	{
		struct task_dyld_info about;
		mach_msg_type_number_t size = TASK_DYLD_INFO_COUNT;

		if (task_info(task, TASK_DYLD_INFO, (task_info_t)&about,
		              &size) == KERN_SUCCESS) {
			unsigned long long words[40];
			mach_vm_size_t got = sizeof(words);
			const kern_return_t how =
				mach_vm_read_overwrite(task,
				                       (mach_vm_address_t)about.all_image_info_addr,
				                       sizeof(words),
				                       (mach_vm_address_t)words, &got);

			(void)printf("mem: pid %d all_image_info at 0x%llx (%d)\n", pid,
			             (unsigned long long)about.all_image_info_addr, how);
			if (how == KERN_SUCCESS) {
				for (unsigned i = 0; i < 40; i += 4) {
					(void)printf("mem:   aii+0x%02x: %016llx %016llx "
					             "%016llx %016llx\n", i * 8, words[i],
					             words[i+1], words[i+2], words[i+3]);
				}
			}
		} else {
			(void)printf("mem: pid %d dyld info unreadable\n", pid);
		}
		(void)fflush(stdout);
	}

	{
		thread_act_array_t threads = NULL;
		mach_msg_type_number_t many = 0;
		/*
		 * Report the code. The first version of this branch printed
		 * "threads unreadable" and no reason -- in the same function
		 * whose other branches were rewritten precisely to make silence
		 * impossible. The rule was applied to the code I was thinking
		 * about and not to the code I added next to it.
		 *
		 * The distinction matters here: `task_info` and
		 * `mach_vm_read_overwrite` both succeed on this port, so it
		 * carries read rights. If `task_threads` still refuses, the code
		 * says whether that is a rights problem (`KERN_INVALID_ARGUMENT`
		 * / `MACH_SEND_INVALID_DEST` on a read-only port) or something
		 * else entirely, and those lead to different fixes.
		 */
		const kern_return_t listed = task_threads(task, &threads, &many);

		if (listed == KERN_SUCCESS) {
			unsigned unwound = 0;

			(void)printf("mem: pid %d has %u threads\n", pid, many);
			{
				struct task_dyld_info d2;
				mach_msg_type_number_t s2 = TASK_DYLD_INFO_COUNT;

				if (task_info(task, TASK_DYLD_INFO, (task_info_t)&d2,
				              &s2) == KERN_SUCCESS) {
					gImageInfos = (unsigned long long)d2.all_image_info_addr;
				}
			}
			for (unsigned i = 0; i < many && i < 24; i++) {
				arm_thread_state64_t regs;
				mach_msg_type_number_t size = ARM_THREAD_STATE64_COUNT;

				if (thread_get_state(threads[i], ARM_THREAD_STATE64,
				                     (thread_state_t)&regs,
				                     &size) == KERN_SUCCESS) {
					if (gImageInfos != 0) {
						name_an_address(task, gImageInfos,
						                (unsigned long long)arm_thread_state64_get_pc(regs),
						                "pc");
						name_an_address(task, gImageInfos,
						                (unsigned long long)arm_thread_state64_get_lr(regs),
						                "lr");
						/*
						 * And walk the frame pointers.
						 *
						 * One `pc` told us the main thread was
						 * inside an allocator in Metal -- the
						 * instructions there are `bl`,
						 * `cbz x0`, then zero-stores into the
						 * returned object out to `+0x58`, which
						 * is an object just under the 112 bytes
						 * the heap spacing independently showed.
						 * So it is allocating; it does not say
						 * **who asked it to**, and that is the
						 * loop.
						 *
						 * arm64 keeps a frame-pointer chain for
						 * non-leaf frames: `[fp]` is the caller's
						 * fp and `[fp + 8]` its return address.
						 * Ten frames, each named through the same
						 * image list, is a backtrace -- which is
						 * what `sample` would have given if it
						 * could run here.
						 *
						 * Only for threads whose `pc` is not the
						 * parked `libsystem_kernel` one, so the
						 * eighteen idle workers cost nothing.
						 */
						unsigned long long fp =
							(unsigned long long)arm_thread_state64_get_fp(regs);

						/*
						 * Three backtraces at most. Eighteen of
						 * the twenty-one threads are parked at the
						 * identical `libsystem_kernel + 0xc20`,
						 * and ten frames each would be 180 lines
						 * of nothing into a ring buffer that has
						 * already eaten one instrument's output.
						 */
						if (unwound >= 3) {
							fp = 0;
						} else {
							unwound++;
						}
						for (unsigned depth = 0; depth < 10 && fp > 0x1000;
						     depth++) {
							unsigned long long pair[2];
							mach_vm_size_t two = sizeof(pair);

							if (mach_vm_read_overwrite(task,
							                           (mach_vm_address_t)fp,
							                           sizeof(pair),
							                           (mach_vm_address_t)pair,
							                           &two) != KERN_SUCCESS) {
								break;
							}
							if (pair[1] < 0x1000) {
								break;
							}
							name_an_address(task, gImageInfos,
							                pair[1] & 0x0000007fffffffffULL,
							                "  caller");
							fp = pair[0];
						}
					}
					(void)printf("mem:   thread %u pc 0x%llx lr 0x%llx "
					             "sp 0x%llx fp 0x%llx x0 0x%llx\n", i,
					             (unsigned long long)arm_thread_state64_get_pc(regs),
					             (unsigned long long)arm_thread_state64_get_lr(regs),
					             (unsigned long long)arm_thread_state64_get_sp(regs),
					             (unsigned long long)arm_thread_state64_get_fp(regs),
					             (unsigned long long)regs.__x[0]);
				} else {
					(void)printf("mem:   thread %u state unreadable\n", i);
				}
				(void)mach_port_deallocate(mach_task_self(), threads[i]);
			}
			(void)vm_deallocate(mach_task_self(), (vm_address_t)threads,
			                    many * sizeof(thread_act_t));
		} else {
			(void)printf("mem: pid %d threads unreadable (%d)\n", pid,
			             listed);
			/*
			 * And try again on a port asked for specifically as an
			 * inspect port, which is the one documented to answer
			 * thread enumeration without task control rights.
			 */
			mach_port_t inspect = MACH_PORT_NULL;
			const kern_return_t got =
				task_inspect_for_pid(mach_task_self(), pid, &inspect);

			if (got == KERN_SUCCESS) {
				const kern_return_t again =
					task_threads(inspect, &threads, &many);

				(void)printf("mem: inspect port gave %u threads (%d)\n",
				             many, again);
				if (again == KERN_SUCCESS) {
					for (unsigned i = 0; i < many && i < 24; i++) {
						arm_thread_state64_t regs;
						mach_msg_type_number_t size =
							ARM_THREAD_STATE64_COUNT;
						const kern_return_t state =
							thread_get_state(threads[i],
							                 ARM_THREAD_STATE64,
							                 (thread_state_t)&regs,
							                 &size);

						if (state == KERN_SUCCESS) {
							(void)printf("mem:   thread %u pc 0x%llx "
							             "lr 0x%llx sp 0x%llx\n", i,
							             (unsigned long long)arm_thread_state64_get_pc(regs),
							             (unsigned long long)arm_thread_state64_get_lr(regs),
							             (unsigned long long)arm_thread_state64_get_sp(regs));
						} else {
							(void)printf("mem:   thread %u state "
							             "unreadable (%d)\n", i, state);
						}
						(void)mach_port_deallocate(mach_task_self(),
						                           threads[i]);
					}
					(void)vm_deallocate(mach_task_self(),
					                    (vm_address_t)threads,
					                    many * sizeof(thread_act_t));
				}
				(void)mach_port_deallocate(mach_task_self(), inspect);
			} else {
				(void)printf("mem: no inspect port either (%d)\n", got);
			}
		}
		(void)fflush(stdout);
	}

	for (unsigned step = 0; step < 20000; step++) {
		vm_region_submap_info_data_64_t about;
		mach_msg_type_number_t size = VM_REGION_SUBMAP_INFO_COUNT_64;
		natural_t depth = 0;
		mach_vm_size_t span = 0;

		if (mach_vm_region_recurse(task, &at, &span, &depth,
		                           (vm_region_recurse_info_t)&about,
		                           &size) != KERN_SUCCESS) {
			break;
		}
		/*
		 * Rank by memory actually held, not by address space.
		 *
		 * The first run of this sorted by `span` and reported a 384 GB
		 * region at 0x1000000000 and 7.6 GB of `tag 32` at
		 * 0x180000000 -- the Metal address-space reservation and the
		 * dyld shared cache. Both are virtual: nothing is charged for
		 * either. Ranking by virtual size finds whatever reserved the
		 * most, which is never the thing that allocated the most.
		 *
		 * `pages_resident + pages_swapped_out` is the quantity that
		 * matches the footprint, and the swapped-out half is essential
		 * here: 4.1 GB of the 6.3 GB is in the compressor, so a
		 * resident-only ranking would miss two thirds of it -- the same
		 * mistake that made the resident-size trigger unreliable.
		 */
		const unsigned long long mine =
			((unsigned long long)about.pages_resident +
			 about.pages_swapped_out) * 4096ULL;

		total += mine;
		per_tag[about.user_tag & 0xff] += mine;
		tag_count[about.user_tag & 0xff]++;
		if (held < 10) {
			big[held].at = at;
			big[held].size = span;
			big[held].held = mine;
			big[held].tag = about.user_tag;
			held++;
		} else {
			unsigned least = 0;

			for (unsigned i = 1; i < 10; i++) {
				if (big[i].held < big[least].held) {
					least = i;
				}
			}
			if (mine > big[least].held) {
				big[least].at = at;
				big[least].size = span;
				big[least].held = mine;
				big[least].tag = about.user_tag;
			}
		}
		at += span;
	}
	/*
	 * Totals per tag, which is the measurement that was actually wanted.
	 *
	 * The top ten by memory held came back with the **largest region at
	 * 10 MB** while the footprint was 4.2 GB. So the memory is not in a few
	 * big regions at all -- it is thousands of medium ones, which also
	 * corrects the inference drawn from `regions 1798` earlier in this
	 * file: 5176 MB over ~1800 regions is a 2.9 MB average, not "a few
	 * enormous allocations".
	 *
	 * With a flat distribution the top ten says nothing. The totals per
	 * user tag say everything, because the tag names the allocator:
	 * `2` is `MALLOC_SMALL`, `3` `MALLOC_LARGE`, `11` `MALLOC_NANO`,
	 * `57` `COREGRAPHICS_BACKINGSTORES`, `51` `LAYERKIT`.
	 */
	(void)printf("mem: pid %d holds %llu MB in total; by allocator tag:\n",
	             pid, total >> 20);
	for (unsigned tag = 0; tag < 256; tag++) {
		if (per_tag[tag] >> 20 >= 16) {
			(void)printf("mem:   tag %u: %llu MB in %u regions\n", tag,
			             per_tag[tag] >> 20, tag_count[tag]);
		}
	}
	/*
	 * And what the leaked blocks *are*.
	 *
	 * `tag 2` is `VM_MEMORY_MALLOC_SMALL` and holds 5,232 MB in 1,310
	 * regions -- 99% of the footprint -- so the objects are ordinary heap
	 * blocks between about a kilobyte and a hundred, and there are millions
	 * of them. A size and a tag cannot say *which* objects.
	 *
	 * Their bytes can. If the leaked blocks are Objective-C, the first word
	 * of each is an `isa` pointer into the shared cache, and the shared
	 * cache is already mounted on the build machine -- so a pointer printed
	 * here resolves to a class name offline, with nothing to symbolicate on
	 * the phone. Even if they are not objects, repeated structure or a
	 * recognisable string names the allocator just as well.
	 *
	 * 256 bytes from two places in the largest small-zone region, because
	 * one sample could land in a free block.
	 */
	/*
	 * **Say why when it fails.** The first version of this printed nothing
	 * at all -- no bytes and no reason -- so the boot gave no way to tell a
	 * failed read from a loop that never ran from a candidate that was
	 * never found. Every branch below now reports itself.
	 */
	/*
	 * Where every thread is, as raw register values.
	 *
	 * This is the measurement that matters and it was deferred too long.
	 * The autorelease pool is reproducible and unambiguous -- the
	 * `AUTORELEASE!` magic, sixty-eight thousand pages deep -- and it says
	 * a thread entered a loop before reaching its run loop and never came
	 * out. **Which loop** is the actual question; the class of the pooled
	 * object was only ever a proxy for it, and the attempt to decode one
	 * failed (see the retraction in the notes).
	 *
	 * `thread_get_state` needs no symbols, and the shared-cache slide is
	 * now known -- `0x19610000`, printed just above from this process,
	 * which shares the cache -- so a `pc` printed here subtracts to a file
	 * address and resolves in the mounted cache on the build machine.
	 * That is the whole reason `sample` and `spindump` were unusable: they
	 * insisted on symbolicating on the phone.
	 */
	unsigned tried = 0;

	/*
	 * The shared-cache slide, so a pointer printed here can be resolved
	 * against the cache on the build machine.
	 *
	 * A packed `isa` was recovered from the heap -- `0x01120001f3c61b09`,
	 * non-pointer bit set, class `0x1f3c61b08`, retain count 1 -- and
	 * looking that class up in the mounted cache read **zeros**, because
	 * the cache in the file is based at `0x180000000` and the one in the
	 * process is slid. (A `tag 32` region at `0x2f5200000` is past the
	 * file's last mapping, which is what gave it away.)
	 *
	 * The cache is shared system-wide, so **this process's slide is
	 * WindowServer's slide**: no cross-task work needed, just one call.
	 */
	{
		size_t span = 0;
		const void *const base = _dyld_get_shared_cache_range(&span);

		if (base != NULL) {
			(void)printf("mem: shared cache at %p, %llu MB, slide 0x%llx\n",
			             base, (unsigned long long)(span >> 20),
			             (unsigned long long)((uintptr_t)base - 0x180000000ULL));
		} else {
			(void)printf("mem: no shared cache range reported\n");
		}
		(void)fflush(stdout);
	}

	for (unsigned i = 0; i < held; i++) {
		if (big[i].tag != 2 || big[i].held < (2ULL << 20)) {
			continue;
		}
		tried++;
		for (unsigned which = 0; which < 4; which++) {
			unsigned char bytes[256];
			mach_vm_size_t got = sizeof(bytes);
			static const unsigned long long into[4] = {
				0x1000ULL, 0x10000ULL, 0x100000ULL, 0x200000ULL
			};
			const mach_vm_address_t from =
				(mach_vm_address_t)(big[i].at + into[which]);
			const kern_return_t how =
				mach_vm_read_overwrite(task, from, sizeof(bytes),
				                       (mach_vm_address_t)bytes, &got);

			if (how != KERN_SUCCESS) {
				(void)printf("mem: heap 0x%llx unreadable (%d)\n",
				             (unsigned long long)from, how);
				(void)fflush(stdout);
				continue;
			}
			for (unsigned line = 0; line < 8; line++) {
				char hex[96];
				unsigned at_hex = 0;

				for (unsigned b = 0; b < 32; b += 4) {
					at_hex += (unsigned)snprintf(
						hex + at_hex, sizeof(hex) - at_hex, "%02x%02x%02x%02x ",
						bytes[line * 32 + b + 3], bytes[line * 32 + b + 2],
						bytes[line * 32 + b + 1], bytes[line * 32 + b]);
				}
				(void)printf("mem: heap 0x%llx: %s\n",
				             (unsigned long long)(from + line * 32), hex);
			}
			/*
			 * Follow the first pooled object to its class.
			 *
			 * The header is objc's `AutoreleasePoolPage::magic_t`
			 * -- `0xA1A1A1A1` then the ASCII "AUTORELEASE!" -- so
			 * the layout after it is known: `next`, `thread`,
			 * `parent`, `child`, `depth`/`hiwat`, and then the
			 * pooled object pointers from `page + 0x38`. The ones
			 * seen are spaced exactly 0x70 apart, which is one
			 * 112-byte object per iteration of whatever is
			 * looping.
			 *
			 * An Objective-C object begins with its `isa`, and the
			 * target's shared cache is mounted on the build
			 * machine, so printing that one word names the class
			 * offline -- no symbolication on the phone, which is
			 * the whole reason the earlier tools were unusable.
			 */
			if (which == 0 && bytes[0] == 0xa1 && bytes[4] == 'A') {
				unsigned long long first = 0;
				mach_vm_size_t two = sizeof(first);

				if (mach_vm_read_overwrite(task, from + 0x38,
				                           sizeof(first),
				                           (mach_vm_address_t)&first,
				                           &two) == KERN_SUCCESS &&
				    first > 0x1000) {
					unsigned long long head[8] = {0};
					mach_vm_size_t three = sizeof(head);
					const kern_return_t how2 =
						mach_vm_read_overwrite(task, first,
						                       sizeof(head),
						                       (mach_vm_address_t)head,
						                       &three);

					if (how2 == KERN_SUCCESS) {
						(void)printf("mem: pooled object at 0x%llx:"
						             " isa 0x%llx then 0x%llx 0x%llx"
						             " 0x%llx 0x%llx 0x%llx 0x%llx\n",
						             first, head[0], head[1], head[2],
						             head[3], head[4], head[5],
						             head[6]);
					} else {
						(void)printf("mem: pooled object at 0x%llx"
						             " unreadable (%d)\n", first, how2);
					}
					(void)fflush(stdout);
				}
			}
			(void)fflush(stdout);
		}
		break;
	}
	if (tried == 0) {
		(void)printf("mem: no small-zone region among the ten largest to "
		             "read from\n");
		(void)fflush(stdout);
	}

	(void)printf("mem: pid %d biggest single regions:\n", pid);
	for (unsigned i = 0; i < held; i++) {
		unsigned largest = i;

		for (unsigned k = i + 1; k < held; k++) {
			if (big[k].held > big[largest].held) {
				largest = k;
			}
		}
		if (largest != i) {
			const unsigned long long a = big[i].at, s = big[i].size,
			    h = big[i].held;
			const unsigned g = big[i].tag;

			big[i] = big[largest];
			big[largest].at = a;
			big[largest].size = s;
			big[largest].held = h;
			big[largest].tag = g;
		}
		(void)printf("mem:   %llu MB held (%llu MB mapped) at 0x%llx tag %u\n",
		             big[i].held >> 20, big[i].size >> 20, big[i].at,
		             big[i].tag);
	}
	(void)fflush(stdout);
}

/*
 * Try the open that WindowServer hangs in, ourselves.
 *
 * `sample` now works, and it says WindowServer's main thread sits in
 * `IOServiceOpen` from `WSInitialize` for 692 of 692 samples. Our driver's log
 * names the service: `IOHIDSystem (type 0)` is the last open of the boot and
 * never returns, while types 3, 1 and 1 opened fine.
 *
 * One hypothesis is already refuted: there is exactly **one** type-0 open in
 * the whole boot, so this is not a connection leaked by the two instances that
 * crashed beforehand -- nobody held it first.
 *
 * That leaves two readings, and they want opposite fixes:
 *
 *   1. `IOHIDSystem`'s command gate or workloop is stuck from early boot, in
 *      which case *anyone* opening type 0 blocks, including us; or
 *   2. it is specific to WindowServer -- its credentials, its entitlements, or
 *      the state the system is in by then.
 *
 * So open it from here, as an unprivileged-ish ordinary process, long before
 * WindowServer exists. In a child, because if it blocks it blocks for ever and
 * must not take the rest of the probes with it. The parent reports whether the
 * child finished, so a hang is reported as a hang rather than as silence.
 */
static void
try_the_event_driver(void)
{
	const pid_t child = fork();

	if (child < 0) {
		say_on("IOResources", 0x09);
		return;
	}
	if (child == 0) {
		const int console = open("/dev/console", O_WRONLY | O_NOCTTY);

		if (console >= 0) {
			(void)dup2(console, 1);
			(void)dup2(console, 2);
			if (console > 2) {
				(void)close(console);
			}
		}
		(void)setsid();

		io_service_t hid = IOServiceGetMatchingService(
			kIOMainPortDefault, IOServiceMatching("IOHIDSystem"));

		if (hid == IO_OBJECT_NULL) {
			(void)printf("hid: no IOHIDSystem in the registry\n");
			(void)fflush(stdout);
			_exit(0);
		}
		(void)printf("hid: found IOHIDSystem, opening type 0\n");
		(void)fflush(stdout);

		/*
		 * What IOHIDSystem publishes, before asking it for anything.
		 *
		 * Our open is refused with **0xe00002bd, `kIOReturnNoMemory`**
		 * -- promptly, not hung, so the command gate is fine and an
		 * allocation inside the server open is what fails. IOHIDFamily
		 * sizes that shared memory from its screen state, and this
		 * board has produced garbage display numbers before (`swap
		 * layers 0xffffffff` is in these notes), so the registry's own
		 * numbers are the cheapest place to look for an absurd size.
		 */
		CFMutableDictionaryRef about = NULL;

		if (IORegistryEntryCreateCFProperties(hid, &about,
		                                      kCFAllocatorDefault,
		                                      0) == KERN_SUCCESS &&
		    about != NULL) {
			const CFIndex many = CFDictionaryGetCount(about);
			const void **keys = calloc((size_t)many, sizeof(void *));
			const void **values = calloc((size_t)many, sizeof(void *));

			(void)printf("hid: IOHIDSystem publishes %ld properties\n",
			             (long)many);
			if (keys != NULL && values != NULL) {
				CFDictionaryGetKeysAndValues(about, keys, values);
				for (CFIndex i = 0; i < many; i++) {
					char name[96] = "";
					char shown[900] = "";

					if (CFGetTypeID(keys[i]) == CFStringGetTypeID()) {
						(void)CFStringGetCString(keys[i], name,
						                         sizeof(name),
						                         kCFStringEncodingUTF8);
					}
					/*
					 * `CFCopyDescription` for anything that is
					 * not a number.
					 *
					 * The blob branch handled `CFData` and
					 * `CursorState` printed `<other type>`
					 * anyway -- it is a **dictionary**, not data.
					 * Enumerating types one at a time means every
					 * type I did not think of becomes
					 * `<other type>`, and the one that mattered
					 * was exactly that one, twice in a row.
					 * `CFCopyDescription` prints every type there
					 * is, so there is no list to be incomplete.
					 *
					 * Numbers keep the explicit hex, because hex
					 * is what makes an absurd value obvious and a
					 * description would only give decimal.
					 */
					if (CFGetTypeID(values[i]) == CFNumberGetTypeID()) {
						long long n = 0;

						(void)CFNumberGetValue(values[i],
						                       kCFNumberLongLongType, &n);
						(void)snprintf(shown, sizeof(shown),
						               "%lld (0x%llx)", n,
						               (unsigned long long)n);
					} else {
						CFStringRef told =
							CFCopyDescription(values[i]);

						if (told != NULL) {
							(void)CFStringGetCString(told, shown,
							                         sizeof(shown),
							                         kCFStringEncodingUTF8);
							CFRelease(told);
						} else {
							(void)snprintf(shown, sizeof(shown),
							               "<no description>");
						}
					}
					(void)printf("hid:   %s = %s\n", name, shown);
				}
			}
			free(keys);
			free(values);
			CFRelease(about);
			(void)fflush(stdout);
		} else {
			(void)printf("hid: could not read IOHIDSystem's properties\n");
			(void)fflush(stdout);
		}

		/*
		 * Map the service rather than poke it once.
		 *
		 * Type 0 answers `kIOReturnNoMemory`, and the thirty properties
		 * `IOHIDSystem` publishes are all sane -- no `0xffffffff`
		 * anywhere -- so the garbage-display-number idea gets **no
		 * support** and is dropped rather than left hanging around.
		 *
		 * The open hook that would give the kernel's own view is an XNU
		 * patch, and editing XNU shifts every prelinked kext and
		 * PAC-panics the board (see CLAUDE.md). So the next evidence has
		 * to come from userspace, and three cheap questions fit in one
		 * boot:
		 *
		 *   - **which connect types work.** Types 1 and 3 opened for
		 *     WindowServer; if 0 is the only one that fails, the failure
		 *     is specific to the *server* connection, not to the
		 *     service.
		 *   - **is it exclusive.** If a second type-0 open answers
		 *     `kIOReturnExclusiveAccess` (0xe00002c5) rather than
		 *     `NoMemory` again, then the first attempt took the slot
		 *     despite reporting failure -- which would change
		 *     everything, including what WindowServer is blocked on.
		 *   - **is the HID stack populated at all.** `evOpen` attaches
		 *     default event sources, and a board with no event service
		 *     and no display wrangler may have nothing to attach.
		 */
		for (unsigned kind = 0; kind < 6; kind++) {
			io_connect_t port = IO_OBJECT_NULL;
			const kern_return_t how =
				IOServiceOpen(hid, mach_task_self(), kind, &port);

			(void)printf("hid: type %u answered 0x%x%s\n", kind, how,
			             how == KERN_SUCCESS ? " (opened)" : "");
			(void)fflush(stdout);
			if (port != IO_OBJECT_NULL) {
				(void)IOServiceClose(port);
			}
		}
		{
			io_connect_t again = IO_OBJECT_NULL;
			const kern_return_t twice =
				IOServiceOpen(hid, mach_task_self(), 0, &again);

			(void)printf("hid: type 0 a second time answered 0x%x\n",
			             twice);
			if (again != IO_OBJECT_NULL) {
				(void)IOServiceClose(again);
			}
		}
		{
			static const char *const wanted[] = {
				"IOHIDEventService", "IOHIDEventDriver",
				"IOHIDInterface", "IOHIDEventSystem",
				"IODisplayWrangler", "AppleMultitouchDevice",
				"IOHIDPointing", "IOHIDKeyboard", "AppleEmbeddedHIDEventService"
			};

			for (size_t i = 0; i < sizeof(wanted) / sizeof(wanted[0]); i++) {
				io_iterator_t each = IO_OBJECT_NULL;
				unsigned found = 0;

				if (IOServiceGetMatchingServices(
					kIOMainPortDefault,
					IOServiceMatching(wanted[i]),
					&each) == KERN_SUCCESS) {
					io_object_t one;

					while ((one = IOIteratorNext(each)) != IO_OBJECT_NULL) {
						found++;
						IOObjectRelease(one);
					}
					IOObjectRelease(each);
				}
				(void)printf("hid: registry holds %u %s\n", found, wanted[i]);
			}
			(void)fflush(stdout);
		}
		_exit(0);
	}

	/*
	 * Give it ten seconds, then say so. A hang here is the answer, so it
	 * has to be reported as one.
	 */
	for (unsigned waited = 0; waited < 10; waited++) {
		int status = 0;

		if (waitpid(child, &status, WNOHANG) == child) {
			say_on("IOResources", 0x0a);
			return;
		}
		sleep(1);
	}
	(void)printf("hid: our own type 0 open has not returned in ten seconds\n");
	(void)fflush(stdout);
	say_on("IOResources", 0x0b);
}

static void
watch_what_windowserver_holds(void)
{
	const pid_t child = fork();

	if (child < 0) {
		say_on("IOResources", 0x07);
		return;
	}
	if (child != 0) {
		say_on("IOResources", 0x08);
		return;
	}

	(void)setsid();

	const int console = open("/dev/console", O_WRONLY | O_NOCTTY);

	if (console < 0) {
		_exit(0);
	}
	(void)dup2(console, 1);
	(void)dup2(console, 2);
	if (console > 2) {
		(void)close(console);
	}

	/*
	 * Summarise, do not stream.
	 *
	 * The first version printed one line per sample, and the samples that
	 * mattered were **gone** when the log came back. 180 jetsam kills print
	 * several lines each, and the pstore ring buffer had evicted every
	 * sample older than the storm -- including the whole life of the
	 * instance that ballooned, which is the only part worth having. The
	 * instrument worked and its output was destroyed by the thing it was
	 * measuring.
	 *
	 * So keep the maximum in a variable rather than in the log, and print a
	 * one-line summary every thirty seconds. Whatever survives eviction
	 * then still carries the largest footprint the boot reached and which
	 * pid reached it.
	 */
	/*
	 * In-process, with no shell and nothing to race.
	 *
	 * Five boots of `popen`-ing `ps` and `vmmap` produced five corpses: by
	 * the time a shell has forked, exec'd and attached, the pid chosen from
	 * a snapshot can be gone. And the answer is now known to be ordinary
	 * anonymous memory -- the driver-side probe reported `graphics 0 KB`,
	 * `iokit 48 KB`, `internal 2.4 GB`, `compressed 4.1 GB` -- so what is
	 * wanted is the region list and its user tags, which
	 * `mach_vm_region_recurse` gives directly.
	 *
	 * `proc_listpids` instead of `ps`, `task_for_pid` instead of attaching
	 * a tool, `task_info` for the footprint jetsam actually kills on. The
	 * whole check is microseconds, so the window between deciding and
	 * looking is gone rather than merely smaller.
	 */
	unsigned long most = 0;
	int most_pid = 0, told = 0;

	for (unsigned round = 0; round < 1200; round++) {
		pid_t pids[512];
		const int bytes = proc_listpids(PROC_ALL_PIDS, 0, pids,
		                                (int)sizeof(pids));
		const int count = bytes > 0 ? bytes / (int)sizeof(pid_t) : 0;

		for (int i = 0; i < count; i++) {
			struct proc_bsdinfo about;
			mach_port_t task = MACH_PORT_NULL;
			struct task_vm_info info;
			mach_msg_type_number_t size = TASK_VM_INFO_COUNT;

			if (pids[i] <= 0) {
				continue;
			}
			if (proc_pidinfo(pids[i], PROC_PIDTBSDINFO, 0, &about,
			                 sizeof(about)) <= 0) {
				continue;
			}
			if (strncmp(about.pbi_comm, "WindowServer", 12) != 0) {
				continue;
			}
			if (task_for_pid(mach_task_self(), pids[i], &task) !=
			    KERN_SUCCESS) {
				continue;
			}
			if (task_info(task, TASK_VM_INFO, (task_info_t)&info,
			              &size) == KERN_SUCCESS) {
				const unsigned long kb =
					(unsigned long)(info.phys_footprint >> 10);

				if (kb > most) {
					most = kb;
					most_pid = pids[i];
				}
				/*
				 * Half a gigabyte is far past anything the
				 * healthy instance reaches -- it holds
				 * 1,426 KB -- and far below the six gigabytes
				 * this one ends at, so the list is taken while
				 * the memory is there and the process still is.
				 */
				/*
				 * Twice, and later. The first run fired at
				 * 715 MB, a tenth of the way up; the peak is
				 * past six gigabytes. One telling at 1 GB and
				 * one past 4 GB brackets the climb.
				 */
				/*
				 * Earlier, because the walk itself takes time.
				 * At 1 GB the instance is already close to the
				 * jetsam kill, and the 5 GB region walk runs
				 * long enough that the dyld and thread reads
				 * after it returned `(4)` on a task that had
				 * died meanwhile. 256 MB is far above the
				 * healthy instance's 1.4 MB and leaves the
				 * climb ahead of it.
				 */
				if ((told == 0 && kb > 256UL * 1024) ||
				    (told == 1 && kb > 2048UL * 1024)) {
					told++;
					(void)printf("mem: pid %d footprint %lu KB,"
					             " naming its regions\n",
					             pids[i], kb);
					(void)fflush(stdout);
					name_the_regions(task, pids[i]);
				}
			}
			(void)mach_port_deallocate(mach_task_self(), task);
		}

		if (round % 30 == 0) {
			(void)printf("mem: most %lu KB by pid %d\n", most,
			             most_pid);
			(void)fflush(stdout);
		}
		sleep(1);
	}
	_exit(0);
}

static void ask_the_framebuffer_to_begin_a_swap(void);

static void
ask_the_log_about_windowserver(void)
{
	const pid_t child = fork();

	if (child < 0) {
		say_on("IOResources", 0x05);
		return;
	}
	if (child != 0) {
		say_on("IOResources", 0x06);
		return;
	}

	/*
	 * The child. Nothing here may block the parent, and nothing here is
	 * allowed to take the boot down with it: every failure is silent and
	 * ends the child.
	 */
	(void)setsid();
	sleep(180);

	/*
	 * Drive the swap again, **here**, where the output survives.
	 *
	 * The probe runs from `main` at pid ~58, which is early, and its lines
	 * were **evicted** from the pstore ring buffer by everything the rest
	 * of the boot printed: this boot's log has `mem:` samples and no
	 * `swap:` lines at all, from a 181 KB buffer with no panic and no
	 * truncation. Same failure as the first memory sampler -- output that
	 * exists and is gone by the time the log is read.
	 *
	 * Running it from the delayed child puts the lines near the end of the
	 * buffer, and it is also a better moment: by 180 seconds the display
	 * stack is fully up, where at pid 58 half of it is still matching.
	 */
	(void)printf("swap: driving it again, late, from the delayed child\n");
	(void)fflush(stdout);
	ask_the_framebuffer_to_begin_a_swap();

	/*
	 * Read WindowServer's crash reports.
	 *
	 * Two instances die `exit: code 0xb` at the identical `pc`,
	 * `libobjc + 0xc7e8` = `_objc_rootAllocWithZone + 0x8` -- `alloc` on a
	 * bad class, reproducible across boots. The `lr` masks to
	 * `0x1a1413530`, which **no image in the log covers** -- because the
	 * image table in the log came from a `sample` of a *different*
	 * instance, and the main executable's ASLR differs per process. Only
	 * shared-cache dylibs share addresses across processes, which is
	 * exactly why the `pc` resolved and the `lr` did not.
	 *
	 * So the crashed process's **own** image list is needed, and that is
	 * what a crash report contains, along with the full backtrace. With the
	 * jetsam storm gone, `ReportCrash` runs properly -- it is in the
	 * process lists every boot -- so the reports should exist. This is the
	 * same reasoning that made `sample` work again, applied to the other
	 * tool the storm was breaking.
	 */
	/*
	 * Poll for the report instead of guessing when it lands.
	 *
	 * The crash report has appeared **once** in six attempts: at 180
	 * seconds it was there, at 300 it was not, and `find` honestly
	 * reported nothing both times. `ReportCrash` writes the file some
	 * unpredictable time after the crash, and the crash itself happens at a
	 * different moment each boot -- so any single instant is a guess, and
	 * five of six guesses were wrong.
	 *
	 * The fix is not a better guess. Look every thirty seconds for ten
	 * minutes and print the moment it exists, then stop. If it never
	 * exists, say that too -- the whole point of the field this prints is
	 * the exception's **reason**, which for an unrecognised selector names
	 * the class and the selector outright, and that name is the fix.
	 */
	/*
	 * **Say something on every look**, and finish inside the board's life.
	 *
	 * The previous version printed only on success or at `look == 19`.
	 * Starting at 180 seconds and sleeping 30 between looks, that last
	 * line lands at about 750 seconds -- and the board resets itself around
	 * 525. So the one branch that would have reported failure was
	 * **unreachable in time**, and the boot came back with no `crash:`
	 * lines at all: not a result, not an error, nothing.
	 *
	 * That is the no-silence rule broken in a third new way. The first was
	 * a branch with no print; the second a print after a call that never
	 * returned; this is a print scheduled after the machine stops
	 * existing. A probe has to be audible **within the window it runs in**.
	 *
	 * Fifteen seconds, twenty looks, a line each time: ends at 480
	 * seconds, inside the window, and the count itself says how long the
	 * report took to appear or that it never did.
	 */
	for (unsigned look = 0; look < 20; look++) {
		/*
		 * **List the directory, do not filter it.**
		 *
		 * Twenty looks for `WindowServer*` found nothing, and that is
		 * the fourth time in this file a filtered search answered
		 * "nothing" where the real answer was "something else":
		 * `<other type>` for `CursorState`, three of ninety-two
		 * selectors, the top-ten region list, and now this. The
		 * question is *what reports exist*, and a glob can only answer
		 * *whether one particular name exists*.
		 *
		 * `ReportCrash` is running (pid 169 this boot) and the crashes
		 * are `SIGTRAP`; the single report that ever appeared was for a
		 * `SIGSEGV`. So the name, the directory, or the writing of it
		 * may all differ -- and WindowServer's home directory is
		 * `/var/empty`, which the log says outright, so a per-user
		 * report path would fail silently.
		 */
		FILE *const found = popen(
			"/bin/ls -t /Library/Logs/DiagnosticReports/ 2>/dev/null"
			" | /usr/bin/head -1", "r");
		char path[512] = "";

		if (found != NULL) {
			if (fgets(path, sizeof(path), found) == NULL) {
				path[0] = '\0';
			}
			(void)pclose(found);
		}
		if (path[0] != '\0') {
			char cmd[900];

			path[strcspn(path, "\n")] = '\0';
			{
				char full[600];

				(void)snprintf(full, sizeof(full),
				               "/Library/Logs/DiagnosticReports/%s", path);
				(void)strncpy(path, full, sizeof(path) - 1);
				path[sizeof(path) - 1] = '\0';
			}
			(void)printf("crash: found %s after %u look%s\n", path, look + 1,
			             look == 0 ? "" : "s");
			(void)fflush(stdout);
			(void)snprintf(cmd, sizeof(cmd),
			               "/bin/cat '%s' 2>/dev/null | /usr/bin/tr ',' '\\n'"
			               " | /usr/bin/grep -e 'exception' -e 'signal'"
			               " -e 'subtype' -e 'reason' -e 'message'"
			               " -e 'symbol' | /usr/bin/head -45"
			               " | /usr/bin/sed 's/^/crash: /'", path);
			(void)system(cmd);
			(void)fflush(stdout);
			break;
		}
		if (look == 0 || look == 10) {
			/* What is actually there, twice, rather than a verdict. */
			(void)system("/bin/ls -la /Library/Logs/DiagnosticReports/ 2>&1"
			             " | /usr/bin/head -12"
			             " | /usr/bin/sed 's/^/crash: dir /'");
			(void)system("/bin/ls -d /Library/Logs/CrashReporter"
			             " /var/db/diagnostics /var/empty/Library/Logs 2>&1"
			             " | /usr/bin/sed 's/^/crash: also /'");
			(void)fflush(stdout);
		}
		(void)printf("crash: look %u found nothing yet\n", look + 1);
		(void)fflush(stdout);
		sleep(15);
	}

	const int console = open("/dev/console", O_WRONLY | O_NOCTTY);

	if (console < 0) {
		_exit(0);
	}
	(void)dup2(console, 1);
	(void)dup2(console, 2);
	if (console > 2) {
		(void)close(console);
	}

	/*
	 * The backtrace first, because it is the prize.
	 *
	 * The verbose log said where WindowServer stops but not why. Its main
	 * thread's last act is activating an XPC connection to
	 * `com.apple.timesync.expositor` at 03:24:24.595; a *different* thread
	 * logs `WindowServer starting (pid=120)` 2.7 seconds later, and then
	 * neither says another word for the rest of the boot. A main thread
	 * that stops mid-startup and never speaks again, immediately after
	 * activating an XPC connection, is the shape of a synchronous XPC call
	 * to a service that never answers -- but that is a guess, and a
	 * backtrace is not.
	 *
	 * `sample` reads it directly. Run through /bin/sh rather than execv so
	 * that more than one question can be asked, and so a missing tool is a
	 * shell error on the console rather than a silent dead child.
	 *
	 * Output is bounded deliberately: pstore holds about a hundred
	 * kilobytes and this boot already fills most of it, so the sample is
	 * taken over one second and the second question is a one-line filter
	 * rather than another full dump.
	 */
	/*
	 * Settled, and not by inference: WindowServer's main thread is parked
	 * in a synchronous NSXPC call to the TimeSync daemon. All 689 samples
	 * of `sample WindowServer 1` sat in one stack:
	 *
	 *   SLXServer -> WSInitialize
	 *     -> +[CAWindowServer serverWithOptions:] -> shared_server_init
	 *       -> -[CAWindowServer _init]
	 *         -> -[CAWindowServerDisplayExternalSyncManager _init]
	 *           -> -[DisplayExternalSyncObserver startObservingSSAMDevices]
	 *             -> +[TSSyncEntityManager sharedSyncEntityManager]
	 *               -> -[TSXDaemonServiceClient getSyncEntityManagerProxy]
	 *                 -> __NSXPCCONNECTION_IS_WAITING_FOR_A_SYNCHRONOUS_REPLY__
	 *                   -> xpc_connection_send_message_with_reply_sync
	 *                     -> mach_msg2_trap
	 *
	 * So the display work is finished and this is a missing daemon.
	 * `CAWindowServer _init` sets up an external *sync* manager -- clock
	 * synchronisation for displays -- before it ever touches a
	 * framebuffer, and it asks TimeSync for its entity manager
	 * synchronously.
	 *
	 * And nothing in the entire boot log mentions timesync at all: no
	 * daemon in any process census, and launchd never said a word about
	 * the job. A registered service whose daemon never answers blocks
	 * forever; an *unregistered* one makes the sync send fail immediately,
	 * which WindowServer might survive. Which of those is true decides the
	 * fix, so ask launchd directly.
	 */
	/*
	 * There is no `com.apple.timesyncd` at all.
	 *
	 *     --- print system/com.apple.timesyncd
	 *     Could not find service "com.apple.timesyncd" in domain for system
	 *     ls: LaunchDaemons has no timesync plist
	 *     ls: /usr/libexec/timesyncd: No such file
	 *
	 * `launchctl list` shows `com.apple.timed` running as pid 77, and
	 * nothing else time-related is alive. So the daemon WindowServer is
	 * waiting for is not called `timesyncd` on this system, and the guess
	 * that it was cost nothing but should not be repeated.
	 *
	 * The name it actually waits on is `com.apple.timesync.expositor` --
	 * WindowServer's own log names it, and `-[TSXDaemonServiceClient
	 * getSyncEntityManagerProxy]` is what connects to it. Something must
	 * register that name, because an unregistered mach service makes a
	 * synchronous send fail immediately instead of blocking forever, and
	 * it blocks forever.
	 *
	 * So find the registration rather than guessing at daemon names: the
	 * system domain's own service list, and whichever plist on disk
	 * contains the string.
	 */
	/*
	 * Did the wall come down?
	 *
	 * Publishing `IOTimeSyncClockManager` worked -- the registry went from
	 * zero to one -- and `clocksyncd` went all the way through the two
	 * waits that had stopped it:
	 *
	 *     TSDDaemon clock manager is available
	 *     _supportsRegistryEntryIDDaemonClientMatching YES
	 *     (IOKitten) IOKConnection callMethodWithSelector:... failed with
	 *         error 0xe00002c9
	 *     TSDDaemonService callMethodForDaemonClient failed clientID 1000,
	 *         clientMethodSelector 0
	 *     Assert: result == YES  (TSDClockManager.mm:194)
	 *     Assert: _service != nil (TSDKernelClock.m:143)
	 *     TSDDaemon waiting for gPTP manager to become available
	 *     TSDDaemon gPTP manager is available
	 *
	 * `0xe00002c9` is `kIOReturnInternalError`: selector 0 on the clock
	 * manager's user client fails, and two asserts follow. But they are
	 * debug lines, not a crash, and the daemon carried on past both and
	 * found the gPTP manager -- so whether that failure matters is not
	 * something to assume in either direction.
	 *
	 * The only question that matters is whether WindowServer's main thread
	 * is still standing in `-[CAWindowServer _init]`. A stack answers it
	 * outright, and its log says how far startup got this time.
	 */
	/*
	 * It moved twice more, and is now in MobileGestalt.
	 *
	 * Answering the colour remap call let the `AppleDisplay` constructor
	 * run on another 196 bytes, and the stack now ends:
	 *
	 *   CA::WindowServer::AppleDisplay::AppleDisplay(...) + 2808
	 *     MGGetFloat32Answer (libMobileGestalt) + 48
	 *       ??? libMobileGestalt + 0x23d98
	 *         ??? libMobileGestalt + 0x239e4
	 *           ??? libMobileGestalt + 0x3ed40
	 *
	 * All 693 samples in the same leaf, and -- unlike every stall before
	 * this -- there is **no syscall frame at the bottom**. It is not
	 * waiting on the kernel or on XPC; it is spinning or deadlocked inside
	 * libMobileGestalt itself, with no symbols to say where.
	 *
	 * So the question is which key it was asked for. MobileGestalt is
	 * loud about questions it cannot answer, and the display constructor
	 * asking for a `Float32` narrows it a long way. Its own messages will
	 * name it, from whichever process emits them.
	 *
	 * The WindowServer tail is cut to twelve lines: the last capture's
	 * thirty pushed earlier lines out of a pstore that is nearly full,
	 * and the useful part is only ever the end.
	 */
	(void)write(2, "ws-log: has WindowServer moved\n", 31);
	(void)system("/usr/bin/sample WindowServer 1 -file /dev/stdout 2>&1 | "
	             "/usr/bin/head -45");

	/*
	 * The failure lines, not the last lines.
	 *
	 * With `wsstop` gone the board survives and WindowServer aborts and
	 * relaunches in a loop -- pids 112, 173, 176 within seconds of each
	 * other. A `tail` of its log therefore shows the *newest* instance
	 * starting up, not the older one dying, which is the opposite of what
	 * is wanted.
	 *
	 * And SkyLight says outright that it has something to say:
	 *
	 *   [SkyLight:default] Set a breakpoint at SLSLogBreak to catch
	 *   errors/faults as they are logged.
	 *
	 * That line is printed when SkyLight logs an error or fault, so the
	 * message exists. Filtering the whole five minutes for failure words
	 * across every instance finds it wherever it sits, instead of hoping
	 * it lands inside a twelve-line window.
	 */
	(void)write(2, "ws-log: every failure WindowServer reported\n", 44);
	(void)system("/usr/bin/log show --last 5m --info --debug --style compact "
	             "--predicate 'process == \"WindowServer\"' 2>&1 | "
	             "/usr/bin/grep -iE "
	             "'fault|assert|abort|fatal|cannot|refus|invalid|unsupported' | "
	             "/usr/bin/tail -25");

	/*
	 * MobileGestalt says nothing at all.
	 *
	 * `eventMessage CONTAINS "Gestalt" OR subsystem ==
	 * "com.apple.mobilegestalt"` over five minutes returned only the
	 * `log` invocation itself. So it is not complaining about a question
	 * it cannot answer; it is stuck without a word, which fits a spin
	 * rather than a failure.
	 *
	 * Two things are worth knowing and neither needs symbols.
	 *
	 * Does the leaf move? One second of sampling put all 693 samples at
	 * `libMobileGestalt + 0x3ed40`. Three seconds across a wider report
	 * will show whether that is a single instruction (a tight spin) or a
	 * range (a loop doing work it never finishes). Those want different
	 * fixes.
	 *
	 * And is its cache there? MobileGestalt answers most questions from a
	 * cache file and falls back to computing them; a missing or
	 * unreadable cache is a known way to send it down paths that never
	 * run on a normal machine. This board's root is something this
	 * project already writes into, so a missing cache would be a fixable
	 * answer.
	 */
	/*
	 * Spinning or waiting? One line of `ps` settles it.
	 *
	 * Three seconds of sampling showed the stack is not a tight spin at a
	 * single address -- it is two MobileGestalt question handlers deep:
	 *
	 *   MGGetFloat32Answer + 48
	 *     libMobileGestalt + 0x23d98
	 *       libMobileGestalt + 0x239e4     <- the question dispatcher
	 *         libMobileGestalt + 0x3ed40   <- `blraaz x0`, a handler block
	 *           libMobileGestalt + 0x22590
	 *             libMobileGestalt + 0x239e4   <- the dispatcher AGAIN
	 *               libMobileGestalt + 0x3ed40
	 *                 libMobileGestalt + 0x2238c
	 *
	 * Disassembling the target's own libMobileGestalt out of its shared
	 * cache named the frames: `+0x239e4` is a dispatcher that does
	 * `ldr x0, [x22, #8]; bl <thunk>` to call a per-question handler, and
	 * `+0x3ed40` is the return address inside that thunk -- four
	 * instructions whose body is `blraaz x0`. So MobileGestalt is
	 * answering one question whose handler asks a second question, and the
	 * second handler is stuck at `+0x2238c`, which is the return address of
	 * a `bl` to an auth-stub that resolves through `__AUTH_GOT` at
	 * runtime. Static analysis cannot name it from here.
	 *
	 * But it does not need to. A thread spinning burns processor time; a
	 * thread waiting does not. `ps -M` prints per-thread times, and two
	 * readings five seconds apart tell the two apart with no symbols at
	 * all -- and they want completely different fixes. A lock held by the
	 * outer handler and taken again by the inner one would be a deadlock;
	 * a loop that never terminates would be a computation that cannot
	 * finish on this board.
	 */
	(void)write(2, "ws-log: is WindowServer burning processor time\n", 47);
	(void)system("/bin/ps -M -p $(/bin/ps -axo pid=,comm= | "
	             "/usr/bin/grep WindowServer | /usr/bin/head -1 | "
	             "/usr/bin/awk '{print $1}') 2>&1 | /usr/bin/head -6 ; "
	             "/bin/sleep 5 ; echo '--- five seconds later' ; "
	             "/bin/ps -M -p $(/bin/ps -axo pid=,comm= | "
	             "/usr/bin/grep WindowServer | /usr/bin/head -1 | "
	             "/usr/bin/awk '{print $1}') 2>&1 | /usr/bin/head -6");

	/*
	 * The whole chain, unfiltered -- and a correction.
	 *
	 * `ps -M` answered the spin-or-wait question outright: across five
	 * seconds the main thread's times did not move at all (STIME 0:00.11,
	 * UTIME 0:00.31 both times, %CPU 0.0) and its state is **S**. So it is
	 * *waiting*, not spinning, and every reading that called this a spin
	 * is wrong.
	 *
	 * Which exposes a measurement mistake of my own. The three-second
	 * sample was piped through
	 * `grep -i -e MobileGestalt -e AppleDisplay`, so any frame below
	 * MobileGestalt -- which is exactly where a wait primitive lives --
	 * was thrown away before it could be read. The chain "ending" at
	 * `+0x2238c` was the end of what the filter allowed through, not the
	 * end of the stack.
	 *
	 * That is the third time a filter or cap has been mistaken for a
	 * finding in this work, after `watchmatch` eating the reports and the
	 * CoreGraphics count answering from another process. The rule earns
	 * another restatement: **a measurement's limits are part of the
	 * measurement.**
	 *
	 * So: no grep. Sixty lines of the raw report, which is enough for the
	 * main thread's whole chain, and the wait primitive at the bottom of
	 * it will name itself.
	 */
	(void)write(2, "ws-log: the whole chain, unfiltered\n", 36);
	/*
	 * A hundred lines, because sixty was not enough.
	 *
	 * The last capture's chain ran twenty-eight frames deep and was cut
	 * mid-stack by this very `head`:
	 *
	 *   AppleDisplay::AppleDisplay + 1852
	 *     kern_CopyLayerDisplayedSurface
	 *       -[IOSurface initWithMachPort:]
	 *         IOSurfaceClientLookupFromMachPort
	 *           _ioSurfaceConnectInternal
	 *             dispatch_once -> ___ioSurfaceConnectInternal_block_invoke
	 *               CFURLCopyResourcePropertyForKey
	 *                 _FSURLCopyResourcePropertyForKeyInternal
	 *                   prepareValuesForBitmap
	 *                     corePropertyProviderPrepareValues
	 *                       parseAttributeBuffer
	 *                         MountInfoPrepare
	 *                           FSMountPrepare (CarbonCore)
	 *                             FSMount::FSMount
	 *                               FileIDTreeGetAndLockVolumeEntryForDeviceID
	 *                                 FSNodeStorageGetAndLockCurrentUniverse
	 *                                   FileIDTreeGetCachedPort
	 *                                     dispatch_once          <- cut here
	 *
	 * Which is a remarkable place for a display bring-up to end up:
	 * IOSurface's one-time client connect does a `CFURL` resource-property
	 * lookup, which goes through CoreServicesInternal into **CarbonCore's
	 * mount layer**, and sits in a `dispatch_once` under
	 * `FileIDTreeGetCachedPort`. A cached *port*, fetched once, inside the
	 * filesystem node storage -- almost certainly a `bootstrap_look_up`
	 * for a service that does not answer on this board.
	 *
	 * The frames below that `dispatch_once` are the whole answer and they
	 * were thrown away by a line limit I set when the stacks were ten
	 * frames long. Same class of mistake as the `grep` and the `tail`
	 * before it, and the same fix: stop filtering for the previous
	 * question.
	 */
	(void)system("/usr/bin/sample WindowServer 2 -file /dev/stdout 2>&1 | "
	             "/usr/bin/head -100");

	/*
	 * `coreservicesd`, which is what everything is actually waiting for.
	 *
	 * A hundred lines of stack was enough, and the bottom of it is nothing
	 * to do with graphics:
	 *
	 *   __FileIDTreeGetCachedPort_block_invoke  (CarbonCore)
	 *     scCreateSystemServiceVersion
	 *       getStatus()
	 *         connectToCoreServicesD()
	 *           SCClientSession::checkinWithServer(unsigned *)
	 *             _scclient_ServerCheckinWithResult_rpc
	 *               mach_msg -> mach_msg2_trap
	 *
	 * So: `-[IOSurface initWithMachPort:]` -> a CFURL property lookup ->
	 * CarbonCore's mount layer -> a cached port -> **an RPC to
	 * `coreservicesd` that never returns**. One hundred and seventy-five
	 * of the 176 samples in that block sit in that one `mach_msg`.
	 *
	 * And `coreservicesd` is *running* -- pid 115, in the process census.
	 * It exists and does not answer, which is the same shape as
	 * `clocksyncd` holding `com.apple.timesync.expositor` while waiting
	 * for a clock manager. That one was cracked by sampling the daemon and
	 * reading its log, so this gets the same two instruments.
	 *
	 * The MobileGestalt cache listing this replaces has served its
	 * purpose: the gestalt stall was never about the cache, and the paths
	 * it printed have been missing in every boot since without mattering.
	 */
	(void)write(2, "ws-log: where coreservicesd is standing\n", 40);
	(void)system("/usr/bin/sample coreservicesd 2 -file /dev/stdout 2>&1 | "
	             "/usr/bin/head -60");

	/*
	 * `coreservicesd` is healthy and the error is in its file-ID map.
	 *
	 * Its stacks are all idle: the main thread sits in `CFRunLoopRun` ->
	 * `__CFRunLoopServiceMachPort` -> `mach_msg`, waiting for work; one
	 * worker waits on a condvar in `__fmodWatchProducer_block_invoke` and
	 * another blocks in `read`. Nothing is wedged, so the daemon is not
	 * the fault -- which rules out the `clocksyncd` shape this was
	 * expected to have.
	 *
	 * Its log says what is actually wrong, over and over in the same
	 * millisecond:
	 *
	 *   E [CarbonCore:FileIDMap] _SCUniverseGetEntryAddress: FSNode(122):
	 *       asked for zero entry ref
	 *
	 * So the checkin **is** reaching it. `FileIDTreeGetAndLockVolumeEntryForDeviceID`
	 * asks the universe for the volume entry belonging to a device id, and
	 * the entry ref comes back **zero** -- there is no entry for that
	 * device. It errors in a loop and never replies, and WindowServer
	 * waits forever on the reply.
	 *
	 * Which makes two kernel lines that have been in these logs for boots
	 * look like part of the same story rather than noise:
	 *
	 *   attrlistbulk_iterator: disk1s1 Spent too much time
	 *       (18446744073709)s in iterating, stop iterating
	 *   print_unknown_ioctl: disk3s1 unknown ioctl _IOW('X', 2, 48)
	 *
	 * `18446744073709` is an unsigned wrap -- a negative elapsed time --
	 * so the kernel's own bulk-attribute iterator is giving nonsense on
	 * `disk1s1` and giving up. A universe built from a volume enumeration
	 * that aborts would have exactly the missing entry being complained
	 * about.
	 *
	 * Two things are needed and neither is another stack. **Which** device
	 * has no entry, which means the distinct messages rather than three
	 * hundred copies of one; and what the volumes actually are, so a
	 * device id can be matched to a mount.
	 */
	/*
	 * In order, with timestamps, and alongside WindowServer's.
	 *
	 * The uid is not it either: `volume: / as uid 88 -> identified`. A
	 * child that becomes `_windowserver` by name makes the identical
	 * lookup and it answers. So neither the clock, nor the volume, nor the
	 * mount shapes, nor the uid.
	 *
	 * What is left is the *request*, and the one piece of evidence not yet
	 * used properly is `coreservicesd`'s own error:
	 *
	 *   _SCUniverseGetEntryAddress: FSNode(118): asked for zero entry ref
	 *
	 * The `sort -u` that found it also destroyed its ordering and its
	 * times, which is the fourth time a filter has thrown away the part
	 * that mattered. Whether that burst coincides with WindowServer's
	 * checkin or happens long before it decides whether it is the failing
	 * request or unrelated noise -- and only the timestamps can say.
	 *
	 * So: both logs, in order, timestamps intact, narrow enough to read.
	 * And `launchctl print` on the service, because if `coreservicesd` is
	 * registered per-session then a client in a session it does not serve
	 * would send into a port nobody receives on, which is exactly a
	 * `mach_msg` that never returns.
	 */
	(void)write(2, "ws-log: coreservicesd, in order with times\n", 43);
	(void)system("/usr/bin/log show --last 5m --info --debug --style compact "
	             "--predicate 'process == \"coreservicesd\"' 2>&1 | "
	             "/usr/bin/head -14");

	(void)write(2, "ws-log: and WindowServer at the same moments\n", 45);
	(void)system("/usr/bin/log show --last 5m --info --debug --style compact "
	             "--predicate 'process == \"WindowServer\" AND "
	             "(eventMessage CONTAINS \"SkyLight\" OR eventMessage "
	             "CONTAINS \"CoreServices\")' 2>&1 | /usr/bin/head -14");

	/*
	 * The per-user temporary directory, which is where the session
	 * universe lives.
	 *
	 * With the timestamps restored the sequence is finally legible, and
	 * `coreservicesd` is not refusing WindowServer at all -- it accepts
	 * the checkin and fails *inside* it:
	 *
	 *   noteTaskAdd(sessionID=102 clientPID=215 clientUID=88)
	 *       fServices.size()=0
	 *   noteTaskAdd(sessionID=100 clientPID=215 clientUID=88)
	 *       fServices.size()=1
	 *   [sharedcache] _scserver_SCSessionUniverseInitializeConnectionWithResult_rpc
	 *       (serverPort=1803 requestedUID=88 flags=0x7 clientTask=487b)
	 *   [sharedcache] received identityToken 487b, upgrade to client task
	 *       port 4903
	 *   E [FileIDMap] _SCUniverseGetEntryAddress: FSNode(117): asked for
	 *       zero entry ref        (and again, and again)
	 *
	 * So the client is known, the uid is accepted, the task port is
	 * upgraded -- and then the **session universe** initialisation asks
	 * for an entry address and gets a zero ref, repeatedly, and never
	 * replies. `FSNode(117)` is `coreservicesd`'s own pid, so this is its
	 * own table, not the client's.
	 *
	 * The subsystem name is the clue: `com.apple.CarbonCore:sharedcache`.
	 * A session universe is a **shared memory region**, and on macOS those
	 * live under the per-user temporary directory that `dirhelper` hands
	 * out. WindowServer's own log has carried the matching line since the
	 * very first capture and it was read as noise:
	 *
	 *   _dirhelper_update_tmpdir: old=(null), new=<private>
	 *   All kCFPreferencesCurrentUser domains ... volatile, because
	 *       homeDirPath starts with /var/empty
	 *
	 * A per-user region that cannot be created would give exactly a zero
	 * entry ref. `watchdogd` as root has `/var/root`; uid 88 has
	 * `/var/empty`.
	 *
	 * So ask, as uid 88, for the two directories CarbonCore would use, and
	 * list what exists. `confstr(_CS_DARWIN_USER_TEMP_DIR)` is the call
	 * `dirhelper` answers.
	 */
	(void)write(2, "ws-log: where the per-user region would live\n", 45);
	{
		const struct passwd *who = getpwnam("_windowserver");
		const pid_t child = fork();

		if (child == 0) {
			char path[1024] = {};

			alarm(5);
			if (who != NULL) {
				(void)setgid(who->pw_gid);
				(void)setuid(who->pw_uid);
			}
			if (confstr(_CS_DARWIN_USER_TEMP_DIR, path, sizeof(path)) > 0) {
				fprintf(stderr, "region: uid %u temp dir is %s\n",
				        (unsigned)getuid(), path);
			} else {
				fprintf(stderr, "region: uid %u has no temp dir (%s)\n",
				        (unsigned)getuid(), strerror(errno));
			}
			if (confstr(_CS_DARWIN_USER_CACHE_DIR, path, sizeof(path)) > 0) {
				fprintf(stderr, "region: uid %u cache dir is %s\n",
				        (unsigned)getuid(), path);
			} else {
				fprintf(stderr, "region: uid %u has no cache dir (%s)\n",
				        (unsigned)getuid(), strerror(errno));
			}
			_exit(0);
		}
		if (child > 0) {
			int how = 0;

			(void)waitpid(child, &how, 0);
			if (WIFSIGNALED(how)) {
				fprintf(stderr, "region: asking for the temp dir HUNG\n");
			}
		}
	}
	(void)system("/bin/ls -ld /private/var/folders /var/empty /var/root "
	             "2>&1 | /usr/bin/head -6");

	/*
	 * The user record, which is what that path is really telling us.
	 *
	 * uid 88 *does* get a temporary directory:
	 *
	 *   region: uid 88 temp dir is
	 *       /var/folders/zz/zyxvpxvq6csfxvn_n00000b000002r/T/
	 *   drwxr-xr-x 3 root wheel 96 /private/var/folders
	 *
	 * But `zz/zyxvpxvq6csfxvn_n00000b000002r` is not a per-user hash --
	 * it is macOS's well-known **placeholder** for "there is no valid user
	 * record", and `/private/var/folders` holding a single entry says no
	 * real per-user folder was ever made. So the directory exists and is
	 * the wrong one, which is why asking whether it exists answered
	 * "yes" and told me nothing.
	 *
	 * Which puts the directory service in the chain, and there has been a
	 * line about it in these logs all along, read as noise:
	 *
	 *   process opendirectoryd[73] crossed thread count high watermark
	 *       (32), EXC_RESOURCE suppressed
	 *
	 * and from WindowServer itself, in its first few lines of every boot:
	 *
	 *   (libsystem_info.dylib) Retrieve User by ID
	 *   (libsystem_info.dylib) Membership API: translate identifier
	 *
	 * If `opendirectoryd` cannot translate uid 88 to a user record, the
	 * per-user folder falls back to the placeholder, and a session
	 * universe keyed on it cannot be built -- which is a zero entry ref.
	 *
	 * So: what the system thinks uid 88 is, whether its record can be
	 * read, and what `opendirectoryd` has been saying.
	 */
	(void)write(2, "ws-log: what the system thinks uid 88 is\n", 41);
	(void)system("/usr/bin/id 88 2>&1 | /usr/bin/head -3 ; "
	             "echo '--- the record' ; "
	             "/usr/bin/dscl . -read /Users/_windowserver "
	             "RecordName UniqueID NFSHomeDirectory 2>&1 | "
	             "/usr/bin/head -8 ; "
	             "echo '--- how many users are known' ; "
	             "/usr/bin/dscl . -list /Users 2>&1 | /usr/bin/wc -l");

	/*
	 * Everything about the universe, from `coreservicesd`'s own startup.
	 *
	 * Two corrections first, because both of last boot's readings were
	 * wrong and in opposite directions.
	 *
	 * The user record is **fine**:
	 *
	 *   uid=88(_windowserver) gid=88(_windowserver) groups=88,12,61,100
	 *   RecordName: _windowserver windowserver
	 *   UniqueID: 88     NFSHomeDirectory: /var/empty
	 *   133 users known
	 *
	 * So `opendirectoryd` resolves uid 88 perfectly and the directory
	 * service is not in the chain. That whole link is struck out.
	 *
	 * And the temp directory is probably **not** a placeholder either.
	 * `/var/folders/zz/zyxvpxvq6csfxvn_n00000b000002r/` encodes the uid in
	 * its second component -- stock macOS gives uid 0
	 * `zz/zyxvpxvq6csfxvn_n0000gn` -- so `_n00000b000002r` is most likely
	 * uid 88's own legitimate folder under the `zz` prefix that daemon
	 * users share. Calling it "the placeholder" was a guess dressed as a
	 * finding.
	 *
	 * Worse, the probe could not have told me: the child `setuid`s from
	 * root, and `dirhelper` attributes requests by **audit token**, which
	 * still says root. So it very likely reported root's folder under a
	 * label claiming uid 88. A probe that changes credentials after the
	 * process starts cannot answer a question about credentials.
	 *
	 * What is left standing, and it is specific: `coreservicesd` accepts
	 * the checkin, runs session universe initialisation, and
	 * `_SCUniverseGetEntryAddress` returns a zero entry ref. The string
	 * beside that one in the binary is `_SCCreateUn...`, so the universe
	 * has creation logging of its own -- and if it failed to build at
	 * `coreservicesd` startup, the zero ref at WindowServer's checkin is a
	 * symptom and the cause is minutes earlier.
	 *
	 * So ask for every universe line in the whole window, from its start,
	 * rather than the fourteen nearest WindowServer's death.
	 */
	/*
	 * Whether uid 88 can actually use its own folder.
	 *
	 * The universe lines gave a clean discriminator. Early in the boot the
	 * same RPC runs twice for root and finishes without complaint:
	 *
	 *   [sharedcache] _scserver_SCSessionUniverseInitializeConnectionWithResult_rpc
	 *       (serverPort=1303 requestedUID=0 flags=0x7 clientTask=1443)
	 *   [sharedcache] received identityToken 1443, upgrade to client task
	 *       port 2e03
	 *   ... again for another root client, no errors after either ...
	 *
	 * and at WindowServer's checkin the identical RPC with
	 * `requestedUID=88`, same `flags=0x7`, is followed immediately by the
	 * flood of `asked for zero entry ref`.
	 *
	 * So the system universe is built and fine; it is the **per-uid**
	 * session universe for 88 that cannot be made. That brings the
	 * per-user folder back -- not as "there is no user record", which was
	 * wrong, but as "the shared region for this uid cannot be created".
	 *
	 * A session universe is a shared memory region in that folder, so the
	 * test is the thing itself rather than another inference: as uid 88,
	 * ask for the folder, create a file in it, write to it, and map it.
	 * Each step reports separately, so a failure names which one. If all
	 * four succeed the folder is not the problem and the region is being
	 * refused somewhere else; if one fails, that is the hole, and it is in
	 * a directory this project writes into.
	 */
	/*
	 * It is the **session**, not the uid -- and the proof was already in
	 * hand two boots ago.
	 *
	 * The folder test passed completely:
	 *
	 *   folder: uid 88 dir /var/folders/zz/zyxvpxvq6csfxvn_n00000b000002r/T/
	 *   folder: created a file
	 *   folder: mapped it shared and wrote to it -- the folder is usable
	 *
	 * So uid 88 can create and map a shared region. The per-user folder
	 * theory is dead in all its forms.
	 *
	 * And here is the part I under-weighted when I had it: two boots ago
	 * `volume: / as uid 88 -> identified` succeeded. That is the **same**
	 * `CFURLCopyResourcePropertyForKey` call, down the same CarbonCore
	 * path, through the same `FileIDTreeGetCachedPort` `dispatch_once`,
	 * at uid 88 -- and it returned. I read it only as "not the uid" and
	 * moved on, when it also said the whole CoreServices path works for a
	 * uid-88 process.
	 *
	 * What `watchdogd`'s child does *not* have is a session.
	 * `coreservicesd` logged WindowServer's checkin as
	 * `noteTaskAdd(sessionID=102 ...)` and `noteTaskAdd(sessionID=100
	 * ...)`; a launchd daemon's child sits in session 0. Root's two
	 * successful session-universe RPCs were for root's session. Nothing in
	 * any capture shows a session universe ever being **created** for
	 * session 100.
	 *
	 * So the sharpened claim: there is no session universe for
	 * WindowServer's audit session, and `_SCUniverseGetEntryAddress`
	 * returning zero is that absence. Which puts the thing that creates
	 * GUI sessions next -- `loginwindow`, which is up in every boot and
	 * has never once been looked at.
	 */
	(void)write(2, "ws-log: what loginwindow has been saying\n", 41);
	(void)system("/usr/bin/log show --last 6m --info --debug --style compact "
	             "--predicate 'process == \"loginwindow\"' 2>&1 | "
	             "/usr/bin/head -20");

	/*
	 * Whether a GUI session domain exists at all.
	 *
	 * `loginwindow` logged **one line in six minutes**:
	 *
	 *   [CoreAnalytics:client] Received configuration update from daemon
	 *       (initial)
	 *
	 * That is all. A `loginwindow` that was setting up a session, drawing
	 * a login window or talking to WindowServer would be far noisier. So
	 * it is running and idle, not working -- which fits the missing
	 * session universe exactly: nothing created session 100 because
	 * nothing has got as far as establishing a GUI session.
	 *
	 * (The `id -p` and `ps` lines in the previous probe printed their
	 * markers and nothing else. Rather than guess why, each command below
	 * gets its own marker *and* `2>&1`, so silence is distinguishable from
	 * failure. Three boots have now been spent on output that went
	 * missing; the cheap fix is to make every command say something.)
	 *
	 * `launchctl print` names the domains directly. On a Mac at the login
	 * window there is a `gui/88`-style domain for the session; if there is
	 * none here, that is the hole, and it is above everything this project
	 * has built rather than inside it.
	 */
	(void)write(2, "ws-log: and what sessions exist\n", 32);
	(void)system("echo '--- id -p' ; /usr/bin/id -p 2>&1 | /usr/bin/head -6 ; "
	             "echo '--- audit session of this child' ; "
	             "/usr/bin/id -a 2>&1 | /usr/bin/head -2 ; "
	             "echo '--- gui domain for 88' ; "
	             "/bin/launchctl print gui/88 2>&1 | /usr/bin/head -12 ; "
	             "echo '--- user domain for 88' ; "
	             "/bin/launchctl print user/88 2>&1 | /usr/bin/head -8 ; "
	             "echo '--- who is running' ; "
	             "/bin/ps -axo pid,uid,comm 2>&1 | "
	             "/usr/bin/grep -E 'loginwindow|WindowServer|coreservicesd' "
	             "2>&1 | /usr/bin/head -5 ; "
	             "echo '--- end'");

	(void)write(2, "ws-log: can uid 88 use its own folder\n", 38);
	{
		const struct passwd *who = getpwnam("_windowserver");
		const pid_t child = fork();

		if (child == 0) {
			char dir[1024] = {};
			char path[1200] = {};

			alarm(10);
			if (who != NULL) {
				(void)setgid(who->pw_gid);
				(void)setuid(who->pw_uid);
			}
			if (confstr(_CS_DARWIN_USER_TEMP_DIR, dir, sizeof(dir)) == 0) {
				fprintf(stderr, "folder: uid %u cannot be told its dir (%s)\n",
				        (unsigned)getuid(), strerror(errno));
				_exit(0);
			}
			fprintf(stderr, "folder: uid %u dir %s\n", (unsigned)getuid(), dir);
			snprintf(path, sizeof(path), "%sstallion-region-test", dir);

			const int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);

			if (fd < 0) {
				fprintf(stderr, "folder: cannot create a file there (%s)\n",
				        strerror(errno));
				_exit(0);
			}
			fprintf(stderr, "folder: created a file\n");
			if (ftruncate(fd, 4096) != 0) {
				fprintf(stderr, "folder: cannot size it (%s)\n",
				        strerror(errno));
				_exit(0);
			}
			void *where = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
			                   MAP_SHARED, fd, 0);

			if (where == MAP_FAILED) {
				fprintf(stderr, "folder: cannot map it shared (%s)\n",
				        strerror(errno));
				_exit(0);
			}
			*(volatile unsigned *)where = 0x5747;
			fprintf(stderr, "folder: mapped it shared and wrote to it -- the "
			        "folder is usable\n");
			(void)munmap(where, 4096);
			(void)close(fd);
			(void)unlink(path);
			_exit(0);
		}
		if (child > 0) {
			int how = 0;

			(void)waitpid(child, &how, 0);
			if (WIFSIGNALED(how)) {
				fprintf(stderr, "folder: the test HUNG\n");
			}
		}
	}

	/*
	 * How many entries the handler asks for, and what became of disk1s1.
	 *
	 * The window around the uid-88 RPC is three lines and then a flood,
	 * all in the same millisecond on the handler's own thread 336:
	 *
	 *   03:24:17.605 I  _scserver_SCSessionUniverseInitializeConnection...
	 *                   (serverPort=1603 requestedUID=88 flags=0x7)
	 *   03:24:17.605 I  received identityToken 383f, upgrade to client
	 *                   task port 3303
	 *   03:24:17.605 E  _SCUniverseGetEntryAddress: FSNode(108): asked for
	 *                   zero entry ref        x many
	 *
	 * and nothing after. So the handler loops, logs once per failed entry,
	 * and returns -- without replying. The **count** of that loop is the
	 * one number in it that carries information: if it matches the number
	 * of mounts, the handler is walking the mount list and finding no
	 * entry for any of them, which says the new universe was created empty
	 * rather than populated.
	 *
	 * Our captures have all been truncated by their own `head`, so the
	 * count has never been visible. `grep -c` on the device gives it.
	 *
	 * And one line in the boot log turns out to matter after all:
	 *
	 *   Got boot device = ... AppleAPFSContainer/Macintosh HD@1
	 *   BSD root: disk1s1, major 1, minor 2
	 *
	 * `disk1s1` is **the boot root**, "Macintosh HD" -- while the mount
	 * table later shows `/dev/disk3s1 on /`, the seed-update system
	 * cryptex. So the root moved, and `disk1s1` is the volume the kernel's
	 * `attrlistbulk_iterator` complains about and that `mount` does not
	 * list.
	 *
	 * (A line I nearly misread on the way: `disk1s1: device is not
	 * readable` with `hfs_mountfs: buf_meta_bread failed with 13` is HFS
	 * being probed before APFS succeeds. Benign, and not evidence of a
	 * bad device. Likewise `failed to find named root snapshot: Need
	 * authenticator` is the expected path when booting without a sealed
	 * snapshot.)
	 */
	(void)write(2, "ws-log: how big the flood is, and where disk1s1 went\n", 53);
	(void)system("echo -n 'flood lines: ' ; "
	             "/usr/bin/log show --last 6m --info --debug "
	             "--predicate 'process == \"coreservicesd\"' 2>/dev/null | "
	             "/usr/bin/grep -c 'zero entry ref' ; "
	             "echo -n 'mount count: ' ; /sbin/mount 2>&1 | "
	             "/usr/bin/grep -c . ; "
	             "echo '--- any disk1 mounted' ; "
	             "/sbin/mount 2>&1 | /usr/bin/grep disk1 ; "
	             "echo '--- device id of every mount point' ; "
	             "/sbin/mount 2>&1 | /usr/bin/awk '{print $3}' | "
	             "/usr/bin/xargs -I{} /usr/bin/stat -f '%d {}' {} 2>&1 | "
	             "/usr/bin/head -12 ; echo '--- end'");

	(void)write(2, "ws-log: the lines around the uid 88 request\n", 44);
	(void)system("/usr/bin/log show --last 6m --info --debug --style compact "
	             "--predicate 'process == \"coreservicesd\"' 2>&1 | "
	             "/usr/bin/grep -A8 'requestedUID=88' 2>&1 | "
	             "/usr/bin/head -24 ; echo '--- end of the uid 88 window'");

	(void)write(2, "ws-log: every universe line coreservicesd logged\n", 49);
	(void)system("/usr/bin/log show --last 6m --info --debug --style compact "
	             "--predicate 'process == \"coreservicesd\" AND "
	             "(eventMessage CONTAINS \"niverse\" OR eventMessage "
	             "CONTAINS \"sharedcache\" OR eventMessage CONTAINS "
	             "\"FSNode\")' 2>&1 | /usr/bin/head -18");

	(void)write(2, "ws-log: and its first words of all\n", 35);
	(void)system("/usr/bin/log show --last 6m --info --debug --style compact "
	             "--predicate 'process == \"coreservicesd\"' 2>&1 | "
	             "/usr/bin/head -10");

	(void)write(2, "ws-log: how coreservicesd is registered\n", 40);
	(void)system("/bin/launchctl print system/com.apple.coreservicesd 2>&1 | "
	             "/usr/bin/head -22");

	/*
	 * Which volume breaks the lookup.
	 *
	 * The mount table is the interesting part of the last boot:
	 *
	 *   /dev/disk3s1 on /                      apfs, sealed, ro, union
	 *   /dev/disk7s1 on /System/Volumes/Data   apfs
	 *   /dev/disk5s1 on .../Cryptexes/App      apfs, sealed, ro
	 *   /private/var/ngpu/preboot    on /System/Volumes/Preboot        bindfs
	 *   /System on .../Cryptexes/OS/System                             bindfs
	 *   /usr    on .../Cryptexes/OS/usr                                bindfs
	 *   /private/var/ngpu/bootshim   on .../apfs.fs/Contents/Resources bindfs
	 *   /private/var/ngpu/libexecshim on /usr/libexec                  bindfs
	 *
	 * Nine mounts, and **three of the bindfs ones are ours** -- the
	 * addon's unions over Preboot, over apfs.fs's Resources, and over
	 * /usr/libexec. `bindfs` is Apple's own cryptex mechanism, so the
	 * shape is not unheard of, but a CarbonCore universe that cannot find
	 * an entry for a device id is exactly what an unexpected mount would
	 * produce.
	 *
	 * Also worth noting: `disk1s1`, the volume the kernel's
	 * `attrlistbulk_iterator` complains about, is **not in the table at
	 * all**. Whatever it was, it is not mounted by the time anyone looks.
	 *
	 * `CFURLCopyResourcePropertyForKey` is the exact call IOSurface's
	 * connect makes, so asking it directly for each mount point names the
	 * offending volume instead of inferring it. One forked child per path
	 * with a five-second alarm: a path that hangs kills its own child and
	 * is reported, and the rest still get asked. Nothing here can stall
	 * the capture.
	 */
	ask_the_volumes("late, from the delayed child");

	(void)write(2, "ws-log: what is mounted\n", 24);
	(void)system("/sbin/mount 2>&1 | /usr/bin/head -16 ; "
	             "echo '--- stat of the volumes' ; "
	             "/usr/bin/stat -f '%d %N' / /System/Volumes/Data /private/var "
	             "2>&1");

	_exit(0);
}


/*
 * Whether the volumes can be identified, and *when*.
 *
 * All eight paths came back `identified` from the delayed child -- `/`,
 * `/usr`, `/usr/libexec`, `/private/var`, Data, Preboot, apfs.fs's Resources
 * and PrivateFrameworks. Nothing hung and nothing was refused. So
 * `CFURLCopyResourcePropertyForKey` on the volume identifier key is not
 * broken, and the mount shapes -- our three `bindfs` unions included -- are
 * not the problem in themselves. That is a clean negative and it kills the
 * unions hypothesis.
 *
 * Which leaves the one difference the test could not see: **time**. That
 * child runs three minutes after `watchdogd` starts, around 280 seconds into
 * the boot. WindowServer asks at around 40 seconds and
 * `coreservicesd`'s flood of `asked for zero entry ref` is timestamped with
 * it. If the universe is simply not built yet when WindowServer asks, then
 * every answer gathered at 280 seconds is the right answer to the wrong
 * question.
 *
 * So the same probe runs twice: once immediately, from `main`, at roughly a
 * hundred seconds -- as early as this program exists -- and once from the
 * delayed child as before. Two readings with a timestamp each. If the early
 * one fails and the late one succeeds, this is a race and the fix is to make
 * WindowServer wait or to build the universe sooner. If both succeed, the
 * failure is specific to WindowServer and the next place to look is what is
 * different about it -- its sandbox, its session, its entitlements.
 */
static void
ask_the_volumes(const char *when)
{
	/*
	 * Its own console, because `main`'s stderr goes nowhere.
	 *
	 * The early call produced **no output at all** last boot while the
	 * late one printed all eight lines. Not a failure of the probe: the
	 * delayed child does `dup2` of `/dev/console` onto its stdout and
	 * stderr before anything else, and `main` never has. Everything this
	 * function printed from `main` went to a descriptor nobody reads.
	 *
	 * Same mistake as `watchmatch` eating the reports, in a different
	 * costume: the output channel was arranged for one caller and then a
	 * second caller was added. So the function now points itself at the
	 * console, which is idempotent and works from either place.
	 */
	{
		const int console = open("/dev/console", O_WRONLY | O_NOCTTY);

		if (console >= 0) {
			/*
			 * **Both** descriptors, not just standard error.
			 *
			 * The previous fix here redirected fd 2 alone, and the
			 * early `sample coreservicesd` consequently printed
			 * nothing at all -- not even its own `--- end` marker,
			 * which is what gave it away. Anything run through
			 * `system()` writes to fd **1**, which was still
			 * `watchdogd`'s original stdout and goes nowhere.
			 *
			 * Fifth time output has gone missing in this work, and
			 * the second time at this exact spot. The first fix was
			 * right about the cause and incomplete about the remedy:
			 * I checked that `fprintf(stderr, ...)` worked and did
			 * not check that a subprocess did.
			 */
			(void)dup2(console, 1);
			(void)dup2(console, 2);
			if (console > 2) {
				(void)close(console);
			}
		}
	}
	fprintf(stderr, "ws-log: which volume cannot be identified (%s)\n", when);

	/*
	 * And the same lookup as WindowServer's own user.
	 *
	 * The race theory is dead. With `fsdelay=45` the registry stays busy
	 * until after `IOServiceWaitQuiet`, so WindowServer starts *after*
	 * `watchdogd` (pid 58) has already done the `/` lookup successfully --
	 * `volume: / became identifiable after 9 seconds` appears **before**
	 * the census that first lists `WindowServer(114)`. The universe is
	 * warm by the time it asks. And its stack is unchanged, to the
	 * instruction:
	 *
	 *   FileIDTreeGetCachedPort -> dispatch_once
	 *     -> scCreateSystemServiceVersion -> getStatus
	 *       -> connectToCoreServicesD
	 *         -> SCClientSession::checkinWithServer
	 *           -> _scclient_ServerCheckinWithResult_rpc -> mach_msg
	 *
	 * So `watchdogd` can check in with `coreservicesd` and WindowServer
	 * cannot. Same daemon, same call, same boot, different **client** --
	 * and the difference is not time.
	 *
	 * What differs is credentials and confinement: `watchdogd` is root out
	 * of libexec, WindowServer runs as `_windowserver`, sandboxed, with
	 * `homeDirPath` at `/var/empty`. A checkin that never gets a reply for
	 * one uid and answers instantly for another is a permission or session
	 * question, not a filesystem one.
	 *
	 * So ask as `_windowserver`. The child looks the user up by name --
	 * never a hardcoded uid -- drops its group and then its uid, and does
	 * the identical lookup with the same five-second alarm.
	 */
	/*
	 * `coreservicesd` **while** WindowServer is blocked.
	 *
	 * Every sample of that daemon so far was taken from the delayed child,
	 * around 280 seconds, by which time WindowServer has been killed and
	 * relaunched several times -- so "all threads idle" described a daemon
	 * with nothing to do, not a daemon serving the request that hangs.
	 * That is a sampling-window mistake of the same family as the `tail`
	 * that showed the wrong instance.
	 *
	 * This call runs early, around a hundred seconds, with `fsdelay=45`
	 * putting WindowServer's start at roughly sixty -- so it should catch
	 * the serving thread mid-checkin. If a thread is sitting in the
	 * universe *creation* path, that names the step that fails; if every
	 * thread is still idle while WindowServer waits, then the request was
	 * never dispatched and the problem is the port, not the work.
	 *
	 * A caution against the obvious conclusion from the last boot: a real
	 * Mac's WindowServer makes this same IOSurface connect long before any
	 * user logs in, so "no Aqua session" cannot by itself be why the
	 * universe is missing. The GUI-domain finding is solid; its causal
	 * role is not, and this sample is aimed at the mechanism rather than
	 * the correlation.
	 */
	if (when != NULL && when[0] == 'e') {
		const struct passwd *who = getpwnam("_windowserver");
		const pid_t child = fork();

		if (child == 0) {
			alarm(5);
			if (who == NULL) {
				fprintf(stderr, "volume: no _windowserver user to become\n");
				_exit(0);
			}
			(void)setgid(who->pw_gid);
			if (setuid(who->pw_uid) != 0) {
				fprintf(stderr, "volume: could not become uid %u\n",
				        (unsigned)who->pw_uid);
				_exit(0);
			}

			CFURLRef url = CFURLCreateWithFileSystemPath(
				NULL, CFSTR("/"), kCFURLPOSIXPathStyle, true);
			CFTypeRef answer = NULL;
			Boolean got = url != NULL &&
				CFURLCopyResourcePropertyForKey(
					url, kCFURLVolumeIdentifierKey, &answer, NULL);

			fprintf(stderr, "volume: / as uid %u -> %s\n",
			        (unsigned)who->pw_uid, got ? "identified" : "refused");
			_exit(0);
		}
		if (child > 0) {
			int how = 0;

			(void)waitpid(child, &how, 0);
			if (WIFSIGNALED(how)) {
				fprintf(stderr, "volume: / as _windowserver -> HUNG "
				        "(killed after 5s)\n");
			}
		}
	}

	/*
	 * And *when* the root volume becomes identifiable, which is the whole
	 * question now.
	 *
	 * The two probes answered it between them. Early, from `main` at
	 * roughly a hundred seconds:
	 *
	 *   volume: /                  -> HUNG (killed after 5s)
	 *   volume: /usr               -> identified
	 *   volume: /usr/libexec       -> identified
	 *   ... every other path       -> identified
	 *
	 * Late, from the delayed child at roughly 280 seconds: **all eight
	 * identified, including `/`.**
	 *
	 * So it is a race, and it is one volume: the root. `/` is
	 * `/dev/disk3s1`, apfs, sealed, read-only and `union`. Every other
	 * mount answers immediately from the first moment this program runs;
	 * `/` answers only later. WindowServer asks at about forty seconds,
	 * long before even the early probe, and a path on `/` is what IOSurface
	 * hands to `CFURLCopyResourcePropertyForKey`.
	 *
	 * That is why `coreservicesd` says `asked for zero entry ref`: the
	 * universe has no entry for the root device yet. It is not broken and
	 * the unions are not malformed -- the entry simply is not there when
	 * the compositor needs it.
	 *
	 * What decides the next move is **how late** it arrives. If `/`
	 * becomes identifiable a few seconds after this point, delaying
	 * WindowServer is viable. If it takes a hundred seconds, nothing short
	 * of fixing the root volume's registration will do. So the early
	 * caller polls `/` every two seconds and reports the first moment it
	 * answers, with the elapsed time attached.
	 */
	if (when != NULL && when[0] == 'e') {
		const time_t began = time(NULL);

		for (unsigned tries = 0; tries < 90; tries++) {
			const pid_t child = fork();

			if (child == 0) {
				alarm(3);

				CFURLRef url = CFURLCreateWithFileSystemPath(
					NULL, CFSTR("/"), kCFURLPOSIXPathStyle, true);
				CFTypeRef answer = NULL;

				_exit(url != NULL &&
				      CFURLCopyResourcePropertyForKey(
					      url, kCFURLVolumeIdentifierKey, &answer, NULL)
				      ? 0 : 1);
			}
			if (child < 0) {
				break;
			}

			int how = 0;

			(void)waitpid(child, &how, 0);
			if (WIFEXITED(how) && WEXITSTATUS(how) == 0) {
				fprintf(stderr, "volume: / became identifiable after %ld "
				        "seconds of waiting\n", (long)(time(NULL) - began));
				break;
			}
			if (tries == 89) {
				fprintf(stderr, "volume: / never became identifiable in "
				        "%ld seconds\n", (long)(time(NULL) - began));
			}
			sleep(2);
		}
	}

	/*
	 * The sample, now that root's universe is warm.
	 *
	 * Three findings in one line each, and none of them was the thing I
	 * kept fixing:
	 *
	 *   --- the shell runs
	 *   ws-log: system() returned 0
	 *   --- end of that sample (status 14)
	 *
	 * `system()` works and its output reaches the console, so neither the
	 * shell nor the descriptor was ever the problem -- both of my previous
	 * two "fixes" were aimed at nothing. And status **14** is `SIGALRM`:
	 * `sample` itself **hung**, and our own `alarm(20)` killed it.
	 *
	 * Which is a pleasing explanation rather than an obstacle.
	 * `/usr/bin/sample` symbolicates through CoreSymbolication, which uses
	 * CoreServices -- the very path that is blocked. The instrument
	 * depended on the thing being measured. It also explains cleanly why
	 * every sample from the delayed child worked: by 280 seconds root's
	 * universe is warm, because something has asked for it by then.
	 *
	 * And in this function, the thing that warms it is the `/` poll
	 * immediately above -- which the sample was running **before**. So the
	 * fix is not more plumbing but ordering: ask after the poll has
	 * returned, when root's universe exists and `sample` can symbolicate.
	 */
	/*
	 * Abandoned: sampling `coreservicesd` early.
	 *
	 * Warming root's universe first did not help -- `/ became identifiable
	 * after 7 seconds`, the sample ran after it, and still came back
	 * `status 14`, killed by its own alarm. So `sample`'s hang was never
	 * about the universe. The remaining explanation is that
	 * CoreSymbolication needs `coresymbolicationd`, which does not appear
	 * in any process census until past 200 seconds -- so early sampling
	 * cannot work on this board at all, and three boots is enough spent
	 * on it.
	 *
	 * **And the premise was wrong anyway, which is the part worth
	 * keeping.** I dropped the late samples as "the wrong window". They
	 * were not. Both late samples come from the same delayed child moments
	 * apart, and in that one window:
	 *
	 *   WindowServer -- blocked in _scclient_ServerCheckinWithResult_rpc,
	 *       1403 of 1403 samples
	 *   coreservicesd -- every thread idle: run loop in mach_msg, a
	 *       condvar wait, a blocking read
	 *
	 * That is the observation, and it is complete. The client is waiting
	 * for a reply **while the server has no thread working on its
	 * request**. The message was delivered -- `coreservicesd` logged the
	 * checkin, the identity token and the `zero entry ref` flood -- so the
	 * handler ran, hit the error, and **returned without replying**. A MIG
	 * handler that returns without sending its reply leaves the client
	 * blocked for ever, and nothing further will ever happen.
	 *
	 * So there is no mystery left in the mechanism, only in the error: the
	 * session universe for uid 88 cannot be made, and that is the single
	 * thing to fix. The next capture takes the lines *around* the uid-88
	 * RPC rather than the first fourteen of the log, since that is where
	 * the handler's bail-out would be recorded.
	 */
	if (0) {
		const pid_t child = fork();

		if (child == 0) {
			alarm(25);
			execl("/usr/bin/sample", "sample", "coreservicesd", "2",
			      "-file", "/dev/fd/2", (char *)NULL);
			fprintf(stderr, "ws-log: could not exec sample (%s)\n",
			        strerror(errno));
			_exit(0);
		}
		if (child > 0) {
			int how = 0;

			(void)waitpid(child, &how, 0);
			fprintf(stderr, "--- end of that sample (status %d)\n", how);
		}
	}
	{
		static const char *const paths[] = {
			"/", "/usr", "/usr/libexec", "/private/var",
			"/System/Volumes/Data", "/System/Volumes/Preboot",
			"/System/Library/Filesystems/apfs.fs/Contents/Resources",
			"/System/Library/PrivateFrameworks",
		};

		for (unsigned i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
			const pid_t child = fork();

			if (child == 0) {
				alarm(5);

				CFStringRef where = CFStringCreateWithCString(
					NULL, paths[i], kCFStringEncodingUTF8);
				CFURLRef url = where != NULL ?
					CFURLCreateWithFileSystemPath(
						NULL, where, kCFURLPOSIXPathStyle, true) : NULL;
				CFTypeRef answer = NULL;
				Boolean got = false;

				if (url != NULL) {
					got = CFURLCopyResourcePropertyForKey(
						url, kCFURLVolumeIdentifierKey, &answer, NULL);
				}
				fprintf(stderr, "volume: %s -> %s\n", paths[i],
				        got ? "identified" : "refused");
				_exit(0);
			}
			if (child < 0) {
				continue;
			}

			int how = 0;

			(void)waitpid(child, &how, 0);
			if (WIFSIGNALED(how)) {
				fprintf(stderr, "volume: %s -> HUNG (killed after 5s)\n",
				        paths[i]);
			}
		}
	}
}

int
main(int argc, char **argv)
{
	(void)argc;
	(void)argv;
	/*
	 * A build marker on **stdout**, first thing.
	 *
	 * The line below it goes to stderr and has never appeared in a single
	 * log, while `printf` lines from this same program (`swap: ...`) always
	 * do: **stderr is discarded for this daemon and stdout is kept**. So
	 * "the early marker is missing" has never meant anything, and two
	 * rounds of reasoning about whether the Metal probe ran were built on
	 * a channel that was never there.
	 *
	 * Bump the number with every shim rebuild. If this line is absent, or
	 * shows an older number than the one just built, the binary on the
	 * board is stale and nothing else in the log is evidence about the new
	 * code -- which is the suspicion the `daemons stage 0 status -1` line
	 * from the addon mount already raises.
	 */
	printf("shim: watchdogd build 10 (early)\n");
	fflush(stdout);
	/*
	 * **Relax library validation before WindowServer starts.**
	 *
	 * Removing `-disable_ws_acceleration` changed nothing: WindowServer
	 * still opened the accelerator twice (`type 5`) and still never loaded
	 * the Metal plugin -- all 64 `plugin:` lines stayed `[watchdogd]`. So
	 * that argument was not the cause, and calling it one went past the
	 * evidence.
	 *
	 * What differs between the two processes is privilege, not arguments.
	 * `watchdogd` is root, unsandboxed, and loads the bundle fine.
	 * WindowServer is an Apple **platform binary**, and library validation
	 * refuses to map a dylib into one unless it is signed by the same team;
	 * ours is ad-hoc (`codesign -s -`). `amfi_get_out_of_my_way` relaxes
	 * code-signing enforcement and does not necessarily disable library
	 * validation.
	 *
	 * This runs as root long before WindowServer, so it can try the knobs
	 * and report. Not a fix -- the measurement that says whether validation
	 * is the wall.
	 */
	{
		static const char *const knobs[] = {
			"vm.cs_library_validation",
			"vm.cs_enforcement",
			"vm.cs_all_vnodes",
		};

		/*
		 * **Report with `say()`, because these `printf`s were lost.**
		 *
		 * Last boot every one of them vanished -- the two build markers
		 * and both `csr:` lines -- while `swap:` and `hid:` printfs from
		 * this same program came through, and all four strings were
		 * verified present in the flashed addon by decompressing the
		 * entry. `main` ran straight past them (the swap probe's output
		 * and the Metal probe's codes both appear). I cannot explain
		 * which printfs survive and which do not, so I will stop relying
		 * on it: `say()` codes have never been lost once in this project,
		 * because the kernel prints them as they happen.
		 *
		 * Three codes per knob, so absence and refusal are distinct:
		 *
		 *   0x71/0x72/0x73  cs_library_validation: cleared / refused / absent
		 *   0x74/0x75/0x76  cs_enforcement
		 *   0x77/0x78/0x79  cs_all_vnodes
		 */
		/*
		 * **Which trusted directory actually holds the bundle?**
		 *
		 * `gpu_bundle_find_trusted` walks a three-entry table at
		 * `0x1e0afc050` inside libsystem_sandbox, 16 bytes per entry,
		 * and the directories are:
		 *
		 *     /Library/GPUBundles
		 *     /System/Library/Extensions
		 *     /AppleInternal/Library/Extensions   (flag 1, internal)
		 *
		 * `/Library/GPUBundles` is the interesting one: it is trusted,
		 * and it lives on the **Data** volume, which this board can
		 * write -- no sealed system volume needed. The addon format
		 * already has a `GPUBundles/` prefix for exactly that, but the
		 * boot log says `GPUBundles stage 1, status 2`, and 0 is what
		 * success looks like for these mounts elsewhere in the same line.
		 *
		 * So: does the bundle exist in either place?
		 *
		 *   0x7a (122) present in /Library/GPUBundles
		 *   0x7b (123) absent there
		 *   0x7c (124) present in /System/Library/Extensions
		 *   0x7d (125) absent there
		 */
		{
			static const char *const where[] = {
				"/Library/GPUBundles/NativeMaliMetal.bundle",
				"/System/Library/Extensions/NativeMaliMetal.bundle",
			};

			for (unsigned which = 0; which < 2; which++) {
				struct stat found;

				say(stat(where[which], &found) == 0
				    ? 0x7a + which * 2 : 0x7b + which * 2);
			}

			/*
			 * **Put it in the canonical directory too.**
			 *
			 * Measured: `122` and `125` -- the bundle **is** in
			 * `/Library/GPUBundles` and is **not** in
			 * `/System/Library/Extensions`. So the `GPUBundles`
			 * staging works and it is the extensions union mount
			 * that does not (`addon mounts: extensions stage 1
			 * status 2` every boot).
			 *
			 * Both directories are in libsystem_sandbox's trusted
			 * table, so `gpu_bundle_find_trusted` can resolve the
			 * bundle either way -- and watchdogd loads it from
			 * `/Library/GPUBundles` today. But WindowServer does
			 * not, and the one structural difference left is that
			 * Apple's own GPU bundles live in
			 * `/System/Library/Extensions`: whatever WindowServer's
			 * sandbox permits, that is the path it is written for.
			 *
			 * This runs as root before WindowServer starts, so it
			 * can simply copy the bundle there. If the system
			 * volume refuses the write, that is an answer too, and
			 * a useful one -- it would mean the canonical directory
			 * is unreachable on this board and the sandbox profile
			 * is the thing to read next.
			 *
			 *   0x7e (126) the copy reported success
			 *   0x7f (127) the copy failed
			 */
			/*
			 * **Can uid 88 read it?**
			 *
			 * `plugin: [SecurityAgent]` appeared for the first time
			 * this boot -- 18 lines -- so the bundle **does** load
			 * in a process other than `watchdogd`, and a sandboxed
			 * GUI one at that. That rules out the sandbox, library
			 * validation and the bundle's placement all at once.
			 *
			 * It also rules out timing: WindowServer reads
			 * `MetalPluginName` three times (log lines 1854, 2284,
			 * 5164) and SecurityAgent's successful load sits
			 * between the second and third.
			 *
			 * What is left is who they are. `watchdogd` and
			 * `SecurityAgent` run as **root**; WindowServer runs as
			 * **uid 88**, `_windowserver`. And the macOS profile
			 * patch deliberately marks the `/Library/GPUBundles`
			 * files `com.apple.rootless = KernelExtensionManagement`
			 * and `SF_RESTRICTED` (`protected 11` in the writer's
			 * line), which is about trust -- but the ordinary mode
			 * bits decide whether uid 88 may open the file at all.
			 *
			 *   128/129  /Library/GPUBundles              world-readable?
			 *   130/131  .../NativeMaliMetal.bundle       world-readable?
			 *   132/133  .../Contents/MacOS/NativeMaliMetal
			 */
			{
				static const char *const chain[] = {
					"/Library/GPUBundles",
					"/Library/GPUBundles/NativeMaliMetal.bundle",
					"/Library/GPUBundles/NativeMaliMetal.bundle/Contents/MacOS/NativeMaliMetal",
				};

				for (unsigned step = 0; step < 3; step++) {
					struct stat how;

					if (stat(chain[step], &how) != 0) {
						say(0x81 + step * 2);
						continue;
					}
					say((how.st_mode & S_IROTH) != 0
					    ? 0x80 + step * 2 : 0x81 + step * 2);
				}
			}

			struct stat already;

			if (stat(where[1], &already) != 0) {
				const pid_t child = fork();

				if (child == 0) {
					execl("/bin/cp", "cp", "-R",
					      "/Library/GPUBundles/NativeMaliMetal.bundle",
					      "/System/Library/Extensions/", (char *)NULL);
					_exit(127);
				}
				if (child > 0) {
					int how = 0;

					if (waitpid(child, &how, 0) == child) {
						say(WIFEXITED(how) && WEXITSTATUS(how) == 0
						    ? 0x7e : 0x7f);
					}
					say(stat(where[1], &already) == 0 ? 0x7c : 0x7d);
				}
			}
		}

		for (unsigned which = 0; which < 3; which++) {
			int off = 0, before = -1;
			size_t size = sizeof(before);
			const unsigned base = 0x71 + which * 3;

			if (sysctlbyname(knobs[which], &before, &size, NULL, 0) != 0) {
				say(base + 2);
				continue;
			}
			say(sysctlbyname(knobs[which], NULL, 0, &off, sizeof(off)) == 0
			    ? base : base + 1);
		}
	}
	fflush(stdout);
	fprintf(stderr, "watchdogd (owner): no watchdog service on this board; the firmware owns it\n");
	/*
	 * First, before any other probe.
	 *
	 * It was last, and it missed the only thing it exists to catch. Its
	 * first sample already showed `pid 298`, the instance that stops early
	 * at the HID error and stays at five megabytes -- meaning the two
	 * instances that reached Metal and ballooned to 6.2 GB had both lived
	 * and died before the sampler forked. Everything above it in this list
	 * is slow: the volume probes fork one child per path and the framebuffer
	 * and shim probes do IOKit work.
	 *
	 * Fourth artefact of this exact shape in these notes, and the rule was
	 * already written down: an instrument aimed at the right question and
	 * the wrong moment. A watcher that must cover the whole boot starts
	 * before anything that can take time.
	 */
	watch_what_windowserver_holds();
	/*
	 * Second, not last. It used to run after the volume, framebuffer, shim
	 * and crash-report probes, the last of which polls for 300 seconds on a
	 * board that lives about 525 -- so its answer arrived, if at all, at the
	 * very edge of the log. The Metal question is now the sharpest one
	 * there is, so it is asked while there is plenty of boot left.
	 */
	ask_metal_for_a_device();
	try_the_event_driver();
	ask_the_volumes("early, straight from main");
	ask_what_userspace_sees();
	ask_the_framebuffer_to_begin_a_swap();
	/*
	 * **Early stdout is lost; late stdout is kept.**
	 *
	 * Build 4 was on the board -- the flashed addon's `watchdogd` contains
	 * `shim: watchdogd build 4`, the libexec union mounted
	 * (`libexec shim stage 5, status 0`), the writer wrote all seven files
	 * fresh (`7 written, 0 same`), and only this binary prints `swap:` --
	 * yet its first two printfs produced nothing while its later ones
	 * printed normally. So the binary was never stale: **launchd connects
	 * this daemon's stdout after it has already started**, and anything
	 * printed before that is gone, fflush or not. The staleness reading was
	 * wrong, and the absent marker was the same missing channel again.
	 *
	 * So the marker and the Metal probe are repeated here, after probes
	 * whose output provably survives.
	 */
	printf("shim: watchdogd build 10 (late, after the swap probe)\n");
	fflush(stdout);
	ask_metal_for_a_device();
	ask_the_shim_to_take_a_frame();
	ask_the_log_about_windowserver();
	ask_coregraphics_in_a_child();
	ask_in_a_child();
	return 0;
}
