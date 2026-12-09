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
#include <signal.h>
#include <stdio.h>
#include <sys/wait.h>
#include <unistd.h>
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
	void *metal = dlopen("/System/Library/Frameworks/Metal.framework/Metal", RTLD_LAZY);

	if (metal == NULL) {
		say(0x52);
		_exit(0);
	}
	void *(*create)(void) = (void *(*)(void))dlsym(metal, "MTLCreateSystemDefaultDevice");
	if (create == NULL) {
		say(0x52);
		_exit(0);
	}
	say(create() != NULL ? 0x50 : 0x51);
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
		/* No child to ask in, and asking here would risk the boot. */
		return;
	}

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
		say(0x53);
	}
}

int
main(int argc, char **argv)
{
	(void)argc;
	(void)argv;
	fprintf(stderr, "watchdogd (owner): no watchdog service on this board; the firmware owns it\n");
	ask_what_userspace_sees();
	ask_metal_for_a_device();
	return 0;
}
