/*
 * (hakios, beyond1lte) bluetoothd's first step, in order and not in parallel: run BlueTool -R to its end,
 * then become bluetoothd in the same process image. iOS has no /bin/sh (411 taught that), so this is the
 * shell. BlueTool and bluetoothd share one UART; started as two launchd jobs they open it together and
 * their HCI traffic interleaves (408's log: unit 1 and unit 2 both live), and the phone's Bluetooth then
 * spins. BlueTool is the one that resets the chip, so it goes first and completes; nobody else has the
 * port until bluetoothd execs.
 *
 * argv[0] is what the kernel's injection matches on: "BlueTool" while BlueTool runs, "bluetoothd" after.
 */
#include <errno.h>
#include <spawn.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

int
main(void)
{
	char *tool_argv[] = { "/usr/sbin/BlueTool", "-R", NULL };
	char *daemon_argv[] = { "/usr/sbin/bluetoothd", NULL };
	pid_t pid;
	int status;

	if (posix_spawn(&pid, "/usr/sbin/BlueTool", NULL, NULL, tool_argv, environ) == 0) {
		waitpid(pid, &status, 0);
	} else {
		fprintf(stderr, "btstart: BlueTool: %s\n", strerror(errno));
	}
	execve("/usr/sbin/bluetoothd", daemon_argv, environ);
	fprintf(stderr, "btstart: bluetoothd: %s\n", strerror(errno));
	return 1;
}
