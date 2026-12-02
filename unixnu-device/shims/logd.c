// SPDX-License-Identifier: MIT
// Diagnostic replacement of /usr/libexec/logd. Not for a working system.
//
// launchd writes to the console until logd is running, and to logd after that.
// On this board logd's files live on the Data volume, which is made of memory
// and does not survive the reset that follows a panic -- so the moment logd
// starts, every message that matters becomes unreadable. launchd aborts a few
// tasks later and says why into that void.
//
// Exiting immediately keeps launchd on the console. Shown over the original
// with libexec-boot-shim=1, and only while the question is what launchd says.
#include <stdio.h>

int
main(int argc, char **argv)
{
	(void)argc;
	(void)argv;
	fprintf(stderr, "logd (owner): not running, so launchd keeps logging to the console\n");
	return 0;
}
