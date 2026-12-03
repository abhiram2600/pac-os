// SPDX-License-Identifier: MIT
// Owner replacement of /usr/libexec/logd, for seeing the rest of the boot.
//
// Everything launchd and the daemons say goes to the console until logd
// exists; from the moment it does, it drains the log and the console goes
// quiet. On a machine with a screen and a terminal that is what you want. On
// this one the console is the only thing that survives a reset -- it is
// copied into a ring buffer the next Android boot can read -- so the real
// logd makes the second half of every boot invisible. The last capture was
// fifty-nine kilobytes for thirty-seven minutes, almost all of it the first
// ninety seconds.
//
// This program takes logd's place and never collects anything, so the log
// stays where it can be read. It must not exit: its launchd job restarts it
// whatever it returns, and a stub that exits immediately becomes a restart
// loop that fills the log with its own starting -- which is exactly what the
// first attempt at this did, four hundred times, up to pid 349. So it sleeps,
// and keeps sleeping, and the boot goes on around it.
//
// Nothing else is affected: a process that writes to a log nobody drains
// carries on. This is a diagnostic, not a fix, and it comes out again once
// there is a screen to read the log on.
#include <stdio.h>
#include <unistd.h>

int
main(int argc, char **argv)
{
	(void)argc;
	(void)argv;
	fprintf(stderr, "logd (owner): not collecting, so the console keeps the boot\n");
	for (;;) {
		pause();
	}
}
